#define _POSIX_C_SOURCE 200809L

#include "world.h"

#include <stdlib.h>
#include <string.h>

void sfemu_world_init(sfemu_world *world, sfemu_bus *bus, sfemu_enum_chain *chain,
                      const sfemu_world_options *options) {
  *world = (sfemu_world){.bus = bus, .chain = chain};
  if (options != NULL)
    world->options = *options;
  if (world->options.active_window_ns <= 0)
    world->options.active_window_ns = sfemu_bus_byte_ns(bus);
  if (world->options.idle_window_ns <= 0)
    world->options.idle_window_ns = SFEMU_WORLD_DEFAULT_IDLE_WINDOW_NS;
  if (world->options.idle_window_ns < world->options.active_window_ns)
    world->options.idle_window_ns = world->options.active_window_ns;
  if (world->options.await_timeout_ms <= 0)
    world->options.await_timeout_ms = SFEMU_WORLD_DEFAULT_AWAIT_MS;
  vclock_init(&world->clock);
  sfemu_hub_init(&world->hub, &world->clock);
}

int sfemu_world_stop(sfemu_world *world) {
  if (!world->started)
    return 0;
  world->started = false;
  return sfemu_hub_shutdown(&world->hub, 5000);
}

void sfemu_world_free(sfemu_world *world) {
  (void)sfemu_world_stop(world);
  sfemu_hub_free(&world->hub);
  free(world->nodes);
  free(world->driver_on);
  free(world->enum_level);
  world->nodes = NULL;
  world->driver_on = NULL;
  world->enum_level = NULL;
  world->module_count = world->module_capacity = 0;
}

int sfemu_world_add_module(sfemu_world *world, const char *name, const char *program,
                           char *const argv[]) {
  if (world->started)
    return -1;
  if (world->module_count == world->module_capacity) {
    size_t capacity = world->module_capacity == 0 ? 8 : world->module_capacity * 2;
    int *nodes = realloc(world->nodes, capacity * sizeof(*nodes));
    if (nodes == NULL)
      return -1;
    world->nodes = nodes;
    bool *drivers = realloc(world->driver_on, capacity * sizeof(*drivers));
    if (drivers == NULL)
      return -1;
    world->driver_on = drivers;
    bool *levels = realloc(world->enum_level, capacity * sizeof(*levels));
    if (levels == NULL)
      return -1;
    world->enum_level = levels;
    world->module_capacity = capacity;
  }
  int node = sfemu_bus_attach(world->bus, NULL, NULL, false);
  if (node < 0)
    return -1;
  int index = sfemu_hub_add_program(&world->hub, name, program, argv);
  if (index < 0 || (size_t)index != world->module_count)
    return -1;
  world->nodes[index] = node;
  world->driver_on[index] = false;
  world->enum_level[index] = false;
  world->module_count++;
  return index;
}

/* ---- module inputs ---- */

static vclock_time_t boot_of(const sfemu_world *world, size_t index) {
  return world->hub.clients[index].boot;
}

/* Send one input stamped with a global time (never before the module's boot). */
static int send_input(sfemu_world *world, size_t index, vclock_time_t at, uint8_t kind,
                      uint8_t value, uint8_t flags) {
  vclock_time_t local = at - boot_of(world, index);
  if (local < 0)
    local = 0;
  const sfemu_record record = {kind, value, flags};
  return sfemu_hub_send_input(&world->hub, index, local, &record);
}

/* Send the ENUM_IN level of every module whose input differs from what it was
 * last told, stamped `at`. */
static void refresh_enum_inputs(sfemu_world *world, vclock_time_t at) {
  for (size_t i = 0; i < world->module_count; i++) {
    bool level = sfemu_enum_input(world->chain, i);
    if (level == world->enum_level[i])
      continue;
    world->enum_level[i] = level;
    if (send_input(world, i, at, SFEMU_INPUT_ENUM_IN, level ? 1 : 0, 0) != 0)
      world->failed = true;
  }
}

void sfemu_world_head_changed(sfemu_world *world, vclock_time_t at) {
  if (at <= world->now) {
    refresh_enum_inputs(world, world->now);
    return;
  }
  /* The change lies ahead of the world: the next window ends there, and the
   * inputs follow the chain once the world has reached it. Two changes before
   * that coalesce into the level the chain holds. */
  if (!world->head_pending) {
    world->head_pending = true;
    world->head_at = at;
  }
}

/* ---- reports ---- */

/* Apply one module report to the bus model. */
static void apply_event(sfemu_world *world, const sfemu_event *event) {
  sfemu_record record;
  if (event->type != SFEMU_MSG_EVENT ||
      sfemu_proto_decode_record(event->payload, event->size, &record) != 0) {
    world->stats.rejected_events++;
    return;
  }
  const size_t index = event->source;
  if (index >= world->module_count) {
    world->stats.rejected_events++;
    return;
  }
  const int node = world->nodes[index];
  switch (record.kind) {
  case SFEMU_REPORT_BUS_DRIVER: {
    world->stats.driver_events++;
    const bool on = record.value != 0;
    if (sfemu_bus_set_driver(world->bus, node, on, event->at) != 0) {
      world->stats.rejected_events++;
      return;
    }
    if (on != world->driver_on[index]) {
      world->driver_on[index] = on;
      if (on)
        world->drivers_on++;
      else
        world->drivers_on--;
    }
    break;
  }
  case SFEMU_REPORT_BUS_BYTE:
    world->stats.byte_events++;
    if (sfemu_bus_send_byte(world->bus, node, record.value, event->at) != 0)
      world->stats.rejected_events++;
    break;
  case SFEMU_REPORT_ENUM_OUT:
    world->stats.enum_events++;
    if (sfemu_enum_set_output(world->chain, index, record.value != 0) != 0)
      world->stats.rejected_events++;
    else
      refresh_enum_inputs(world, event->at);
    break;
  case SFEMU_REPORT_LED:
    world->stats.led_events++;
    break;
  default:
    world->stats.rejected_events++;
    break;
  }
}

