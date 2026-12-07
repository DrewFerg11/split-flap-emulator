/* The RS-485 bus: see bus.h for the model. */

#include "bus.h"

#include <stdlib.h>
#include <string.h>

#define SFEMU_NS_PER_SECOND 1000000000LL

int sfemu_bus_init(sfemu_bus *bus, uint32_t baud) {
  memset(bus, 0, sizeof(*bus));
  if (baud == 0) {
    return -1;
  }
  /* The byte time must be a whole number of nanoseconds, or the on-wire
   * timestamps would drift from the rate they claim. */
  const int64_t bits_ns = (int64_t)SFEMU_BUS_BITS_PER_BYTE * SFEMU_NS_PER_SECOND;
  if (bits_ns % (int64_t)baud != 0) {
    return -1;
  }
  bus->baud = baud;
  bus->byte_ns = bits_ns / (int64_t)baud;
  if (bus->byte_ns < 1) {
    return -1;
  }
  return 0;
}

void sfemu_bus_free(sfemu_bus *bus) {
  for (size_t i = 0; i < bus->node_count; i++) {
    free(bus->nodes[i].toggles);
  }
  free(bus->nodes);
  free(bus->pending);
  free(bus->noise_links);
  memset(bus, 0, sizeof(*bus));
}

vclock_time_t sfemu_bus_byte_ns(const sfemu_bus *bus) { return bus->byte_ns; }

static void seed_receiver(sfemu_bus_node *node, uint32_t seed, uint32_t receiver) {
  sfemu_rng_init(&node->rx_noise_rng,
                 sfemu_rng_seed_for(seed, receiver, SFEMU_RNG_PURPOSE_BUS_NOISE));
}

static void seed_link(sfemu_bus_noise_link *link, uint32_t seed) {
  uint32_t source_seed =
      sfemu_rng_seed_for(seed, (uint32_t)link->source, SFEMU_RNG_PURPOSE_BUS_LINK_NOISE);
  sfemu_rng_init(&link->rng, sfemu_rng_seed_for(source_seed, (uint32_t)link->receiver,
                                                SFEMU_RNG_PURPOSE_BUS_LINK_NOISE));
}

int sfemu_bus_attach(sfemu_bus *bus, sfemu_bus_listener listener, void *context, bool hears_own) {
  if (bus->node_count == bus->node_capacity) {
    size_t capacity = bus->node_capacity ? bus->node_capacity * 2 : 8;
    sfemu_bus_node *nodes = realloc(bus->nodes, capacity * sizeof(*nodes));
    if (nodes == NULL) {
      return -1;
    }
    bus->nodes = nodes;
    bus->node_capacity = capacity;
  }
  sfemu_bus_node *node = &bus->nodes[bus->node_count];
  memset(node, 0, sizeof(*node));
  node->listener = listener;
  node->context = context;
  node->hears_own = hears_own;
  node->rx_baud = bus->baud;
  seed_receiver(node, bus->noise_seed, (uint32_t)bus->node_count);
  return (int)bus->node_count++;
}

static sfemu_bus_node *node_at(sfemu_bus *bus, int index) {
  if (index < 0 || (size_t)index >= bus->node_count) {
    return NULL;
  }
  return &bus->nodes[index];
}

int sfemu_bus_receive(sfemu_bus *bus, int node_index, sfemu_bus_rx_byte *byte) {
  sfemu_bus_node *node = node_at(bus, node_index);
  if (node == NULL) {
    return -1;
  }
  if (node->rx_count == 0) {
    return 0;
  }
  *byte = node->rx[node->rx_head];
  node->rx_head = (node->rx_head + 1) % SFEMU_BUS_RX_CAPACITY;
  node->rx_count--;
  return 1;
}

int sfemu_bus_get_rx_stats(const sfemu_bus *bus, int node_index, sfemu_bus_rx_stats *stats) {
  if (node_index < 0 || (size_t)node_index >= bus->node_count) {
    return -1;
  }
  *stats = bus->nodes[node_index].rx_stats;
  return 0;
}

int sfemu_bus_set_rx_baud(sfemu_bus *bus, int node_index, uint32_t baud) {
  sfemu_bus_node *node = node_at(bus, node_index);
  if (node == NULL || baud == 0) {
    return -1;
  }
  node->rx_baud = baud;
  return 0;
}

static bool noise_valid(const sfemu_bus_noise *noise) {
  return noise->drop_ppm <= SFEMU_BUS_NOISE_SCALE &&
         noise->duplicate_ppm <= SFEMU_BUS_NOISE_SCALE &&
         noise->bit_flip_ppm <= SFEMU_BUS_NOISE_SCALE;
}

