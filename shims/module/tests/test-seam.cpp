/* The module hardware seam against the model, without the firmware or the
 * hub: an in-memory link scripts the grants, and the tests call the seam the
 * way node.cpp does. Covers time and its 32-bit wrap, grant gating, input
 * delivery during blocking calls, the bus UART, the PWM mapping, the
 * encoder, the exact hall interrupt, the current sense, identity, the state
 * a reset keeps, and determinism. */

#include "acutest.h"

#include <math.h>
#include <string.h>

#include <deque>
#include <stdexcept>
#include <vector>

#include "hw.h"
#include "seam.h"
#include "usart.h"

namespace {

using sfemu_seam::Grant;
using sfemu_seam::Wake;

struct Report {
  int64_t at;
  sfemu_record record;
};

/* A link whose grants are scripted: each wait() hands out the next one, and
 * running out of script (or a terminate) is an exception the test sees. */
class FakeLink : public sfemu_seam::Link {
public:
  std::vector<Report> reports;
  std::vector<int64_t> acks;
  std::deque<Grant> script;
  /* Marks the order of acks relative to grants taken. */
  std::vector<int> events;

  void grant(int64_t deadline) { script.push_back({Wake::Advance, deadline}); }

  void report(int64_t at_ns, const sfemu_record &record) override {
    reports.push_back({at_ns, record});
  }
  void reached(int64_t deadline_ns) override {
    acks.push_back(deadline_ns);
    events.push_back(-1);
  }
  Grant wait() override {
    if (script.empty()) {
      throw std::runtime_error("no grant left");
    }
    Grant next = script.front();
    script.pop_front();
    events.push_back((int)(next.deadline / 1000));
    return next;
  }
  void terminate(Wake) override { throw std::runtime_error("terminate"); }

  /* Reports of one kind, in order. */
  std::vector<Report> of_kind(uint8_t kind) const {
    std::vector<Report> out;
    for (const Report &r : reports) {
      if (r.record.kind == kind) {
        out.push_back(r);
      }
    }
    return out;
  }
};

/* A module with no variation, so a test can compute its mechanics. */
sfemu_module_truth plain_truth() {
  sfemu_module_desc desc;
  sfemu_module_desc_defaults(&desc, SFEMU_SIZE_33MM);
  desc.variation = sfemu_variation();
  for (int i = 0; i < SFEMU_UID_BYTES; i++) {
    desc.uid[i] = (uint8_t)(0x10 + i);
  }
  sfemu_module_truth truth;
  if (sfemu_module_realize(&truth, &desc, 1, 0) != 0) {
    throw std::runtime_error("realize");
  }
  return truth;
}

const int64_t US = 1000;
const int64_t MS = 1000000;

/* Boot a module with one open-ended grant. */
void boot(FakeLink &link, int64_t step_ns = sfemu_seam::DEFAULT_PHYSICS_STEP_NS,
          int64_t deadline = INT64_MAX / 2) {
  sfemu_seam::configure(plain_truth(), &link, step_ns, nullptr);
  link.grant(deadline);
  sfemu_seam::gate();
}

void push_byte(int64_t at, uint8_t value, uint8_t flags = 0) {
  sfemu_record record = {SFEMU_INPUT_BUS_BYTE, value, flags};
  sfemu_seam::push_input(at, record);
}

void drive_forward(uint32_t duty_pct) {
  const uint32_t top = hw::pwmInit();
  hw::pwmWrite(1, top);
  hw::pwmWrite(2, top * (100 - duty_pct) / 100);
}

} /* namespace */

static void test_time_follows_blocking_calls_and_wraps_at_32_bits(void) {
  FakeLink link;
  /* A coarse grid keeps the long runs below cheap; time is what is tested. */
  boot(link, 1000 * 1000 * MS);
  TEST_CHECK(hw::micros() == 0 && hw::millis() == 0);

  hw::delayMicroseconds(1500);
  TEST_CHECK(hw::micros() == 1500);
  TEST_CHECK(hw::millis() == 1);
  TEST_CHECK(sfemu_seam::now_ns() == 1500 * US);

  /* Past 2^32 microseconds (71 minutes) and 2^32 milliseconds (49 days): both
   * counts wrap, and the firmware's subtraction still sees elapsed time. */
  const uint32_t start_us = hw::micros();
  const uint32_t start_ms = hw::millis();
  for (int i = 0; i < 1100; i++) {
    hw::delayMicroseconds(4000000000u);
  }
  const int64_t elapsed_ns = sfemu_seam::now_ns();
  TEST_CHECK(elapsed_ns > 4294967296LL * MS);
  TEST_CHECK(hw::millis() == (uint32_t)(elapsed_ns / MS));
  TEST_CHECK((uint64_t)hw::millis() < (uint64_t)(elapsed_ns / MS)); /* it did wrap */
  TEST_CHECK(hw::millis() - start_ms == (uint32_t)((elapsed_ns / MS) - 1));
  TEST_CHECK(hw::micros() - start_us == (uint32_t)((elapsed_ns / US) - 1500));
}