/* ---- the lockstep round ---- */

bool sfemu_world_active(const sfemu_world *world) {
  return world->drivers_on > 0 || world->bus->pending_count > 0;
}

/* How far the next window may reach: the width the bus's state allows, cut at
 * the first moment something changes for the receivers. */
static vclock_time_t choose_limit(const sfemu_world *world, vclock_time_t target) {
  const sfemu_bus *bus = world->bus;
  vclock_time_t width =
      world->drivers_on > 0 ? world->options.active_window_ns : world->options.idle_window_ns;
  vclock_time_t limit = target;
  for (size_t i = 0; i < bus->pending_count; i++) {
    const sfemu_bus_pending *byte = &bus->pending[i];
    if (byte->start <= world->now) {
      /* In flight: the bus is busy, and the byte is heard at its end. */
      width = world->options.active_window_ns;
    } else if (byte->start < limit) {
      /* Traffic begins here: the window before it is quiet. */
      limit = byte->start;
    }
    if (byte->end > world->now && byte->end < limit)
      limit = byte->end;
  }
  if (world->head_pending && world->head_at > world->now && world->head_at < limit)
    limit = world->head_at;
  if (limit - world->now > width)
    limit = world->now + width;
  return limit;
}

/* Grant every module up to `limit`, wait, apply what they reported, settle the
 * bus and deliver what the receivers heard. */
static int run_round(sfemu_world *world, vclock_time_t limit) {
  for (size_t i = 0; i < world->module_count; i++) {
    if (sfemu_hub_send_advance(&world->hub, i, limit - boot_of(world, i)) != 0)
      return -1;
  }
  if (sfemu_hub_await_grants(&world->hub, world->options.await_timeout_ms) != 0)
    return -1;

  sfemu_event event;
  while (sfemu_hub_pop_event(&world->hub, &event) == 0) {
    apply_event(world, &event);
    free(event.payload);
  }
  sfemu_bus_advance(world->bus, limit);
  vclock_advance_to(&world->clock, limit);
  world->now = limit;

  for (size_t i = 0; i < world->module_count; i++) {
    sfemu_bus_rx_byte byte;
    while (sfemu_bus_receive(world->bus, world->nodes[i], &byte) == 1) {
      uint8_t flags = 0;
      if (byte.framing_error)
        flags |= SFEMU_INPUT_FLAG_FRAMING_ERROR;
      if (byte.wire.collision)
        flags |= SFEMU_INPUT_FLAG_COLLISION;
      if (send_input(world, i, byte.wire.end, SFEMU_INPUT_BUS_BYTE, byte.wire.value, flags) != 0)
        return -1;
      world->stats.bytes_delivered++;
    }
  }
  world->stats.rounds++;
  return 0;
}

int sfemu_world_advance(sfemu_world *world, vclock_time_t target) {
  if (world->failed || !world->started)
    return -1;
  for (;;) {
    if (world->head_pending && world->head_at <= world->now) {
      world->head_pending = false;
      refresh_enum_inputs(world, world->now);
    }
    if (world->failed)
      return -1;
    if (world->now >= target)
      return 0;
    vclock_time_t limit = choose_limit(world, target);
    if (limit < target)
      world->stats.cut_rounds++;
    if (run_round(world, limit) != 0) {
      world->failed = true;
      return -1;
    }
  }
}

int sfemu_world_start(sfemu_world *world, int timeout_ms) {
  if (world->started || world->module_count == 0 || world->chain->count < world->module_count)
    return -1;
  if (sfemu_hub_start(&world->hub) != 0)
    return -1;
  world->started = true;
  /* Each module greets once its firmware's process is up. Poll in short
   * slices so the wait is bounded by host time, never by the model. */
  for (int waited = 0;; waited += 5) {
    size_t greeted = 0;
    for (size_t i = 0; i < world->module_count; i++)
      if (world->hub.clients[i].generations >= 1)
        greeted++;
    if (greeted == world->module_count)
      break;
    if (waited >= timeout_ms || sfemu_hub_service(&world->hub, 5) < 0) {
      world->failed = true;
      return -1;
    }
    sfemu_hub_reap(&world->hub);
    for (size_t i = 0; i < world->module_count; i++) {
      if (!world->hub.clients[i].alive) {
        world->failed = true;
        return -1;
      }
    }
  }
  refresh_enum_inputs(world, 0);
  return world->failed ? -1 : 0;
}

int sfemu_world_reset_module(sfemu_world *world, size_t index, int timeout_ms) {
  if (!world->started || world->failed || index >= world->module_count)
    return -1;
  /* The fresh instance forgets the grants its predecessor owed and boots at
   * the hub's clock, which is the world's time. The module carries its
   * physical state and its ENUM_IN level through the exec itself, so the
   * levels the world has sent stay true. */
  return sfemu_hub_reset_client(&world->hub, index, timeout_ms);
}

int sfemu_world_power_cycle_module(sfemu_world *world, size_t index, vclock_time_t dark_ns,
                                   int timeout_ms) {
  if (!world->started || world->failed || index >= world->module_count)
    return -1;
  return sfemu_hub_power_cycle_client(&world->hub, index, dark_ns, timeout_ms);
}

int sfemu_world_fault_module(sfemu_world *world, size_t index, sfemu_module_fault fault) {
  if (!world->started || world->failed || index >= world->module_count)
    return -1;
  return send_input(world, index, world->now, SFEMU_INPUT_MODULE_FAULT, (uint8_t)fault, 0);
}
