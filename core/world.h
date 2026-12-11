/* The world: the bus model, the ENUM chain and a set of native module
 * processes, advanced together in lockstep (plan phase P8.4).
 *
 * Whoever owns the clock calls sfemu_world_advance(target); in QEMU mode that
 * is a virtual-clock timer, so QEMU stays the clock authority and the module
 * processes simply run to the times it names. One call grants every module a
 * window of local time, waits for all of them to reach it, turns what they
 * reported into bus-model operations in a fixed order, settles the bus, and
 * hands each module the bytes its receiver saw as stamped INPUT messages.
 *
 * Causality and the window.
 *
 *   - A module reports only things that happen inside the window it was
 *     granted, so every report is at or after the bus's settled horizon (the
 *     end of the previous window). The bus is settled only after the reports
 *     are in, which is what lets a module answer "at or after the horizon"
 *     and never before it.
 *   - A byte becomes visible to receivers when its stop bit has ended, and
 *     the bus delivers it at the first settle that passes that time. A window
 *     therefore ends at the end of the earliest byte still in flight: the
 *     byte is delivered with the very time the receiving module's grant runs
 *     to, so it hears it at its stop bit, not later. That makes delivery
 *     exact for every byte that is already on the bus when a window starts
 *     (all of the controller's bytes, whose frames the attachment queues
 *     whole; and a module's own bytes once it has reported them).
 *   - What a window cannot make exact is an output that is born inside it: a
 *     module byte that starts and ends within one window reaches the other
 *     receivers (and the ENUM_IN of the next module in the chain) at the end
 *     of that window, late by less than the window width. While a driver is
 *     on or a byte is in flight the width is one byte time (40 us), so the
 *     lateness stays below one byte. With the bus quiet it is the idle width,
 *     and that is the bound on how late the first bytes of an answer that
 *     starts inside such a window reach whoever pumps the world (the QEMU
 *     attachment injects them into the guest's UART at the end of the window,
 *     together; the rest of the frame follows at wire pace). Those are the
 *     only approximations; nothing is reordered, and a module's own timeline
 *     does not depend on the window width at all (its physics step on a grid
 *     of its own local time).
 *   - Grants cost a round trip through every module, so the idle width is the
 *     batching knob (docs/spikes/lockstep.md): wide while nothing is in
 *     flight, narrow while the bus is busy. The default of 1 ms is 25 byte
 *     times: the modules' answer latency (500 us turnaround) is of that order,
 *     and a quiet-bus round trip costs about a tenth of a millisecond of host
 *     time with three modules (qemu/README.md has the measured trade-off).
 *
 * Determinism: the same arguments, the same seeds and the same calls give the
 * same run. Modules are granted identical windows; their reports are applied
 * in the hub's (time, module index, sequence) order; bus bytes are handed to
 * modules in node order.
 *
 * POSIX only (it spawns processes through the hub).
 */
#ifndef SFEMU_WORLD_H
#define SFEMU_WORLD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "bus.h"
#include "enum-chain.h"
#include "hub.h"
#include "vclock.h"

typedef struct sfemu_world_options {
  /* Window while a driver is on or a byte is in flight; 0 = one byte time. */
  vclock_time_t active_window_ns;
  /* Widest window while the bus is quiet; 0 = the default (1 ms). */
  vclock_time_t idle_window_ns;
  /* Host time to wait for the modules to reach a grant; 0 = 30 s. */
  int await_timeout_ms;
} sfemu_world_options;

#define SFEMU_WORLD_DEFAULT_IDLE_WINDOW_NS 1000000
#define SFEMU_WORLD_DEFAULT_AWAIT_MS 30000

typedef struct sfemu_world_stats {
  /* Lockstep rounds (one grant to every module), and how many were cut short
   * at a byte end or the start of traffic. */
  uint64_t rounds;
  uint64_t cut_rounds;
  /* Module reports applied, by kind, and reports the bus refused. */
  uint64_t driver_events;
  uint64_t byte_events;
  uint64_t enum_events;
  uint64_t led_events;
  uint64_t rejected_events;
  /* Bytes delivered to module receivers. */
  uint64_t bytes_delivered;
} sfemu_world_stats;

