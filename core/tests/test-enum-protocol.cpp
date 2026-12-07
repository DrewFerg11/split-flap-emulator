#include "acutest.h"
#include "sfbus.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

extern "C" {
#include "bus.h"
#include "enum-chain.h"
}

/* Acutest catches C++ exceptions. Unwind fixture-owned allocations on
 * setup failure instead of jumping across C++ destructors. */
#define REQUIRE(condition)                                                                         \
  do {                                                                                             \
    if (!(condition)) {                                                                            \
      throw std::runtime_error(#condition);                                                        \
    }                                                                                              \
  } while (false)

static constexpr vclock_time_t NS_PER_MS = 1000000;
static constexpr vclock_time_t SLOT_NS = sfbus::SLOT_US * 1000;

struct Participant {
  int node;
  std::array<uint32_t, 3> uid;
  uint8_t address = sfbus::ADDR_NEW;
  unsigned assignments = 0;
};

struct Wall {
  sfemu_bus bus{};
  sfemu_enum_chain chain{};
  std::vector<Participant> modules;
  int controller = -1;
  vclock_time_t now = 0;

  ~Wall() {
    sfemu_bus_free(&bus);
    sfemu_enum_chain_free(&chain);
  }
};

static void send_frame(Wall &wall, int node, vclock_time_t start, uint8_t address, uint8_t command,
                       const void *payload, uint8_t size) {
  uint8_t encoded[sfbus::MAX_FRAME];
  size_t length = sfbus::encode(encoded, address, command, payload, size);
  vclock_time_t end = start + static_cast<vclock_time_t>(length) * sfemu_bus_byte_ns(&wall.bus);
  REQUIRE(sfemu_bus_set_driver(&wall.bus, node, true, start) == 0);
  REQUIRE(sfemu_bus_send_frame(&wall.bus, node, encoded, length, start) == 0);
  REQUIRE(sfemu_bus_set_driver(&wall.bus, node, false, end) == 0);
}

static std::vector<sfbus::Frame> read_frames(Wall &wall, int receiver) {
  sfbus::Parser parser;
  std::vector<sfbus::Frame> frames;
  sfemu_bus_rx_byte byte;
  while (sfemu_bus_receive(&wall.bus, receiver, &byte) == 1) {
    if (parser.feed(byte.wire.value, static_cast<uint32_t>(byte.wire.end / NS_PER_MS))) {
      frames.push_back(parser.frame());
    }
  }
  return frames;
}

static void send_ping(Wall &wall, const Participant &module, vclock_time_t start, uint8_t command) {
  sfbus::Ping ping{1, {}};
  std::memcpy(ping.uid, module.uid.data(), sizeof(ping.uid));
  send_frame(wall, module.node, start, module.address, command | sfbus::REPLY, &ping, sizeof(ping));
}

/* Run one scripted command and response window. Every participant parses
 * the command from its own RX FIFO using the firmware parser. */
static std::vector<sfbus::Frame> exchange(Wall &wall, uint8_t address, uint8_t command,
                                          const void *payload = nullptr, uint8_t size = 0) {
  send_frame(wall, wall.controller, wall.now, address, command, payload, size);
  wall.now += NS_PER_MS;
  sfemu_bus_advance(&wall.bus, wall.now);
  for (size_t i = 0; i < wall.modules.size(); i++) {
    Participant &module = wall.modules[i];
    auto frames = read_frames(wall, module.node);
    REQUIRE(frames.size() == 1);
    const auto &frame = frames.front();
    if (frame.addr == sfbus::ADDR_BCAST && frame.cmd == sfbus::C_ADVANCE) {
      if (module.address != sfbus::ADDR_NEW) {
        TEST_CHECK(sfemu_enum_set_output(&wall.chain, i, true) == 0);
      }
      continue;
    }
    if (frame.addr != sfbus::ADDR_NEW || module.address != sfbus::ADDR_NEW ||
        !sfemu_enum_input(&wall.chain, i)) {
      continue;
    }
    if (frame.cmd == sfbus::C_DISCOVER && frame.len == 1) {
      auto slot = sfbus::discoverSlot(module.uid.data(), frame.data[0]);
      send_ping(wall, module, wall.now + slot * SLOT_NS, frame.cmd);
    } else if (frame.cmd == sfbus::C_ASSIGN && frame.len == sizeof(sfbus::AssignMsg)) {
      sfbus::AssignMsg assignment;
      std::memcpy(&assignment, frame.data, sizeof(assignment));
      if (std::memcmp(assignment.uid, module.uid.data(), sizeof(assignment.uid)) == 0 &&
          assignment.addr > sfbus::ADDR_NEW && assignment.addr <= sfbus::ADDR_MAX) {
        module.address = assignment.addr;
        module.assignments++;
        send_ping(wall, module, wall.now, frame.cmd);
      }
    }
  }
  wall.now += sfbus::DISCOVER_SLOTS * SLOT_NS;
  sfemu_bus_advance(&wall.bus, wall.now);
  for (const auto &module : wall.modules) {
    read_frames(wall, module.node);
  }
  return read_frames(wall, wall.controller);
}

static void check_topology(const std::vector<size_t> &rows, bool head_wired) {
  Wall wall;
  REQUIRE(sfemu_enum_chain_init(&wall.chain, rows.data(), rows.size(), head_wired) == 0);
  REQUIRE(sfemu_bus_init(&wall.bus, SFEMU_BUS_DEFAULT_BAUD) == 0);
  REQUIRE(wall.chain.count <= sfbus::ADDR_MAX);
  wall.controller = sfemu_bus_attach(&wall.bus, nullptr, nullptr, false);
  REQUIRE(wall.controller >= 0);
  for (uint32_t i = 0; i < wall.chain.count; i++) {
    int node = sfemu_bus_attach(&wall.bus, nullptr, nullptr, false);
    REQUIRE(node >= 0);
    Participant module{};
    module.node = node;
    module.uid = {{i + 1, 0x43484149u, (i + 1) * 573u}};
    wall.modules.push_back(module);
  }
  size_t row_start = 0;
  for (size_t length : rows) {
    TEST_CHECK(sfemu_enum_input(&wall.chain, row_start) == !head_wired);
    for (size_t i = 1; i < length; i++) {
      TEST_CHECK(!sfemu_enum_input(&wall.chain, row_start + i));
    }
    row_start += length;
  }
  sfemu_enum_set_head(&wall.chain, true);

  uint8_t next = 1;
  uint8_t seed = 0;
  unsigned retries = 0;
  while (next <= wall.modules.size()) {
    size_t eligible = 0;
    for (size_t i = 0; i < wall.modules.size(); i++) {
      if (wall.modules[i].address == sfbus::ADDR_NEW && sfemu_enum_input(&wall.chain, i)) {
        eligible++;
      }
    }
    REQUIRE(eligible > 0);
    for (unsigned round = 0; eligible != 0 && round < 256; round++) {
      auto before = wall.bus.stats.collisions;
      auto replies = exchange(wall, sfbus::ADDR_NEW, sfbus::C_DISCOVER, &seed, sizeof(seed));
      seed++;
      if (wall.bus.stats.collisions > before) {
        retries++;
      }
      for (const auto &reply : replies) {
        REQUIRE(reply.addr == sfbus::ADDR_NEW);
        REQUIRE(reply.cmd == (sfbus::C_DISCOVER | sfbus::REPLY));
        REQUIRE(reply.len == sizeof(sfbus::Ping));
        sfbus::Ping ping;
        std::memcpy(&ping, reply.data, sizeof(ping));
        sfbus::AssignMsg assignment{};
        std::memcpy(assignment.uid, ping.uid, sizeof(assignment.uid));
        assignment.addr = next;
        auto ack =
            exchange(wall, sfbus::ADDR_NEW, sfbus::C_ASSIGN, &assignment, sizeof(assignment));
        REQUIRE(ack.size() == 1);
        TEST_CHECK(ack[0].addr == next);
        TEST_CHECK(ack[0].cmd == (sfbus::C_ASSIGN | sfbus::REPLY));
        TEST_CHECK(ack[0].len == sizeof(ping));
        TEST_CHECK(std::memcmp(ack[0].data, &ping, sizeof(ping)) == 0);
        REQUIRE(eligible > 0);
        eligible--;
        next++;
      }
    }
    REQUIRE(eligible == 0);
    TEST_CHECK(exchange(wall, sfbus::ADDR_BCAST, sfbus::C_ADVANCE).empty());
  }

  std::array<bool, sfbus::ADDR_MAX + 1> assigned{};
  for (const auto &module : wall.modules) {
    REQUIRE(module.address > sfbus::ADDR_NEW && module.address <= sfbus::ADDR_MAX);
    TEST_CHECK(module.assignments == 1);
    TEST_CHECK(!assigned[module.address]);
    assigned[module.address] = true;
  }
  row_start = 0;
  for (size_t length : rows) {
    for (size_t i = 1; i < length; i++) {
      TEST_CHECK(wall.modules[row_start + i - 1].address < wall.modules[row_start + i].address);
    }
    row_start += length;
  }
  if (rows.size() > sfbus::DISCOVER_SLOTS) {
    TEST_CHECK(retries > 0);
  }
}

static void test_chain_topologies() {
  check_topology({1}, true);
  check_topology({12}, true);
  check_topology(std::vector<size_t>(21, 3), true);
  check_topology({1, 4, 2, 7, 3}, false);
}

static void test_chain_levels() {
  sfemu_enum_chain chain{};
  const size_t rows[] = {2, 1, 3};
  REQUIRE(sfemu_enum_chain_init(&chain, rows, 3, true) == 0);
  sfemu_enum_set_head(&chain, true);
  TEST_CHECK(sfemu_enum_input(&chain, 0));
  TEST_CHECK(sfemu_enum_input(&chain, 2));
  TEST_CHECK(sfemu_enum_input(&chain, 3));
  TEST_CHECK(!sfemu_enum_input(&chain, 1));
  TEST_CHECK(sfemu_enum_set_output(&chain, 0, true) == 0);
  TEST_CHECK(sfemu_enum_set_output(&chain, 3, true) == 0);
  sfemu_enum_set_head(&chain, false);
  TEST_CHECK(!sfemu_enum_input(&chain, 0));
  TEST_CHECK(!sfemu_enum_input(&chain, 2));
  TEST_CHECK(sfemu_enum_input(&chain, 1));
  TEST_CHECK(sfemu_enum_input(&chain, 4));
  TEST_CHECK(!sfemu_enum_input(&chain, 5));
  TEST_CHECK(sfemu_enum_set_output(&chain, 0, false) == 0);
  TEST_CHECK(!sfemu_enum_input(&chain, 1));
  sfemu_enum_chain_free(&chain);
}

static void test_parser_gap_and_crc_over_bus() {
  Wall wall;
  REQUIRE(sfemu_bus_init(&wall.bus, SFEMU_BUS_DEFAULT_BAUD) == 0);
  int source = sfemu_bus_attach(&wall.bus, nullptr, nullptr, false);
  int receiver = sfemu_bus_attach(&wall.bus, nullptr, nullptr, false);
  REQUIRE(sfemu_bus_set_driver(&wall.bus, source, true, 0) == 0);
  uint8_t encoded[sfbus::MAX_FRAME];
  uint8_t seed = 7;
  size_t length = sfbus::encode(encoded, sfbus::ADDR_NEW, sfbus::C_DISCOVER, &seed, sizeof(seed));
  REQUIRE(sfemu_bus_send_frame(&wall.bus, source, encoded, 3, 0) == 0);
  REQUIRE(sfemu_bus_send_frame(&wall.bus, source, encoded + 3, length - 3, 5 * NS_PER_MS) == 0);
  sfemu_bus_advance(&wall.bus, 6 * NS_PER_MS);
  TEST_CHECK(read_frames(wall, receiver).empty());

  encoded[4] ^= 1;
  REQUIRE(sfemu_bus_send_frame(&wall.bus, source, encoded, length, 6 * NS_PER_MS) == 0);
  encoded[4] ^= 1;
  REQUIRE(sfemu_bus_send_frame(&wall.bus, source, encoded, length, 7 * NS_PER_MS) == 0);
  sfemu_bus_advance(&wall.bus, 8 * NS_PER_MS);
  auto recovered = read_frames(wall, receiver);
  REQUIRE(recovered.size() == 1);
  TEST_CHECK(recovered[0].cmd == sfbus::C_DISCOVER);
  TEST_CHECK(recovered[0].data[0] == seed);
}

TEST_LIST = {{"ENUM chain levels and row isolation", test_chain_levels},
             {"enumeration over multiple topologies", test_chain_topologies},
             {"firmware parser gap and CRC over the bus", test_parser_gap_and_crc_over_bus},
             {nullptr, nullptr}};
