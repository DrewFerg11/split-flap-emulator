#include "Arduino.h"
#include "Preferences.h"
#include "bench.h"

#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <limits>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

extern "C" {
#include "bus.h"
#include "enum-chain.h"
#include "hwconfig.h"
#include "scenario-control.h"
#include "world.h"
}

namespace {
volatile std::sig_atomic_t stop_requested = 0;

void stop(int) { stop_requested = 1; }

class Wall {
public:
  ~Wall() {
    if (world_.bus)
      sfemu_world_free(&world_);
    sfemu_enum_chain_free(&chain_);
    sfemu_bus_free(&bus_);
    sfemu_scenario_control_close(&control_);
  }

  void start(char *hardware_path, char *module_program, uint32_t seed, int fd, bool realtime) {
    std::ifstream input(hardware_path, std::ios::binary);
    if (!input)
      throw std::runtime_error("cannot read hardware description");
    std::string text{std::istreambuf_iterator<char>(input), {}};
    sfemu_hw_config config{};
    char error[160];
    if (sfemu_hw_load(&config, text.data(), text.size(), error, sizeof error) != 0)
      throw std::runtime_error(error);
    const auto count = config.module_count;
    std::vector<size_t> rows(config.row_count);
    bool ordered = true;
    for (uint32_t i = 0; i < count; ++i) {
      const auto row = config.modules[i].row;
      if (i && row < config.modules[i - 1].row)
        ordered = false;
      ++rows[row];
    }
    sfemu_hw_config_free(&config);
    if (!ordered || sfemu_enum_chain_init(&chain_, rows.data(), rows.size(), true) != 0)
      throw std::runtime_error("hardware rows must be ordered and nonempty");
    if (count > sfctl::MAX_ADDR)
      throw std::runtime_error("wall exceeds the controller address limit");
    if (sfemu_bus_init(&bus_, SFEMU_BUS_DEFAULT_BAUD) != 0)
      throw std::runtime_error("cannot initialize the bus");
    controller_ = sfemu_bus_attach(&bus_, nullptr, nullptr, false);
    if (controller_ < 0)
      throw std::runtime_error("cannot attach the controller bus");
    if (sfemu_scenario_control_open(&control_, fd) != 0)
      throw std::runtime_error("invalid scenario control socket");
    realtime_ = realtime;
    sfemu_world_init(&world_, &bus_, &chain_, nullptr);
    auto seed_text = std::to_string(seed);
    for (uint32_t index = 0; index < count; ++index) {
      auto slot = std::to_string(index);
      // Same process identity as the QEMU launcher's modules (qemu/glue.c).
      auto name = "module" + slot;
      char report[] = "--report-state", enabled[] = "1";
      char *args[] = {
          module_program, hardware_path, slot.data(), seed_text.data(), fd >= 0 ? report : nullptr,
          enabled,        nullptr};
      if (sfemu_world_add_module(&world_, name.c_str(), module_program, args) < 0)
        throw std::runtime_error("cannot register a wall module");
    }
    if (sfemu_world_start(&world_, 15000) != 0)
      throw std::runtime_error("native wall modules could not start");
    host_start_ = std::chrono::steady_clock::now();
    const auto pins = sfctl::defaultPins();
    sfemu::controller::configure(
        {
            [&] { return static_cast<uint64_t>(world_.now); },
            [&](uint64_t ns) { advance(ns); },
            [](int, int) {},
            [this, pins](int pin, int value) { writePin(pins, pin, value); },
            [](int) { return HIGH; },
            [&](int, uint8_t byte) {
              if (sfemu_bus_send_byte(&bus_, controller_, byte, world_.now) != 0)
                throw std::runtime_error("controller UART could not queue a bus byte");
            },
            [](const uint8_t *data, size_t size) {
              if (fwrite(data, 1, size, stdout) != size || fflush(stdout) != 0)
                throw std::runtime_error("cannot write controller console");
            },
        },
        seed);
  }