typedef struct sfemu_world {
  vclock_t clock;
  sfemu_hub hub;
  sfemu_bus *bus;
  sfemu_enum_chain *chain;
  sfemu_world_options options;
  /* Per module, in registration order (also the ENUM chain index). */
  int *nodes;
  bool *driver_on;
  bool *enum_level;
  size_t module_count;
  size_t module_capacity;
  size_t drivers_on;
  /* A head change that lies ahead of the world, applied when it gets there. */
  bool head_pending;
  vclock_time_t head_at;
  /* The time the world has advanced to; the bus is settled up to here. */
  vclock_time_t now;
  bool started;
  bool failed;
  sfemu_world_stats stats;
} sfemu_world;

/* Start an empty world over `bus` and `chain`, neither owned by the world.
 * `options` may be NULL for the defaults. */
void sfemu_world_init(sfemu_world *world, sfemu_bus *bus, sfemu_enum_chain *chain,
                      const sfemu_world_options *options);

/* Release everything the world owns; shuts the modules down first if they are
 * still running. */
void sfemu_world_free(sfemu_world *world);

/* Register one module process: its executable path and NULL-terminated argv
 * (copied), and a diagnostic name. The world attaches a bus node of its own
 * for the module (a transmitter that hears every other node), and the chain
 * entry with the module's index is its ENUM position. Returns the module
 * index, or -1 on failure. Call before sfemu_world_start. */
int sfemu_world_add_module(sfemu_world *world, const char *name, const char *program,
                           char *const argv[]);

/* Spawn every module and wait (up to timeout_ms of host time) for each to
 * announce itself. The chain must have an entry for every module. Returns 0,
 * or -1 on failure (the world is then unusable and may be freed). */
int sfemu_world_start(sfemu_world *world, int timeout_ms);

/* Advance the world to `target` (a no-op when it is not ahead). Returns 0, or
 * -1 once a module has failed to answer a grant (the world is then failed and
 * every later call returns -1 at once). */
int sfemu_world_advance(sfemu_world *world, vclock_time_t target);

/* The chain's head level has just changed (the caller has already set it in
 * the chain) at `at`, which must not be before the world's time. The
 * modules' ENUM_IN inputs follow it, stamped `at`. */
void sfemu_world_head_changed(sfemu_world *world, vclock_time_t at);

/* True while a module driver is on or a byte is in flight: the next advance
 * uses the narrow window. */
bool sfemu_world_active(const sfemu_world *world);

/* Reset module `index` by re-exec, as the microcontroller's reset would; its
 * physical state carries over. Returns 0, or -1 on timeout or error. */
int sfemu_world_reset_module(sfemu_world *world, size_t index, int timeout_ms);

/* Cut module `index`'s power for dark_ns and restore it: the chip resets, its
 * outputs release (the motor coasts, the bus driver and ENUM_OUT go low), and
 * the supply stays down for dark_ns of virtual time, during which the module
 * hears nothing and answers nothing. Physical state carries over, so a drum
 * that was turning keeps turning on its momentum. A dark_ns of 0 is a plain
 * reset. Returns 0, or -1 on timeout or error. */
int sfemu_world_power_cycle_module(sfemu_world *world, size_t index, vclock_time_t dark_ns,
                                   int timeout_ms);
/* Apply a physical fault at the world's current settled time. */
int sfemu_world_fault_module(sfemu_world *world, size_t index, sfemu_module_fault fault);

/* Send every module SHUTDOWN, wait for the processes to exit, kill and reap
 * stragglers. Idempotent. Returns 0 when every module exited cleanly. */
int sfemu_world_stop(sfemu_world *world);

#endif /* SFEMU_WORLD_H */
