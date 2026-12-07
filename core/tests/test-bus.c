/* RS-485 bus tests: byte timing, half duplex and driver gating, collisions,
 * whole-frame re-serialisation, and the settled-horizon rules (plan P4.1). */

#include "acutest.h"
#include "bus.h"

#include <string.h>

#define BYTE_NS 40000
#define LOG_CAPACITY 64

typedef struct {
  sfemu_bus_byte items[LOG_CAPACITY];
  size_t count;
} bus_log;

static void record(void *context, const sfemu_bus_byte *byte) {
  bus_log *log = context;
  if (log->count < LOG_CAPACITY) {
    log->items[log->count++] = *byte;
  }
}

static int logs_equal(const bus_log *a, const bus_log *b) {
  if (a->count != b->count) {
    return 0;
  }
  for (size_t i = 0; i < a->count; i++) {
    if (a->items[i].start != b->items[i].start || a->items[i].end != b->items[i].end ||
        a->items[i].value != b->items[i].value || a->items[i].source != b->items[i].source ||
        a->items[i].collision != b->items[i].collision) {
      return 0;
    }
  }
  return 1;
}

static void test_byte_time_follows_the_baud_rate(void) {
  sfemu_bus bus;
  TEST_CHECK(sfemu_bus_init(&bus, SFEMU_BUS_DEFAULT_BAUD) == 0);
  /* 8N1 is ten bit times of 4 us: 40 us per byte at 250 kbps. */
  TEST_CHECK(sfemu_bus_byte_ns(&bus) == 40000);
  sfemu_bus_free(&bus);

  TEST_CHECK(sfemu_bus_init(&bus, 125000) == 0);
  TEST_CHECK(sfemu_bus_byte_ns(&bus) == 80000);
  sfemu_bus_free(&bus);

  /* A rate that does not divide into whole nanoseconds, and zero, are
   * refused rather than drifting. */
  TEST_CHECK(sfemu_bus_init(&bus, 300000) == -1);
  TEST_CHECK(sfemu_bus_init(&bus, 0) == -1);
}

static void test_a_byte_reaches_every_listener_with_its_wire_timestamps(void) {
  sfemu_bus bus;
  sfemu_bus_init(&bus, SFEMU_BUS_DEFAULT_BAUD);
  bus_log first = {{{0}}, 0};
  bus_log second = {{{0}}, 0};
  int talker = sfemu_bus_attach(&bus, NULL, NULL, false);
  sfemu_bus_attach(&bus, record, &first, false);
  sfemu_bus_attach(&bus, record, &second, false);
  sfemu_bus_set_driver(&bus, talker, true, 0);

  TEST_CHECK(sfemu_bus_send_byte(&bus, talker, 0xA5, 1000) == 0);
  TEST_CHECK(sfemu_bus_advance(&bus, 1000 + BYTE_NS) == 1);

  TEST_CHECK(first.count == 1 && second.count == 1);
  TEST_CHECK(first.items[0].start == 1000);
  TEST_CHECK(first.items[0].end == 1000 + BYTE_NS);
  TEST_CHECK(first.items[0].value == 0xA5);
  TEST_CHECK(first.items[0].source == (uint32_t)talker);
  TEST_CHECK(!first.items[0].collision);
  TEST_CHECK(logs_equal(&first, &second));
  sfemu_bus_free(&bus);
}

static void test_a_byte_is_delivered_only_once_it_has_finished(void) {
  sfemu_bus bus;
  sfemu_bus_init(&bus, SFEMU_BUS_DEFAULT_BAUD);
  bus_log log = {{{0}}, 0};
  int talker = sfemu_bus_attach(&bus, NULL, NULL, false);
  sfemu_bus_attach(&bus, record, &log, false);
  sfemu_bus_set_driver(&bus, talker, true, 0);
  sfemu_bus_send_byte(&bus, talker, 0x11, 0);

  TEST_CHECK(sfemu_bus_advance(&bus, BYTE_NS - 1) == 0);
  TEST_CHECK(log.count == 0);
  TEST_CHECK(sfemu_bus_advance(&bus, BYTE_NS) == 1);
  TEST_CHECK(log.count == 1);
  sfemu_bus_free(&bus);
}

