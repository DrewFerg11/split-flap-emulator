/* sfemu-module: one split-flap module as a native process.
 *
 *   sfemu-module <hardware.json> <module-index> <scenario-seed>
 *                [--loop-cost-ns N] [--physics-step-ns N]
 *
 * The process realizes its module from the hardware description (the same
 * index and seed always give the same true values and UID), connects to the
 * hub over the inherited socket at SFEMU_HUB_FD, GREETs, and then runs the
 * firmware's own setup() and loop() against the seam (seam.h): the hub grants
 * local time, the firmware runs inside the grant, and every output the model
 * sees is reported with its local timestamp (protocol.h).
 *
 * A RESET from the hub re-execs this program with the same arguments. The
 * microcontroller's reset leaves the physical model alone, so the physical
 * state travels through the exec in an unlinked temporary file whose
 * descriptor is named by SFEMU_MODULE_RESUME_FD; the fresh instance continues
 * from it, boots its firmware, and GREETs again.
 */

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "seam.h"

extern "C" {
#include "client.h"
#include "hwconfig.h"
}

/* The firmware's entry points (node.cpp). */
extern "C" void setup();
extern "C" void loop();

namespace {

const char *const RESUME_ENV = "SFEMU_MODULE_RESUME_FD";

char **g_argv = nullptr;

/* The hub socket as a Link. */
class SocketLink : public sfemu_seam::Link {
public:
  explicit SocketLink(bool report_state) : report_state_(report_state) {}

  void report(int64_t at_ns, const sfemu_record &record) override {
    if (sfemu_client_send_record(SFEMU_HUB_FD, at_ns, &record) != 0) {
      _exit(3);
    }
  }

  void reached(int64_t deadline_ns) override {
    uint8_t state[SFEMU_REACHED_STATE_SIZE];
    if (report_state_) {
      const sfemu_drum &drum = sfemu_seam::model().drum;
      sfemu_proto_encode_u32(state, (uint32_t)drum.params.flaps);
      sfemu_proto_encode_u32(state + 4, (uint32_t)(sfemu_drum_flap_position(&drum) * 1000000));
      sfemu_proto_encode_u64(state + 8, (uint64_t)sfemu_seam::motor_busy_until());
    }
    if (sfemu_client_send(SFEMU_HUB_FD, SFEMU_MSG_REACHED, deadline_ns, state,
                          report_state_ ? sizeof state : 0) != 0) {
      _exit(3);
    }
  }

  sfemu_seam::Grant wait() override {
    for (;;) {
      sfemu_client_message message;
      if (sfemu_client_receive(SFEMU_HUB_FD, &message) != 0) {
        _exit(3);
      }
      sfemu_record record;
      switch (message.type) {
      case SFEMU_MSG_INPUT:
        if (sfemu_proto_decode_record(message.payload, message.size, &record) != 0) {
          _exit(4);
        }
        sfemu_seam::push_input(message.time_ns, record);
        break;
      case SFEMU_MSG_ADVANCE:
        return {sfemu_seam::Wake::Advance, message.time_ns};
      case SFEMU_MSG_RESET:
        return {sfemu_seam::Wake::Reset, message.time_ns};
      case SFEMU_MSG_SHUTDOWN:
        return {sfemu_seam::Wake::Shutdown, 0};
      default:
        break;
      }
    }
  }

  void terminate(sfemu_seam::Wake why) override {
    if (why == sfemu_seam::Wake::Shutdown) {
      exit(0);
    }
    reexec();
  }

private:
  bool report_state_;

  [[noreturn]] static void reexec() {
    sfemu_seam::Resume resume;
    sfemu_seam::snapshot(&resume);
    FILE *state = tmpfile();
    if (state == nullptr || fwrite(&resume, sizeof(resume), 1, state) != 1 || fflush(state) != 0 ||
        fseek(state, 0, SEEK_SET) != 0) {
      _exit(5);
    }
    const int fd = fileno(state);
    const int flags = fcntl(fd, F_GETFD);
    if (flags < 0 || fcntl(fd, F_SETFD, flags & ~FD_CLOEXEC) != 0) {
      _exit(5);
    }
    char text[16];
    snprintf(text, sizeof(text), "%d", fd);
    setenv(RESUME_ENV, text, 1);
    execv(g_argv[0], g_argv);
    _exit(127);
  }
};

/* Take the physical state a previous instance left, if there is one. */
bool read_resume(sfemu_seam::Resume *resume) {
  const char *text = getenv(RESUME_ENV);
  if (text == nullptr) {
    return false;
  }
  const int fd = atoi(text);
  unsetenv(RESUME_ENV);
  const ssize_t got = read(fd, resume, sizeof(*resume));
  close(fd);
  return got == (ssize_t)sizeof(*resume);
}

bool read_file(const char *path, char **text, size_t *length) {
  FILE *file = fopen(path, "rb");
  if (file == nullptr) {
    return false;
  }
  size_t capacity = 4096;
  size_t used = 0;
  char *buffer = (char *)malloc(capacity);
  while (buffer != nullptr) {
    const size_t got = fread(buffer + used, 1, capacity - used, file);
    used += got;
    if (used < capacity) {
      break;
    }
    capacity *= 2;
    buffer = (char *)realloc(buffer, capacity);
  }
  fclose(file);
  *text = buffer;
  *length = used;
  return buffer != nullptr;
}

int usage() {
  fprintf(stderr, "usage: sfemu-module <hardware.json> <module-index> <scenario-seed> "
                  "[--loop-cost-ns N] [--physics-step-ns N]\n");
  return 2;
}

} /* namespace */

