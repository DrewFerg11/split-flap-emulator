/* The module hardware seam against the physical model: see seam.h. */

#include "seam.h"

#include <math.h>
#include <string.h>

#include <deque>

#include "hw.h"
#include "motion.h"
#include "usart.h"

namespace sfemu_seam {
namespace {

const double SEAM_PI = 3.14159265358979323846;

struct Input {
  int64_t at;
  sfemu_record record;
};

/* The one module this process is. */
Link *g_link = nullptr;
sfemu_module g_module;
int64_t g_step_ns = DEFAULT_PHYSICS_STEP_NS;
Stats g_stats;

/* Time: local now, the deadline of the newest grant, how far the model has
 * been stepped (a multiple of the step, or the present after a snapshot),
 * and whether the newest grant still needs its acknowledgement. */
int64_t g_now = 0;
int64_t g_deadline = 0;
int64_t g_physics = 0;
int64_t g_motor_busy_until = 0;
bool g_owed = false;

/* Whether this instance continues a previous one, how long it stays dark, and
 * the dark time the reset that is ending this instance asked for. */
bool g_resumed = false;
int64_t g_dark_ns = 0;
int64_t g_next_dark_ns = 0;

/* Pins and peripherals. */
bool g_enum_in = false;
bool g_enum_out = false;
bool g_led = false;
void (*g_hall_isr)() = nullptr;
uint8_t g_hall_fault = SFEMU_FAULT_HALL_RESTORE;
int32_t g_encoder_origin = 0;
/* The PY32's TIM3 counts in 16 bits and its hardware layer widens every read with
 * motion::extend16. The seam keeps the same pair of values and does the same, so the firmware sees
 * the wrap, and its limit (a read must come before 32768 counts), as it would on the chip. */
int32_t g_encoder_count = 0;
uint16_t g_encoder_last = 0;
uint32_t g_pwm[3] = {0, 0, 0};

/* The bus UART. */
int64_t g_byte_ns = 40000;
std::deque<Input> g_inputs;
std::deque<Input> g_faults;
uint8_t g_rx[RX_CAPACITY + 1];
unsigned g_rx_head = 0;
unsigned g_rx_tail = 0;

void report(uint8_t kind, uint8_t value) {
  sfemu_record record = {kind, value, 0};
  g_link->report(g_now, record);
}

/* ---- inputs ---- */

void rx_push(uint8_t value) {
  unsigned next = (g_rx_head + 1) % (RX_CAPACITY + 1);
  if (next == g_rx_tail) {
    g_stats.rx_overflows++;
    return;
  }
  g_rx[g_rx_head] = value;
  g_rx_head = next;
}

/* Apply every queued input whose time has come, in arrival order. */
void drain_inputs() {
  while (!g_inputs.empty() && g_inputs.front().at <= g_now) {
    const sfemu_record &record = g_inputs.front().record;
    if (record.kind == SFEMU_INPUT_BUS_BYTE) {
      if (record.flags != 0) {
        g_stats.rx_flagged++;
      }
      rx_push(record.value);
    } else if (record.kind == SFEMU_INPUT_ENUM_IN) {
      g_enum_in = record.value != 0;
    }
    g_inputs.pop_front();
  }
}

/* ---- motor drive ---- */

bool motor_busy() {
  return g_module.motor.mode == SFEMU_MOTOR_DRIVE || g_module.motor.speed_rad_s != 0.0;
}

void apply_pwm() {
  const bool was_busy = motor_busy();
  const uint32_t top = PWM_PERIOD;
  const uint32_t c1 = g_pwm[1];
  const uint32_t c2 = g_pwm[2];
  if (c1 == 0 && c2 == 0) {
    sfemu_motor_coast(&g_module.motor);
  } else if (c1 >= top && c2 >= top) {
    sfemu_motor_brake(&g_module.motor);
  } else if (c1 >= top) {
    sfemu_module_set_drive(&g_module, (double)(top - c2) / (double)top);
  } else if (c2 >= top) {
    g_stats.reverse_writes++;
    sfemu_module_set_drive(&g_module, -(double)(top - c1) / (double)top);
  } else {
    sfemu_motor_coast(&g_module.motor);
  }
  if (was_busy || motor_busy())
    g_motor_busy_until = g_now;
}

/* ---- the model ---- */

/* A noisy hall sensor chatters at a fixed rate whatever the magnet does: low
 * for the first half of every period, so it falls once a period. 100 falling
 * edges a second is well above the 40 a second the firmware allows (a real
 * pass gives two a drum revolution). */
const int64_t HALL_NOISE_PERIOD_NS = 10000000;

bool hall_low() {
  if (g_hall_fault == SFEMU_FAULT_HALL_HIGH)
    return false;
  if (g_hall_fault == SFEMU_FAULT_HALL_LOW)
    return true;
  if (g_hall_fault == SFEMU_FAULT_HALL_NOISY)
    return g_now % HALL_NOISE_PERIOD_NS < HALL_NOISE_PERIOD_NS / 2;
  return sfemu_drum_hall_low(&g_module.drum);
}

void hall_falling() {
  if (g_hall_isr != nullptr) {
    g_stats.hall_edges++;
    g_hall_isr();
  }
}

/* One physics step of dt, starting at local time base. A step that turns the
 * drum by more than half the magnet's width is halved and retried, so a
 * coarse grid can never carry the magnet past the sensor unseen. When the
 * step carries the hall output from high to low, find the first nanosecond
 * at which the output is low by replaying the step from a copy, run the
 * interrupt there, and finish the step. */
void physics_step(int64_t base, int64_t dt) {
  const sfemu_module before = g_module;
  const bool hall_was_low = sfemu_drum_hall_low(&g_module.drum);
  sfemu_module_step(&g_module, dt);
  const double turned = fabs(g_module.drum.drum_angle_rad - before.drum.drum_angle_rad);
  const double half_magnet = g_module.drum.params.hall_magnet_width_deg * SEAM_PI / 360.0;
  if (dt > 1 && turned > half_magnet) {
    g_module = before;
    physics_step(base, dt / 2);
    physics_step(base + dt / 2, dt - dt / 2);
    return;
  }
  if (g_hall_fault == SFEMU_FAULT_HALL_NOISY) {
    if (g_hall_isr == nullptr)
      return;
    /* The chatter falls at every period boundary inside the step: replay the
     * step to each one and run the interrupt there, at its own time, as the
     * magnet edge below does. */
    g_module = before;
    int64_t stepped = 0;
    for (int64_t edge = (base / HALL_NOISE_PERIOD_NS + 1) * HALL_NOISE_PERIOD_NS; edge <= base + dt;
         edge += HALL_NOISE_PERIOD_NS) {
      if (edge - base > stepped) {
        sfemu_module_step(&g_module, edge - base - stepped);
        stepped = edge - base;
      }
      if (edge > g_now)
        g_now = edge;
      hall_falling();
    }
    if (dt > stepped)
      sfemu_module_step(&g_module, dt - stepped);
    return;
  }
  if (g_hall_fault != SFEMU_FAULT_HALL_RESTORE || hall_was_low ||
      !sfemu_drum_hall_low(&g_module.drum) || g_hall_isr == nullptr) {
    return;
  }

  int64_t low = 0;   /* hall still high after low ns */
  int64_t high = dt; /* hall low after high ns */
  while (high - low > 1) {
    const int64_t mid = low + (high - low) / 2;
    sfemu_module probe = before;
    sfemu_module_step(&probe, mid);
    if (sfemu_drum_hall_low(&probe.drum)) {
      high = mid;
    } else {
      low = mid;
    }
  }
  g_module = before;
  sfemu_module_step(&g_module, high);
  const int64_t edge = base + high;
  if (edge > g_now) {
    g_now = edge;
  }
  hall_falling();
  if (dt > high) {
    sfemu_module_step(&g_module, dt - high);
  }
}

void apply_fault(uint8_t kind) {
  if (g_physics < g_now) {
    physics_step(g_physics, g_now - g_physics);
    g_physics = g_now;
  }
  const bool was_low = hall_low();
  switch (kind) {
  case SFEMU_FAULT_HALL_HIGH:
  case SFEMU_FAULT_HALL_LOW:
  case SFEMU_FAULT_HALL_RESTORE:
  case SFEMU_FAULT_HALL_NOISY:
    g_hall_fault = kind;
    if (!was_low && hall_low())
      hall_falling();
    break;
  case SFEMU_FAULT_MOTOR_JAM:
    g_module.jammed = true;
    g_module.motor.speed_rad_s = 0.0;
    break;
  case SFEMU_FAULT_MOTOR_RESTORE:
    g_module.jammed = false;
    g_module.motor_disconnected = false;
    break;
  case SFEMU_FAULT_MOTOR_DEAD:
    g_module.motor_disconnected = true;
    break;
  }
}

void apply_due_faults() {
  while (!g_faults.empty() && g_faults.front().at <= g_now) {
    const auto fault = g_faults.front().record.value;
    g_faults.pop_front();
    apply_fault(fault);
  }
}

/* Move local time to target (not past the deadline), stepping the model on
 * its grid on the way. */
void run_to(int64_t target) {
  while (g_now < target) {
    apply_due_faults();
    const int64_t limit =
        g_faults.empty() || g_faults.front().at > target ? target : g_faults.front().at;
    const int64_t grid_end = g_physics + g_step_ns;
    if (grid_end <= limit) {
      const bool was_busy = motor_busy();
      physics_step(g_physics, g_step_ns);
      if (was_busy || motor_busy())
        g_motor_busy_until = grid_end;
      g_physics = grid_end;
      if (grid_end > g_now) {
        g_now = grid_end;
      }
    } else {
      g_now = limit;
    }
  }
  apply_due_faults();
}

/* The deadline is reached: acknowledge it and take the next message. */
void await_grant() {
  for (;;) {
    if (g_owed) {
      g_link->reached(g_deadline);
      g_owed = false;
    }
    const Grant grant = g_link->wait();
    apply_due_faults();
    if (grant.wake != Wake::Advance) {
      g_next_dark_ns = grant.wake == Wake::Reset ? grant.deadline : 0;
      g_link->terminate(grant.wake);
      return;
    }
    g_owed = true;
    if (grant.deadline > g_deadline) {
      g_deadline = grant.deadline;
    }
    if (g_deadline > g_now) {
      return;
    }
  }
}

void advance_to(int64_t target) {
  while (g_now < target) {
    if (g_now >= g_deadline) {
      await_grant();
      continue;
    }
    run_to(target < g_deadline ? target : g_deadline);
  }
}

} /* namespace */

void configure(const sfemu_module_truth &truth, Link *link, int64_t physics_step_ns,
               const Resume *resume) {
  g_link = link;
  g_step_ns = physics_step_ns > 0 ? physics_step_ns : DEFAULT_PHYSICS_STEP_NS;
  g_stats = Stats();
  g_now = 0;
  g_deadline = 0;
  g_physics = 0;
  g_motor_busy_until = 0;
  g_owed = false;
  g_led = false;
  g_enum_out = false;
  g_hall_isr = nullptr;
  g_resumed = resume != nullptr;
  g_dark_ns = g_resumed ? resume->dark_ns : 0;
  g_next_dark_ns = 0;
  g_hall_fault = SFEMU_FAULT_HALL_RESTORE;
  if (resume != nullptr &&
      (resume->hall_fault == SFEMU_FAULT_HALL_HIGH || resume->hall_fault == SFEMU_FAULT_HALL_LOW ||
       resume->hall_fault == SFEMU_FAULT_HALL_NOISY))
    g_hall_fault = resume->hall_fault;
  g_encoder_origin = 0;
  g_encoder_count = 0;
  g_encoder_last = 0;
  g_pwm[1] = g_pwm[2] = 0;
  g_inputs.clear();
  g_faults.clear();
  g_rx_head = g_rx_tail = 0;
  g_byte_ns = 40000;
  if (resume != nullptr) {
    g_module = resume->module;
    g_enum_in = resume->enum_in;
  } else {
    sfemu_module_init(&g_module, &truth);
    g_enum_in = false;
  }
}

void push_input(int64_t at_ns, const sfemu_record &record) {
  Input input;
  input.at = at_ns;
  input.record = record;
  if (record.kind == SFEMU_INPUT_MODULE_FAULT)
    g_faults.push_back(input);
  else
    g_inputs.push_back(input);
}

int64_t now_ns() { return g_now; }
int64_t motor_busy_until() { return motor_busy() ? g_now : g_motor_busy_until; }

void advance(int64_t dt_ns) {
  if (dt_ns > 0) {
    advance_to(g_now + dt_ns);
  }
}

void power_up() {
  if (!g_resumed)
    return;
  g_pwm[1] = g_pwm[2] = 0;
  apply_pwm();
  report(SFEMU_REPORT_BUS_DRIVER, 0);
  report(SFEMU_REPORT_ENUM_OUT, 0);
  while (g_now < g_dark_ns) {
    gate();
    const int64_t left = g_dark_ns - g_now;
    advance(left < g_step_ns ? left : g_step_ns);
    drain_inputs();
    g_rx_head = g_rx_tail = 0;
  }
}

void gate() {
  while (g_now >= g_deadline) {
    await_grant();
  }
}

void snapshot(Resume *out) {
  /* Bring the model to the present with one partial step; the new instance
   * starts its own grid at its own zero. */
  if (g_now > g_physics) {
    sfemu_module_step(&g_module, g_now - g_physics);
    g_physics = g_now;
  }
  out->module = g_module;
  out->enum_in = g_enum_in;
  out->hall_fault = g_hall_fault;
  out->dark_ns = g_next_dark_ns;
}

const sfemu_module &model() { return g_module; }
const Stats &stats() { return g_stats; }

} /* namespace sfemu_seam */