static void test_a_frame_is_serialised_at_one_byte_time_per_byte(void) {
  sfemu_bus bus;
  sfemu_bus_init(&bus, SFEMU_BUS_DEFAULT_BAUD);
  bus_log log = {{{0}}, 0};
  int talker = sfemu_bus_attach(&bus, NULL, NULL, false);
  sfemu_bus_attach(&bus, record, &log, false);
  sfemu_bus_set_driver(&bus, talker, true, 0);

  const uint8_t frame[4] = {0x7E, 0x01, 0x02, 0x03};
  TEST_CHECK(sfemu_bus_send_frame(&bus, talker, frame, sizeof(frame), 1000) == 0);
  TEST_CHECK(sfemu_bus_advance(&bus, 1000 + 2 * BYTE_NS + BYTE_NS / 2) == 2);
  TEST_CHECK(sfemu_bus_advance(&bus, 1000 + 4 * BYTE_NS) == 2);

  for (size_t i = 0; i < 4; i++) {
    TEST_CHECK(log.items[i].start == 1000 + (long long)i * BYTE_NS);
    TEST_CHECK(log.items[i].end == 1000 + (long long)(i + 1) * BYTE_NS);
    TEST_CHECK(log.items[i].value == frame[i]);
  }

  /* A second frame from the same node, asked for "now", queues behind the
   * first instead of overlapping it. */
  TEST_CHECK(sfemu_bus_send_frame(&bus, talker, frame, 2, 0) == -1); /* before the horizon */
  TEST_CHECK(sfemu_bus_send_frame(&bus, talker, frame, 2, 1000 + 4 * BYTE_NS) == 0);
  TEST_CHECK(sfemu_bus_advance(&bus, 1000 + 6 * BYTE_NS) == 2);
  TEST_CHECK(log.items[4].start == 1000 + 4 * BYTE_NS);
  sfemu_bus_free(&bus);
}

static void test_a_frame_handed_over_at_its_end_is_placed_to_end_there(void) {
  sfemu_bus bus;
  sfemu_bus_init(&bus, SFEMU_BUS_DEFAULT_BAUD);
  bus_log log = {{{0}}, 0};
  int talker = sfemu_bus_attach(&bus, NULL, NULL, false);
  sfemu_bus_attach(&bus, record, &log, false);
  sfemu_bus_set_driver(&bus, talker, true, 0);

  /* The source reports a three-byte frame the moment it has finished. */
  const uint8_t frame[3] = {0xAA, 0xBB, 0xCC};
  const vclock_time_t end = 400000;
  TEST_CHECK(sfemu_bus_send_frame_ending_at(&bus, talker, frame, 3, end) == 0);
  TEST_CHECK(sfemu_bus_advance(&bus, end) == 3);
  TEST_CHECK(log.items[0].start == end - 3 * BYTE_NS);
  TEST_CHECK(log.items[2].end == end);

  /* A frame that would have had to start in the settled past is refused. */
  TEST_CHECK(sfemu_bus_send_frame_ending_at(&bus, talker, frame, 3, end + BYTE_NS) == -1);

  /* When the node is still busy the frame follows its earlier bytes. */
  TEST_CHECK(sfemu_bus_send_byte(&bus, talker, 0x01, end) == 0); /* ends end+BYTE_NS */
  TEST_CHECK(sfemu_bus_send_frame_ending_at(&bus, talker, frame, 3, end + 3 * BYTE_NS) == 0);
  TEST_CHECK(sfemu_bus_advance(&bus, end + 5 * BYTE_NS) == 4);
  TEST_CHECK(log.items[4].start == end + BYTE_NS); /* the frame, behind the byte */
  TEST_CHECK(log.items[6].end == end + 4 * BYTE_NS);
  sfemu_bus_free(&bus);
}