int main(int argc, char *argv[]) {
  g_argv = argv;
  if (argc < 4) {
    return usage();
  }
  const unsigned long index = strtoul(argv[2], nullptr, 10);
  const uint32_t seed = (uint32_t)strtoul(argv[3], nullptr, 10);
  int64_t loop_cost_ns = sfemu_seam::DEFAULT_LOOP_COST_NS;
  int64_t physics_step_ns = sfemu_seam::DEFAULT_PHYSICS_STEP_NS;
  bool report_state = false;
  for (int i = 4; i < argc; i += 2) {
    if (i + 1 >= argc) {
      return usage();
    }
    if (strcmp(argv[i], "--loop-cost-ns") == 0) {
      loop_cost_ns = atoll(argv[i + 1]);
    } else if (strcmp(argv[i], "--physics-step-ns") == 0) {
      physics_step_ns = atoll(argv[i + 1]);
    } else if (strcmp(argv[i], "--report-state") == 0 && strcmp(argv[i + 1], "1") == 0) {
      report_state = true;
    } else {
      return usage();
    }
  }
  if (loop_cost_ns < 1 || physics_step_ns < 1) {
    return usage();
  }

  char *text = nullptr;
  size_t length = 0;
  if (!read_file(argv[1], &text, &length)) {
    fprintf(stderr, "sfemu-module: cannot read %s\n", argv[1]);
    return 2;
  }
  sfemu_hw_config config;
  char error[160];
  const int loaded = sfemu_hw_load(&config, text, length, error, sizeof(error));
  free(text);
  if (loaded != 0) {
    fprintf(stderr, "sfemu-module: %s: %s\n", argv[1], error);
    return 2;
  }
  if (index >= config.module_count) {
    fprintf(stderr, "sfemu-module: no module %lu in %s\n", index, argv[1]);
    sfemu_hw_config_free(&config);
    return 2;
  }
  sfemu_module_desc desc;
  sfemu_module_truth truth;
  const int built = sfemu_module_desc_from_hw(&desc, &config.modules[index], seed, (uint32_t)index);
  sfemu_hw_config_free(&config);
  if (built != 0 || sfemu_module_realize(&truth, &desc, seed, (uint32_t)index) != 0) {
    fprintf(stderr, "sfemu-module: module %lu does not describe a usable model\n", index);
    return 2;
  }

  SocketLink link(report_state);
  sfemu_seam::Resume resume;
  const bool resumed = read_resume(&resume);
  sfemu_seam::configure(truth, &link, physics_step_ns, resumed ? &resume : nullptr);

  /* GREET comes before power_up() on purpose. It marks the start of this
   * instance's local time, and the dark window is spent in that time, so
   * the hub's boot instant is the start of the outage, as the instance sees
   * it. It is also what ends the hub's wait in sfemu_hub_power_cycle_client:
   * that call blocks while the world cannot advance, so a GREET held back
   * until the supply returns would never arrive. The state the hub holds is
   * refreshed by the first acknowledgement inside the dark window. */
  uint8_t greet[SFEMU_PROTOCOL_UID_SIZE] = {0};
  memcpy(greet, truth.uid, SFEMU_UID_BYTES);
  if (sfemu_client_send(SFEMU_HUB_FD, SFEMU_MSG_GREET, 0, greet, sizeof(greet)) != 0) {
    return 3;
  }

  sfemu_seam::power_up();
  setup();
  for (;;) {
    sfemu_seam::gate();
    loop();
    sfemu_seam::advance(loop_cost_ns);
  }
}
