/* End to end: the firmware's real module logic (node.cpp) as a native
 * process, on the bus model, under the hub (plan P5.3).
 *
 * The test is the world. It owns a hub with one spawned sfemu-module, a bus
 * model with a controller node (scripted here, sending real sfbus frames)
 * and the module's node, and runs the lockstep exchange itself: grant a
 * window, wait for the module to reach it, route what it reported onto the
 * bus, settle the bus. Controller frames are scripted ahead of time, so the
 * bytes the module hears are handed to it as stamped inputs before the
 * grants that pass their time; the module's own bytes come back as reports
 * and the bus model delivers them to the controller with their wire timing.
 *
 * Covered: discovery (slot delay), assignment, the ENUM chain pins, ping and
 * status (500 us reply delay), a homing run against the model's true hall
 * edge, silence while ENUM_IN is low, the physical state surviving a reset
 * by re-exec, and a byte-for-byte replay of the whole run. */

#include "acutest.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <stdexcept>
#include <string>
#include <vector>

extern "C" {
#include "bus.h"
#include "hub.h"
#include "hwconfig.h"
#include "module.h"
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
/* The module's loop-pass cost and the bus byte time at 250 kbps. */
const vclock_time_t LOOP_NS = 10 * US;
const vclock_time_t BYTE_NS = 40 * US;
const vclock_time_t REPLY_DELAY_NS = 500 * US;
const uint32_t SCENARIO_SEED = 4242;

const char HARDWARE[] =
    "{\"schema\":1,\"rows\":1,\"modules\":[{\"row\":0,\"counts_per_revolution\":10856.0,"
    "\"hall_offset_degrees\":-2.0,\"backlash_degrees\":0.5,"
    "\"uid\":\"0102030405060708090a0b0c\"}]}";

struct Seen {
  vclock_time_t at;
  uint8_t kind;
  uint8_t value;
};

struct Reply {
  sfbus::Frame frame;
  vclock_time_t first_start;
  vclock_time_t last_end;
};

/* The world around one module process. */
struct World {
  vclock_t clock;
  sfemu_hub hub;
  sfemu_bus bus;
  int controller = -1;
  int module = -1;
  vclock_time_t t = 0;
  vclock_time_t window = 2 * MS;
  char config_path[64] = {0};
  bool hub_ready = false;

  std::vector<Seen> seen;
  std::vector<Reply> replies;
  std::vector<sfemu_bus_byte> controller_rx_log;
  sfbus::Parser parser;
  vclock_time_t command_end = 0;
  bool enum_out = false;

  World() {
    memset(&hub, 0, sizeof(hub));
    memset(&bus, 0, sizeof(bus));
  }

  ~World() {
    if (hub_ready) {
      sfemu_hub_shutdown(&hub, 5000);
      sfemu_hub_free(&hub);
    }
    sfemu_bus_free(&bus);
    if (config_path[0] != 0) {
      unlink(config_path);
    }
  }

  vclock_time_t boot() const { return hub.clients[0].boot; }

  void start(const char *hardware, uint32_t seed, const char *extra_option = nullptr,
             const char *extra_value = nullptr) {
    snprintf(config_path, sizeof(config_path), "/tmp/sfemu-module-test-XXXXXX");
    const int fd = mkstemp(config_path);
    REQUIRE(fd >= 0);
    REQUIRE(write(fd, hardware, strlen(hardware)) == (ssize_t)strlen(hardware));
    close(fd);

    vclock_init(&clock);
    REQUIRE(sfemu_bus_init(&bus, SFEMU_BUS_DEFAULT_BAUD) == 0);
    controller = sfemu_bus_attach(&bus, nullptr, nullptr, false);
    module = sfemu_bus_attach(&bus, nullptr, nullptr, false);
    REQUIRE(controller >= 0 && module >= 0);

    sfemu_hub_init(&hub, &clock);
    hub_ready = true;
    char seed_text[16];
    snprintf(seed_text, sizeof(seed_text), "%u", seed);
    char program[] = SFEMU_TEST_MODULE_PATH;
    char zero[] = "0";
    char *argv[8] = {program, config_path, zero, seed_text, nullptr, nullptr, nullptr, nullptr};
    if (extra_option != nullptr) {
      argv[4] = const_cast<char *>(extra_option);
      argv[5] = const_cast<char *>(extra_value);
    }
    REQUIRE(sfemu_hub_add_program(&hub, "module0", SFEMU_TEST_MODULE_PATH, argv) == 0);
    REQUIRE(sfemu_hub_start(&hub) == 0);
    wait_for_greet(1);
  }

  void wait_for_greet(uint64_t generations) {
    for (int i = 0; i < 4000; i++) {
      sfemu_hub_service(&hub, 5);
      if (hub.clients[0].generations >= generations) {
        return;
      }
    }
    throw std::runtime_error("module never greeted");
  }

  void send_input(vclock_time_t global_at, uint8_t kind, uint8_t value, uint8_t flags = 0) {
    const sfemu_record record = {kind, value, flags};
    REQUIRE(sfemu_hub_send_input(&hub, 0, global_at - boot(), &record) == 0);
  }

  void set_enum_in(bool high) { send_input(t, SFEMU_INPUT_ENUM_IN, high ? 1 : 0); }

  /* Hand the module what the bus delivered to its node. */
  void forward_to_module() {
    sfemu_bus_rx_byte rx;
    while (sfemu_bus_receive(&bus, module, &rx) == 1) {
      uint8_t flags = 0;
      flags |= rx.framing_error ? SFEMU_INPUT_FLAG_FRAMING_ERROR : 0;
      flags |= rx.wire.collision ? SFEMU_INPUT_FLAG_COLLISION : 0;
      send_input(rx.wire.end, SFEMU_INPUT_BUS_BYTE, rx.wire.value, flags);
    }
  }

  void harvest_replies() {
    sfemu_bus_rx_byte rx;
    while (sfemu_bus_receive(&bus, controller, &rx) == 1) {
      controller_rx_log.push_back(rx.wire);
      if (parser.feed(rx.wire.value, (uint32_t)(rx.wire.end / MS))) {
        const sfbus::Frame frame = parser.frame();
        const size_t length = 6 + (size_t)frame.len;
        REQUIRE(controller_rx_log.size() >= length);
        replies.push_back(
            {frame, controller_rx_log[controller_rx_log.size() - length].start, rx.wire.end});
      }
    }
  }

  void drain_events(vclock_time_t limit) {
    sfemu_event event;
    while (sfemu_hub_pop_event(&hub, &event) == 0) {
      sfemu_record record;
      REQUIRE(sfemu_proto_decode_record(event.payload, event.size, &record) == 0);
      free(event.payload);
      REQUIRE(event.at <= limit);
      seen.push_back({event.at, record.kind, record.value});
      if (record.kind == SFEMU_REPORT_BUS_DRIVER) {
        REQUIRE(sfemu_bus_set_driver(&bus, module, record.value != 0, event.at) == 0);
      } else if (record.kind == SFEMU_REPORT_BUS_BYTE) {
        REQUIRE(sfemu_bus_send_byte(&bus, module, record.value, event.at) == 0);
      } else if (record.kind == SFEMU_REPORT_ENUM_OUT) {
        enum_out = record.value != 0;
      }
    }
  }

  /* One lockstep round per window: grant, wait, route, settle. */
  void run_until(vclock_time_t target) {
    while (t < target) {
      const vclock_time_t limit = t + window < target ? t + window : target;
      REQUIRE(sfemu_hub_send_advance(&hub, 0, limit - boot()) == 0);
      REQUIRE(sfemu_hub_await_grants(&hub, 30000) == 0);
      drain_events(limit);
      sfemu_bus_advance(&bus, limit);
      vclock_advance_to(&clock, limit);
      harvest_replies();
      t = limit;
    }
  }

  /* The controller sends one frame starting now. */
  void send(uint8_t address, uint8_t command, const void *payload = nullptr, uint8_t size = 0) {
    uint8_t frame[sfbus::MAX_FRAME];
    const size_t length = sfbus::encode(frame, address, command, payload, size);
    const vclock_time_t start = t;
    const vclock_time_t end = start + (vclock_time_t)length * BYTE_NS;
    REQUIRE(sfemu_bus_set_driver(&bus, controller, true, start) == 0);
    REQUIRE(sfemu_bus_send_frame(&bus, controller, frame, length, start) == 0);
    REQUIRE(sfemu_bus_set_driver(&bus, controller, false, end) == 0);
    sfemu_bus_advance(&bus, end);
    forward_to_module();
    command_end = end;
  }

  /* Run until a reply arrives or the budget passes; returns it or null. */
  const Reply *await_reply(vclock_time_t budget) {
    const size_t before = replies.size();
    const vclock_time_t give_up = t + budget;
    while (replies.size() == before && t < give_up) {
      run_until(t + window);
    }
    return replies.size() > before ? &replies.back() : nullptr;
  }

  const Reply *exchange(uint8_t address, uint8_t command, const void *payload = nullptr,
                        uint8_t size = 0, vclock_time_t budget = 30 * MS) {
    send(address, command, payload, size);
    return await_reply(budget);
  }

  /* Run for a stretch with nothing sent, then report whether any reply came. */
  bool silent_for(vclock_time_t duration) {
    const size_t before = replies.size();
    run_until(t + duration);
    return replies.size() == before;
  }

  sfbus::Status status(uint8_t address) {
    const Reply *reply = exchange(address, sfbus::C_STATUS);
    REQUIRE(reply != nullptr);
    REQUIRE(reply->frame.cmd == (sfbus::C_STATUS | sfbus::REPLY));
    REQUIRE(reply->frame.len == sizeof(sfbus::Status));
    sfbus::Status s;
    memcpy(&s, reply->frame.data, sizeof(s));
    return s;
  }
};

void expected_uid(uint32_t words[3]) {
  const uint8_t bytes[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
  memcpy(words, bytes, sizeof(bytes));
}

/* The module's true values as the process realizes them. */
sfemu_module_truth truth_for(const char *hardware, uint32_t seed) {
  sfemu_hw_config config;
  char error[160];
  REQUIRE(sfemu_hw_load(&config, hardware, strlen(hardware), error, sizeof(error)) == 0);
  sfemu_module_desc desc;
  sfemu_module_truth truth;
  REQUIRE(sfemu_module_desc_from_hw(&desc, &config.modules[0], seed, 0) == 0);
  REQUIRE(sfemu_module_realize(&truth, &desc, seed, 0) == 0);
  sfemu_hw_config_free(&config);
  return truth;
}

std::string render(const World &world) {
  std::string out;
  char line[160];
  for (const Seen &s : world.seen) {
    snprintf(line, sizeof(line), "seen %lld %u %u\n", (long long)s.at, s.kind, s.value);
    out += line;
  }
  for (const Reply &r : world.replies) {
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

/* The whole scripted run: enumerate, ping, status, home. checks asserts as
 * it goes; the second pass of the determinism test runs it without.
 *
 * By default only homing is under test, so the two compiled defaults that make
 * a module travel on after homing (flap 0 is the blank, 39 flaps past the hall
 * edge: foff 8142, rest 0) are turned off. With firmware_defaults the module
 * keeps them, as it does out of the box. */
std::string run_scenario(bool checks, bool firmware_defaults = false) {
  World world;
  world.start(HARDWARE, SCENARIO_SEED);
  uint32_t uid[3];
  expected_uid(uid);

  /* The row head's ENUM_IN is held high by the controller. */
  world.set_enum_in(true);
  world.run_until(2 * MS);

  /* Discovery: the module answers in the slot its UID and the seed pick,
   * after the 500 us turnaround. */
  const uint8_t seed_byte = 7;
  const Reply *reply = world.exchange(sfbus::ADDR_NEW, sfbus::C_DISCOVER, &seed_byte, 1, 40 * MS);
  REQUIRE(reply != nullptr);
  if (checks) {
    const vclock_time_t slot_delay =
        (vclock_time_t)sfbus::discoverSlot(uid, seed_byte) * sfbus::SLOT_US * US;
    const vclock_time_t delay = reply->first_start - world.command_end;
    TEST_CHECK(delay >= slot_delay + REPLY_DELAY_NS &&
               delay <= slot_delay + REPLY_DELAY_NS + LOOP_NS);
    TEST_CHECK(reply->frame.cmd == (sfbus::C_DISCOVER | sfbus::REPLY));
    TEST_CHECK(reply->frame.addr == sfbus::ADDR_NEW);
    sfbus::Ping ping;
    TEST_CHECK(sfbus::decodePing(reply->frame.data, reply->frame.len, ping));
    TEST_CHECK(memcmp(ping.uid, uid, sizeof(uid)) == 0);
    TEST_CHECK(ping.fw == sfbus::FW_VERSION);
    TEST_CHECK(ping.chip == 0x460);
    /* The reply occupies the wire for its whole length at one byte per 40 us. */
    TEST_CHECK(reply->last_end - reply->first_start ==
               (vclock_time_t)(6 + reply->frame.len) * BYTE_NS);
  }
  world.run_until(world.t + 20 * MS);

  /* Assignment: the module takes address 5 and answers from it. */
  sfbus::AssignMsg assign;
  memcpy(assign.uid, uid, sizeof(uid));
  assign.addr = 5;
  reply = world.exchange(sfbus::ADDR_NEW, sfbus::C_ASSIGN, &assign, sizeof(assign));
  REQUIRE(reply != nullptr);
  if (checks) {
    const vclock_time_t delay = reply->first_start - world.command_end;
    TEST_CHECK(delay >= REPLY_DELAY_NS && delay <= REPLY_DELAY_NS + LOOP_NS);
    TEST_CHECK(reply->frame.cmd == (sfbus::C_ASSIGN | sfbus::REPLY) && reply->frame.addr == 5);
    TEST_CHECK(!world.enum_out); /* ENUM_OUT stays low until C_ADVANCE */
  }

  /* The broadcast advance raises ENUM_OUT; it is not answered. */
  world.send(sfbus::ADDR_BCAST, sfbus::C_ADVANCE);
  const size_t replies_before = world.replies.size();
  world.run_until(world.t + 4 * MS);
  if (checks) {
    TEST_CHECK(world.enum_out);
    TEST_CHECK(world.replies.size() == replies_before);
  }

  /* Ping. */
  reply = world.exchange(5, sfbus::C_PING);
  REQUIRE(reply != nullptr);
  if (checks) {
    const vclock_time_t delay = reply->first_start - world.command_end;
    TEST_CHECK(delay >= REPLY_DELAY_NS && delay <= REPLY_DELAY_NS + LOOP_NS);
    TEST_CHECK(reply->frame.cmd == (sfbus::C_PING | sfbus::REPLY) && reply->frame.addr == 5);
    sfbus::Ping ping;
    TEST_CHECK(sfbus::decodePing(reply->frame.data, reply->frame.len, ping));
    TEST_CHECK(memcmp(ping.uid, uid, sizeof(uid)) == 0);
  }
  world.run_until(world.t + 2 * MS);

  /* Status of a module that has never been told anything. */
  const sfbus::Status first = world.status(5);
  if (checks) {
    const vclock_time_t delay = world.replies.back().first_start - world.command_end;
    TEST_CHECK(delay >= REPLY_DELAY_NS && delay <= REPLY_DELAY_NS + LOOP_NS);
    TEST_CHECK(first.fw == sfbus::FW_VERSION && first.mode == sfbus::M_IDLE);
    TEST_CHECK(first.flags == (sfbus::F_HALL | sfbus::F_FRESH | sfbus::F_ENUM));
    TEST_CHECK(first.count == 0 && first.flapX100 == -1 && first.mA == 0);
    /* uptime is the module's millisecond count when it built the reply. */
    TEST_CHECK(first.uptimeMs == (uint32_t)((world.command_end - world.boot()) / MS));
  }
  world.run_until(world.t + 2 * MS);

  if (!firmware_defaults) {
    const sfbus::SetMsg settings[] = {{sfbus::K_FOFF, 0}, {sfbus::K_REST, -1}};
    for (const sfbus::SetMsg &setting : settings) {
      reply = world.exchange(5, sfbus::C_SET, &setting, sizeof(setting));
      REQUIRE(reply != nullptr);
      world.run_until(world.t + 2 * MS);
    }
  }

  /* Home, with the firmware's own default duties (slow 20 %, home 25 %). */
  reply = world.exchange(5, sfbus::C_HOME);
  REQUIRE(reply != nullptr);
  if (checks) {
    sfbus::Status s;
    memcpy(&s, reply->frame.data, sizeof(s));
    TEST_CHECK(s.mode == sfbus::M_HOMING);
    /* Only the homing-alone run has sent a SET; the default run is still fresh. */
    TEST_CHECK(!!(s.flags & sfbus::F_FRESH) == firmware_defaults);
  }

  sfbus::Status done = {};
  bool homed = false;
  world.window = 5 * MS;
  /* Sixteen seconds: at the 25 % homing duty the drum turns about 0.3 times a
   * second, and the hall edge can be nearly a revolution away. */
  for (int poll = 0; poll < 400 && !homed; poll++) {
    world.run_until(world.t + 40 * MS);
    done = world.status(5);
    homed = done.mode == sfbus::M_IDLE && (done.flags & sfbus::F_HOMED);
  }
  TEST_CHECK(homed);
  if (checks && homed && firmware_defaults) {
    /* The module homed and then moved on to its rest flap, so it ends having
     * finished a move, not at the hall edge. */
    TEST_CHECK(done.stop == sfbus::R_DONE);
    TEST_CHECK(done.peakmA > 0 && done.peakmA < 2000);
  } else if (checks && homed) {
    TEST_CHECK(done.stop == sfbus::R_HOMED);
    TEST_CHECK(done.flapX100 >= 0);
    TEST_CHECK(done.peakmA > 0 && done.peakmA < 2000);

    /* The hall zero the firmware recorded is the count at which the model's
     * drum really reached the magnet edge: the interrupt saw the count of
     * that very instant. The firmware's flap position is the distance from
     * that zero in flaps, so count minus that distance recovers it (modulo
     * one revolution, to the 0.01 flap the status carries). The drum keeps
     * rolling after the firmware's settle, so aux (counted at the settle)
     * cannot be used with the later count. */
    const sfemu_module_truth truth = truth_for(HARDWARE, SCENARIO_SEED);
    const double cpr = (double)truth.drum.counts_per_revolution;
    const double edge_deg =
        360.0 + truth.drum.hall_edge_to_flap0_deg + truth.drum.backlash_deg / 2.0;
    const double expected = fmod(edge_deg / 360.0 * cpr, cpr);
    const double per_flap = cpr / (double)truth.drum.flaps;
    double seen_zero = fmod((double)done.count - (double)done.flapX100 / 100.0 * per_flap, cpr);
    if (seen_zero < 0.0) {
      seen_zero += cpr;
    }
    double miss = fabs(seen_zero - expected);
    miss = miss < cpr - miss ? miss : cpr - miss;
    if (!TEST_CHECK(miss <= 3.0)) {
      TEST_MSG("hall zero %.1f, true edge %.1f (count %d, flap x100 %d)", seen_zero, expected,
               (int)done.count, (int)done.flapX100);
    }
  }

  world.window = 2 * MS;
  return render(world);
}

} /* namespace */

static void test_module_answers_on_the_bus_and_homes_against_the_model(void) {
  const std::string trace = run_scenario(true);
  /* The LED ran too: lit from the first pass (the unplaced blink), and off
   * again by the time the module is placed and starts counting its address. */
  TEST_CHECK(trace.find("seen 0 4 1\n") != std::string::npos);
  const size_t first_off = trace.find(" 4 0\n");
  TEST_CHECK(first_off != std::string::npos &&
             trace.find(" 4 0\n", first_off + 1) != std::string::npos);
}

static void test_a_module_on_its_defaults_homes_and_travels_on_to_the_blank(void) {
  run_scenario(true, true);
}

static void test_the_same_scenario_replays_identically(void) {
  const std::string first = run_scenario(false);
  const std::string second = run_scenario(false);
  TEST_CHECK(!first.empty());
  TEST_CHECK(first == second);
}

static void test_module_is_silent_while_enum_in_is_low(void) {
  World world;
  world.start(HARDWARE, SCENARIO_SEED);
  const uint8_t seed_byte = 1;
  world.run_until(2 * MS);

  /* ENUM_IN low (the pull-down): an unplaced module takes no part. */
  world.send(sfbus::ADDR_NEW, sfbus::C_DISCOVER, &seed_byte, 1);
  TEST_CHECK(world.silent_for(40 * MS));

  /* Once the pin is high it answers the same command. */
  world.set_enum_in(true);
  world.run_until(world.t + 2 * MS);
  const Reply *reply = world.exchange(sfbus::ADDR_NEW, sfbus::C_DISCOVER, &seed_byte, 1, 40 * MS);
  TEST_CHECK(reply != nullptr);
}

static void test_a_reset_keeps_the_drum_turning(void) {
  World world;
  world.start(HARDWARE, SCENARIO_SEED);
  world.set_enum_in(true);
  world.run_until(2 * MS);
  const uint8_t seed_byte = 3;
  REQUIRE(world.exchange(sfbus::ADDR_NEW, sfbus::C_DISCOVER, &seed_byte, 1, 40 * MS) != nullptr);
  world.run_until(world.t + 20 * MS);
  uint32_t uid[3];
  expected_uid(uid);
  sfbus::AssignMsg assign;
  memcpy(assign.uid, uid, sizeof(uid));
  assign.addr = 2;
  REQUIRE(world.exchange(sfbus::ADDR_NEW, sfbus::C_ASSIGN, &assign, sizeof(assign)) != nullptr);
  world.run_until(world.t + 2 * MS);

  /* Open-loop drive, then let it run up to speed. */
  int8_t duty = 90;
  REQUIRE(world.exchange(2, sfbus::C_DRIVE, &duty, 1) != nullptr);
  world.run_until(world.t + 300 * MS);
  const sfbus::Status before = world.status(2);
  TEST_CHECK(before.mode == sfbus::M_DRIVE && before.count > 1000);

  /* Reset the microcontroller: a new instance boots with its settings and
   * its encoder count back at their defaults, but the drum has not stopped. */
  REQUIRE(sfemu_hub_reset_client(&world.hub, 0, 10000) == 0);
  TEST_CHECK(world.hub.clients[0].generations == 2);
  TEST_CHECK(world.boot() == world.clock.now);

  /* It is unplaced again, and the ENUM_IN level survived the reset (nothing
   * raised the pin again), so it answers discovery and takes an address. */
  world.run_until(world.t + 2 * MS);
  const Reply *reply = world.exchange(sfbus::ADDR_NEW, sfbus::C_DISCOVER, &seed_byte, 1, 40 * MS);
  REQUIRE(reply != nullptr);
  world.run_until(world.t + 20 * MS);
  REQUIRE(world.exchange(sfbus::ADDR_NEW, sfbus::C_ASSIGN, &assign, sizeof(assign)) != nullptr);
  world.run_until(world.t + 2 * MS);

  const sfbus::Status first = world.status(2);
  world.run_until(world.t + 10 * MS);
  const sfbus::Status second = world.status(2);
  TEST_CHECK(first.mode == sfbus::M_IDLE && (first.flags & sfbus::F_FRESH));
  TEST_CHECK(first.uptimeMs < 200);
  /* The firmware's count restarted from zero and the motor, released by the
   * reset, coasts on: the count climbs from the instant of the reset. */
  TEST_CHECK(first.count > 0 && first.count < before.count);
  TEST_CHECK(second.count > first.count);
}

TEST_LIST = {{"module answers on the bus and homes against the model",
              test_module_answers_on_the_bus_and_homes_against_the_model},
             {"a module on its defaults homes and travels on to the blank",
              test_a_module_on_its_defaults_homes_and_travels_on_to_the_blank},
             {"the same scenario replays identically", test_the_same_scenario_replays_identically},
             {"module is silent while ENUM_IN is low", test_module_is_silent_while_enum_in_is_low},
             {"a reset keeps the drum turning", test_a_reset_keeps_the_drum_turning},
             {NULL, NULL}};