static void test_bytes_without_a_driver_never_reach_the_wire(void) {
  sfemu_bus bus;
  sfemu_bus_init(&bus, SFEMU_BUS_DEFAULT_BAUD);
  bus_log log = {{{0}}, 0};
  int quiet = sfemu_bus_attach(&bus, NULL, NULL, false);
  int cut_short = sfemu_bus_attach(&bus, NULL, NULL, false);
  int late = sfemu_bus_attach(&bus, NULL, NULL, false);
  int exact = sfemu_bus_attach(&bus, NULL, NULL, false);
  sfemu_bus_attach(&bus, record, &log, false);

  /* The driver is off by default: nothing is put on the pair. */
  sfemu_bus_send_byte(&bus, quiet, 0x01, 0);
  /* Disabled before the byte ends: the byte is cut short, so it is lost. */
  sfemu_bus_set_driver(&bus, cut_short, true, 0);
  sfemu_bus_set_driver(&bus, cut_short, false, BYTE_NS / 2);
  sfemu_bus_send_byte(&bus, cut_short, 0x02, 0);
  /* Enabled after the byte started: likewise lost. */
  sfemu_bus_set_driver(&bus, late, true, BYTE_NS / 4);
  sfemu_bus_send_byte(&bus, late, 0x03, 0);
  /* Enabled exactly as the byte starts: on the wire. */
  sfemu_bus_set_driver(&bus, exact, true, 0);
  sfemu_bus_send_byte(&bus, exact, 0x04, BYTE_NS * 2);

  /* The first three bytes overlap in time but none is on the wire, so no
   * collision is made of them; only the fourth is delivered. */
  sfemu_bus_advance(&bus, 4 * BYTE_NS);
  TEST_CHECK(log.count == 1);
  TEST_CHECK(log.items[0].value == 0x04);
  TEST_CHECK(bus.stats.undriven == 3);
  TEST_CHECK(bus.stats.collisions == 0);
  sfemu_bus_free(&bus);
}

static void test_undriven_byte_cannot_join_or_delay_clean_bytes(void) {
  sfemu_bus bus;
  TEST_ASSERT(sfemu_bus_init(&bus, SFEMU_BUS_DEFAULT_BAUD) == 0);
  bus_log log = {{{0}}, 0};
  int talker = sfemu_bus_attach(&bus, NULL, NULL, false);
  int quiet = sfemu_bus_attach(&bus, NULL, NULL, false);
  sfemu_bus_attach(&bus, record, &log, false);

  TEST_ASSERT(sfemu_bus_set_driver(&bus, talker, true, 0) == 0);
  const uint8_t frame[] = {1, 2};
  TEST_ASSERT(sfemu_bus_send_frame(&bus, talker, frame, sizeof(frame), 0) == 0);
  TEST_ASSERT(sfemu_bus_send_byte(&bus, quiet, 0xff, BYTE_NS / 2) == 0);

  TEST_CHECK(sfemu_bus_advance(&bus, BYTE_NS) == 1);
  TEST_CHECK(sfemu_bus_advance(&bus, 2 * BYTE_NS) == 1);
  TEST_CHECK(log.count == 2);
  TEST_CHECK(log.items[0].value == 1);
  TEST_CHECK(log.items[1].value == 2);
  TEST_CHECK(bus.stats.undriven == 1);
  TEST_CHECK(bus.stats.collisions == 0);
  sfemu_bus_free(&bus);
}