static void test_blocking_calls_yield_at_the_deadline(void) {
  FakeLink link;
  sfemu_seam::configure(plain_truth(), &link, sfemu_seam::DEFAULT_PHYSICS_STEP_NS, nullptr);
  link.grant(100 * US);
  link.grant(300 * US);
  sfemu_seam::gate(); /* takes the first grant */

  /* A 250 us delay crosses the first deadline: the seam acknowledges it and
   * takes the next grant before time goes on, and never passes a deadline. */
  hw::delayMicroseconds(250);
  TEST_CHECK(hw::micros() == 250);
  TEST_CHECK(link.acks.size() == 1 && link.acks[0] == 100 * US);
  TEST_CHECK(link.events.size() == 3);
  TEST_CHECK(link.events[0] == 100 && link.events[1] == -1 && link.events[2] == 300);

  /* Up to the deadline is fine; the next call crossing it needs a grant, and
   * with none scripted the exception shows the seam asked for one. */
  hw::delayMicroseconds(50);
  TEST_CHECK(hw::micros() == 300);
  TEST_CHECK(link.acks.size() == 1);
  TEST_EXCEPTION(hw::delayMicroseconds(1), std::runtime_error);
  TEST_CHECK(link.acks.size() == 2 && link.acks[1] == 300 * US);

  /* A grant at or below the deadline already held is acknowledged at once
   * and the wait goes on. */
  link.grant(300 * US);
  link.grant(500 * US);
  hw::delayMicroseconds(10);
  TEST_CHECK(link.acks.size() == 3 && link.acks[2] == 300 * US);
  TEST_CHECK(hw::micros() == 310);
}

static void test_shutdown_and_reset_end_the_wait(void) {
  FakeLink link;
  sfemu_seam::configure(plain_truth(), &link, sfemu_seam::DEFAULT_PHYSICS_STEP_NS, nullptr);
  link.script.push_back({Wake::Shutdown, 0});
  TEST_EXCEPTION(sfemu_seam::gate(), std::runtime_error);
  TEST_CHECK(link.acks.empty());
}

static void test_bus_bytes_arrive_during_a_blocking_delay(void) {
  FakeLink link;
  boot(link);
  push_byte(40 * US, 0xa5);
  push_byte(80 * US, 0x01, SFEMU_INPUT_FLAG_FRAMING_ERROR);
  push_byte(120 * US, 0x02, SFEMU_INPUT_FLAG_COLLISION);

  /* Nothing is there before a byte's stop bit ends. */
  bus_init(250000);
  hw::delayMicroseconds(39);
  TEST_CHECK(bus_read() == -1);
  hw::delayMicroseconds(1);
  TEST_CHECK(bus_read() == 0xa5);
  TEST_CHECK(bus_read() == -1);

  /* During one blocking delay the rest arrive and queue, in order, with the
   * flagged ones delivered like any other (the UART reads its register
   * whatever the error flags say). */
  hw::delayMicroseconds(500);
  TEST_CHECK(bus_read() == 0x01);
  TEST_CHECK(bus_read() == 0x02);
  TEST_CHECK(bus_read() == -1);
  TEST_CHECK(sfemu_seam::stats().rx_flagged == 2);
}

static void test_a_late_input_is_applied_at_the_next_poll(void) {
  FakeLink link;
  boot(link);
  hw::delayMicroseconds(1000);
  push_byte(10 * US, 0x77); /* stamped in the past */
  TEST_CHECK(bus_read() == 0x77);
}

