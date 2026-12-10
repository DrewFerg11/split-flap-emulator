#define _POSIX_C_SOURCE 200809L

#include "glue.h"

#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#include "attach.h"
#include "bus.h"
#include "enum-chain.h"
#include "hwconfig.h"
#include "stub-modules.h"
#include "world.h"

struct scheduled_reset {
  vclock_time_t at;
  size_t index;
  struct scheduled_reset *next;
};

/* One attachment per process: QEMU's callback table has no context pointer. */
static struct {
  struct sfemu_glue_qemu qemu;
  bool started;
  pthread_mutex_t lock;
  sfemu_bus bus;
  sfemu_enum_chain chain;
  sfemu_stub_modules *modules;
  /* Native modules (instead of the stand-ins): the world owns their processes
   * and the bus settle. */
  bool native;
  sfemu_world world;
  vclock_time_t idle_ns;
  sfemu_attach attach;
  _Alignas(16) unsigned char timer[SFEMU_QEMU_TIMER_STORAGE];
  bool timer_ready;
  bool timer_armed;
  vclock_time_t timer_at;
  int scenario_fd;
  vclock_time_t bus_busy_until;
  struct scheduled_reset *resets;
} g = {.lock = PTHREAD_MUTEX_INITIALIZER};

/* Pin map for the machine: element 0 is the count, then GPIO4 and GPIO18. */
static const short int pinmap[3] = {2, 4, 18};

static vclock_time_t now_ns(void) {
  int64_t now = g.qemu.clock_get_ns(SFEMU_QEMU_CLOCK_VIRTUAL);
  return now < 0 ? 0 : (vclock_time_t)now;
}

static void on_timer(void *opaque);

/* Called with the lock held. The timer is initialised on first use, not at
 * start: QEMU builds its clock lists inside qemu_init, and a timer initialised
 * before that is bound to no list. Callbacks only fire while the machine is
 * being built or running, which is after the lists exist. The timer fires at
 * `when` or earlier: an armed timer that is already due sooner is left alone,
 * and a later one is pulled forward. */
static void arm_at(vclock_time_t when) {
  if (g.timer_armed && g.timer_at <= when)
    return;
  if (!g.timer_ready) {
    g.qemu.timer_init_full(g.timer, NULL, SFEMU_QEMU_CLOCK_VIRTUAL, SFEMU_QEMU_SCALE_NS, 0,
                           on_timer, NULL);
    g.timer_ready = true;
  }
  g.timer_armed = true;
  g.timer_at = when;
  g.qemu.timer_mod_ns(g.timer, (int64_t)when);
}

static void arm(vclock_time_t now) { arm_at(now + sfemu_bus_byte_ns(&g.bus)); }

static void inject(void *context, uint8_t byte) {
  (void)context;
  g.qemu.uart_receive(SFEMU_GLUE_UART_ID, &byte, 1);
}

/* The attachment's settle step in native mode: the world advances the modules
 * and the bus together to the guest's time. A module that stops answering ends
 * the run: the controller would otherwise wait on a bus that can never reply. */
static void world_advance(void *context, vclock_time_t now) {
  (void)context;
  while (g.resets != NULL && g.resets->at <= now) {
    struct scheduled_reset *reset = g.resets;
    g.resets = reset->next;
    int status = sfemu_world_advance(&g.world, reset->at);
    if (status == 0)
      status = sfemu_world_reset_module(&g.world, reset->index, 5000);
    free(reset);
    if (status != 0) {
      fprintf(stderr, "launcher: scheduled module reset failed\n");
      exit(4);
    }
  }
  if (sfemu_world_advance(&g.world, now) != 0) {
    fprintf(stderr, "launcher: a native module stopped answering at t=%lld ns\n", (long long)now);
    exit(4);
  }
}

/* One request per pump. The private datagram socket preserves request boundaries
 * without blocking QEMU's virtual-clock callback on the host runner. */