static void test_a_transmitter_hears_its_own_bytes_only_when_it_asks_to(void) {
  sfemu_bus bus;
  sfemu_bus_init(&bus, SFEMU_BUS_DEFAULT_BAUD);
  bus_log echoing = {{{0}}, 0};
  bus_log deaf = {{{0}}, 0};
  bus_log other = {{{0}}, 0};
  int a = sfemu_bus_attach(&bus, record, &echoing, true);
  int b = sfemu_bus_attach(&bus, record, &deaf, false);
  sfemu_bus_attach(&bus, record, &other, false);
  sfemu_bus_set_driver(&bus, a, true, 0);
  sfemu_bus_set_driver(&bus, b, true, 0);

  sfemu_bus_send_byte(&bus, a, 0x10, 0);
  sfemu_bus_send_byte(&bus, b, 0x20, BYTE_NS);
  sfemu_bus_advance(&bus, 2 * BYTE_NS);

  /* a hears itself (the echo) and b; b hears only a; the bystander hears
   * both. */
  TEST_CHECK(echoing.count == 2);
  TEST_CHECK(deaf.count == 1 && deaf.items[0].value == 0x10);
  TEST_CHECK(other.count == 2);
  sfemu_bus_free(&bus);
}

static void test_overlapping_drivers_corrupt_each_other(void) {
  sfemu_bus bus;
  sfemu_bus_init(&bus, SFEMU_BUS_DEFAULT_BAUD);
  bus_log bystander = {{{0}}, 0};
  bus_log first_hears = {{{0}}, 0};
  int a = sfemu_bus_attach(&bus, record, &first_hears, false);
  int b = sfemu_bus_attach(&bus, NULL, NULL, false);
  sfemu_bus_attach(&bus, record, &bystander, false);
  sfemu_bus_set_driver(&bus, a, true, 0);
  sfemu_bus_set_driver(&bus, b, true, 0);

  /* b starts half a byte after a: the two bytes overlap. */
  sfemu_bus_send_byte(&bus, a, 0xF0, 0);
  sfemu_bus_send_byte(&bus, b, 0x3C, BYTE_NS / 2);
  sfemu_bus_advance(&bus, 2 * BYTE_NS);

  /* One corrupted byte spanning both: the AND (a driven-low bit wins). */
  TEST_CHECK(bystander.count == 1);
  TEST_CHECK(bystander.items[0].collision);
  TEST_CHECK(bystander.items[0].value == (0xF0 & 0x3C));
  TEST_CHECK(bystander.items[0].start == 0);
  TEST_CHECK(bystander.items[0].end == BYTE_NS / 2 + BYTE_NS);
  TEST_CHECK(bystander.items[0].source == (uint32_t)a);
  TEST_CHECK(bus.stats.collisions == 1);
  /* a took part and did not ask to hear itself, so it gets nothing. */
  TEST_CHECK(first_hears.count == 0);
  sfemu_bus_free(&bus);
}

static void test_touching_bytes_do_not_collide_but_chained_overlaps_do(void) {
  sfemu_bus bus;
  sfemu_bus_init(&bus, SFEMU_BUS_DEFAULT_BAUD);
  bus_log log = {{{0}}, 0};
  int a = sfemu_bus_attach(&bus, NULL, NULL, false);
  int b = sfemu_bus_attach(&bus, NULL, NULL, false);
  int c = sfemu_bus_attach(&bus, NULL, NULL, false);
  sfemu_bus_attach(&bus, record, &log, false);
  sfemu_bus_set_driver(&bus, a, true, 0);
  sfemu_bus_set_driver(&bus, b, true, 0);
  sfemu_bus_set_driver(&bus, c, true, 0);

  /* One ends exactly as the next starts: two clean bytes. */
  sfemu_bus_send_byte(&bus, a, 0x01, 0);
  sfemu_bus_send_byte(&bus, b, 0x02, BYTE_NS);
  sfemu_bus_advance(&bus, 2 * BYTE_NS);
  TEST_CHECK(log.count == 2);
  TEST_CHECK(!log.items[0].collision && !log.items[1].collision);

  /* a overlaps b, and b overlaps c, though a and c never meet: one group. */
  log.count = 0;
  const vclock_time_t base = 10 * BYTE_NS;
  sfemu_bus_send_byte(&bus, a, 0xFF, base);
  sfemu_bus_send_byte(&bus, b, 0x0F, base + BYTE_NS - 100);
  sfemu_bus_send_byte(&bus, c, 0x3F, base + 2 * BYTE_NS - 200);
  sfemu_bus_advance(&bus, base + 4 * BYTE_NS);
  TEST_CHECK(log.count == 1);
  TEST_CHECK(log.items[0].collision);
  TEST_CHECK(log.items[0].value == (0xFF & 0x0F & 0x3F));
  TEST_CHECK(log.items[0].end == base + 3 * BYTE_NS - 200);
  sfemu_bus_free(&bus);
}

