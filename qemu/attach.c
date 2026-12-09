#include "attach.h"

#include <stddef.h>

void sfemu_attach_init(sfemu_attach *attach, sfemu_bus *bus, sfemu_enum_chain *chain, int node,
                       int driver_enable_pin, int enum_head_pin, sfemu_attach_inject_fn inject,
                       void *inject_context) {
  *attach = (sfemu_attach){
      .bus = bus,
      .chain = chain,
      .node = node,
      .driver_enable_pin = driver_enable_pin,
      .enum_head_pin = enum_head_pin,
      .inject = inject,
      .inject_context = inject_context,
  };
}

void sfemu_attach_set_settled(sfemu_attach *attach, sfemu_attach_settled_fn settled,
                              void *context) {
  attach->settled = settled;
  attach->settled_context = context;
}

void sfemu_attach_set_advance(sfemu_attach *attach, sfemu_attach_advance_fn advance,
                              void *context) {
  attach->advance = advance;
  attach->advance_context = context;
}

void sfemu_attach_set_head_hook(sfemu_attach *attach, sfemu_attach_head_fn head, void *context) {
  attach->head = head;
  attach->head_context = context;
}

/* Nothing may be queued before the settled horizon; a guest event that the
 * glue reports slightly early is moved up to it, and counted. */
static vclock_time_t not_before_horizon(sfemu_attach *attach, vclock_time_t time, bool count) {
  if (time < attach->bus->settled) {
    if (count)
      attach->clamped_tx++;
    return attach->bus->settled;
  }
  return time;
}

/* Apply a waiting falling edge once the bus has reached it. */
static void apply_fall(sfemu_attach *attach, vclock_time_t now) {
  if (attach->fall_pending && attach->fall_at <= now) {
    (void)sfemu_bus_set_driver(attach->bus, attach->node, false, attach->fall_at);
    attach->driver_on = false;
    attach->fall_pending = false;
  }
}

void sfemu_attach_tx(sfemu_attach *attach, uint8_t value, vclock_time_t now) {
  apply_fall(attach, now);
  vclock_time_t start = not_before_horizon(attach, now, true);
  if (sfemu_bus_send_byte(attach->bus, attach->node, value, start) == 0)
    attach->tx_bytes++;
}

void sfemu_attach_pin(sfemu_attach *attach, int pin, bool level, vclock_time_t now) {
  if (pin == attach->enum_head_pin) {
    if (attach->chain != NULL)
      sfemu_enum_set_head(attach->chain, level);
    if (attach->head != NULL)
      attach->head(attach->head_context, level, now);
    return;
  }
  if (pin != attach->driver_enable_pin)
    return;
  apply_fall(attach, now);
  if (level) {
    /* Rising before the previous frame finished: the driver never dropped. */
    attach->fall_pending = false;
    if (!attach->driver_on) {
      vclock_time_t at = not_before_horizon(attach, now, false);
      (void)sfemu_bus_set_driver(attach->bus, attach->node, true, at);
      attach->driver_on = true;
    }
    return;
  }
  if (!attach->driver_on)
    return;
  /* The guest believes its frame has left; the wire says otherwise until the
   * last queued byte ends. */
  vclock_time_t last_end = attach->bus->nodes[attach->node].next_free;
  vclock_time_t fall = last_end > now ? last_end : now;
  attach->fall_at = not_before_horizon(attach, fall, false);
  attach->fall_pending = true;
}

bool sfemu_attach_pump(sfemu_attach *attach, vclock_time_t now) {
  apply_fall(attach, now);
  if (attach->advance != NULL)
    attach->advance(attach->advance_context, now);
  else
    (void)sfemu_bus_advance(attach->bus, now);
  if (attach->settled != NULL)
    attach->settled(attach->settled_context, now);

  sfemu_bus_rx_byte byte;
  while (sfemu_bus_receive(attach->bus, attach->node, &byte) == 1) {
    if (attach->inject != NULL)
      attach->inject(attach->inject_context, byte.wire.value);
    attach->injected_bytes++;
  }
  /* Bytes still on their way, a waiting edge, or a node that will keep
   * transmitting keep the pump running; an idle bus does not. */
  return attach->bus->pending_count > 0 || attach->fall_pending;
}
