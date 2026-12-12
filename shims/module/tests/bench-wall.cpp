/* Performance and stability measurements for a 21-row wall of real module
 * processes under the lockstep world (plan P10.4).
 *
 *   bench-wall [--modules N] [--min-idle-speed X] [--min-active-speed X]
 *              [--max-rss-mb X]
 *
 * It runs one fixed workload twice with the same seed:
 *   - idle: the bus is quiet and virtual time simply advances;
 *   - active: the controller sends a discover or unassign frame every 20
 *     virtual milliseconds, so the narrow window and the bus model work.
 * Speed is virtual seconds per host second. Stability is the two runs giving
 * identical world and bus counters.
 *
 * Peak memory is a separate estimate for the whole wall, not a per-row figure:
 * the parent's peak plus the largest module process's peak counted once for
 * each module (the modules are identical, so this is a close upper estimate).
 *
 * It prints one JSON line and exits 1 when a given floor or ceiling is missed
 * or the runs differ, and 2 for a bad option or a failure to run. Each option
 * takes a number above zero. */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include <cmath>
#include <stdexcept>
#include <string>
#include <vector>

extern "C" {
#include "bus.h"
#include "enum-chain.h"
#include "world.h"
}
#include "sfbus.h"

namespace {

const vclock_time_t MS = 1000000;
const vclock_time_t BYTE_NS = 40000;
const vclock_time_t IDLE_VIRTUAL = 5000 * MS;
const vclock_time_t ACTIVE_VIRTUAL = 2000 * MS;
const vclock_time_t FRAME_PERIOD = 20 * MS;
const uint32_t SEED = 4242;

#define REQUIRE(condition)                                                                         \
  do {                                                                                             \
    if (!(condition)) {                                                                            \
      throw std::runtime_error(#condition);                                                        \
    }                                                                                              \
  } while (false)

struct Result {
  double idle_speed;
  double active_speed;
  uint64_t signature[6];
};

double host_seconds() {
  timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

/* A wall of `rows` rows of three modules each, with seeded variation and UIDs
 * derived from the seed. */
std::string hardware(size_t modules) {
  std::string text = "{\"schema\":1,\"rows\":" + std::to_string(modules / 3) + ",\"modules\":[";
  for (size_t i = 0; i < modules; i++) {
    text += std::string(i ? "," : "") + "{\"row\":" + std::to_string(i / 3) +
            ",\"counts_per_revolution\":10856.0,\"hall_offset_degrees\":-2.0,"
            "\"backlash_degrees\":0.5}";
  }
  return text + "]}";
}

/* The hardware file of one run, removed when the run ends, including when a
 * failed check throws out of it. */
struct ConfigFile {
  char path[sizeof("/tmp/sfemu-bench-XXXXXX")] = "/tmp/sfemu-bench-XXXXXX";
  bool created = false;
  ~ConfigFile() {
    if (created)
      unlink(path);
  }
};

Result run(size_t modules, const char *module_path) {
  ConfigFile config;
  const int fd = mkstemp(config.path);
  REQUIRE(fd >= 0);
  config.created = true;
  const std::string json = hardware(modules);
  REQUIRE(write(fd, json.data(), json.size()) == (ssize_t)json.size());
  close(fd);

  sfemu_bus bus = {};
  sfemu_enum_chain chain = {};
  sfemu_world world = {};
  REQUIRE(sfemu_bus_init(&bus, SFEMU_BUS_DEFAULT_BAUD) == 0);
  const int controller = sfemu_bus_attach(&bus, nullptr, nullptr, false);
  REQUIRE(controller >= 0);
  std::vector<size_t> rows(modules / 3, 3);
  REQUIRE(sfemu_enum_chain_init(&chain, rows.data(), rows.size(), true) == 0);
  sfemu_world_init(&world, &bus, &chain, nullptr);
  const std::string seed = std::to_string(SEED);
  for (size_t i = 0; i < modules; i++) {
    const std::string index = std::to_string(i);
    char program[512];
    snprintf(program, sizeof(program), "%s", module_path);
    char *argv[] = {program, config.path, (char *)index.c_str(), (char *)seed.c_str(), nullptr};
    REQUIRE(sfemu_world_add_module(&world, index.c_str(), program, argv) == (int)i);
  }
  REQUIRE(sfemu_world_start(&world, 60000) == 0);

  auto drain = [&] {
    sfemu_bus_rx_byte rx;
    while (sfemu_bus_receive(&bus, controller, &rx) == 1) {
    }
  };

  Result result = {};
  double began = host_seconds();
  REQUIRE(sfemu_world_advance(&world, world.now + IDLE_VIRTUAL) == 0);
  result.idle_speed = ((double)IDLE_VIRTUAL / 1e9) / (host_seconds() - began);

  sfemu_enum_set_head(&chain, true);
  sfemu_world_head_changed(&world, world.now);
  began = host_seconds();
  const vclock_time_t start = world.now;
  for (int sent = 0; world.now < start + ACTIVE_VIRTUAL; sent++) {
    uint8_t frame[sfbus::MAX_FRAME];
    const uint8_t seed_byte = (uint8_t)(sent + 1);
    const size_t length =
        sent % 2 ? sfbus::encode(frame, sfbus::ADDR_BCAST, sfbus::C_UNASSIGN, nullptr, 0)
                 : sfbus::encode(frame, sfbus::ADDR_NEW, sfbus::C_DISCOVER, &seed_byte, 1);
    const vclock_time_t at = world.now;
    REQUIRE(sfemu_bus_set_driver(&bus, controller, true, at) == 0);
    REQUIRE(sfemu_bus_send_frame(&bus, controller, frame, length, at) == 0);
    REQUIRE(sfemu_bus_set_driver(&bus, controller, false, at + (vclock_time_t)length * BYTE_NS) ==
            0);
    REQUIRE(sfemu_world_advance(&world, at + FRAME_PERIOD) == 0);
    drain();
  }
  result.active_speed = ((double)(world.now - start) / 1e9) / (host_seconds() - began);

  result.signature[0] = (uint64_t)world.now;
  result.signature[1] = world.stats.rounds;
  result.signature[2] = world.stats.byte_events;
  result.signature[3] = world.stats.bytes_delivered;
  result.signature[4] = bus.stats.delivered;
  result.signature[5] = bus.stats.collisions;

  REQUIRE(sfemu_world_stop(&world) == 0);
  sfemu_world_free(&world);
  sfemu_enum_chain_free(&chain);
  sfemu_bus_free(&bus);
  return result;
}

double peak_rss_mb(size_t modules) {
  rusage self, children;
  getrusage(RUSAGE_SELF, &self);
  getrusage(RUSAGE_CHILDREN, &children);
  /* ru_maxrss is in kilobytes on Linux. */
  return ((double)self.ru_maxrss + (double)children.ru_maxrss * (double)modules) / 1024.0;
}

/* A finite number above zero, with the whole text consumed. A floor or ceiling
 * that parsed as zero would silently turn its check off, so nothing else is
 * accepted. */
bool parse_positive(const char *text, double *value) {
  char *end = nullptr;
  errno = 0;
  const double parsed = strtod(text, &end);
  if (end == text || *end != '\0' || errno == ERANGE || !std::isfinite(parsed) || parsed <= 0)
    return false;
  *value = parsed;
  return true;
}

} /* namespace */

int main(int argc, char **argv) {
  size_t modules = 63;
  double min_idle = 0, min_active = 0, max_rss = 0;
  for (int i = 1; i < argc; i += 2) {
    double value = 0;
    if (i + 1 >= argc || !parse_positive(argv[i + 1], &value)) {
      fprintf(stderr, "bench-wall: %s needs a number above zero\n", argv[i]);
      return 2;
    }
    if (strcmp(argv[i], "--modules") == 0) {
      if (value < 3) {
        fprintf(stderr, "bench-wall: --modules needs at least 3\n");
        return 2;
      }
      modules = (size_t)value / 3 * 3;
    } else if (strcmp(argv[i], "--min-idle-speed") == 0) {
      min_idle = value;
    } else if (strcmp(argv[i], "--min-active-speed") == 0) {
      min_active = value;
    } else if (strcmp(argv[i], "--max-rss-mb") == 0) {
      max_rss = value;
    } else {
      fprintf(stderr, "bench-wall: unknown option %s\n", argv[i]);
      return 2;
    }
  }
  try {
    const Result first = run(modules, SFEMU_TEST_MODULE_PATH);
    const Result second = run(modules, SFEMU_TEST_MODULE_PATH);
    const bool stable = memcmp(first.signature, second.signature, sizeof(first.signature)) == 0;
    const double idle = first.idle_speed < second.idle_speed ? first.idle_speed : second.idle_speed;
    const double active =
        first.active_speed < second.active_speed ? first.active_speed : second.active_speed;
    const double rss = peak_rss_mb(modules);
    printf("{\"modules\":%zu,\"idle_speed\":%.2f,\"active_speed\":%.2f,\"peak_rss_mb\":%.0f,"
           "\"stable\":%s}\n",
           modules, idle, active, rss, stable ? "true" : "false");
    bool ok = stable;
    if (!stable)
      fprintf(stderr, "bench-wall: the same seed gave two different runs\n");
    if (idle < min_idle) {
      fprintf(stderr, "bench-wall: idle speed %.2f is below %.2f\n", idle, min_idle);
      ok = false;
    }
    if (active < min_active) {
      fprintf(stderr, "bench-wall: active speed %.2f is below %.2f\n", active, min_active);
      ok = false;
    }
    if (max_rss > 0 && rss > max_rss) {
      fprintf(stderr, "bench-wall: peak memory %.0f MB is above %.0f MB\n", rss, max_rss);
      ok = false;
    }
    return ok ? 0 : 1;
  } catch (const std::exception &error) {
    fprintf(stderr, "bench-wall: %s\n", error.what());
    return 2;
  }
}