static void test_a_group_waits_until_everything_it_could_join_has_finished(void) {
  sfemu_bus bus;
  sfemu_bus_init(&bus, SFEMU_BUS_DEFAULT_BAUD);
  bus_log log = {{{0}}, 0};
  int a = sfemu_bus_attach(&bus, NULL, NULL, false);
  int b = sfemu_bus_attach(&bus, NULL, NULL, false);
  sfemu_bus_attach(&bus, record, &log, false);
  sfemu_bus_set_driver(&bus, a, true, 0);
  sfemu_bus_set_driver(&bus, b, true, 0);

  sfemu_bus_send_byte(&bus, a, 0xF0, 0);
  sfemu_bus_send_byte(&bus, b, 0x3C, 30000); /* overlaps a, ends at 70000 */

  /* a alone has finished by 50000, but b is still on the wire and joined it,
   * so nothing can be said yet. */
  TEST_CHECK(sfemu_bus_advance(&bus, 50000) == 0);
  TEST_CHECK(log.count == 0);
  TEST_CHECK(sfemu_bus_advance(&bus, 70000) == 1);
  TEST_CHECK(log.items[0].collision);
  sfemu_bus_free(&bus);
}

static void test_history_before_the_horizon_cannot_be_rewritten(void) {
  sfemu_bus bus;
  sfemu_bus_init(&bus, SFEMU_BUS_DEFAULT_BAUD);
  int a = sfemu_bus_attach(&bus, NULL, NULL, false);
  sfemu_bus_set_driver(&bus, a, true, 0);
  sfemu_bus_advance(&bus, 100000);

  TEST_CHECK(sfemu_bus_send_byte(&bus, a, 0x01, 50000) == -1);
  TEST_CHECK(sfemu_bus_set_driver(&bus, a, false, 50000) == -1);
  TEST_CHECK(sfemu_bus_send_byte(&bus, a, 0x01, 100000) == 0);
  /* Driver changes must also come in time order. */
  TEST_CHECK(sfemu_bus_set_driver(&bus, a, false, 150000) == 0);
  TEST_CHECK(sfemu_bus_set_driver(&bus, a, true, 120000) == -1);
  /* An unknown node, and an advance into the past, are harmless. */
  TEST_CHECK(sfemu_bus_send_byte(&bus, 7, 0x01, 200000) == -1);
  TEST_CHECK(sfemu_bus_advance(&bus, 1000) == 0);
  sfemu_bus_free(&bus);
}

/* One scripted exchange with a collision, a dropped byte and a frame, run
 * twice: the delivered logs are identical. */