static void test_receive_queue_drops_like_the_uart_ring(void) {
  FakeLink link;
  boot(link);
  for (int i = 0; i < 300; i++) {
    push_byte(0, (uint8_t)i);
  }
  int count = 0;
  int first = bus_read();
  TEST_CHECK(first == 0);
  count++;
  while (bus_read() >= 0) {
    count++;
  }
  TEST_CHECK(count == (int)sfemu_seam::RX_CAPACITY);
  TEST_CHECK(sfemu_seam::stats().rx_overflows == 300 - sfemu_seam::RX_CAPACITY);
}

static void test_enum_in_follows_the_input_and_enum_out_is_reported(void) {
  FakeLink link;
  boot(link);
  hw::enumInit();
  TEST_CHECK(!hw::enumIn());
  sfemu_record level = {SFEMU_INPUT_ENUM_IN, 1, 0};
  sfemu_seam::push_input(200 * US, level);
  hw::delayMicroseconds(199);
  TEST_CHECK(!hw::enumIn());
  hw::delayMicroseconds(1);
  TEST_CHECK(hw::enumIn());

  hw::enumOut(true);
  hw::enumOut(true);
  hw::enumOut(false);
  std::vector<Report> out = link.of_kind(SFEMU_REPORT_ENUM_OUT);
  /* The boot report, then only changes. */
  TEST_CHECK(out.size() == 3);
  TEST_CHECK(out[0].record.value == 0 && out[1].record.value == 1 && out[2].record.value == 0);
  TEST_CHECK(out[1].at == 200 * US);
}

static void test_led_reports_changes(void) {
  FakeLink link;
  boot(link);
  hw::ledInit();
  hw::ledSet(false);
  hw::delayMicroseconds(10);
  hw::ledSet(true);
  hw::ledSet(true);
  std::vector<Report> out = link.of_kind(SFEMU_REPORT_LED);
  TEST_CHECK(out.size() == 2);
  TEST_CHECK(out[0].record.value == 0 && out[1].record.value == 1 && out[1].at == 10 * US);
}

static void test_bus_write_reports_driver_and_bytes_on_the_wire_timeline(void) {
  FakeLink link;
  boot(link);
  bus_init(250000);
  hw::delayMicroseconds(7);
  const uint8_t frame[3] = {0xa5, 0x00, 0x81};
  bus_write(frame, 3);

  /* Driver on with the first start bit, one byte per 40 us, driver off after
   * the last stop bit; and the call returned only then. */
  TEST_CHECK(hw::micros() == 7 + 120);
  std::vector<Report> driver = link.of_kind(SFEMU_REPORT_BUS_DRIVER);
  std::vector<Report> bytes = link.of_kind(SFEMU_REPORT_BUS_BYTE);
  TEST_CHECK(driver.size() == 2 && bytes.size() == 3);
  TEST_CHECK(driver[0].record.value == 1 && driver[0].at == 7 * US);
  TEST_CHECK(driver[1].record.value == 0 && driver[1].at == (7 + 120) * US);
  for (size_t i = 0; i < 3; i++) {
    TEST_CHECK(bytes[i].record.value == frame[i]);
    TEST_CHECK(bytes[i].at == (7 + 40 * (int64_t)i) * US);
  }
}

static void test_pwm_maps_to_coast_brake_drive_and_the_unmodelled_reverse(void) {
  FakeLink link;
  boot(link);
  const uint32_t top = hw::pwmInit();
  TEST_CHECK(top == sfemu_seam::PWM_PERIOD);
  const sfemu_module &module = sfemu_seam::model();
  TEST_CHECK(module.motor.mode == SFEMU_MOTOR_COAST);

  /* Channel 1 held high, channel 2 the braking share: forward, slow decay. */
  hw::pwmWrite(1, top);
  hw::pwmWrite(2, 0);
  TEST_CHECK(module.motor.mode == SFEMU_MOTOR_DRIVE && module.motor.drive_duty == 1.0);
  hw::pwmWrite(2, top * 60 / 100);
  TEST_CHECK(module.motor.mode == SFEMU_MOTOR_DRIVE);
  TEST_CHECK(fabs(module.motor.drive_duty - 0.4) < 1e-3);

  /* Both held high: brake. */
  hw::pwmWrite(2, top);
  TEST_CHECK(module.motor.mode == SFEMU_MOTOR_BRAKE);

  /* Both zero: coast. */
  hw::pwmWrite(2, 0);
  hw::pwmWrite(1, 0);
  TEST_CHECK(module.motor.mode == SFEMU_MOTOR_COAST);

  /* Reverse polarity drives the other way at the same duty mapping, and the
   * occurrence is counted. */
  TEST_CHECK(sfemu_seam::stats().reverse_writes == 0);
  hw::pwmWrite(2, top);
  hw::pwmWrite(1, top / 4);
  TEST_CHECK(module.motor.mode == SFEMU_MOTOR_DRIVE);
  TEST_CHECK(fabs(module.motor.drive_duty + 0.75) < 1e-9);
  TEST_CHECK(sfemu_seam::stats().reverse_writes >= 1);

  /* A compare above the period is the period. */
  hw::pwmWrite(1, top * 3);
  hw::pwmWrite(2, 0);
  TEST_CHECK(module.motor.drive_duty == 1.0);
}

