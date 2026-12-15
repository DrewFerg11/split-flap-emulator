/* The launcher's QEMU glue (plan phase P8.3): supplies QEMU's virtual clock and
 * timers to the attachment and exposes the callback table that feeds guest
 * events into it.
 *
 * The bus model lives in the launcher process. Guest UART bytes and pin
 * changes arrive through the callbacks, are stamped with QEMU's virtual clock,
 * and a virtual-clock timer pumps the bus while there is anything in flight.
 * Run QEMU with `-icount shift=3,sleep=off` so that virtual time is
 * instruction-driven and a replay of the same guest is identical (the launcher
 * adds the option itself when modules are attached).
 */
#ifndef SFEMU_GLUE_H
#define SFEMU_GLUE_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "abi.h"

/* The library entry points the glue calls, resolved by the launcher. */
struct sfemu_glue_qemu {
  /* qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) */
  int64_t (*clock_get_ns)(int type);
  /* timer_init_full(ts, NULL, QEMU_CLOCK_VIRTUAL, SCALE_NS, 0, cb, opaque) */
  void (*timer_init_full)(void *timer, void *group, int type, int scale, int attributes,
                          void (*cb)(void *), void *opaque);
  void (*timer_mod_ns)(void *timer, int64_t expire_time);
  void (*uart_receive)(const int id, const uint8_t *buf, int size);
  /* Optional: the stock ESP32-S3 machine has no callback for the bus UART's
   * transmit bytes, so the S3 backend (qemu/s3.c) leaves them in a socket and
   * this reads what is waiting, without blocking (0 when nothing is). The glue
   * reads it before every pin change and every pump, which keeps the bytes
   * ordered against driver-enable; see "Bytes from the stock S3 machine" in
   * glue.c. NULL for the ESP32, whose library reports each byte itself. */
  ssize_t (*read_uart)(uint8_t *buf, size_t max);
};

/* Values the glue passes to QEMU; checked against the source by
 * tools/check_qemu_abi.py (constants in qemu/abi.json). */
#define SFEMU_QEMU_CLOCK_VIRTUAL 1
#define SFEMU_QEMU_SCALE_NS 1

/* Room for QEMU's timer object. The pinned struct is 56 bytes on LP64
 * (qemu/abi.json records its layout); the extra room is slack, and the glue
 * refuses a configuration whose pointer width would change that. */
#define SFEMU_QEMU_TIMER_STORAGE 128

/* What to attach to the controller's bus. Exactly one of the two module
 * sources is set. */
struct sfemu_glue_config {
  /* Protocol-level stand-in modules in one ENUM row (stub-modules.h). */
  size_t stub_modules;
  /* Native modules: one `module_program` process per module described by the
   * hardware JSON file (core/hwconfig.h), each given `seed`, lockstepped to
   * QEMU's virtual clock (core/world.h). `idle_window_ns` is the widest grant
   * while the bus is quiet (0 = the world's default). */
  const char *hardware_path;
  const char *module_program;
  uint32_t seed;
  int64_t idle_window_ns;
  /* Private datagram socket inherited from the scenario runner; -1 disables it. */
  int scenario_fd;
};

/* Build the bus, the ENUM chain, the modules and the attachment. Returns 0, or
 * -1 on failure (nothing is left allocated; the reason is on stderr). */
int sfemu_glue_start(const struct sfemu_glue_qemu *qemu, const struct sfemu_glue_config *config);
void sfemu_glue_stop(void);

/* The callback table to register with the library. Valid after a successful
 * sfemu_glue_start. */
const callbacks_t *sfemu_glue_callbacks(void);

/* Machine wiring the callbacks assume: the pin map handed to QEMU maps pin 1 to
 * GPIO4 (driver-enable) and pin 2 to GPIO18 (ENUM head), and the bus is the
 * machine's UART2 (GPIO16 receive, GPIO17 transmit). */
#define SFEMU_GLUE_UART_ID 2
#define SFEMU_GLUE_PIN_DRIVER_ENABLE 1
#define SFEMU_GLUE_PIN_ENUM_HEAD 2

#endif