static void scripted_run(bus_log *out) {
  sfemu_bus bus;
  sfemu_bus_init(&bus, SFEMU_BUS_DEFAULT_BAUD);
  int a = sfemu_bus_attach(&bus, NULL, NULL, false);
  int b = sfemu_bus_attach(&bus, NULL, NULL, false);
  int c = sfemu_bus_attach(&bus, NULL, NULL, false);
  sfemu_bus_attach(&bus, record, out, false);
  sfemu_bus_set_driver(&bus, a, true, 0);
  sfemu_bus_set_driver(&bus, b, true, 0);

  const uint8_t frame[5] = {1, 2, 3, 4, 5};
  sfemu_bus_send_frame(&bus, a, frame, sizeof(frame), 0);
  sfemu_bus_send_byte(&bus, b, 0x55, 3 * BYTE_NS + 1000); /* collides with a's 4th byte */
  sfemu_bus_send_byte(&bus, c, 0x66, 0);                  /* c has no driver: lost */
  sfemu_bus_advance(&bus, 10 * BYTE_NS);
  sfemu_bus_free(&bus);
}

static void test_a_scripted_exchange_replays_identically(void) {
  bus_log first = {{{0}}, 0};
  bus_log second = {{{0}}, 0};
  scripted_run(&first);
  scripted_run(&second);
  TEST_CHECK(first.count > 0);
  TEST_CHECK(logs_equal(&first, &second));
}

static void test_receive_ring_overflows_and_wraps(void) {
  sfemu_bus bus;
  TEST_ASSERT(sfemu_bus_init(&bus, SFEMU_BUS_DEFAULT_BAUD) == 0);
  int source = sfemu_bus_attach(&bus, NULL, NULL, false);
  int receiver = sfemu_bus_attach(&bus, NULL, NULL, false);
  TEST_ASSERT(sfemu_bus_set_driver(&bus, source, true, 0) == 0);
  uint8_t frame[SFEMU_BUS_RX_CAPACITY + 1];
  for (size_t i = 0; i < sizeof(frame); i++) {
    frame[i] = (uint8_t)i;
  }
  TEST_ASSERT(sfemu_bus_send_frame(&bus, source, frame, sizeof(frame), 0) == 0);
  vclock_time_t end = (vclock_time_t)sizeof(frame) * BYTE_NS;
  TEST_CHECK(sfemu_bus_advance(&bus, end) == sizeof(frame));

  sfemu_bus_rx_stats stats;
  TEST_ASSERT(sfemu_bus_get_rx_stats(&bus, receiver, &stats) == 0);
  TEST_CHECK(stats.overruns == 1);
  TEST_CHECK(stats.framing_errors == 0);
  sfemu_bus_rx_byte byte;
  TEST_ASSERT(sfemu_bus_receive(&bus, receiver, &byte) == 1);
  TEST_CHECK(byte.wire.start == 0);
  TEST_CHECK(byte.wire.value == 0);

  TEST_ASSERT(sfemu_bus_send_byte(&bus, source, 0x42, end) == 0);
  TEST_CHECK(sfemu_bus_advance(&bus, end + BYTE_NS) == 1);
  for (size_t i = 1; i < SFEMU_BUS_RX_CAPACITY; i++) {
    TEST_ASSERT(sfemu_bus_receive(&bus, receiver, &byte) == 1);
    TEST_CHECK(byte.wire.value == (uint8_t)i);
  }
  TEST_ASSERT(sfemu_bus_receive(&bus, receiver, &byte) == 1);
  TEST_CHECK(byte.wire.start == end);
  TEST_CHECK(byte.wire.value == 0x42);
  TEST_CHECK(sfemu_bus_receive(&bus, receiver, &byte) == 0);
  TEST_CHECK(sfemu_bus_receive(&bus, source, &byte) == 0);
  sfemu_bus_free(&bus);
}