static void test_drive_moves_the_encoder_and_the_current_sense_reads(void) {
  FakeLink link;
  boot(link);
  hw::encInit();
  hw::adcInit();
  TEST_CHECK(hw::encRaw() == 0 && hw::adcRead() == 0);

  drive_forward(100);
  hw::delayMicroseconds(100000);
  const int32_t moved = hw::encRaw();
  TEST_CHECK(moved > 1000);
  TEST_CHECK(moved == sfemu_drum_encoder_count(&sfemu_seam::model().drum));
  const uint32_t sensed = hw::adcRead();
  TEST_CHECK(sensed > 0 && sensed <= 4095);
  TEST_CHECK(sensed == sfemu_current_sense_raw(&sfemu_seam::model().current));

  /* Coast: the current reads zero and only friction slows the drum. */
  hw::pwmWrite(1, 0);
  hw::pwmWrite(2, 0);
  hw::delayMicroseconds(1000);
  TEST_CHECK(hw::adcRead() == 0);
  TEST_CHECK(hw::encRaw() > moved);

  /* encZero rebases the firmware's count without touching the model. */
  const int32_t truth = sfemu_drum_encoder_count(&sfemu_seam::model().drum);
  hw::encZero();
  TEST_CHECK(hw::encRaw() == 0);
  hw::delayMicroseconds(2000);
  TEST_CHECK(hw::encRaw() == sfemu_drum_encoder_count(&sfemu_seam::model().drum) - truth);
}

/* The PY32's encoder counter is 16 bits wide and its hardware layer widens each read. The seam does
 * the same, so a long run through several wraps still reads the true travel. */
static void test_encoder_counts_through_the_16_bit_wrap(void) {
  FakeLink link;
  boot(link);
  hw::encInit();
  const int32_t origin = sfemu_drum_encoder_count(&sfemu_seam::model().drum);
  drive_forward(100);
  int wraps_seen = 0;
  bool exact = true;
  for (int pass = 0; pass < 200000 && wraps_seen < 3; pass++) {
    hw::delayMicroseconds(2000);
    const int32_t travel = sfemu_drum_encoder_count(&sfemu_seam::model().drum) - origin;
    exact = exact && hw::encRaw() == travel;
    wraps_seen = travel / 65536;
  }
  TEST_CHECK(wraps_seen >= 3);
  TEST_CHECK(exact);
}

/* The limit is the chip's: a read has to come before the counter has moved 32768 counts. */
static void test_encoder_read_too_late_aliases_like_the_chip(void) {
  FakeLink link;
  boot(link);
  hw::encInit();
  const int32_t origin = sfemu_drum_encoder_count(&sfemu_seam::model().drum);
  drive_forward(100);
  int32_t travel = 0;
  for (int pass = 0; pass < 200000 && travel < 40000; pass++) {
    hw::delayMicroseconds(2000);
    travel = sfemu_drum_encoder_count(&sfemu_seam::model().drum) - origin;
  }
  TEST_CHECK(travel >= 40000 && travel < 65536);
  TEST_CHECK(hw::encRaw() == (int32_t)(int16_t)(uint16_t)travel);
  TEST_CHECK(hw::encRaw() != travel);
}