int sfemu_bus_set_noise(sfemu_bus *bus, uint32_t seed, const sfemu_bus_noise *noise) {
  if (!noise_valid(noise)) {
    return -1;
  }
  bus->noise = *noise;
  bus->noise_seed = seed;
  for (size_t i = 0; i < bus->node_count; i++) {
    seed_receiver(&bus->nodes[i], seed, (uint32_t)i);
  }
  for (size_t i = 0; i < bus->noise_link_count; i++) {
    seed_link(&bus->noise_links[i], seed);
  }
  return 0;
}

static size_t find_noise_link(const sfemu_bus *bus, uint32_t source, uint32_t receiver) {
  size_t i = 0;
  while (i < bus->noise_link_count) {
    const sfemu_bus_noise_link *link = &bus->noise_links[i];
    if ((uint32_t)link->source == source && (uint32_t)link->receiver == receiver) {
      break;
    }
    i++;
  }
  return i;
}

int sfemu_bus_set_link_noise(sfemu_bus *bus, int source, int receiver,
                             const sfemu_bus_noise *noise) {
  if (node_at(bus, source) == NULL || node_at(bus, receiver) == NULL ||
      (noise != NULL && !noise_valid(noise))) {
    return -1;
  }
  size_t i = find_noise_link(bus, (uint32_t)source, (uint32_t)receiver);
  if (noise == NULL) {
    if (i < bus->noise_link_count) {
      bus->noise_links[i] = bus->noise_links[--bus->noise_link_count];
    }
    return 0;
  }
  if (i == bus->noise_link_count) {
    sfemu_bus_noise_link *links = realloc(bus->noise_links, (i + 1) * sizeof(*links));
    if (links == NULL) {
      return -1;
    }
    bus->noise_links = links;
    bus->noise_link_count++;
  }
  sfemu_bus_noise_link *link = &bus->noise_links[i];
  *link = (sfemu_bus_noise_link){.source = source, .receiver = receiver, .noise = *noise};
  seed_link(link, bus->noise_seed);
  return 0;
}

int sfemu_bus_set_driver(sfemu_bus *bus, int node_index, bool enabled, vclock_time_t at) {
  sfemu_bus_node *node = node_at(bus, node_index);
  if (node == NULL || at < bus->settled) {
    return -1;
  }
  if (node->toggle_count > 0 && at < node->toggles[node->toggle_count - 1].at) {
    return -1;
  }
  if (node->toggle_count == node->toggle_capacity) {
    size_t capacity = node->toggle_capacity ? node->toggle_capacity * 2 : 8;
    sfemu_bus_toggle *toggles = realloc(node->toggles, capacity * sizeof(*toggles));
    if (toggles == NULL) {
      return -1;
    }
    node->toggles = toggles;
    node->toggle_capacity = capacity;
  }
  node->toggles[node->toggle_count].at = at;
  node->toggles[node->toggle_count].enabled = enabled;
  node->toggle_count++;
  return 0;
}

static int pending_reserve(sfemu_bus *bus, size_t extra) {
  size_t needed = bus->pending_count + extra;
  if (needed <= bus->pending_capacity) {
    return 0;
  }
  size_t capacity = bus->pending_capacity ? bus->pending_capacity : 32;
  while (capacity < needed) {
    capacity *= 2;
  }
  sfemu_bus_pending *pending = realloc(bus->pending, capacity * sizeof(*pending));
  if (pending == NULL) {
    return -1;
  }
  bus->pending = pending;
  bus->pending_capacity = capacity;
  return 0;
}

/* Queue one byte at its already-resolved start; capacity is reserved. */
static void queue_byte(sfemu_bus *bus, int node_index, sfemu_bus_node *node, uint8_t value,
                       vclock_time_t start) {
  sfemu_bus_pending *slot = &bus->pending[bus->pending_count++];
  slot->start = start;
  slot->end = start + bus->byte_ns;
  slot->value = value;
  slot->source = (uint32_t)node_index;
  slot->sequence = bus->next_sequence++;
  node->next_free = slot->end;
}

static vclock_time_t resolve_start(const sfemu_bus_node *node, vclock_time_t start) {
  return start > node->next_free ? start : node->next_free;
}

int sfemu_bus_send_byte(sfemu_bus *bus, int node_index, uint8_t value, vclock_time_t start) {
  sfemu_bus_node *node = node_at(bus, node_index);
  if (node == NULL || start < bus->settled || pending_reserve(bus, 1) != 0) {
    return -1;
  }
  queue_byte(bus, node_index, node, value, resolve_start(node, start));
  return 0;
}