static void scenario_request(void) {
  char request[96], reply[128];
  ssize_t size = recv(g.scenario_fd, request, sizeof request - 1, MSG_DONTWAIT);
  if (size <= 0)
    return;
  request[size] = '\0';
  unsigned module;
  int64_t at;
  char extra;
  int length;
  if (sscanf(request, "state %u %c", &module, &extra) == 1 && module <= g.world.module_count) {
    vclock_time_t busy_until = g.bus_busy_until;
    for (size_t i = 0; i < g.world.module_count; i++) {
      const sfemu_hub_client *client = &g.world.hub.clients[i];
      vclock_time_t busy = client->flaps ? client->motor_busy_until : g.world.now;
      if (busy > busy_until)
        busy_until = busy;
    }
    const sfemu_hub_client *client = module ? &g.world.hub.clients[module - 1] : NULL;
    length = snprintf(reply, sizeof reply, "ok %" PRId64 " %" PRId64 " %u %u %" PRIu64, g.world.now,
                      g.world.now - busy_until, client ? client->flaps : 0,
                      client ? client->microflaps : 0, client ? client->generations : 0);
  } else if (sscanf(request, "reset %u %" SCNd64 " %c", &module, &at, &extra) == 2 && module > 0 &&
             module <= g.world.module_count && at > g.world.now) {
    struct scheduled_reset *reset = malloc(sizeof *reset);
    if (reset == NULL) {
      length = snprintf(reply, sizeof reply, "error cannot allocate scheduled reset");
    } else {
      struct scheduled_reset **next = &g.resets;
      while (*next != NULL && (*next)->at <= at)
        next = &(*next)->next;
      *reset = (struct scheduled_reset){.at = at, .index = module - 1, .next = *next};
      *next = reset;
      length = snprintf(reply, sizeof reply, "ok");
    }
  } else {
    length = snprintf(reply, sizeof reply, "error unknown module, invalid command or time in past");
  }
  (void)send(g.scenario_fd, reply, (size_t)length, MSG_DONTWAIT | MSG_NOSIGNAL);
}

static void world_head(void *context, bool level, vclock_time_t now) {
  (void)context;
  (void)level;
  sfemu_world_head_changed(&g.world, now);
}

/* Virtual-clock timer: settle the bus, and keep pumping one byte time apart
 * while anything is in flight. With native modules the pump never stops: the
 * modules' own time must keep up with the guest's, so a quiet bus is pumped at
 * the world's idle width. */
static void on_timer(void *opaque) {
  (void)opaque;
  pthread_mutex_lock(&g.lock);
  g.timer_armed = false;
  vclock_time_t now = now_ns();
  uint64_t delivered = g.bus.stats.delivered;
  uint64_t drivers = g.world.stats.driver_events;
  bool busy = sfemu_attach_pump(&g.attach, now);
  if (g.scenario_fd >= 0) {
    if (busy || g.attach.driver_on || sfemu_world_active(&g.world) ||
        g.bus.stats.delivered != delivered || g.world.stats.driver_events != drivers)
      g.bus_busy_until = now;
    scenario_request();
  }
  if (g.native)
    arm_at(now + (busy || sfemu_world_active(&g.world) ? sfemu_bus_byte_ns(&g.bus) : g.idle_ns));
  else if (busy)
    arm(now);
  pthread_mutex_unlock(&g.lock);
}

static void on_write_pin(int pin, int value) {
  pthread_mutex_lock(&g.lock);
  vclock_time_t now = now_ns();
  sfemu_attach_pin(&g.attach, pin, value != 0, now);
  if (g.scenario_fd >= 0 && pin == SFEMU_GLUE_PIN_DRIVER_ENABLE)
    g.bus_busy_until = now;
  arm(now);
  pthread_mutex_unlock(&g.lock);
}

static void on_dir_pin(int pin, int value) {
  (void)pin;
  (void)value;
}

static void on_uart_tx_event(const uint8_t id, const uint8_t value) {
  if (id != SFEMU_GLUE_UART_ID)
    return;
  pthread_mutex_lock(&g.lock);
  vclock_time_t now = now_ns();
  sfemu_attach_tx(&g.attach, value, now);
  if (g.scenario_fd >= 0)
    g.bus_busy_until = now;
  arm(now);
  pthread_mutex_unlock(&g.lock);
}

static int on_i2c_event(const uint8_t id, const uint8_t addr, const uint16_t event) {
  (void)id;
  (void)addr;
  (void)event;
  return 0;
}

static uint8_t on_spi_event(const uint8_t id, const uint16_t event) {
  (void)id;
  (void)event;
  return 0;
}

