/* Attach a controller's UART and two GPIOs to the bus model (plan phase P8.3).
 *
 * This is the part of the QEMU attachment that does not depend on QEMU: it
 * turns "the guest wrote a byte", "the guest changed a pin" and "time has
 * reached T" into bus-model operations, and hands bytes the bus delivers back
 * through an injection callback. The launcher's glue supplies QEMU's clock and
 * timers; tests supply a fake clock.
 *
 * What the guest side gives us, and what the attachment does about it:
 *
 *   - The emulated UART drains its transmit FIFO instantly, so the guest's
 *     bytes all arrive at one virtual instant. Each is queued on the bus at
 *     that time and the bus re-serialises them at one byte time each.
 *   - The controller's `flush()` therefore returns at once and the firmware
 *     drops driver-enable at the instant it queued the frame, long before the
 *     bytes would have left the wire. A falling edge is applied only when the
 *     last queued byte has ended, and a rising edge that arrives first cancels
 *     it. The consequence is a known limit of QEMU mode: a controller that
 *     drops driver-enable too early (before the frame has gone out) cannot be
 *     detected here, and native mode is where that fault is caught.
 *   - Received bytes are injected when their stop bit has ended, so injection
 *     is paced at the wire rate. The guest's own UART FIFO (128 bytes) and
 *     drain are the guest's: a guest that does not read it in time loses
 *     bytes exactly as it would on hardware.
 *
 * Time is the guest's virtual time in nanoseconds and must not go backward.
 * The bus is settled in steps (sfemu_bus_advance), so callers pump at most
 * one byte time apart while the attachment reports activity. That spacing is
 * what lets a module answer at or after the settled horizon.
 */
#ifndef SFEMU_ATTACH_H
#define SFEMU_ATTACH_H

#include <stdbool.h>
#include <stdint.h>

#include "bus.h"
#include "enum-chain.h"
#include "vclock.h"

/* Deliver one received byte to the guest's UART. */
typedef void (*sfemu_attach_inject_fn)(void *context, uint8_t byte);

/* Work to do after each settle step, with the time reached: the stand-in
 * modules send the replies their listeners queued during the step. */
typedef void (*sfemu_attach_settled_fn)(void *context, vclock_time_t now);

/* Settle the world up to `now` in place of a plain bus settle: native modules
 * run in lockstep up to that time, and the world settles the bus itself
 * (qemu/README.md, "Native modules"). */
typedef void (*sfemu_attach_advance_fn)(void *context, vclock_time_t now);

/* The guest changed the ENUM head level at `now` (the chain is already
 * updated): native modules' ENUM_IN inputs follow it. */
typedef void (*sfemu_attach_head_fn)(void *context, bool level, vclock_time_t now);

typedef struct sfemu_attach {
  sfemu_bus *bus;
  sfemu_enum_chain *chain;
  int node;
  /* The pin numbers the guest reports: indexes into the machine's pin map. */
  int driver_enable_pin;
  int enum_head_pin;
  sfemu_attach_inject_fn inject;
  void *inject_context;
  sfemu_attach_settled_fn settled;
  void *settled_context;
  sfemu_attach_advance_fn advance;
  void *advance_context;
  sfemu_attach_head_fn head;
  void *head_context;

  bool driver_on;
  /* A falling edge waiting for the last queued byte to end. */
  bool fall_pending;
  vclock_time_t fall_at;

  uint64_t tx_bytes;
  uint64_t injected_bytes;
  /* Bytes that arrived before the settled horizon and were clamped to it. */
  uint64_t clamped_tx;
} sfemu_attach;

/* Attach `node` of `bus` as the controller. `chain` may be NULL when the
 * attachment drives no ENUM chain. */
void sfemu_attach_init(sfemu_attach *attach, sfemu_bus *bus, sfemu_enum_chain *chain, int node,
                       int driver_enable_pin, int enum_head_pin, sfemu_attach_inject_fn inject,
                       void *inject_context);

/* Register the after-settle hook (optional). */
void sfemu_attach_set_settled(sfemu_attach *attach, sfemu_attach_settled_fn settled, void *context);

/* Replace the pump's bus settle with `advance` (optional). The hook must leave
 * the bus settled up to `now`. */
void sfemu_attach_set_advance(sfemu_attach *attach, sfemu_attach_advance_fn advance, void *context);

/* Register the ENUM head hook (optional). */
void sfemu_attach_set_head_hook(sfemu_attach *attach, sfemu_attach_head_fn head, void *context);

/* The guest wrote a byte to its UART at `now`. */
void sfemu_attach_tx(sfemu_attach *attach, uint8_t value, vclock_time_t now);

/* The guest drove `pin` to `level` at `now`. Unknown pins are ignored. */
void sfemu_attach_pin(sfemu_attach *attach, int pin, bool level, vclock_time_t now);

/* Settle the bus up to `now`, run the settled hook, and inject every byte the
 * controller has received. Returns true while activity is pending (bytes in
 * flight, a waiting falling edge, or replies queued); the caller pumps again
 * one byte time later. Returns false when the bus is idle. */
bool sfemu_attach_pump(sfemu_attach *attach, vclock_time_t now);

#endif