int sfemu_bus_send_frame(sfemu_bus *bus, int node_index, const uint8_t *bytes, size_t length,
                         vclock_time_t start) {
  sfemu_bus_node *node = node_at(bus, node_index);
  if (node == NULL || start < bus->settled || pending_reserve(bus, length) != 0) {
    return -1;
  }
  vclock_time_t at = resolve_start(node, start);
  for (size_t i = 0; i < length; i++) {
    queue_byte(bus, node_index, node, bytes[i], at);
    at += bus->byte_ns;
  }
  return 0;
}

int sfemu_bus_send_frame_ending_at(sfemu_bus *bus, int node_index, const uint8_t *bytes,
                                   size_t length, vclock_time_t end) {
  sfemu_bus_node *node = node_at(bus, node_index);
  if (node == NULL) {
    return -1;
  }
  vclock_time_t start = end - (vclock_time_t)length * bus->byte_ns;
  if (start < bus->settled) {
    return -1;
  }
  return sfemu_bus_send_frame(bus, node_index, bytes, length, start);
}

/* Whether the node's driver was enabled for the whole span [start, end]. */
static bool driven_throughout(const sfemu_bus_node *node, vclock_time_t start, vclock_time_t end) {
  bool enabled = false;
  size_t i = 0;
  while (i < node->toggle_count && node->toggles[i].at <= start) {
    enabled = node->toggles[i].enabled;
    i++;
  }
  if (!enabled) {
    return false;
  }
  /* A disable strictly inside the byte cuts it short. */
  for (; i < node->toggle_count && node->toggles[i].at < end; i++) {
    if (!node->toggles[i].enabled) {
      return false;
    }
  }
  return true;
}

/* A byte already cut off before the new horizon cannot rejoin the wire.
 * Keep future bytes: their drivers can still be enabled at their start. */
static void drop_undriven(sfemu_bus *bus, vclock_time_t until) {
  size_t kept = 0;
  for (size_t i = 0; i < bus->pending_count; i++) {
    const sfemu_bus_pending byte = bus->pending[i];
    const vclock_time_t checked_end = byte.end < until ? byte.end : until;
    if (byte.start < until &&
        !driven_throughout(&bus->nodes[byte.source], byte.start, checked_end)) {
      bus->stats.undriven++;
    } else {
      bus->pending[kept++] = byte;
    }
  }
  bus->pending_count = kept;
}

static int pending_order(const void *left, const void *right) {
  const sfemu_bus_pending *a = left;
  const sfemu_bus_pending *b = right;
  if (a->start != b->start) {
    return a->start < b->start ? -1 : 1;
  }
  if (a->source != b->source) {
    return a->source < b->source ? -1 : 1;
  }
  if (a->sequence != b->sequence) {
    return a->sequence < b->sequence ? -1 : 1;
  }
  return 0;
}

static bool hit(sfemu_rng *rng, uint32_t ppm) {
  return ppm != 0 && sfemu_rng_below(rng, SFEMU_BUS_NOISE_SCALE) < ppm;
}

static void push_rx(sfemu_bus_node *node, sfemu_bus_rx_byte byte) {
  if (byte.framing_error) {
    node->rx_stats.framing_errors++;
  }
  if (node->rx_count == SFEMU_BUS_RX_CAPACITY) {
    node->rx_stats.overruns++;
    return;
  }
  size_t tail = (node->rx_head + node->rx_count) % SFEMU_BUS_RX_CAPACITY;
  node->rx[tail] = byte;
  node->rx_count++;
}

static void receive_wire_byte(sfemu_bus *bus, uint32_t receiver, const sfemu_bus_byte *wire) {
  sfemu_bus_node *node = &bus->nodes[receiver];
  const sfemu_bus_noise *noise = &bus->noise;
  sfemu_rng *rng = &node->rx_noise_rng;
  size_t i = find_noise_link(bus, wire->source, receiver);
  if (i < bus->noise_link_count) {
    noise = &bus->noise_links[i].noise;
    rng = &bus->noise_links[i].rng;
  }
  if (hit(rng, noise->drop_ppm)) {
    return;
  }

  sfemu_bus_rx_byte byte = {.wire = *wire, .framing_error = node->rx_baud != bus->baud};
  if (byte.framing_error) {
    /* A repeatable garbage value. The receiver model does not sample waveforms. */
    byte.wire.value ^= UINT8_MAX;
  }
  if (hit(rng, noise->bit_flip_ppm)) {
    byte.wire.value ^= (uint8_t)(1u << sfemu_rng_below(rng, 8));
  }
  push_rx(node, byte);
  if (hit(rng, noise->duplicate_ppm)) {
    push_rx(node, byte);
  }
}