static void test_brake_stops_the_drum_sooner_than_coast(void) {
  int32_t braked = 0;
  int32_t coasted = 0;
  for (int pass = 0; pass < 2; pass++) {
    FakeLink link;
    boot(link);
    hw::encInit();
    drive_forward(100);
    hw::delayMicroseconds(50000);
    if (pass == 0) {
      hw::pwmWrite(1, sfemu_seam::PWM_PERIOD);
      hw::pwmWrite(2, sfemu_seam::PWM_PERIOD);
    } else {
      hw::pwmWrite(1, 0);
      hw::pwmWrite(2, 0);
    }
    const int32_t at_release = hw::encRaw();
    hw::delayMicroseconds(2000000);
    (pass == 0 ? braked : coasted) = hw::encRaw() - at_release;
  }
  TEST_CHECK(braked > 0 && coasted > braked);
}

static int32_t g_isr_count;
static int32_t g_isr_raw;
static bool g_isr_active;
static int64_t g_isr_at;

static void hall_isr() {
  g_isr_count++;
  g_isr_raw = hw::encRaw();
  g_isr_active = hw::hallActive();
  g_isr_at = sfemu_seam::now_ns();
}

/* The first falling edge after a start from rest is where the drum has
 * turned the hall position's complement of a revolution, plus half the
 * backlash. The interrupt must see the count of that edge to within a count,
 * however coarse the physics step is. */
static void test_hall_interrupt_is_exact_whatever_the_step(void) {
  const int64_t steps[] = {10 * US, 1 * MS, 4 * MS};
  const sfemu_module_truth truth = plain_truth();
  const double edge_deg = 360.0 + truth.drum.hall_edge_to_flap0_deg + truth.drum.backlash_deg / 2.0;
  const double expected = edge_deg / 360.0 * (double)truth.drum.counts_per_revolution;

  for (int64_t step : steps) {
    FakeLink link;
    boot(link, step);
    hw::encInit();
    g_isr_count = 0;
    hw::hallInit(hall_isr);
    TEST_CHECK(hw::hallActive()); /* the magnet starts in front of the sensor */
    drive_forward(100);
    int64_t waited = 0;
    /* At full duty the drum turns about 1.3 times a second, so the edge comes
     * within one revolution. */
    while (g_isr_count == 0 && waited < 2000 * MS) {
      hw::delayMicroseconds(100);
      waited += 100 * US;
    }
    TEST_CHECK(g_isr_count == 1);
    TEST_CHECK(g_isr_active);
    if (!TEST_CHECK(fabs((double)g_isr_raw - expected) <= 1.0)) {
      TEST_MSG("step %lld ns: interrupt saw %d, expected %.2f", (long long)step, (int)g_isr_raw,
               expected);
    }
    TEST_CHECK(g_isr_at <= sfemu_seam::now_ns());
    /* The magnet's far edge raises no interrupt. */
    hw::delayMicroseconds(20000);
    TEST_CHECK(g_isr_count == 1);
  }
}

/* A noisy hall sensor chatters whatever the drum does: about 100 falling
 * edges a second, each one an interrupt, until the fault is cleared. The drum
 * stands still throughout, so every interrupt here is the noise. */
static void test_a_noisy_hall_raises_an_interrupt_every_period(void) {
  FakeLink link;
  /* A 3 ms physics step, so the 10 ms period boundaries fall inside steps. */
  boot(link, 3 * MS);
  hw::encInit();
  g_isr_count = 0;
  hw::hallInit(hall_isr);
  const sfemu_record noisy = {SFEMU_INPUT_MODULE_FAULT, SFEMU_FAULT_HALL_NOISY, 0};
  sfemu_seam::push_input(10 * MS, noisy);
  hw::delayMicroseconds(1000 * 1000);
  if (!TEST_CHECK(g_isr_count >= 98 && g_isr_count <= 101)) {
    TEST_MSG("interrupts in a second of noise: %d", g_isr_count);
  }
  /* Each interrupt runs at its own instant, a period boundary, not at the end
   * of the physics step that crossed it. */
  if (!TEST_CHECK(g_isr_at % 10000000 == 0)) {
    TEST_MSG("last noise interrupt at %lld ns", (long long)g_isr_at);
  }
  const sfemu_record restore = {SFEMU_INPUT_MODULE_FAULT, SFEMU_FAULT_HALL_RESTORE, 0};
  sfemu_seam::push_input(sfemu_seam::now_ns(), restore);
  hw::delayMicroseconds(1000);
  const int settled = g_isr_count;
  hw::delayMicroseconds(200 * 1000);
  TEST_CHECK(g_isr_count == settled);
}

