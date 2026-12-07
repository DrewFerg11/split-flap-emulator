/* A stand-in for the QEMU library that exports the same entry points, so the
 * launcher's load order, registration order and bus attachment can be tested
 * without building QEMU.
 *
 * qemu_init checks that the callback table was registered before it ran, the
 * ordering the real machine depends on, and echoes what it was given. When the
 * registered table carries the bus attachment's pin map (two pins), qemu_init
 * also plays the guest: it raises the ENUM head pin, sends a discover frame on
 * UART2 with the driver-enable pin raised and dropped in the same instant, as
 * the controller firmware does, then runs the timers the attachment armed on a
 * fake virtual clock and prints every byte injected back into the UART. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "abi.h"

static const callbacks_t *registered;

/* --- fake virtual clock and timers -------------------------------------- */

static int64_t fake_now;
static int64_t timer_deadline = -1;
static void (*timer_cb)(void *);
static void *timer_opaque;

int64_t qemu_clock_get_ns(int type) {
  (void)type;
  return fake_now;
}

void timer_init_full(void *ts, void *group, int type, int scale, int attributes, void (*cb)(void *),
                     void *opaque) {
  (void)ts;
  (void)group;
  (void)type;
  (void)scale;
  (void)attributes;
  timer_cb = cb;
  timer_opaque = opaque;
}

void timer_mod_ns(void *ts, int64_t expire_time) {
  (void)ts;
  timer_deadline = expire_time;
}

void timer_del(void *ts) {
  (void)ts;
  timer_deadline = -1;
}

/* --- the entry points the launcher resolves ----------------------------- */

void qemu_picsimlab_register_callbacks(void *arg) { registered = (const callbacks_t *)arg; }

void qemu_picsimlab_set_pin(int pin, int value) {
  (void)pin;
  (void)value;
}

void qemu_picsimlab_uart_receive(const int id, const uint8_t *buf, int size) {
  printf("fake-qemu: rx uart%d t=%lld", id, (long long)fake_now);
  for (int i = 0; i < size; i++)
    printf(" %02x", buf[i]);
  printf("\n");
}

uint32_t *qemu_picsimlab_get_internals(int cfg) {
  (void)cfg;
  return NULL;
}

/* --- a minimal guest ----------------------------------------------------- */

/* The bus protocol's CRC and framing, as in the firmware's shared/sfbus.h. */
static uint16_t crc16(const uint8_t *p, size_t n) {
  uint16_t c = 0xFFFF;
  while (n--) {
    c ^= *p++;
    for (int i = 0; i < 8; i++)
      c = (c & 1) ? (uint16_t)((c >> 1) ^ 0xA001) : (uint16_t)(c >> 1);
  }
  return c;
}

static size_t encode(uint8_t *out, uint8_t addr, uint8_t cmd, const uint8_t *payload, uint8_t len) {
  out[0] = 0xA5;
  out[1] = addr;
  out[2] = cmd;
  out[3] = len;
  if (len)
    memcpy(out + 4, payload, len);
  uint16_t c = crc16(out + 1, (size_t)3 + len);
  out[4 + len] = (uint8_t)(c & 0xFF);
  out[5 + len] = (uint8_t)(c >> 8);
  return (size_t)6 + len;
}

static void run_timers(int64_t until) {
  while (timer_deadline >= 0 && timer_deadline <= until) {
    fake_now = timer_deadline;
    timer_deadline = -1;
    timer_cb(timer_opaque);
  }
  fake_now = until;
}

static void play_guest(void) {
  enum { PIN_DE = 1, PIN_ENUM = 2, UART = 2, C_DISCOVER = 14 };
  uint8_t frame[16];
  const uint8_t seed = 0;
  size_t length = encode(frame, 0, C_DISCOVER, &seed, 1);

  fake_now = 1000000; /* 1 ms into the run */
  registered->picsimlab_write_pin(PIN_ENUM, 1);
  registered->picsimlab_write_pin(PIN_DE, 1);
  for (size_t i = 0; i < length; i++)
    registered->picsimlab_uart_tx_event(UART, frame[i]);
  registered->picsimlab_write_pin(PIN_DE, 0);
  printf("fake-qemu: tx %zu bytes at t=%lld\n", length, (long long)fake_now);
  run_timers(fake_now + 40000000); /* 40 ms covers every discovery slot */
}

void qemu_init(int argc, char **argv) {
  printf("fake-qemu: init argc=%d argv0=%s registered=%d pinmap_count=%d\n", argc, argv[0],
         registered != NULL, registered != NULL && registered->pinmap ? registered->pinmap[0] : -1);
  for (int i = 1; i < argc; i++)
    printf("fake-qemu: arg %s\n", argv[i]);
  if (registered != NULL && registered->pinmap != NULL && registered->pinmap[0] == 2)
    play_guest();
  fflush(stdout);
}

int qemu_main_loop(void) { return 7; }

void qemu_cleanup(int status) { printf("fake-qemu: cleanup status=%d\n", status); }