  void advance(uint64_t ns) {
    if (ns > static_cast<uint64_t>(std::numeric_limits<int64_t>::max() - world_.now))
      throw std::runtime_error("wall time overflow");
    const auto delivered = bus_.stats.delivered;
    const auto drivers = world_.stats.driver_events;
    if (sfemu_scenario_advance(&control_, &world_, world_.now + static_cast<int64_t>(ns)) != 0)
      throw std::runtime_error("wall failed to advance");
    sfemu_bus_rx_byte byte{};
    while (sfemu_bus_receive(&bus_, controller_, &byte) == 1)
      Serial2.receive(byte.wire.value);
    if (driver_on_ || sfemu_world_active(&world_) || bus_.stats.delivered != delivered ||
        world_.stats.driver_events != drivers)
      control_.bus_busy_until = world_.now;
    sfemu_scenario_request(&control_, &world_);
    if (realtime_)
      std::this_thread::sleep_until(host_start_ + std::chrono::nanoseconds(world_.now));
  }

  int shutdown() { return sfemu_world_stop(&world_) == 0 ? 0 : 1; }

private:
  void writePin(const sfctl::Pins &pins, int pin, int value) {
    if (pin == pins.de) {
      driver_on_ = value == HIGH;
      if (sfemu_bus_set_driver(&bus_, controller_, driver_on_, world_.now) != 0)
        throw std::runtime_error("cannot update controller driver enable");
      control_.bus_busy_until = world_.now;
    }
    if (pin == pins.enumHead) {
      sfemu_enum_set_head(&chain_, value == HIGH);
      sfemu_world_head_changed(&world_, world_.now);
    }
  }

  sfemu_bus bus_{};
  sfemu_enum_chain chain_{};
  sfemu_world world_{};
  sfemu_scenario_control control_{-1, 0, nullptr};
  int controller_ = -1;
  bool driver_on_ = false;
  bool realtime_ = false;
  std::chrono::steady_clock::time_point host_start_;
};

bool read_console() {
  pollfd input{STDIN_FILENO, POLLIN, 0};
  const int ready = poll(&input, 1, 0);
  if (ready < 0 && errno != EINTR)
    throw std::runtime_error("cannot poll console input");
  if (ready <= 0)
    return true;
  uint8_t bytes[1024];
  const auto count = read(STDIN_FILENO, bytes, sizeof bytes);
  if (count < 0 && errno != EINTR)
    throw std::runtime_error("cannot read console input");
  for (ssize_t i = 0; i < count; ++i)
    Serial.receive(bytes[i]);
  return count != 0;
}
} // namespace

int main(int argc, char **argv) {
  uint32_t seed = 0;
  if (argc != 5 && argc != 7) {
    std::fputs(
        "usage: sfemu-native-wall HARDWARE.json MODULE SEED SETTINGS_DIR [CONTROL_FD SPEED]\n",
        stderr);
    return 2;
  }
  std::string seed_arg = argv[3];
  const auto parsed = std::from_chars(seed_arg.data(), seed_arg.data() + seed_arg.size(), seed);
  if (parsed.ec != std::errc{} || parsed.ptr != seed_arg.data() + seed_arg.size()) {
    std::fputs("sfemu-native-wall: invalid seed\n", stderr);
    return 2;
  }
  int fd = -1;
  std::string speed = argc == 7 ? argv[6] : "max";
  if (argc == 7) {
    std::string fd_arg = argv[5];
    const auto descriptor = std::from_chars(fd_arg.data(), fd_arg.data() + fd_arg.size(), fd);
    if (descriptor.ec != std::errc{} || descriptor.ptr != fd_arg.data() + fd_arg.size() || fd < 3 ||
        (speed != "max" && speed != "realtime")) {
      std::fputs("sfemu-native-wall: invalid control descriptor or speed\n", stderr);
      return 2;
    }
  }
  std::signal(SIGINT, stop);
  std::signal(SIGTERM, stop);
  std::signal(SIGPIPE, SIG_IGN);
  try {
    Wall wall;
    sfemu::controller::set_preferences_root(argv[4]);
    wall.start(argv[1], argv[2], seed, fd, speed == "realtime");
    if (!sfctl::beginBench())
      throw std::runtime_error("bench controller could not initialize");
    bool open = true;
    while (!stop_requested && (open || Serial.available())) {
      if (open)
        open = read_console();
      sfctl::serviceBench();
      wall.advance(1000000);
    }
    // Input parsing can queue a final command when it consumes the newline.
    if (!stop_requested)
      sfctl::serviceBench();
    return wall.shutdown();
  } catch (const std::exception &error) {
    std::fprintf(stderr, "sfemu-native-wall: %s\n", error.what());
    return 1;
  }
}