static void test_identity(void) {
  FakeLink link;
  boot(link);
  uint32_t words[3];
  hw::uid(words);
  const sfemu_module_truth truth = plain_truth();
  TEST_CHECK(memcmp(words, truth.uid, sizeof(words)) == 0);
  TEST_CHECK(hw::deviceId() == 0x460);
}

static void test_firmware_calls_never_change_the_true_values(void) {
  FakeLink link;
  boot(link);
  const sfemu_module_truth before = sfemu_seam::model().truth;
  hw::encInit();
  hw::hallInit(hall_isr);
  drive_forward(80);
  hw::delayMicroseconds(30000);
  hw::encZero();
  hw::pwmWrite(2, sfemu_seam::PWM_PERIOD);
  hw::pwmWrite(1, 0);
  hw::delayMicroseconds(10000);
  TEST_CHECK(memcmp(&before, &sfemu_seam::model().truth, sizeof(before)) == 0);
}

static void test_a_reset_keeps_the_physical_state(void) {
  FakeLink link;
  boot(link);
  hw::encInit();
  drive_forward(100);
  hw::delayMicroseconds(40000);
  sfemu_record level = {SFEMU_INPUT_ENUM_IN, 1, 0};
  sfemu_seam::push_input(0, level);
  TEST_CHECK(hw::enumIn());
  hw::delayMicroseconds(37);

  sfemu_seam::Resume resume;
  sfemu_seam::snapshot(&resume);
  const int32_t count = sfemu_drum_encoder_count(&sfemu_seam::model().drum);
  const double angle = sfemu_motor_angle_rad(&sfemu_seam::model().motor);

  /* The next instance continues from it: same drum, same input pin, local
   * time back at zero, the motor released like a reset microcontroller's
   * outputs, and the firmware's own encoder count restarted. */
  FakeLink next;
  sfemu_seam::configure(plain_truth(), &next, sfemu_seam::DEFAULT_PHYSICS_STEP_NS, &resume);
  next.grant(1000 * MS);
  sfemu_seam::gate();
  TEST_CHECK(sfemu_seam::now_ns() == 0);
  TEST_CHECK(sfemu_drum_encoder_count(&sfemu_seam::model().drum) == count);
  TEST_CHECK(sfemu_motor_angle_rad(&sfemu_seam::model().motor) == angle);
  TEST_CHECK(hw::enumIn());
  hw::pwmInit();
  hw::encInit();
  TEST_CHECK(hw::encRaw() == 0);
  hw::delayMicroseconds(10000);
  /* Still spinning: coasting on its momentum. */
  TEST_CHECK(hw::encRaw() > 0);
}

/* Reset a spinning, driving module and return what the next instance
 * continues from, with the dark time the reset asked for. */
static sfemu_seam::Resume reset_a_spinning_module(int64_t dark_ns) {
  FakeLink link;
  boot(link, sfemu_seam::DEFAULT_PHYSICS_STEP_NS, 50 * MS);
  hw::encInit();
  drive_forward(100);
  hw::delayMicroseconds(40000);
  link.script.push_back({Wake::Reset, dark_ns});
  try {
    /* Runs into the end of the grant, where the RESET is waiting. */
    hw::delayMicroseconds(20000);
  } catch (const std::runtime_error &) {
  }
  sfemu_seam::Resume resume;
  sfemu_seam::snapshot(&resume);
  return resume;
}

static void test_a_reset_carries_its_dark_time_to_the_next_instance(void) {
  TEST_CHECK(reset_a_spinning_module(0).dark_ns == 0);
  TEST_CHECK(reset_a_spinning_module(7 * MS).dark_ns == 7 * MS);
}

static void test_a_first_boot_has_no_power_up(void) {
  FakeLink link;
  boot(link);
  link.reports.clear();
  sfemu_seam::power_up();
  TEST_CHECK(link.reports.empty());
  TEST_CHECK(sfemu_seam::now_ns() == 0);
}

