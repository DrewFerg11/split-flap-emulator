/* The module hardware seam, implemented against the physical model.
 *
 * The firmware's node.cpp calls the chip only through include/hw.h and the
 * bus UART in src/usart.h. This library implements both for one module
 * process: per-module virtual time, the LED, ENUM_IN and ENUM_OUT pins, the
 * quadrature encoder, the hall sensor with its interrupt, the two PWM
 * channels, the current-sense ADC, the identity registers and the bus UART.
 * It owns file-static state, one module per process (ADR 0001, section 3),
 * and is driven by process.cpp, which is the only user of the hub socket.
 *
 * Time. The module has a local clock (nanoseconds since boot) that moves
 * only when the firmware lets it: a loop() pass costs a configured amount,
 * and every blocking call (delayMicroseconds, bus_write) advances it. The
 * clock never passes the deadline of the newest grant: a call that would
 * cross it yields to the hub, which is how lockstep reaches the firmware
 * without a thread. Whatever the module does is reported under the grant it
 * ran in, stamped with the local time it happened at.
 *
 * Physics. The model steps on a fixed grid of local time, so a run does not
 * depend on how the hub chose its grants. Firmware reads see the model as
 * of the last step (at most one step old). The hall interrupt is exact to
 * the nanosecond: when a step carries the hall output from high to low, the
 * step is replayed from a copy up to the falling edge, the callback runs
 * there (between instructions, never inside one), and the step is finished.
 * The count the callback reads is the count of the edge itself. A step that
 * turns the drum by more than half the magnet's width is halved and retried,
 * so no grid is coarse enough to jump the magnet over the sensor. When time
 * stops partway through a step (a grant deadline off the grid) the callback
 * runs at that later instant, still with the count of the edge.
 *
 * Inputs. Bus bytes and the ENUM_IN level arrive from the hub as stamped
 * records and wait in a queue. The firmware observes them only by polling
 * (bus_read, enumIn), so they are applied lazily at the poll, in arrival
 * order, once their time has come: the receive queue then holds exactly
 * what the UART interrupt would have queued by that moment.
 *
 * PWM. The firmware holds one channel at the full period and PWMs the other,
 * and the compare value is the share of the period spent braking (see the
 * comment at the top of node.cpp). The mapping to the motor model is:
 *
 *     both compares 0                       coast (winding disconnected)
 *     both at the period                    brake (winding shorted)
 *     channel 1 at the period, channel 2 c  drive, duty (period - c) / period
 *     channel 2 at the period, channel 1 c  reverse drive: not modelled, see
 *                                           Stats::reverse_writes; braked
 *     anything else                         coast (the firmware never does it)
 *
 * Channel 1 held high is the direction in which the model turns and in which
 * the raw encoder count rises for a module with direction +1. The motor
 * model has one direction of rotation (flaps fall one way), so the reverse
 * polarity cannot move the drum; the seam brakes instead and counts the
 * occurrence.
 */

#ifndef SFEMU_MODULE_SEAM_H
#define SFEMU_MODULE_SEAM_H

#include <stdint.h>

extern "C" {
#include "module.h"
#include "protocol.h"
}

namespace sfemu_seam {

/* Virtual time one loop() pass costs. A real pass on the 64 MHz part takes a
 * few microseconds; the cost sets how soon the firmware notices a received
 * byte (at most one pass after its stop bit) and how often it samples. */
const int64_t DEFAULT_LOOP_COST_NS = 10000;

/* The physics grid. One loop pass per step keeps the model and the firmware
 * in step; the hall edge is resolved finer than this. */
const int64_t DEFAULT_PHYSICS_STEP_NS = 10000;

/* The PWM period in timer ticks: 64 MHz timer clock over the 20 kHz PWM. */
const uint32_t PWM_PERIOD = 3200;

/* hw::deviceId(): the STM32G031's DBGMCU_IDCODE DEV_ID. */
const uint16_t DEVICE_ID = 0x460;

/* The receive queue holds 255 bytes, like the firmware's UART ring (one slot
 * is the full marker); a byte arriving to a full queue is dropped. */
const unsigned RX_CAPACITY = 255;

enum class Wake { Advance, Shutdown, Reset };

struct Grant {
  Wake wake;
  /* The new local deadline, for Wake::Advance. For Wake::Reset, how long the
   * fresh instance stays unpowered (0 for an ordinary reset). */
  int64_t deadline;
};

/* How the module talks to the world. process.cpp implements it over the hub
 * socket; tests implement it in memory. */
class Link {
public:
  virtual ~Link() {}
  /* Something the module did, at local time at_ns (never after the deadline
   * of the grant it ran under). */
  virtual void report(int64_t at_ns, const sfemu_record &record) = 0;
  /* The module reached the deadline of a grant and has reported everything
   * up to it. */
  virtual void reached(int64_t deadline_ns) = 0;
  /* Block until the next message that matters. INPUT messages met on the
   * way go to push_input(); the call returns at an ADVANCE, SHUTDOWN or
   * RESET. */
  virtual Grant wait() = 0;
  /* Act on SHUTDOWN or RESET. The process exits or re-execs and does not
   * return; an in-memory link may throw. */
  virtual void terminate(Wake why) = 0;
};

/* What survives a reset by re-exec: the physical state, which the
 * microcontroller's reset does not touch, and the level of the input pin,
 * which the world drives. */
struct Resume {
  sfemu_module module;
  bool enum_in;
  uint8_t hall_fault;
  /* How long the next instance stays unpowered before its firmware starts. */
  int64_t dark_ns;
};

/* Counters the tests and diagnostics read; nothing in the firmware sees
 * them. */
struct Stats {
  /* pwmWrite calls that left the channels in the reverse polarity. */
  uint64_t reverse_writes;
  /* Received bytes dropped because the queue was full. */
  uint64_t rx_overflows;
  /* Received bytes that carried a framing-error or collision flag. */
  uint64_t rx_flagged;
  /* Hall interrupts delivered. */
  uint64_t hall_edges;
};

/* Start (or restart) the module: build the model from its true values, or
 * continue from a resumed physical state, and zero local time. physics_step_ns
 * is the grid. The link must outlive the run. */
void configure(const sfemu_module_truth &truth, Link *link, int64_t physics_step_ns,
               const Resume *resume);

/* Bring a resumed instance up the way a reset chip comes up, before the
 * firmware's setup() runs; a first boot does nothing. A reset chip's pins
 * float, so the motor coasts and the bus driver and ENUM_OUT the dead
 * instance may have left asserted are released. When the reset was a power
 * loss, local time then runs on, with the supply down, until the dark time is
 * over: the physics keep stepping (a spinning drum coasts), the module hears
 * and answers nothing, and no hall interrupt is delivered. The ENUM_IN level
 * is only a wire and is still tracked. */
void power_up();

/* Queue an input for local time at_ns (see protocol.h). A time already
 * past is applied at the next poll. */
void push_input(int64_t at_ns, const sfemu_record &record);

/* Local time, nanoseconds since boot. */
int64_t now_ns();

/* Let firmware time pass: the model steps, the hall interrupt fires where it
 * falls, and the call waits for grants when it reaches the deadline. */
void advance(int64_t dt_ns);

/* Wait, if need be, until local time is inside a grant. process.cpp calls it
 * before every loop() pass; the first call is what waits for the first
 * grant. */
void gate();

/* Settle the physics to the present and capture what a reset keeps. */
void snapshot(Resume *out);
int64_t motor_busy_until();

const sfemu_module &model();
const Stats &stats();

} /* namespace sfemu_seam */

#endif /* SFEMU_MODULE_SEAM_H */
