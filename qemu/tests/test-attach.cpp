#include "acutest.h"
#include "sfbus.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <utility>
#include <vector>

extern "C" {
#include "attach.h"
#include "bus.h"
#include "enum-chain.h"
#include "stub-modules.h"
}

#define REQUIRE(condition)                                                                         \
  do {                                                                                             \
    if (!(condition)) {                                                                            \
      throw std::runtime_error(#condition);                                                        \
    }                                                                                              \
  } while (false)

static constexpr vclock_time_t NS_PER_US = 1000;
static constexpr vclock_time_t NS_PER_MS = 1000000;
static constexpr vclock_time_t BYTE_NS = 40 * NS_PER_US;
static constexpr int DE_PIN = 1;
static constexpr int ENUM_PIN = 2;

/* A byte as the guest saw it arrive: the value and the time it was injected. */
struct Injected {
  uint8_t value;
  vclock_time_t at;
};

/* A bus with the controller attached through sfemu_attach, driven the way the
 * launcher's glue drives it: guest events at instants, pumps one byte time
 * apart while activity is pending. */
struct Rig {
  sfemu_bus bus{};
  sfemu_enum_chain chain{};
  sfemu_attach attach{};
  sfemu_stub_modules *modules = nullptr;
  int controller = -1;
  vclock_time_t now = 0;
  std::vector<Injected> injected;

  ~Rig() {
    sfemu_stub_modules_destroy(modules);
    sfemu_bus_free(&bus);
    sfemu_enum_chain_free(&chain);
  }

  static void inject(void *context, uint8_t byte) {
    auto *rig = static_cast<Rig *>(context);
    rig->injected.push_back({byte, rig->now});
  }

  void start(size_t module_count) {
    REQUIRE(sfemu_bus_init(&bus, SFEMU_BUS_DEFAULT_BAUD) == 0);
    controller = sfemu_bus_attach(&bus, nullptr, nullptr, false);
    REQUIRE(controller >= 0);
    sfemu_attach_init(&attach, &bus, module_count ? &chain : nullptr, controller, DE_PIN, ENUM_PIN,
                      inject, this);
    if (module_count != 0) {
      const size_t rows[] = {module_count};
      REQUIRE(sfemu_enum_chain_init(&chain, rows, 1, true) == 0);
      modules = sfemu_stub_modules_create(&bus, &chain, module_count);
      REQUIRE(modules != nullptr);
      sfemu_attach_set_settled(&attach, sfemu_stub_modules_settled, modules);
    }
  }

  /* Move time forward one byte time at a time, pumping at each step. */
  void run_for(vclock_time_t duration) {
    vclock_time_t until = now + duration;
    while (now < until) {
      now += BYTE_NS;
      sfemu_attach_pump(&attach, now);
    }
  }

  /* The guest sends a frame the way the controller firmware does: driver on,
   * every byte queued at once, driver off before the bytes could have left. */
  void send_frame(uint8_t address, uint8_t command, const void *payload = nullptr,
                  uint8_t size = 0) {
    uint8_t encoded[sfbus::MAX_FRAME];
    size_t length = sfbus::encode(encoded, address, command, payload, size);
    sfemu_attach_pin(&attach, DE_PIN, true, now);
    for (size_t i = 0; i < length; i++) {
      sfemu_attach_tx(&attach, encoded[i], now);
    }
    sfemu_attach_pin(&attach, DE_PIN, false, now);
    frame_end = now + static_cast<vclock_time_t>(length) * BYTE_NS;
  }
  vclock_time_t frame_end = 0;

  std::vector<sfbus::Frame> frames_since(size_t first) const {
    sfbus::Parser parser;
    std::vector<sfbus::Frame> frames;
    for (size_t i = first; i < injected.size(); i++) {
      if (parser.feed(injected[i].value, static_cast<uint32_t>(injected[i].at / NS_PER_MS))) {
        frames.push_back(parser.frame());
      }
    }
    return frames;
  }
};

/* Records what a plain listener hears, with on-wire times. */
struct Recorder {
  std::vector<sfemu_bus_byte> bytes;
  static void listen(void *context, const sfemu_bus_byte *byte) {
    static_cast<Recorder *>(context)->bytes.push_back(*byte);
  }
};

static void test_instant_tx_is_reserialised_at_byte_time() {
  Rig rig;
  rig.start(0);
  Recorder recorder;
  REQUIRE(sfemu_bus_attach(&rig.bus, Recorder::listen, &recorder, false) >= 0);
  rig.now = 1 * NS_PER_MS;
  sfemu_attach_pin(&rig.attach, DE_PIN, true, rig.now);
  for (uint8_t value = 0; value < 5; value++) {
    sfemu_attach_tx(&rig.attach, value, rig.now);
  }
  sfemu_attach_pin(&rig.attach, DE_PIN, false, rig.now);
  rig.run_for(1 * NS_PER_MS);

  REQUIRE(recorder.bytes.size() == 5);
  for (size_t i = 0; i < 5; i++) {
    TEST_CHECK(recorder.bytes[i].value == i);
    TEST_CHECK(recorder.bytes[i].start == 1 * NS_PER_MS + i * BYTE_NS);
    TEST_CHECK(recorder.bytes[i].end == 1 * NS_PER_MS + (i + 1) * BYTE_NS);
  }
  TEST_CHECK(rig.bus.stats.undriven == 0);
}

static void test_early_driver_drop_does_not_lose_the_frame() {
  Rig rig;
  rig.start(0);
  Recorder recorder;
  REQUIRE(sfemu_bus_attach(&rig.bus, Recorder::listen, &recorder, false) >= 0);
  /* The firmware drops driver-enable in the same instant it queued 10 bytes. */
  sfemu_attach_pin(&rig.attach, DE_PIN, true, 0);
  for (int i = 0; i < 10; i++) {
    sfemu_attach_tx(&rig.attach, 0xA5, 0);
  }
  sfemu_attach_pin(&rig.attach, DE_PIN, false, 0);
  TEST_CHECK(rig.attach.fall_pending);
  TEST_CHECK(rig.attach.fall_at == 10 * BYTE_NS);
  rig.run_for(1 * NS_PER_MS);
  TEST_CHECK(recorder.bytes.size() == 10);
  TEST_CHECK(!rig.attach.fall_pending);
  TEST_CHECK(!rig.attach.driver_on);
  TEST_CHECK(rig.bus.stats.undriven == 0);
}

static void test_rising_edge_cancels_a_waiting_fall() {
  Rig rig;
  rig.start(0);
  Recorder recorder;
  REQUIRE(sfemu_bus_attach(&rig.bus, Recorder::listen, &recorder, false) >= 0);
  /* Two back-to-back frames: the second raises driver-enable while the first
   * is still being serialised. Both must reach the wire in full. */
  sfemu_attach_pin(&rig.attach, DE_PIN, true, 0);
  for (int i = 0; i < 4; i++) {
    sfemu_attach_tx(&rig.attach, 0x11, 0);
  }
  sfemu_attach_pin(&rig.attach, DE_PIN, false, 0);
  rig.now = 2 * BYTE_NS;
  rig.run_for(0);
  sfemu_attach_pump(&rig.attach, rig.now);
  sfemu_attach_pin(&rig.attach, DE_PIN, true, rig.now);
  TEST_CHECK(!rig.attach.fall_pending);
  for (int i = 0; i < 4; i++) {
    sfemu_attach_tx(&rig.attach, 0x22, rig.now);
  }
  sfemu_attach_pin(&rig.attach, DE_PIN, false, rig.now);
  rig.run_for(1 * NS_PER_MS);
  TEST_CHECK(recorder.bytes.size() == 8);
  TEST_CHECK(rig.bus.stats.undriven == 0);
  for (size_t i = 0; i < recorder.bytes.size(); i++) {
    TEST_CHECK(recorder.bytes[i].value == (i < 4 ? 0x11 : 0x22));
    TEST_CHECK(recorder.bytes[i].start == i * BYTE_NS);
  }
}

static void test_bytes_without_driver_enable_never_reach_the_wire() {
  Rig rig;
  rig.start(0);
  Recorder recorder;
  REQUIRE(sfemu_bus_attach(&rig.bus, Recorder::listen, &recorder, false) >= 0);
  for (int i = 0; i < 3; i++) {
    sfemu_attach_tx(&rig.attach, 0x33, 0);
  }
  rig.run_for(1 * NS_PER_MS);
  TEST_CHECK(recorder.bytes.empty());
  TEST_CHECK(rig.bus.stats.undriven == 3);
}

static void test_received_bytes_are_injected_at_wire_pace() {
  Rig rig;
  rig.start(0);
  int talker = sfemu_bus_attach(&rig.bus, nullptr, nullptr, false);
  REQUIRE(talker >= 0);
  REQUIRE(sfemu_bus_set_driver(&rig.bus, talker, true, 0) == 0);
  for (uint8_t value = 0; value < 6; value++) {
    REQUIRE(sfemu_bus_send_byte(&rig.bus, talker, value, 0) == 0);
  }
  rig.run_for(1 * NS_PER_MS);
  REQUIRE(rig.injected.size() == 6);
  for (size_t i = 0; i < rig.injected.size(); i++) {
    TEST_CHECK(rig.injected[i].value == i);
    /* Never before the stop bit ends, and no later than one pump after it. */
    TEST_CHECK(rig.injected[i].at >= (i + 1) * BYTE_NS);
    TEST_CHECK(rig.injected[i].at < (i + 1) * BYTE_NS + BYTE_NS);
  }
}

static void test_ping_round_trip_timing() {
  Rig rig;
  rig.start(1);
  sfemu_attach_pin(&rig.attach, ENUM_PIN, true, 0);

  /* Place the one module: discover, assign, advance. */
  uint8_t seed = 0;
  rig.send_frame(sfbus::ADDR_NEW, sfbus::C_DISCOVER, &seed, 1);
  rig.run_for(30 * NS_PER_MS);
  auto replies = rig.frames_since(0);
  REQUIRE(replies.size() == 1);
  sfbus::Ping ping;
  std::memcpy(&ping, replies[0].data, sizeof(ping));
  sfbus::AssignMsg assignment{};
  std::memcpy(assignment.uid, ping.uid, sizeof(assignment.uid));
  assignment.addr = 1;
  size_t before = rig.injected.size();
  rig.send_frame(sfbus::ADDR_NEW, sfbus::C_ASSIGN, &assignment, sizeof(assignment));
  rig.run_for(10 * NS_PER_MS);
  REQUIRE(rig.frames_since(before).size() == 1);
  TEST_CHECK(sfemu_stub_modules_address(rig.modules, 0) == 1);

  /* A ping to the placed module: the reply's last byte reaches the guest no
   * earlier than command end + 500 us + the reply's time on the wire,
   * and within one pump step of that. */
  rig.run_for(2 * NS_PER_MS);
  before = rig.injected.size();
  rig.send_frame(1, sfbus::C_PING);
  const vclock_time_t command_end = rig.frame_end;
  rig.run_for(10 * NS_PER_MS);
  auto pong = rig.frames_since(before);
  REQUIRE(pong.size() == 1);
  TEST_CHECK(pong[0].addr == 1);
  TEST_CHECK(pong[0].cmd == (sfbus::C_PING | sfbus::REPLY));
  TEST_CHECK(pong[0].len == sizeof(sfbus::Ping));
  uint8_t encoded[sfbus::MAX_FRAME];
  const size_t reply_bytes =
      sfbus::encode(encoded, pong[0].addr, pong[0].cmd, pong[0].data, pong[0].len);
  const vclock_time_t earliest = command_end + 500 * NS_PER_US + reply_bytes * BYTE_NS;
  TEST_CHECK(rig.injected.back().at >= earliest);
  TEST_CHECK(rig.injected.back().at < earliest + 2 * BYTE_NS);
  TEST_CHECK(sfemu_stub_modules_late_replies(rig.modules) == 0);
}

static void test_status_and_unknown_commands() {
  Rig rig;
  rig.start(1);
  sfemu_attach_pin(&rig.attach, ENUM_PIN, true, 0);
  uint8_t seed = 0;
  rig.send_frame(sfbus::ADDR_NEW, sfbus::C_DISCOVER, &seed, 1);
  rig.run_for(30 * NS_PER_MS);
  sfbus::Ping ping;
  std::memcpy(&ping, rig.frames_since(0)[0].data, sizeof(ping));
  sfbus::AssignMsg assignment{};
  std::memcpy(assignment.uid, ping.uid, sizeof(assignment.uid));
  assignment.addr = 5;
  rig.send_frame(sfbus::ADDR_NEW, sfbus::C_ASSIGN, &assignment, sizeof(assignment));
  rig.run_for(10 * NS_PER_MS);

  size_t before = rig.injected.size();
  rig.send_frame(5, sfbus::C_STATUS);
  rig.run_for(10 * NS_PER_MS);
  auto status = rig.frames_since(before);
  REQUIRE(status.size() == 1);
  TEST_CHECK(status[0].len == sizeof(sfbus::Status));

  /* A motion command to the module and a ping to someone else get no reply. */
  before = rig.injected.size();
  rig.send_frame(5, sfbus::C_HOME);
  rig.run_for(5 * NS_PER_MS);
  rig.send_frame(6, sfbus::C_PING);
  rig.run_for(5 * NS_PER_MS);
  TEST_CHECK(rig.injected.size() == before);
}

static void test_enumeration_places_modules_in_chain_order() {
  Rig rig;
  const size_t count = 5;
  rig.start(count);
  sfemu_attach_pin(&rig.attach, ENUM_PIN, true, 0);

  uint8_t next = 1;
  uint8_t seed = 0;
  unsigned rounds = 0;
  while (next <= count && rounds++ < 200) {
    size_t before = rig.injected.size();
    rig.send_frame(sfbus::ADDR_NEW, sfbus::C_DISCOVER, &seed, 1);
    seed++;
    rig.run_for(sfbus::DISCOVER_SLOTS * sfbus::SLOT_US * NS_PER_US + 5 * NS_PER_MS);
    auto replies = rig.frames_since(before);
    for (const auto &reply : replies) {
      sfbus::Ping ping;
      std::memcpy(&ping, reply.data, sizeof(ping));
      sfbus::AssignMsg assignment{};
      std::memcpy(assignment.uid, ping.uid, sizeof(assignment.uid));
      assignment.addr = next;
      size_t mark = rig.injected.size();
      rig.send_frame(sfbus::ADDR_NEW, sfbus::C_ASSIGN, &assignment, sizeof(assignment));
      rig.run_for(5 * NS_PER_MS);
      auto ack = rig.frames_since(mark);
      REQUIRE(ack.size() == 1);
      TEST_CHECK(ack[0].addr == next);
      next++;
    }
    /* One module per row is eligible at a time; advance moves the row on. */
    rig.send_frame(sfbus::ADDR_BCAST, sfbus::C_ADVANCE);
    rig.run_for(2 * NS_PER_MS);
  }
  REQUIRE(next == count + 1);
  for (size_t i = 0; i < count; i++) {
    TEST_CHECK(sfemu_stub_modules_address(rig.modules, i) == i + 1);
  }
  TEST_CHECK(sfemu_stub_modules_late_replies(rig.modules) == 0);
}

/* The native-module hooks: the pump hands the guest's time to the advance hook
 * instead of settling the bus itself, and a head change reaches the head hook
 * after the chain is updated. */
struct HookProbe {
  std::vector<vclock_time_t> advanced;
  std::vector<std::pair<bool, vclock_time_t>> heads;
  sfemu_bus *bus = nullptr;
  sfemu_enum_chain *chain = nullptr;
  bool chain_was_current = true;

  static void advance(void *context, vclock_time_t now) {
    auto *probe = static_cast<HookProbe *>(context);
    probe->advanced.push_back(now);
    /* The hook owns settling: it must leave the bus settled up to `now`. */
    sfemu_bus_advance(probe->bus, now);
  }

  static void head(void *context, bool level, vclock_time_t now) {
    auto *probe = static_cast<HookProbe *>(context);
    probe->heads.push_back({level, now});
    probe->chain_was_current = probe->chain_was_current && probe->chain->head_high == level;
  }
};

static void test_native_hooks_replace_the_settle_and_report_the_head() {
  Rig rig;
  rig.start(1);
  HookProbe probe;
  probe.bus = &rig.bus;
  probe.chain = &rig.chain;
  sfemu_attach_set_advance(&rig.attach, HookProbe::advance, &probe);
  sfemu_attach_set_head_hook(&rig.attach, HookProbe::head, &probe);

  rig.now = 1 * NS_PER_MS;
  sfemu_attach_pin(&rig.attach, ENUM_PIN, true, rig.now);
  sfemu_attach_pin(&rig.attach, ENUM_PIN, false, rig.now + BYTE_NS);
  REQUIRE(probe.heads.size() == 2);
  TEST_CHECK(probe.heads[0].first && probe.heads[0].second == 1 * NS_PER_MS);
  TEST_CHECK(!probe.heads[1].first && probe.heads[1].second == 1 * NS_PER_MS + BYTE_NS);
  TEST_CHECK(probe.chain_was_current);

  /* Only the head pin is a head change. */
  sfemu_attach_pin(&rig.attach, DE_PIN, true, rig.now);
  TEST_CHECK(probe.heads.size() == 2);

  rig.now += BYTE_NS;
  sfemu_attach_pump(&rig.attach, rig.now);
  REQUIRE(probe.advanced.size() == 1);
  TEST_CHECK(probe.advanced[0] == rig.now);
  TEST_CHECK(rig.bus.settled == rig.now);
}

TEST_LIST = {
    {"native hooks replace the settle and report the head",
     test_native_hooks_replace_the_settle_and_report_the_head},
    {"instant TX bytes are re-serialised at byte time",
     test_instant_tx_is_reserialised_at_byte_time},
    {"an early driver drop does not lose the frame",
     test_early_driver_drop_does_not_lose_the_frame},
    {"a rising edge cancels a waiting fall", test_rising_edge_cancels_a_waiting_fall},
    {"bytes without driver-enable never reach the wire",
     test_bytes_without_driver_enable_never_reach_the_wire},
    {"received bytes are injected at wire pace", test_received_bytes_are_injected_at_wire_pace},
    {"ping round trip follows module timing", test_ping_round_trip_timing},
    {"status reply and unanswered commands", test_status_and_unknown_commands},
    {"enumeration places modules in chain order", test_enumeration_places_modules_in_chain_order},
    {nullptr, nullptr}};