static void test_wrong_baud_is_a_receive_error(void) {
  sfemu_bus bus;
  TEST_ASSERT(sfemu_bus_init(&bus, SFEMU_BUS_DEFAULT_BAUD) == 0);
  int source = sfemu_bus_attach(&bus, NULL, NULL, false);
  int receiver = sfemu_bus_attach(&bus, NULL, NULL, false);
  TEST_ASSERT(sfemu_bus_set_driver(&bus, source, true, 0) == 0);
  TEST_ASSERT(sfemu_bus_set_rx_baud(&bus, receiver, 115200) == 0);
  TEST_ASSERT(sfemu_bus_send_byte(&bus, source, 0x55, 0) == 0);
  TEST_CHECK(sfemu_bus_advance(&bus, BYTE_NS) == 1);
  TEST_ASSERT(sfemu_bus_set_rx_baud(&bus, receiver, SFEMU_BUS_DEFAULT_BAUD) == 0);
  TEST_ASSERT(sfemu_bus_send_byte(&bus, source, 0x55, BYTE_NS) == 0);
  TEST_CHECK(sfemu_bus_advance(&bus, 2 * BYTE_NS) == 1);

  sfemu_bus_rx_byte byte;
  TEST_ASSERT(sfemu_bus_receive(&bus, receiver, &byte) == 1);
  TEST_CHECK(byte.framing_error);
  TEST_CHECK(byte.wire.value != 0x55);
  TEST_ASSERT(sfemu_bus_receive(&bus, receiver, &byte) == 1);
  TEST_CHECK(!byte.framing_error);
  TEST_CHECK(byte.wire.value == 0x55);
  sfemu_bus_rx_stats stats;
  TEST_ASSERT(sfemu_bus_get_rx_stats(&bus, receiver, &stats) == 0);
  TEST_CHECK(stats.framing_errors == 1);
  sfemu_bus_free(&bus);
}

static void test_noise_can_override_a_directed_link(void) {
  sfemu_bus bus;
  TEST_ASSERT(sfemu_bus_init(&bus, SFEMU_BUS_DEFAULT_BAUD) == 0);
  int source = sfemu_bus_attach(&bus, NULL, NULL, false);
  int other = sfemu_bus_attach(&bus, NULL, NULL, false);
  int receiver = sfemu_bus_attach(&bus, NULL, NULL, false);
  bus_log observer = {{{0}}, 0};
  int bystander = sfemu_bus_attach(&bus, record, &observer, false);
  TEST_ASSERT(sfemu_bus_set_driver(&bus, source, true, 0) == 0);
  TEST_ASSERT(sfemu_bus_set_driver(&bus, other, true, 0) == 0);
  const sfemu_bus_noise drop = {.drop_ppm = SFEMU_BUS_NOISE_SCALE};
  const sfemu_bus_noise alter = {.duplicate_ppm = SFEMU_BUS_NOISE_SCALE,
                                 .bit_flip_ppm = SFEMU_BUS_NOISE_SCALE};
  TEST_ASSERT(sfemu_bus_set_noise(&bus, 23, &drop) == 0);
  TEST_ASSERT(sfemu_bus_set_link_noise(&bus, source, receiver, &alter) == 0);
  TEST_ASSERT(sfemu_bus_send_byte(&bus, source, 0, 0) == 0);
  TEST_ASSERT(sfemu_bus_send_byte(&bus, other, 0, BYTE_NS) == 0);
  TEST_CHECK(sfemu_bus_advance(&bus, 2 * BYTE_NS) == 2);

  sfemu_bus_rx_byte first;
  sfemu_bus_rx_byte second;
  TEST_ASSERT(sfemu_bus_receive(&bus, receiver, &first) == 1);
  TEST_ASSERT(sfemu_bus_receive(&bus, receiver, &second) == 1);
  TEST_CHECK(first.wire.value != 0);
  TEST_CHECK((first.wire.value & (first.wire.value - 1)) == 0);
  TEST_CHECK(second.wire.value == first.wire.value);
  TEST_CHECK(second.wire.start == first.wire.start);
  TEST_CHECK(sfemu_bus_receive(&bus, receiver, &second) == 0);
  TEST_CHECK(sfemu_bus_receive(&bus, bystander, &second) == 0);
  TEST_CHECK(observer.count == 2);
  TEST_CHECK(observer.items[0].value == 0);

  TEST_ASSERT(sfemu_bus_set_link_noise(&bus, source, receiver, NULL) == 0);
  TEST_ASSERT(sfemu_bus_send_byte(&bus, source, 0, 2 * BYTE_NS) == 0);
  TEST_CHECK(sfemu_bus_advance(&bus, 3 * BYTE_NS) == 1);
  TEST_CHECK(sfemu_bus_receive(&bus, receiver, &second) == 0);
  sfemu_bus_free(&bus);
}