static void on_rmt_event(const uint8_t channel, const uint32_t config0, const uint32_t value) {
  (void)channel;
  (void)config0;
  (void)value;
}

static void stop_at_exit(void) { sfemu_glue_stop(); }

/* Read a whole file into memory; the caller frees it. */
static char *read_file(const char *path, size_t *length) {
  FILE *file = fopen(path, "rb");
  if (file == NULL)
    return NULL;
  size_t capacity = 4096;
  size_t used = 0;
  char *buffer = malloc(capacity);
  while (buffer != NULL) {
    used += fread(buffer + used, 1, capacity - used, file);
    if (used < capacity)
      break;
    capacity *= 2;
    char *grown = realloc(buffer, capacity);
    if (grown == NULL) {
      free(buffer);
      buffer = NULL;
    } else {
      buffer = grown;
    }
  }
  fclose(file);
  *length = used;
  return buffer;
}

/* Describe the chain of the hardware file and spawn its modules. Row lengths
 * come from the modules' rows, which must be listed row by row, as the chain
 * indexes modules in row-major order. */
static int start_native(const struct sfemu_glue_config *config) {
  size_t length = 0;
  char *text = read_file(config->hardware_path, &length);
  if (text == NULL) {
    fprintf(stderr, "launcher: cannot read %s\n", config->hardware_path);
    return -1;
  }
  sfemu_hw_config hardware;
  char error[160];
  int loaded = sfemu_hw_load(&hardware, text, length, error, sizeof(error));
  free(text);
  if (loaded != 0) {
    fprintf(stderr, "launcher: %s: %s\n", config->hardware_path, error);
    return -1;
  }

  int status = -1;
  size_t *rows = calloc(hardware.row_count, sizeof(*rows));
  if (rows == NULL)
    goto done;
  for (uint32_t i = 0; i < hardware.module_count; i++) {
    uint32_t row = hardware.modules[i].row;
    if (row >= hardware.row_count || (i > 0 && row < hardware.modules[i - 1].row)) {
      fprintf(stderr, "launcher: %s: modules must be listed row by row\n", config->hardware_path);
      goto done;
    }
    rows[row]++;
  }
  for (uint32_t row = 0; row < hardware.row_count; row++) {
    if (rows[row] == 0) {
      fprintf(stderr, "launcher: %s: row %u has no modules\n", config->hardware_path,
              (unsigned)row);
      goto done;
    }
  }
  if (sfemu_enum_chain_init(&g.chain, rows, hardware.row_count, true) != 0)
    goto done;

  sfemu_world_options options = {.idle_window_ns = config->idle_window_ns};
  sfemu_world_init(&g.world, &g.bus, &g.chain, &options);
  for (uint32_t i = 0; i < hardware.module_count; i++) {
    char index[16];
    char seed[16];
    char name[24];
    snprintf(index, sizeof(index), "%u", (unsigned)i);
    snprintf(seed, sizeof(seed), "%u", (unsigned)config->seed);
    snprintf(name, sizeof(name), "module%u", (unsigned)i);
    char *argv[] = {(char *)config->module_program,
                    (char *)config->hardware_path,
                    index,
                    seed,
                    config->scenario_fd >= 0 ? "--report-state" : NULL,
                    "1",
                    NULL};
    if (sfemu_world_add_module(&g.world, name, config->module_program, argv) != (int)i)
      goto done;
  }
  if (sfemu_world_start(&g.world, 15000) != 0) {
    fprintf(stderr, "launcher: the native modules did not start (%s)\n", config->module_program);
    goto done;
  }
  g.native = true;
  status = 0;
done:
  free(rows);
  sfemu_hw_config_free(&hardware);
  if (status != 0) {
    sfemu_world_free(&g.world);
    sfemu_enum_chain_free(&g.chain);
  }
  return status;
}

