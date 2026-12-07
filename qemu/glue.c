#define _POSIX_C_SOURCE 200809L

#include "glue.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>

#include "attach.h"
#include "bus.h"
#include "enum-chain.h"
#include "stub-modules.h"

/* One attachment per process: QEMU's callback table has no context pointer. */
static struct {
  struct sfemu_glue_qemu qemu;
  bool started;
  pthread_mutex_t lock;
  sfemu_bus bus;
  sfemu_enum_chain chain;
  sfemu_stub_modules *modules;
  sfemu_attach attach;
  _Alignas(16) unsigned char timer[SFEMU_QEMU_TIMER_STORAGE];
  bool timer_ready;
  bool timer_armed;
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
 * being built or running, which is after the lists exist. */
static void arm(vclock_time_t now) {
  if (g.timer_armed)
    return;
  if (!g.timer_ready) {
    g.qemu.timer_init_full(g.timer, NULL, SFEMU_QEMU_CLOCK_VIRTUAL, SFEMU_QEMU_SCALE_NS, 0,
                           on_timer, NULL);
    g.timer_ready = true;
  }
  g.timer_armed = true;
  g.qemu.timer_mod_ns(g.timer, (int64_t)(now + sfemu_bus_byte_ns(&g.bus)));
}

static void inject(void *context, uint8_t byte) {
  (void)context;
  g.qemu.uart_receive(SFEMU_GLUE_UART_ID, &byte, 1);
}

/* Virtual-clock timer: settle the bus, and keep pumping one byte time apart
 * while anything is in flight. */
static void on_timer(void *opaque) {
  (void)opaque;
  pthread_mutex_lock(&g.lock);
  g.timer_armed = false;
  vclock_time_t now = now_ns();
  if (sfemu_attach_pump(&g.attach, now))
    arm(now);
  pthread_mutex_unlock(&g.lock);
}

static void on_write_pin(int pin, int value) {
  pthread_mutex_lock(&g.lock);
  vclock_time_t now = now_ns();
  sfemu_attach_pin(&g.attach, pin, value != 0, now);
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

int sfemu_glue_start(const struct sfemu_glue_qemu *qemu, size_t module_count) {
  if (g.started || module_count == 0 || sizeof(void *) != 8)
    return -1;
  g.qemu = *qemu;
  const size_t rows[] = {module_count};
  if (sfemu_bus_init(&g.bus, SFEMU_BUS_DEFAULT_BAUD) != 0)
    return -1;
  int controller = sfemu_bus_attach(&g.bus, NULL, NULL, false);
  if (controller < 0 || sfemu_enum_chain_init(&g.chain, rows, 1, true) != 0) {
    sfemu_bus_free(&g.bus);
    return -1;
  }
  g.modules = sfemu_stub_modules_create(&g.bus, &g.chain, module_count);
  if (g.modules == NULL) {
    sfemu_enum_chain_free(&g.chain);
    sfemu_bus_free(&g.bus);
    return -1;
  }
  sfemu_attach_init(&g.attach, &g.bus, &g.chain, controller, SFEMU_GLUE_PIN_DRIVER_ENABLE,
                    SFEMU_GLUE_PIN_ENUM_HEAD, inject, NULL);
  sfemu_attach_set_settled(&g.attach, sfemu_stub_modules_settled, g.modules);
  g.timer_ready = false;
  g.timer_armed = false;
  g.started = true;
  return 0;
}

void sfemu_glue_stop(void) {
  if (!g.started)
    return;
  g.started = false;
  sfemu_stub_modules_destroy(g.modules);
  g.modules = NULL;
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
