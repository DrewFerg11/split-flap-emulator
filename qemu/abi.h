/* The callback ABI the launcher registers with the QEMU library before
 * qemu_init. It mirrors, field for field, the callbacks_t struct the pinned
 * QEMU source declares; qemu/abi.json records that struct and
 * tools/check_qemu_abi.py compares the two on every pin bump, so a layout
 * change in the library cannot slip through unnoticed.
 *
 * Callbacks run on QEMU's threads. The launcher's own callbacks are
 * placeholders until the bus attachment (plan phase P8.3). */
#ifndef SFEMU_QEMU_ABI_H
#define SFEMU_QEMU_ABI_H

#include <stdint.h>

#define SFEMU_QEMU_ABI_VERSION 1

/* SFEMU-ABI-BEGIN */
typedef struct {
  void (*picsimlab_write_pin)(int pin, int value);
  void (*picsimlab_dir_pin)(int pin, int value);
  int (*picsimlab_i2c_event)(const uint8_t id, const uint8_t addr, const uint16_t event);
  uint8_t (*picsimlab_spi_event)(const uint8_t id, const uint16_t event);
  void (*picsimlab_uart_tx_event)(const uint8_t id, const uint8_t value);
  const short int *pinmap;
  void (*picsimlab_rmt_event)(const uint8_t channel, const uint32_t config0, const uint32_t value);
} callbacks_t;
/* SFEMU-ABI-END */

#endif