int sfemu_glue_start(const struct sfemu_glue_qemu *qemu, const struct sfemu_glue_config *config) {
  bool native = config->hardware_path != NULL;
  if (g.started || sizeof(void *) != 8 ||
      (native ? config->module_program == NULL : config->stub_modules == 0))
    return -1;
  g.qemu = *qemu;
  g.native = false;
  g.scenario_fd = config->scenario_fd;
  g.bus_busy_until = 0;
  if (g.scenario_fd >= 0) {
    int type;
    socklen_t length = sizeof type;
    if (!native || getsockopt(g.scenario_fd, SOL_SOCKET, SO_TYPE, &type, &length) != 0 ||
        type != SOCK_DGRAM || fcntl(g.scenario_fd, F_SETFD, FD_CLOEXEC) != 0) {
      fprintf(stderr, "launcher: scenario control requires native modules and a datagram socket\n");
      return -1;
    }
  }
  g.idle_ns =
      config->idle_window_ns > 0 ? config->idle_window_ns : SFEMU_WORLD_DEFAULT_IDLE_WINDOW_NS;
  if (sfemu_bus_init(&g.bus, SFEMU_BUS_DEFAULT_BAUD) != 0)
    return -1;
  int controller = sfemu_bus_attach(&g.bus, NULL, NULL, false);
  if (controller < 0) {
    sfemu_bus_free(&g.bus);
    return -1;
  }
  if (native) {
    if (start_native(config) != 0) {
      sfemu_bus_free(&g.bus);
      return -1;
    }
    sfemu_attach_init(&g.attach, &g.bus, &g.chain, controller, SFEMU_GLUE_PIN_DRIVER_ENABLE,
                      SFEMU_GLUE_PIN_ENUM_HEAD, inject, NULL);
    sfemu_attach_set_advance(&g.attach, world_advance, NULL);
    sfemu_attach_set_head_hook(&g.attach, world_head, NULL);
    /* The modules are processes: make sure they go whichever way the run ends. */
    atexit(stop_at_exit);
  } else {
    const size_t rows[] = {config->stub_modules};
    if (sfemu_enum_chain_init(&g.chain, rows, 1, true) != 0) {
      sfemu_bus_free(&g.bus);
      return -1;
    }
    g.modules = sfemu_stub_modules_create(&g.bus, &g.chain, config->stub_modules);
    if (g.modules == NULL) {
      sfemu_enum_chain_free(&g.chain);
      sfemu_bus_free(&g.bus);
      return -1;
    }
    sfemu_attach_init(&g.attach, &g.bus, &g.chain, controller, SFEMU_GLUE_PIN_DRIVER_ENABLE,
                      SFEMU_GLUE_PIN_ENUM_HEAD, inject, NULL);
    sfemu_attach_set_settled(&g.attach, sfemu_stub_modules_settled, g.modules);
  }
  g.timer_ready = false;
  g.timer_armed = false;
  g.started = true;
  return 0;
}

void sfemu_glue_stop(void) {
  if (!g.started)
    return;
  g.started = false;
  if (g.scenario_fd >= 0)
    close(g.scenario_fd);
  while (g.resets != NULL) {
    struct scheduled_reset *reset = g.resets;
    g.resets = reset->next;
    free(reset);
  }
  if (g.native) {
    if (getenv("SFEMU_WORLD_STATS") != NULL) {
      const sfemu_world_stats *s = &g.world.stats;
      fprintf(stderr,
              "launcher: world t=%lld ns, %llu rounds (%llu cut), %llu byte, %llu driver, "
              "%llu enum events, %llu rejected, %llu bytes delivered to modules\n",
              (long long)g.world.now, (unsigned long long)s->rounds,
              (unsigned long long)s->cut_rounds, (unsigned long long)s->byte_events,
              (unsigned long long)s->driver_events, (unsigned long long)s->enum_events,
              (unsigned long long)s->rejected_events, (unsigned long long)s->bytes_delivered);
    }
    sfemu_world_free(&g.world);
    g.native = false;
  } else {
    sfemu_stub_modules_destroy(g.modules);
    g.modules = NULL;
  }
  sfemu_enum_chain_free(&g.chain);
  sfemu_bus_free(&g.bus);
}

const callbacks_t *sfemu_glue_callbacks(void) {
  static const callbacks_t callbacks = {
      .picsimlab_write_pin = on_write_pin,
      .picsimlab_dir_pin = on_dir_pin,
      .picsimlab_i2c_event = on_i2c_event,
      .picsimlab_spi_event = on_spi_event,
      .picsimlab_uart_tx_event = on_uart_tx_event,
      .pinmap = pinmap,
      .picsimlab_rmt_event = on_rmt_event,
  };
  return &callbacks;
}
