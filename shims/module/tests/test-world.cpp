/* The world library with real module processes (plan P8.4): three native
 * modules in one ENUM row, a scripted controller on the bus, and the world's
 * lockstep rounds between them. The clock here is the test's own, which is the
 * role QEMU's virtual clock plays in the launcher.
 *
 * Covered: ENUM placement of three modules in chain order, the 500 us reply
 * turnaround measured from the end of the command (so the bytes the modules
 * hear are delivered at their stop bit), homing of all three against their own
 * model hall edge, the controller-visible trace not depending on the idle
 * window width, an identical replay, and a module reset by re-exec. */

#include "acutest.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <stdexcept>
#include <string>
#include <vector>

extern "C" {
#include "bus.h"
#include "enum-chain.h"
#include "scenario-control.h"
#include "world.h"
}
#include "sfbus.h"

#define REQUIRE(condition)                                                                         \
  do {                                                                                             \
    if (!(condition)) {                                                                            \
      throw std::runtime_error(#condition);                                                        \
    }                                                                                              \
  } while (false)

namespace {

const vclock_time_t US = 1000;
const vclock_time_t MS = 1000000;
const vclock_time_t BYTE_NS = 40 * US;
const vclock_time_t REPLY_DELAY_NS = 500 * US;
const uint32_t SEED = 4242;
const size_t MODULES = 3;

const char HARDWARE[] = "{\"schema\":1,\"rows\":1,\"modules\":["
                        "{\"row\":0,\"counts_per_revolution\":10856.0,\"hall_offset_degrees\":-2.0,"
                        "\"backlash_degrees\":0.5,\"uid\":\"0102030405060708090a0b0c\"},"
                        "{\"row\":0,\"counts_per_revolution\":10856.0,\"hall_offset_degrees\":-1.0,"
                        "\"backlash_degrees\":0.6,\"uid\":\"1112131415161718191a1b1c\"},"
                        "{\"row\":0,\"counts_per_revolution\":10856.0,\"hall_offset_degrees\":-3.0,"
                        "\"backlash_degrees\":0.4,\"uid\":\"2122232425262728292a2b2c\"}]}";

struct Reply {
  sfbus::Frame frame;
  vclock_time_t first_start;
  vclock_time_t last_end;
};

struct Rig {
  sfemu_bus bus;
  sfemu_enum_chain chain;
  sfemu_world world;
  int controller = -1;
  char config_path[64] = {0};
  bool ready = false;

  std::vector<Reply> replies;
  std::vector<sfemu_bus_byte> rx_log;
  sfbus::Parser parser;
  vclock_time_t command_end = 0;
  vclock_time_t step = 1 * MS;

  Rig() {
    memset(&bus, 0, sizeof(bus));
    memset(&chain, 0, sizeof(chain));
    memset(&world, 0, sizeof(world));
  }

  ~Rig() {
    if (ready) {
      sfemu_world_free(&world);
      sfemu_enum_chain_free(&chain);
      sfemu_bus_free(&bus);
    }
    if (config_path[0] != 0) {
      unlink(config_path);
    }
  }

  void start(vclock_time_t idle_window = 0, uint32_t seed = SEED) {
    snprintf(config_path, sizeof(config_path), "/tmp/sfemu-world-test-XXXXXX");
    const int fd = mkstemp(config_path);
    REQUIRE(fd >= 0);
    REQUIRE(write(fd, HARDWARE, strlen(HARDWARE)) == (ssize_t)strlen(HARDWARE));
    close(fd);

    REQUIRE(sfemu_bus_init(&bus, SFEMU_BUS_DEFAULT_BAUD) == 0);
    controller = sfemu_bus_attach(&bus, nullptr, nullptr, false);
    REQUIRE(controller >= 0);
    const size_t rows[] = {MODULES};
    REQUIRE(sfemu_enum_chain_init(&chain, rows, 1, true) == 0);
    ready = true;

    sfemu_world_options options = {};
    options.idle_window_ns = idle_window;
    sfemu_world_init(&world, &bus, &chain, &options);
    char seed_text[16];
    snprintf(seed_text, sizeof(seed_text), "%u", seed);
    for (size_t i = 0; i < MODULES; i++) {
      char program[] = SFEMU_TEST_MODULE_PATH;
      char index[8];
      snprintf(index, sizeof(index), "%zu", i);
      char *argv[] = {program, config_path, index, seed_text, nullptr};
      char name[16];
      snprintf(name, sizeof(name), "module%zu", i);
      REQUIRE(sfemu_world_add_module(&world, name, program, argv) == (int)i);
    }
    REQUIRE(sfemu_world_start(&world, 10000) == 0);
  }

  vclock_time_t now() const { return world.now; }

  void harvest() {
    sfemu_bus_rx_byte rx;
    while (sfemu_bus_receive(&bus, controller, &rx) == 1) {
      rx_log.push_back(rx.wire);
      if (parser.feed(rx.wire.value, (uint32_t)(rx.wire.end / MS))) {
        const sfbus::Frame frame = parser.frame();
        const size_t length = 6 + (size_t)frame.len;
        REQUIRE(rx_log.size() >= length);
        replies.push_back({frame, rx_log[rx_log.size() - length].start, rx.wire.end});
      }
    }
  }

  void run_until(vclock_time_t target) {
    while (world.now < target) {
      const vclock_time_t to = world.now + step < target ? world.now + step : target;
      REQUIRE(sfemu_world_advance(&world, to) == 0);
      harvest();
    }
  }

  void set_head(bool high) {
    sfemu_enum_set_head(&chain, high);
    sfemu_world_head_changed(&world, world.now);
  }

  /* The controller sends one frame starting now, as the attachment queues the
   * guest's: the whole frame at once, driver enable around it. */
  void send(uint8_t address, uint8_t command, const void *payload = nullptr, uint8_t size = 0) {
    uint8_t frame[sfbus::MAX_FRAME];
    const size_t length = sfbus::encode(frame, address, command, payload, size);
    const vclock_time_t start = world.now;
    const vclock_time_t end = start + (vclock_time_t)length * BYTE_NS;
    REQUIRE(sfemu_bus_set_driver(&bus, controller, true, start) == 0);
    REQUIRE(sfemu_bus_send_frame(&bus, controller, frame, length, start) == 0);
    REQUIRE(sfemu_bus_set_driver(&bus, controller, false, end) == 0);
    command_end = end;
  }

  const Reply *await_reply(vclock_time_t budget) {
    const size_t before = replies.size();
    const vclock_time_t give_up = world.now + budget;
    while (replies.size() == before && world.now < give_up) {
      run_until(world.now + step);
    }
    return replies.size() > before ? &replies.back() : nullptr;
  }

  const Reply *exchange(uint8_t address, uint8_t command, const void *payload = nullptr,
                        uint8_t size = 0, vclock_time_t budget = 40 * MS) {
    send(address, command, payload, size);
    return await_reply(budget);
  }

  sfbus::Status status(uint8_t address) {
    const Reply *reply = exchange(address, sfbus::C_STATUS);
    REQUIRE(reply != nullptr);
    REQUIRE(reply->frame.cmd == (sfbus::C_STATUS | sfbus::REPLY));
    sfbus::Status s;
    REQUIRE(reply->frame.len == sizeof(s));
    memcpy(&s, reply->frame.data, sizeof(s));
    return s;
  }

  /* The enumeration the controller runs: one position at a time, a discover,
   * an assignment, and two advances. Returns the UIDs in placement order. */
  std::vector<sfbus::Ping> enumerate(bool checks) {
    std::vector<sfbus::Ping> placed;
    run_until(world.now + 2 * MS);
    for (int pass = 0; pass < 2; pass++) {
      send(sfbus::ADDR_BCAST, sfbus::C_UNASSIGN);
      run_until(command_end + 5 * MS);
    }
    set_head(true);
    run_until(world.now + 20 * MS);
    for (size_t position = 0; position <= MODULES; position++) {
      const uint8_t seed_byte = (uint8_t)(position + 1);
      const Reply *reply = exchange(sfbus::ADDR_NEW, sfbus::C_DISCOVER, &seed_byte, 1, 40 * MS);
      if (reply == nullptr) {
        break;
      }
      sfbus::Ping ping;
      REQUIRE(reply->frame.cmd == (sfbus::C_DISCOVER | sfbus::REPLY));
      REQUIRE(sfbus::decodePing(reply->frame.data, reply->frame.len, ping));
      if (checks) {
        /* The reply starts after the turnaround and the module's slot, counted
         * from the stop bit of the command's last byte. */
        uint32_t uid[3];
        memcpy(uid, ping.uid, sizeof(uid));
        const vclock_time_t slot =
            (vclock_time_t)sfbus::discoverSlot(uid, seed_byte) * sfbus::SLOT_US * US;
        const vclock_time_t delay = reply->first_start - command_end;
        TEST_CHECK(delay >= slot + REPLY_DELAY_NS);
        TEST_CHECK(delay <= slot + REPLY_DELAY_NS + 30 * US);
      }
      placed.push_back(ping);
      run_until(world.now + 20 * MS);
      sfbus::AssignMsg assign;
      memcpy(assign.uid, ping.uid, sizeof(assign.uid));
      assign.addr = (uint8_t)placed.size();
      REQUIRE(exchange(sfbus::ADDR_NEW, sfbus::C_ASSIGN, &assign, sizeof(assign)) != nullptr);
      run_until(world.now + 2 * MS);
      for (int pass = 0; pass < 2; pass++) {
        send(sfbus::ADDR_BCAST, sfbus::C_ADVANCE);
        run_until(command_end + 2 * MS);
      }
    }
    return placed;
  }
};

std::string render(const Rig &rig) {
  std::string out;
  char line[160];
  for (const Reply &r : rig.replies) {
    snprintf(line, sizeof(line), "reply %lld %lld %02x %02x %u:", (long long)r.first_start,
             (long long)r.last_end, r.frame.addr, r.frame.cmd, r.frame.len);
    out += line;
    for (uint8_t i = 0; i < r.frame.len; i++) {
      snprintf(line, sizeof(line), "%02x", r.frame.data[i]);
      out += line;
    }
    out += "\n";
  }
  return out;
}

bool uid_is(const sfbus::Ping &ping, const char *hex) {
  uint8_t bytes[12];
  for (int i = 0; i < 12; i++) {
    unsigned value = 0;
    sscanf(hex + 2 * i, "%2x", &value);
    bytes[i] = (uint8_t)value;
  }
  return memcmp(ping.uid, bytes, sizeof(bytes)) == 0;
}

} /* namespace */

static void test_three_modules_are_placed_in_chain_order(void) {
  Rig rig;
  rig.start();
  const std::vector<sfbus::Ping> placed = rig.enumerate(true);
  TEST_CHECK(placed.size() == MODULES);
  if (placed.size() == MODULES) {
    TEST_CHECK(uid_is(placed[0], "0102030405060708090a0b0c"));
    TEST_CHECK(uid_is(placed[1], "1112131415161718191a1b1c"));
    TEST_CHECK(uid_is(placed[2], "2122232425262728292a2b2c"));
  }

  /* Every placed module answers from its own address after the turnaround,
   * and the ENUM_OUT chain went high module by module. */
  for (uint8_t address = 1; address <= MODULES; address++) {
    const Reply *reply = rig.exchange(address, sfbus::C_PING);
    TEST_CHECK(reply != nullptr);
    if (reply != nullptr) {
      TEST_CHECK(reply->frame.addr == address);
      const vclock_time_t delay = reply->first_start - rig.command_end;
      TEST_CHECK(delay >= REPLY_DELAY_NS && delay <= REPLY_DELAY_NS + 30 * US);
    }
    rig.run_until(rig.now() + 2 * MS);
  }
  TEST_CHECK(rig.world.stats.rejected_events == 0);
  TEST_CHECK(rig.world.stats.cut_rounds > 0);
  TEST_CHECK(rig.world.stats.bytes_delivered > 0);
}

static void test_each_module_homes_against_its_own_hall_edge(void) {
  Rig rig;
  rig.start();
  TEST_CHECK(rig.enumerate(false).size() == MODULES);
  rig.run_until(rig.now() + 5 * MS);

  /* Home with the firmware's own default duties. Only homing is under test, so
   * turn off the defaults that make a module travel on to the blank flap
   * afterwards (flap 0 is the hall edge; there is no rest flap). */
  for (uint8_t address = 1; address <= MODULES; address++) {
    const sfbus::SetMsg settings[] = {{sfbus::K_FOFF, 0}, {sfbus::K_REST, -1}};
    for (const sfbus::SetMsg &setting : settings) {
      REQUIRE(rig.exchange(address, sfbus::C_SET, &setting, sizeof(setting)) != nullptr);
      rig.run_until(rig.now() + 2 * MS);
    }
  }
  for (uint8_t address = 1; address <= MODULES; address++) {
    const Reply *reply = rig.exchange(address, sfbus::C_HOME);
    REQUIRE(reply != nullptr);
    rig.run_until(rig.now() + 2 * MS);
  }
  bool homed[MODULES + 1] = {false};
  for (int poll = 0; poll < 100; poll++) {
    rig.run_until(rig.now() + 40 * MS);
    bool all = true;
    for (uint8_t address = 1; address <= MODULES; address++) {
      if (!homed[address]) {
        const sfbus::Status s = rig.status(address);
        homed[address] =
            s.mode == sfbus::M_IDLE && (s.flags & sfbus::F_HOMED) && s.stop == sfbus::R_HOMED;
      }
      all = all && homed[address];
    }
    if (all) {
      break;
    }
  }
  for (uint8_t address = 1; address <= MODULES; address++) {
    TEST_CHECK(homed[address]);
  }
}

static void test_the_trace_does_not_depend_on_the_idle_window(void) {
  /* What the controller sees (reply bytes and their wire times) depends on the
   * module firmware and the bus, not on how wide the quiet-bus grants are. */
  Rig wide;
  wide.start(4 * MS);
  TEST_CHECK(wide.enumerate(false).size() == MODULES);
  Rig narrow;
  narrow.start(200 * US);
  TEST_CHECK(narrow.enumerate(false).size() == MODULES);
  TEST_CHECK(!wide.replies.empty());
  TEST_CHECK(render(wide) == render(narrow));
  TEST_CHECK(narrow.world.stats.rounds > wide.world.stats.rounds);
}

static void test_the_same_run_replays_identically(void) {
  Rig first;
  first.start();
  TEST_CHECK(first.enumerate(false).size() == MODULES);
  Rig second;
  second.start();
  TEST_CHECK(second.enumerate(false).size() == MODULES);
  TEST_CHECK(!first.replies.empty());
  TEST_CHECK(render(first) == render(second));
}

static void test_a_module_reset_by_re_exec_is_placed_again(void) {
  Rig rig;
  rig.start();
  TEST_CHECK(rig.enumerate(false).size() == MODULES);
  const size_t boots = rig.world.hub.clients[0].generations;
  REQUIRE(sfemu_world_reset_module(&rig.world, 0, 10000) == 0);
  TEST_CHECK(rig.world.hub.clients[0].generations == boots + 1);
  rig.run_until(rig.now() + 5 * MS);

  /* Module 1 is unplaced again and, with ENUM_IN still high, answers
   * discovery; the other two still answer from their addresses. */
  const uint8_t seed_byte = 9;
  TEST_CHECK(rig.exchange(sfbus::ADDR_NEW, sfbus::C_DISCOVER, &seed_byte, 1) != nullptr);
  rig.run_until(rig.now() + 20 * MS);
  TEST_CHECK(rig.exchange(2, sfbus::C_PING) != nullptr);
  rig.run_until(rig.now() + 2 * MS);
  TEST_CHECK(rig.exchange(3, sfbus::C_PING) != nullptr);
}

static void test_a_power_loss_silences_the_module_until_the_supply_returns(void) {
  Rig rig;
  rig.start();
  TEST_CHECK(rig.enumerate(false).size() == MODULES);
  const size_t boots = rig.world.hub.clients[0].generations;
  const vclock_time_t lost_at = rig.now();
  REQUIRE(sfemu_world_power_cycle_module(&rig.world, 0, 60 * MS, 10000) == 0);
  TEST_CHECK(rig.world.hub.clients[0].generations == boots + 1);

  /* Module 1 would answer discovery now (it is unplaced after any reset and
   * its ENUM_IN is high), but its supply is down: nothing comes back, while
   * the modules that kept their power still answer. */
  const uint8_t seed_byte = 9;
  rig.run_until(lost_at + 2 * MS);
  TEST_CHECK(rig.exchange(sfbus::ADDR_NEW, sfbus::C_DISCOVER, &seed_byte, 1, 20 * MS) == nullptr);
  TEST_CHECK(rig.now() < lost_at + 60 * MS);
  TEST_CHECK(rig.exchange(2, sfbus::C_PING) != nullptr);

  /* Once the supply returns the module boots fresh and answers again. */
  rig.run_until(lost_at + 80 * MS);
  TEST_CHECK(rig.exchange(sfbus::ADDR_NEW, sfbus::C_DISCOVER, &seed_byte, 1) != nullptr);
}

/* Send one control command and return the reply text. */
static std::string ask(int peer, sfemu_scenario_control *control, const sfemu_world *world,
                       const std::string &command) {
  REQUIRE(send(peer, command.data(), command.size(), 0) == (ssize_t)command.size());
  sfemu_scenario_request(control, world);
  char reply[128];
  const ssize_t size = recv(peer, reply, sizeof(reply) - 1, MSG_DONTWAIT);
  REQUIRE(size > 0);
  return std::string(reply, (size_t)size);
}

static void test_the_control_channel_schedules_a_power_loss(void) {
  Rig rig;
  rig.start();
  TEST_CHECK(rig.enumerate(false).size() == MODULES);
  int pair[2];
  REQUIRE(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0);
  sfemu_scenario_control control;
  REQUIRE(sfemu_scenario_control_open(&control, pair[0]) == 0);

  const vclock_time_t at = rig.now() + 10 * MS;
  const std::string when = std::to_string(at);
  /* Unknown modules, empty or absurd durations and times in the past are
   * refused, and nothing is scheduled. */
  TEST_CHECK(ask(pair[1], &control, &rig.world, "power 0 " + when + " 1000000").rfind("error", 0) ==
             0);
  TEST_CHECK(ask(pair[1], &control, &rig.world, "power 4 " + when + " 1000000").rfind("error", 0) ==
             0);
  TEST_CHECK(ask(pair[1], &control, &rig.world, "power 1 " + when + " 0").rfind("error", 0) == 0);
  TEST_CHECK(ask(pair[1], &control, &rig.world, "power 1 " + when + " -5").rfind("error", 0) == 0);
  TEST_CHECK(
      ask(pair[1], &control, &rig.world, "power 1 " + when + " 600000000001").rfind("error", 0) ==
      0);
  TEST_CHECK(ask(pair[1], &control, &rig.world, "power 1 1 1000000").rfind("error", 0) == 0);
  TEST_CHECK(
      ask(pair[1], &control, &rig.world, "power 1 " + when + " 1000000 extra").rfind("error", 0) ==
      0);
  /* A power request names what it needs; the other commands keep the generic
   * reply. */
  TEST_CHECK(ask(pair[1], &control, &rig.world, "power 1 " + when).rfind("error power needs", 0) ==
             0);
  TEST_CHECK(
      ask(pair[1], &control, &rig.world, "reset 9 " + when).rfind("error unknown module", 0) == 0);
  TEST_CHECK(control.pending == nullptr);

  TEST_CHECK(ask(pair[1], &control, &rig.world, "power 1 " + when + " 40000000") == "ok");
  const size_t boots = rig.world.hub.clients[0].generations;
  /* Nothing happens before the time, and at it the module is power-cycled. */
  REQUIRE(sfemu_scenario_advance(&control, &rig.world, at - 1) == 0);
  TEST_CHECK(rig.world.hub.clients[0].generations == boots);
  REQUIRE(sfemu_scenario_advance(&control, &rig.world, at + 1 * MS) == 0);
  TEST_CHECK(rig.world.hub.clients[0].generations == boots + 1);
  TEST_CHECK(rig.world.hub.clients[1].generations == 1);
  /* It is dark now: discovery gets no answer from it. */
  const uint8_t seed_byte = 9;
  TEST_CHECK(rig.exchange(sfbus::ADDR_NEW, sfbus::C_DISCOVER, &seed_byte, 1, 20 * MS) == nullptr);
  rig.run_until(at + 60 * MS);
  TEST_CHECK(rig.exchange(sfbus::ADDR_NEW, sfbus::C_DISCOVER, &seed_byte, 1) != nullptr);

  sfemu_scenario_control_close(&control);
  close(pair[1]);
}

/* A power cycle must not make the world wait for the dark module: one long
 * advance, with nothing ticking the world in between, runs the whole outage at
 * model speed, and the module is back and answering afterwards. */
static void test_a_power_loss_does_not_stall_a_single_long_advance(void) {
  Rig rig;
  rig.start();
  TEST_CHECK(rig.enumerate(false).size() == MODULES);
  const vclock_time_t lost_at = rig.now();
  REQUIRE(sfemu_world_power_cycle_module(&rig.world, 0, 60 * MS, 10000) == 0);

  const auto began = std::chrono::steady_clock::now();
  REQUIRE(sfemu_world_advance(&rig.world, lost_at + 200 * MS) == 0);
  const auto wall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - began)
                           .count();
  TEST_CHECK(rig.world.now == lost_at + 200 * MS);
  TEST_CHECK(wall_ms < 2000);

  const uint8_t seed_byte = 9;
  TEST_CHECK(rig.exchange(sfbus::ADDR_NEW, sfbus::C_DISCOVER, &seed_byte, 1) != nullptr);
}