static void test_a_reset_releases_the_pins_a_dead_instance_held(void) {
  sfemu_seam::Resume resume = reset_a_spinning_module(0);
  TEST_CHECK(resume.module.motor.mode == SFEMU_MOTOR_DRIVE);
  FakeLink next;
  sfemu_seam::configure(plain_truth(), &next, sfemu_seam::DEFAULT_PHYSICS_STEP_NS, &resume);
  next.grant(1000 * MS);
  sfemu_seam::power_up();
  /* The motor stops driving at once and coasts on its momentum; the bus
   * driver and ENUM_OUT the dead instance may have held are let go. */
  TEST_CHECK(sfemu_seam::model().motor.mode != SFEMU_MOTOR_DRIVE);
  TEST_CHECK(sfemu_seam::model().motor.speed_rad_s > 0.0);
  TEST_CHECK(next.of_kind(SFEMU_REPORT_BUS_DRIVER).size() == 1);
  TEST_CHECK(next.of_kind(SFEMU_REPORT_BUS_DRIVER)[0].record.value == 0);
  TEST_CHECK(next.of_kind(SFEMU_REPORT_ENUM_OUT).size() == 1);
  TEST_CHECK(next.of_kind(SFEMU_REPORT_ENUM_OUT)[0].record.value == 0);
  /* Without a dark time the firmware starts at local time zero. */
  TEST_CHECK(sfemu_seam::now_ns() == 0);
}

static void test_a_power_loss_keeps_the_module_dark_until_it_ends(void) {
  sfemu_seam::Resume resume = reset_a_spinning_module(5 * MS);
  const int32_t count_before = sfemu_drum_encoder_count(&resume.module.drum);
  FakeLink next;
  sfemu_seam::configure(plain_truth(), &next, sfemu_seam::DEFAULT_PHYSICS_STEP_NS, &resume);
  next.grant(1000 * MS);
  bus_init(250000);
  /* A byte and an ENUM_IN edge arrive while the supply is down. */
  push_byte(1 * MS, 0xa5);
  sfemu_record level = {SFEMU_INPUT_ENUM_IN, 1, 0};
  sfemu_seam::push_input(2 * MS, level);
  sfemu_seam::power_up();

  TEST_CHECK(sfemu_seam::now_ns() == 5 * MS);
  /* The drum coasted on through the outage. */
  TEST_CHECK(sfemu_drum_encoder_count(&sfemu_seam::model().drum) > count_before);
  /* The byte was never heard; the wire level was still tracked. */
  TEST_CHECK(bus_read() == -1);
  TEST_CHECK(hw::enumIn());
  TEST_CHECK(sfemu_seam::stats().hall_edges == 0);
  /* Nothing but the pin releases was reported while dark. */
  TEST_CHECK(next.reports.size() == 2);
}

/* The drum's encoder count after an outage of `dark_ns`, with a motor jam due
 * at `jam_at` (none when negative). */
static int32_t count_after_outage(int64_t dark_ns, int64_t jam_at, bool *jammed) {
  sfemu_seam::Resume resume = reset_a_spinning_module(dark_ns);
  FakeLink next;
  sfemu_seam::configure(plain_truth(), &next, sfemu_seam::DEFAULT_PHYSICS_STEP_NS, &resume);
  next.grant(1000 * MS);
  if (jam_at >= 0) {
    sfemu_record jam = {SFEMU_INPUT_MODULE_FAULT, SFEMU_FAULT_MOTOR_JAM, 0};
    sfemu_seam::push_input(jam_at, jam);
  }
  sfemu_seam::power_up();
  *jammed = sfemu_seam::model().jammed;
  return sfemu_drum_encoder_count(&sfemu_seam::model().drum);
}

static void test_a_fault_due_inside_a_power_loss_strikes_during_it(void) {
  bool jammed_with = false, jammed_without = false;
  const int32_t with_jam = count_after_outage(5 * MS, 2 * MS, &jammed_with);
  const int32_t without = count_after_outage(5 * MS, -1, &jammed_without);
  /* The jam takes hold at its own time while the module is still dark, so the
   * drum stops there instead of coasting on to the end of the outage. */
  TEST_CHECK(jammed_with);
  TEST_CHECK(!jammed_without);
  TEST_CHECK(with_jam < without);
  /* A jam due after the outage is not applied before the module is back. */
  bool jammed_late = true;
  count_after_outage(5 * MS, 8 * MS, &jammed_late);
  TEST_CHECK(!jammed_late);
}

