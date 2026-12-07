/* The RS-485 bus: byte timing, half duplex and collisions (plan P4.1).
 *
 * One shared differential pair at 250 kbps, 8N1: a start bit, eight data
 * bits and a stop bit are ten bit times of 4 microseconds, so a byte takes
 * 40 microseconds on the wire. Only a device whose driver is enabled puts
 * anything on the pair; a transceiver that is listening does not. Every
 * attached listener receives each byte with its on-wire timestamps.
 *
 * Time is virtual and the model is settled in steps. Sources queue bytes at
 * the time they start; sfemu_bus_advance(until) then fixes everything up to
 * `until`: bytes that finished by then are delivered, in order, and nothing
 * may be sent or toggled earlier than `until` afterwards. That rule is what
 * keeps a replay of one script identical, and it is the interface the hub's
 * lockstep grants already give: a source answers at or after the horizon,
 * never before it.
 *
 * Half duplex and drivers:
 *   - A byte is on the wire only if its sender's driver is enabled for the
 *     whole byte (enabled at its start, not disabled before its end). A
 *     source that writes bytes with its driver off puts nothing on the pair;
 *     those bytes are counted as undriven.
 *   - A transmitter's own receiver hears the bus like any other listener, so
 *     it hears its own bytes (the echo) when it asked to (hears_own).
 *
 * Collisions:
 *   - Two bytes from different drivers whose on-wire intervals overlap
 *     corrupt each other. Bytes that merely touch (one ends as the next
 *     starts) do not overlap. Overlaps chain: bytes that overlap a member of
 *     a group join it. A group is delivered as ONE corrupted byte: the
 *     bitwise AND of the member values (a driven-low bit wins the contention),
 *     spanning the group's start to its end, marked as a collision.
 *
 * Sources:
 *   - Byte at a time: sfemu_bus_send_byte, for sources that clock bytes out
 *     (the native controller shim, a module's UART).
 *   - A whole frame at once: sfemu_bus_send_frame re-serialises it at one
 *     byte time per byte, and sfemu_bus_send_frame_ending_at does the same
 *     for a source that hands over a frame at its completion time (the QEMU
 *     attachment's UART model reports the frame after the fact).
 * A node's own bytes never overlap: a byte starts at the requested time or as
 * soon as the node's previous byte has ended, whichever is later.
 *
 * Each node has a receive FIFO with UART error counters and deterministic
 * noise hooks (P4.2). Wire observers still see the settled on-wire bytes.
 */

#ifndef SFEMU_BUS_H
#define SFEMU_BUS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "rng.h"
#include "vclock.h"

/* The bus's line rate: 250 kbps. */
#define SFEMU_BUS_DEFAULT_BAUD 250000u
/* 8N1: a start bit, eight data bits and a stop bit. */
#define SFEMU_BUS_BITS_PER_BYTE 10
#define SFEMU_BUS_RX_CAPACITY 256u
#define SFEMU_BUS_NOISE_SCALE 1000000u

/* One byte as the listeners see it. */
typedef struct sfemu_bus_byte {
  /* When the start bit began and when the stop bit ended: the on-wire span. */
  vclock_time_t start;
  vclock_time_t end;
  uint8_t value;
  /* The driving node; for a collision, the lowest-numbered one involved. */
  uint32_t source;
  /* True when this byte is the corrupted result of overlapping drivers. */
  bool collision;
} sfemu_bus_byte;

typedef struct sfemu_bus_rx_byte {
  sfemu_bus_byte wire;
  bool framing_error;
} sfemu_bus_rx_byte;

typedef struct sfemu_bus_rx_stats {
  uint64_t overruns;
  uint64_t framing_errors;
} sfemu_bus_rx_stats;

/* Independent probabilities in parts per million. */
typedef struct sfemu_bus_noise {
  uint32_t drop_ppm;
  uint32_t duplicate_ppm;
  uint32_t bit_flip_ppm;
} sfemu_bus_noise;

typedef struct sfemu_bus_noise_link {
  int source;
  int receiver;
  sfemu_bus_noise noise;
  sfemu_rng rng;
} sfemu_bus_noise_link;

/* Called once per delivered byte, from sfemu_bus_advance. A listener must
 * not call back into the bus: queue its answer and send it after the advance
 * that delivered the byte. */
typedef void (*sfemu_bus_listener)(void *context, const sfemu_bus_byte *byte);

typedef struct sfemu_bus_toggle {
  vclock_time_t at;
  bool enabled;
} sfemu_bus_toggle;

typedef struct sfemu_bus_node {
  sfemu_bus_listener listener;
  void *context;
  bool hears_own;
  uint32_t rx_baud;
  sfemu_bus_rx_byte rx[SFEMU_BUS_RX_CAPACITY];
  size_t rx_head;
  size_t rx_count;
  sfemu_bus_rx_stats rx_stats;
  sfemu_rng rx_noise_rng;
  /* The earliest time this node's next byte may start. */
  vclock_time_t next_free;
  /* The history of driver-enable changes, oldest first; disabled at start. */
  sfemu_bus_toggle *toggles;
  size_t toggle_count;
  size_t toggle_capacity;
} sfemu_bus_node;

