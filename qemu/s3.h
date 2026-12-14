/* The stock ESP32-S3 machine's side of the bus attachment (issue #53).
 *
 * The ESP32 library reports the guest's UART bytes and pin changes through
 * callbacks. The S3 machine in the same library has none, and QEMU is not
 * patched, so this gets the same three things from outside, using only symbols
 * the library already exports (docs/spikes/s3-qemu-observation.md):
 *
 *   - pin changes: the GPIO model has a named output line per pin, which the
 *     backend connects its own handler to once qemu_init has built the machine;
 *   - the bus UART's transmit bytes: the machine binds UART1 to the second
 *     -serial, and the backend gives it a socket chardev it can read;
 *   - receive bytes: qemu_chr_be_write on that chardev.
 *
 * Pin changes arrive synchronously with the guest, on its virtual clock. The
 * bytes are read later (glue.c, "Bytes from the stock S3 machine"). */
#ifndef SFEMU_S3_H
#define SFEMU_S3_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "abi.h"

/* The pins the S3 controller firmware uses by default (its Pins table):
 * driver-enable on GPIO4 and the ENUM head on GPIO7. */
#define SFEMU_S3_GPIO_DRIVER_ENABLE 4
#define SFEMU_S3_GPIO_ENUM_HEAD 7

/* Resolve the library symbols the backend uses. Returns 0, or -1 after naming
 * the first missing one on stderr. */
int sfemu_s3_load(void *library_handle);

/* Open the socket the bus UART will be bound to and write the chardev option
 * value for it into `spec` (for "-chardev"). The launcher then adds
 * "-serial chardev:sfemu-bus" after the user's own -serial, so that the bus is
 * the second serial port, which the machine wires to UART1. */
int sfemu_s3_open(char *spec, size_t size);

/* After qemu_init: find the machine's GPIO device and route the two pins to
 * `callbacks` as the glue's pin numbers (SFEMU_GLUE_PIN_*). Returns 0 or -1. */
int sfemu_s3_connect(const callbacks_t *callbacks);

/* Read the bytes the guest has transmitted on the bus UART, without blocking.
 * Returns the count, or 0 when nothing is waiting. */
ssize_t sfemu_s3_read_uart(uint8_t *buffer, size_t max);

/* Deliver bytes to the guest's bus UART (the glue's uart_receive). */
void sfemu_s3_uart_receive(const int id, const uint8_t *buffer, int size);

#endif