static void test_a_power_loss_ends_on_a_grant_boundary_without_overshoot(void) {
  sfemu_seam::Resume resume = reset_a_spinning_module(1234567);
  FakeLink next;
  sfemu_seam::configure(plain_truth(), &next, sfemu_seam::DEFAULT_PHYSICS_STEP_NS, &resume);
  /* Grants smaller than the dark time: power_up waits for each in turn. */
  for (int i = 1; i <= 3; i++)
    next.grant(i * 500 * US);
  sfemu_seam::power_up();
  TEST_CHECK(sfemu_seam::now_ns() == 1234567);
  TEST_CHECK(next.acks.size() == 2 && next.acks[0] == 500 * US && next.acks[1] == 1000 * US);
}

/* The same script twice gives the same reports, byte for byte. */
static std::vector<Report> scripted_run() {
  FakeLink link;
  boot(link);
  hw::ledInit();
  hw::enumInit();
  hw::encInit();
  hw::hallInit(hall_isr);
  bus_init(250000);
  push_byte(100 * US, 0xa5);
  drive_forward(90);
  const uint8_t frame[2] = {0x11, 0x22};
  for (int i = 0; i < 50; i++) {
    hw::delayMicroseconds(1000);
    if (bus_read() >= 0) {
      bus_write(frame, 2);
    }
    hw::ledSet((i % 3) == 0);
  }
  return link.reports;
}

static void test_a_script_replays_identically(void) {
  const std::vector<Report> first = scripted_run();
  const std::vector<Report> second = scripted_run();
  TEST_CHECK(first.size() > 10);
  TEST_CHECK(first.size() == second.size());
  bool same = first.size() == second.size();
  for (size_t i = 0; same && i < first.size(); i++) {
    same = first[i].at == second[i].at && first[i].record.kind == second[i].record.kind &&
           first[i].record.value == second[i].record.value;
  }
  TEST_CHECK(same);
}

TEST_LIST = {
    {"time follows blocking calls and wraps at 32 bits",
     test_time_follows_blocking_calls_and_wraps_at_32_bits},
    {"blocking calls yield at the deadline", test_blocking_calls_yield_at_the_deadline},
    {"shutdown ends the wait", test_shutdown_and_reset_end_the_wait},
    {"bus bytes arrive during a blocking delay", test_bus_bytes_arrive_during_a_blocking_delay},
    {"a late input is applied at the next poll", test_a_late_input_is_applied_at_the_next_poll},
    {"receive queue drops like the uart ring", test_receive_queue_drops_like_the_uart_ring},
    {"enum pins", test_enum_in_follows_the_input_and_enum_out_is_reported},
    {"led reports changes", test_led_reports_changes},
    {"bus write reports driver and bytes",
     test_bus_write_reports_driver_and_bytes_on_the_wire_timeline},
    {"pwm mapping", test_pwm_maps_to_coast_brake_drive_and_the_unmodelled_reverse},
    {"drive moves the encoder, current sense reads",
     test_drive_moves_the_encoder_and_the_current_sense_reads},
    {"encoder counts through the 16-bit wrap", test_encoder_counts_through_the_16_bit_wrap},
    {"a late encoder read aliases like the chip", test_encoder_read_too_late_aliases_like_the_chip},
    {"brake stops sooner than coast", test_brake_stops_the_drum_sooner_than_coast},
    {"hall interrupt is exact whatever the step", test_hall_interrupt_is_exact_whatever_the_step},
    {"a noisy hall raises an interrupt every period",
     test_a_noisy_hall_raises_an_interrupt_every_period},
    {"identity", test_identity},
    {"firmware calls never change the true values",
     test_firmware_calls_never_change_the_true_values},
    {"a reset keeps the physical state", test_a_reset_keeps_the_physical_state},
    {"a reset carries its dark time to the next instance",
     test_a_reset_carries_its_dark_time_to_the_next_instance},
    {"a first boot has no power-up", test_a_first_boot_has_no_power_up},
    {"a reset releases the pins a dead instance held",
     test_a_reset_releases_the_pins_a_dead_instance_held},
    {"a power loss keeps the module dark until it ends",
     test_a_power_loss_keeps_the_module_dark_until_it_ends},
    {"a power loss ends exactly when its dark time does",
     test_a_power_loss_ends_on_a_grant_boundary_without_overshoot},
    {"a script replays identically", test_a_script_replays_identically},
    {"a fault due inside a power loss strikes during it",
     test_a_fault_due_inside_a_power_loss_strikes_during_it},
    {NULL, NULL}};