typedef struct sfemu_bus_pending {
  vclock_time_t start;
  vclock_time_t end;
  uint8_t value;
  uint32_t source;
  uint64_t sequence;
} sfemu_bus_pending;

typedef struct sfemu_bus_stats {
  /* Bytes handed to listeners (a collision group counts once). */
  uint64_t delivered;
  /* Collision groups delivered. */
  uint64_t collisions;
  /* Bytes sent while the sender's driver was off: never on the wire. */
  uint64_t undriven;
} sfemu_bus_stats;

typedef struct sfemu_bus {
  uint32_t baud;
  uint32_t noise_seed;
  sfemu_bus_noise noise;
  sfemu_bus_noise_link *noise_links;
  size_t noise_link_count;
  vclock_time_t byte_ns;
  sfemu_bus_node *nodes;
  size_t node_count;
  size_t node_capacity;
  sfemu_bus_pending *pending;
  size_t pending_count;
  size_t pending_capacity;
  uint64_t next_sequence;
  /* Everything before this time is settled history. */
  vclock_time_t settled;
  sfemu_bus_stats stats;
} sfemu_bus;

/* Start a bus at the given baud rate (SFEMU_BUS_DEFAULT_BAUD for the real
 * one). Returns 0, or -1 for a rate that does not give a whole number of
 * nanoseconds per byte. */
int sfemu_bus_init(sfemu_bus *bus, uint32_t baud);

/* Release the bus and everything attached to it. */
void sfemu_bus_free(sfemu_bus *bus);

/* Nanoseconds one byte takes on the wire (40,000 at 250 kbps). */
vclock_time_t sfemu_bus_byte_ns(const sfemu_bus *bus);

/* Attach a node: a device that can listen and, with its driver enabled,
 * talk. The listener may be NULL for a node that only transmits. Returns the
 * node's number (stable, in attach order), or -1 on allocation failure. */
int sfemu_bus_attach(sfemu_bus *bus, sfemu_bus_listener listener, void *context, bool hears_own);

/* Read the oldest received byte. Returns 1 for a byte, 0 if empty, or -1
 * for an unknown node. A full ring drops the incoming byte. */
int sfemu_bus_receive(sfemu_bus *bus, int node, sfemu_bus_rx_byte *byte);
int sfemu_bus_get_rx_stats(const sfemu_bus *bus, int node, sfemu_bus_rx_stats *stats);

/* Change the receiver baud. A mismatch produces garbage and a framing error. */
int sfemu_bus_set_rx_baud(sfemu_bus *bus, int node, uint32_t baud);

/* Set global RX noise and reseed all RX noise streams. Link settings
 * override global rates for that directed source/receiver pair. A NULL link
 * setting removes the override. Rates must be within SFEMU_BUS_NOISE_SCALE. */
int sfemu_bus_set_noise(sfemu_bus *bus, uint32_t seed, const sfemu_bus_noise *noise);
int sfemu_bus_set_link_noise(sfemu_bus *bus, int source, int receiver,
                             const sfemu_bus_noise *noise);

/* Enable or disable a node's driver from time `at` on. Changes must come in
 * time order per node and not before the settled horizon. Returns 0, or -1
 * for an unknown node, a time that goes backward, or allocation failure. */
int sfemu_bus_set_driver(sfemu_bus *bus, int node, bool enabled, vclock_time_t at);

/* Queue one byte from `node`, starting at `start` or when the node's
 * previous byte ends. Returns 0, or -1 for an unknown node, a start before
 * the settled horizon, or allocation failure. */
int sfemu_bus_send_byte(sfemu_bus *bus, int node, uint8_t value, vclock_time_t start);

/* Queue a whole frame from `node`, re-serialised at one byte time per byte
 * starting at `start` (or when the node is free). Returns 0, or -1 as for
 * sfemu_bus_send_byte; on failure nothing of the frame is queued. */
int sfemu_bus_send_frame(sfemu_bus *bus, int node, const uint8_t *bytes, size_t length,
                         vclock_time_t start);

/* Queue a whole frame that the source reports at its completion time `end`:
 * the frame is placed so it ends at `end`, or as soon after as the node's
 * previous bytes allow. Delivered bytes carry the actual placement in their
 * timestamps. Returns 0, or -1 when the requested frame would have to start
 * before the settled horizon or on any other failure. */
int sfemu_bus_send_frame_ending_at(sfemu_bus *bus, int node, const uint8_t *bytes, size_t length,
                                   vclock_time_t end);

/* Settle the bus up to `until`: deliver, in order, every byte (or collision
 * group) that ended by then and nothing it could still collide with is
 * pending, and move the settled horizon to `until`. A byte that overlaps
 * another that has not finished yet waits for a later advance. Returns the
 * number of bytes delivered. An `until` before the horizon does nothing. */
size_t sfemu_bus_advance(sfemu_bus *bus, vclock_time_t until);

#endif /* SFEMU_BUS_H */