/* The same, with the outage scheduled through the control channel so that it
 * begins inside one long advance: the world keeps running through it. */
static void test_a_scheduled_power_loss_inside_one_advance_runs_at_model_speed(void) {
  Rig rig;
  rig.start();
  TEST_CHECK(rig.enumerate(false).size() == MODULES);
  int pair[2];
  REQUIRE(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0);
  sfemu_scenario_control control;
  REQUIRE(sfemu_scenario_control_open(&control, pair[0]) == 0);
  const vclock_time_t at = rig.now() + 10 * MS;
  TEST_CHECK(ask(pair[1], &control, &rig.world, "power 1 " + std::to_string(at) + " 60000000") ==
             "ok");

  const auto began = std::chrono::steady_clock::now();
  REQUIRE(sfemu_scenario_advance(&control, &rig.world, at + 200 * MS) == 0);
  const auto wall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - began)
                           .count();
  TEST_CHECK(rig.world.now == at + 200 * MS);
  TEST_CHECK(wall_ms < 2000);
  const uint8_t seed_byte = 9;
  TEST_CHECK(rig.exchange(sfbus::ADDR_NEW, sfbus::C_DISCOVER, &seed_byte, 1) != nullptr);

  sfemu_scenario_control_close(&control);
  close(pair[1]);
}

TEST_LIST = {
    {"three modules are placed in chain order", test_three_modules_are_placed_in_chain_order},
    {"each module homes against its own hall edge",
     test_each_module_homes_against_its_own_hall_edge},
    {"the trace does not depend on the idle window",
     test_the_trace_does_not_depend_on_the_idle_window},
    {"the same run replays identically", test_the_same_run_replays_identically},
    {"a module reset by re-exec is placed again", test_a_module_reset_by_re_exec_is_placed_again},
    {"the control channel schedules a power loss", test_the_control_channel_schedules_a_power_loss},
    {"a power loss silences the module until the supply returns",
     test_a_power_loss_silences_the_module_until_the_supply_returns},
    {"a power loss does not stall a single long advance",
     test_a_power_loss_does_not_stall_a_single_long_advance},
    {"a scheduled power loss inside one advance runs at model speed",
     test_a_scheduled_power_loss_inside_one_advance_runs_at_model_speed},
    {NULL, NULL}};