static void collect_noise(uint32_t seed, int trace[64]) {
  sfemu_bus bus;
  TEST_ASSERT(sfemu_bus_init(&bus, SFEMU_BUS_DEFAULT_BAUD) == 0);
  int source = sfemu_bus_attach(&bus, NULL, NULL, false);
  int receiver = sfemu_bus_attach(&bus, NULL, NULL, false);
  TEST_ASSERT(sfemu_bus_set_driver(&bus, source, true, 0) == 0);
  const sfemu_bus_noise noise = {.drop_ppm = 400000, .bit_flip_ppm = 600000};
  TEST_ASSERT(sfemu_bus_set_noise(&bus, seed, &noise) == 0);
  for (int i = 0; i < 64; i++) {
    TEST_ASSERT(sfemu_bus_send_byte(&bus, source, 0, i * BYTE_NS) == 0);
    TEST_CHECK(sfemu_bus_advance(&bus, (i + 1) * BYTE_NS) == 1);
    sfemu_bus_rx_byte byte;
    trace[i] = sfemu_bus_receive(&bus, receiver, &byte) == 1 ? byte.wire.value : -1;
  }
  sfemu_bus_free(&bus);
}

static void test_noise_replays_from_the_seed(void) {
  int first[64] = {0};
  int replay[64] = {0};
  int other[64] = {0};
  collect_noise(31, first);
  collect_noise(31, replay);
  collect_noise(32, other);
  bool differs = false;
  for (int i = 0; i < 64; i++) {
    TEST_CHECK(first[i] == replay[i]);
    differs = differs || first[i] != other[i];
  }
  TEST_CHECK(differs);
}

TEST_LIST = {
    {"receive ring overflows and wraps", test_receive_ring_overflows_and_wraps},
    {"wrong baud is a receive error", test_wrong_baud_is_a_receive_error},
    {"noise can override a directed link", test_noise_can_override_a_directed_link},
    {"noise replays from the seed", test_noise_replays_from_the_seed},
    {"byte time follows the baud rate", test_byte_time_follows_the_baud_rate},
    {"a byte reaches every listener with wire timestamps",
     test_a_byte_reaches_every_listener_with_its_wire_timestamps},
    {"a byte is delivered once it has finished",
     test_a_byte_is_delivered_only_once_it_has_finished},
    {"a frame is serialised at one byte time per byte",
     test_a_frame_is_serialised_at_one_byte_time_per_byte},
    {"a frame handed over at its end ends there",
     test_a_frame_handed_over_at_its_end_is_placed_to_end_there},
    {"bytes without a driver never reach the wire",
     test_bytes_without_a_driver_never_reach_the_wire},
    {"a transmitter hears itself only when asked",
     test_a_transmitter_hears_its_own_bytes_only_when_it_asks_to},
    {"overlapping drivers corrupt each other", test_overlapping_drivers_corrupt_each_other},
    {"touching bytes do not collide, chained overlaps do",
     test_touching_bytes_do_not_collide_but_chained_overlaps_do},
    {"a group waits for everything it could join",
     test_a_group_waits_until_everything_it_could_join_has_finished},
    {"undriven byte cannot join or delay clean bytes",
     test_undriven_byte_cannot_join_or_delay_clean_bytes},
    {"history before the horizon cannot be rewritten",
     test_history_before_the_horizon_cannot_be_rewritten},
    {"a scripted exchange replays identically", test_a_scripted_exchange_replays_identically},
    {NULL, NULL},
};