/* Hand one finished byte (or collision group) to every listener entitled to
 * hear it: a participating transmitter hears it only if it asked to. */
static void deliver(sfemu_bus *bus, const sfemu_bus_byte *byte, const sfemu_bus_pending *members,
                    size_t member_count) {
  for (size_t n = 0; n < bus->node_count; n++) {
    const sfemu_bus_node *node = &bus->nodes[n];
    bool participated = false;
    for (size_t m = 0; m < member_count; m++) {
      if (members[m].source == (uint32_t)n) {
        participated = true;
        break;
      }
    }
    if (participated && !node->hears_own) {
      continue;
    }
    receive_wire_byte(bus, (uint32_t)n, byte);
    if (node->listener != NULL) {
      node->listener(node->context, byte);
    }
  }
}

size_t sfemu_bus_advance(sfemu_bus *bus, vclock_time_t until) {
  if (until < bus->settled) {
    return 0;
  }

  drop_undriven(bus, until);

  /* Groups are cut out of the queue first and delivered afterwards, so the
   * queue is consistent while listeners run. */
  /* (qsort and memmove are undefined on a null pointer even for a length of
   * zero, and an idle bus has no queue yet.) */
  if (bus->pending_count > 1) {
    qsort(bus->pending, bus->pending_count, sizeof(*bus->pending), pending_order);
  }

  size_t delivered = 0;
  size_t consumed = 0;
  size_t i = 0;
  /* The finished groups, copied out: a listener runs after the queue is
   * compacted and the horizon has moved. */
  sfemu_bus_pending *finished = NULL;
  sfemu_bus_byte *results = NULL;
  size_t *group_sizes = NULL;
  size_t group_count = 0;
  size_t finished_count = 0;

  while (i < bus->pending_count) {
    /* A group is every byte that chains by overlap from this one. */
    size_t j = i + 1;
    vclock_time_t group_end = bus->pending[i].end;
    while (j < bus->pending_count && bus->pending[j].start < group_end) {
      if (bus->pending[j].end > group_end) {
        group_end = bus->pending[j].end;
      }
      j++;
    }
    if (group_end > until) {
      break; /* something in it may still be joined: wait for a later advance */
    }

    const size_t kept = j - i;
    /* Reserve everything before changing anything, so running out of
     * memory leaves this group (and all after it) pending, intact. */
    sfemu_bus_pending *grown = realloc(finished, (finished_count + kept) * sizeof(*finished));
    if (grown != NULL) {
      finished = grown;
    }
    sfemu_bus_byte *results_grown = realloc(results, (group_count + 1) * sizeof(*results));
    if (results_grown != NULL) {
      results = results_grown;
    }
    size_t *sizes_grown = realloc(group_sizes, (group_count + 1) * sizeof(*group_sizes));
    if (sizes_grown != NULL) {
      group_sizes = sizes_grown;
    }
    if (grown == NULL || results_grown == NULL || sizes_grown == NULL) {
      break;
    }

    /* The first member starts the group. Its end spans the overlap chain,
     * its value is the AND of the driven bytes, and its source is the
     * lowest node number among those transmitters. */
    sfemu_bus_byte *result = &results[group_count];
    *result = (sfemu_bus_byte){.start = bus->pending[i].start,
                               .end = group_end,
                               .value = bus->pending[i].value,
                               .source = bus->pending[i].source,
                               .collision = kept > 1};
    for (size_t k = i + 1; k < j; k++) {
      const sfemu_bus_pending *member = &bus->pending[k];
      if (member->source < result->source) {
        result->source = member->source;
      }
      result->value = (uint8_t)(result->value & member->value);
    }
    memcpy(finished + finished_count, bus->pending + i, kept * sizeof(*finished));
    group_sizes[group_count] = kept;
    finished_count += kept;
    group_count++;
    consumed = j;
    i = j;
  }

  /* Drop what was consumed and move the horizon before any listener runs. */
  if (consumed > 0) {
    memmove(bus->pending, bus->pending + consumed,
            (bus->pending_count - consumed) * sizeof(*bus->pending));
    bus->pending_count -= consumed;
  }
  bus->settled = until;

  size_t offset = 0;
  for (size_t g = 0; g < group_count; g++) {
    bus->stats.delivered++;
    if (results[g].collision) {
      bus->stats.collisions++;
    }
    deliver(bus, &results[g], finished + offset, group_sizes[g]);
    offset += group_sizes[g];
    delivered++;
  }

  free(finished);
  free(results);
  free(group_sizes);
  return delivered;
}
