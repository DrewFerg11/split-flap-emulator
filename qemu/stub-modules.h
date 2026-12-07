/* Protocol-level stand-in modules for the QEMU attachment (plan phase P8.3).
 *
 * Until the native module firmware runs against the bus (P8.4), something has
 * to answer the controller so that console commands can be seen to reach a
 * module and its replies to come back. These stand-ins speak the bus protocol
 * of the pinned firmware (shared/sfbus.h) and nothing else: they enumerate over
 * the ENUM chain, answer pings and status requests, and ignore motion
 * commands. They have no mechanics; the physical model is not behind them.
 *
 * Timing follows the module firmware: a reply starts 500 microseconds after
 * the command's last byte, and an enumeration reply waits a further
 * slot * 2000 microseconds, the slot chosen from the module's UID and the
 * command's seed.
 *
 * Each module is a bus node whose listener parses the bytes it receives with
 * the firmware's own parser and queues its reply. Replies are sent from the
 * attachment's after-settle hook, since a listener must not call back into the
 * bus.
 */
#ifndef SFEMU_STUB_MODULES_H
#define SFEMU_STUB_MODULES_H

#include <stddef.h>
#include <stdint.h>

/* The model headers are plain C; keep their linkage C when a C++ file (the
 * module implementation) includes this header. */
#ifdef __cplusplus
extern "C" {
#endif

#include "bus.h"
#include "enum-chain.h"
#include "vclock.h"

typedef struct sfemu_stub_modules sfemu_stub_modules;

/* Create `count` modules in one ENUM row on `bus`, attaching one node each.
 * `chain` must describe the same modules (one row of `count`, head wired).
 * Returns NULL on failure. */
sfemu_stub_modules *sfemu_stub_modules_create(sfemu_bus *bus, sfemu_enum_chain *chain,
                                              size_t count);
void sfemu_stub_modules_destroy(sfemu_stub_modules *modules);

/* The attachment's after-settle hook: sends every queued reply. */
void sfemu_stub_modules_settled(void *modules, vclock_time_t now);

/* The address a module holds (0 while unplaced), or 0 for an unknown index. */
uint8_t sfemu_stub_modules_address(const sfemu_stub_modules *modules, size_t index);

/* Replies sent, and replies whose start had to be moved up to the settled
 * horizon because the settle step overshot (a sign the pump ran too coarsely). */
uint64_t sfemu_stub_modules_replies(const sfemu_stub_modules *modules);
uint64_t sfemu_stub_modules_late_replies(const sfemu_stub_modules *modules);

#ifdef __cplusplus
}
#endif

#endif