/* ---- hw.h ---- */

namespace hw {
using namespace sfemu_seam;

uint32_t millis() { return (uint32_t)(now_ns() / 1000000); }
uint32_t micros() { return (uint32_t)(now_ns() / 1000); }
void delayMicroseconds(uint32_t us) { advance((int64_t)us * 1000); }

void ledInit() {
  g_led = false;
  report(SFEMU_REPORT_LED, 0);
}

void ledSet(bool on) {
  if (on != g_led) {
    g_led = on;
    report(SFEMU_REPORT_LED, on ? 1 : 0);
  }
}

void enumInit() {
  g_enum_out = false;
  report(SFEMU_REPORT_ENUM_OUT, 0);
}

bool enumIn() {
  drain_inputs();
  return g_enum_in;
}

void enumOut(bool high) {
  if (high != g_enum_out) {
    g_enum_out = high;
    report(SFEMU_REPORT_ENUM_OUT, high ? 1 : 0);
  }
}

static void encRebase() {
  g_encoder_origin = sfemu_drum_encoder_count(&g_module.drum);
  g_encoder_count = 0;
  g_encoder_last = 0;
}

void encInit() { encRebase(); }

int32_t encRaw() {
  /* TIM3's counter: the low 16 bits of the travel since it was last zeroed. */
  const uint16_t now =
      (uint16_t)((uint32_t)sfemu_drum_encoder_count(&g_module.drum) - (uint32_t)g_encoder_origin);
  g_encoder_count = motion::extend16(g_encoder_count, g_encoder_last, now);
  g_encoder_last = now;
  return g_encoder_count;
}

void encZero() { encRebase(); }

void hallInit(void (*onFalling)()) { g_hall_isr = onFalling; }

bool hallActive() { return hall_low(); }

uint32_t pwmInit() {
  g_pwm[1] = g_pwm[2] = 0;
  apply_pwm();
  return PWM_PERIOD;
}

void pwmWrite(uint8_t channel, uint32_t compare) {
  g_pwm[channel == 1 ? 1 : 2] = compare > PWM_PERIOD ? PWM_PERIOD : compare;
  apply_pwm();
}

void adcInit() {}

uint32_t adcRead() { return sfemu_current_sense_raw(&g_module.current); }

void uid(uint32_t out[3]) { memcpy(out, g_module.truth.uid, sizeof(uint32_t) * 3); }

uint16_t deviceId() { return DEVICE_ID; }

} /* namespace hw */

/* ---- usart.h ---- */

using namespace sfemu_seam;

void bus_init(uint32_t baud) {
  if (baud > 0) {
    /* 8N1: a start bit, eight data bits and a stop bit. */
    g_byte_ns = 10 * 1000000000LL / (int64_t)baud;
  }
  g_rx_head = g_rx_tail = 0;
}

int bus_read() {
  drain_inputs();
  if (g_rx_head == g_rx_tail) {
    return -1;
  }
  const uint8_t value = g_rx[g_rx_tail];
  g_rx_tail = (g_rx_tail + 1) % (RX_CAPACITY + 1);
  return value;
}

void bus_write(const uint8_t *p, uint16_t n) {
  /* The driver asserts with the first start bit and releases after the last
   * stop bit; each byte is reported as its start bit begins. */
  report(SFEMU_REPORT_BUS_DRIVER, 1);
  for (uint16_t i = 0; i < n; i++) {
    report(SFEMU_REPORT_BUS_BYTE, p[i]);
    advance(g_byte_ns);
  }
  report(SFEMU_REPORT_BUS_DRIVER, 0);
}

void dbg_init(uint32_t) {}
int dbg_read() { return -1; }
void dbg_write(const uint8_t *, uint16_t) {}
