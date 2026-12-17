/* DC motor and H-bridge implementation: see motor.h for the model. */

#include "motor.h"

#include <math.h>
#include <string.h>

void sfemu_motor_params_default(sfemu_motor_params *params) {
  params->supply_volts = 12.0;
  params->winding_ohms = 6.0;
  /* The bench module's N20 gearmotor (the "78 RPM" version): its encoder gives
   * 28 counts per motor turn and the firmware measures 10856 per drum turn, so
   * the gearbox is 10856 / 28 = 387.7 : 1. It runs at 78 rpm at the drum at
   * full duty, a shaft speed of 3167 rad/s; with the 89 mA it draws there (the
   * table in current.h), 12 V - 6 ohm * 0.089 A = ke * 3167 rad/s gives
   * ke = 3.622 mV*s/rad. */
  params->gear_ratio = 10856.0 / 28.0;
  params->back_emf_vs_rad = 0.003622;
  /* An N20 rotor. It sets how far a braked drum runs on: from the slow-duty
   * speed (20 %, about 540 rad/s at the shaft) a short-circuit brake, helped
   * by friction, stops the shaft in about 5.5 ms (time constant
   * J / (ke^2 / R + viscous), 3.3 ms) after about 1.1 rad: 5 encoder counts,
   * the same order as the firmware's default brake lead of 8. Not measured;
   * docs/module-model.md says which bench reading would pin it. The drum's
   * own inertia is negligible behind the gearbox (5e-5 / 387.7^2). */
  params->rotor_inertia_kgm2 = 7.0e-9;
  params->drum_inertia_kgm2 = 5.0e-5;
  /* Static friction: what a duty must overcome to start from rest. The
   * module firmware drives slow decay and starts every move at its slow duty
   * (20 %), and the bench modules start at 20 % and 25 %. The value breaks
   * away at 11.4 % duty for the nominal module (static * R / (ke * V)), which
   * leaves 20 % a margin of 1.45 for the worst module the variation produces
   * (winding +5 %, back-EMF -5 %, friction +10 %). The bench only bounds this
   * from above; docs/module-model.md says which bench reading would pin it.
   *
   * Running friction: at full duty the motor carries 89 mA (current.h), which
   * is ke * 0.089 A = 0.322 mNm at the shaft. Viscous friction takes a fifth
   * of it at the full-duty speed and kinetic friction the rest. */
  params->static_friction_nm = 0.000823;
  params->kinetic_friction_nm = 0.0002579;
  params->viscous_nm_s_rad = 2.04e-8;
}

int sfemu_motor_params_valid(const sfemu_motor_params *params) {
  const double all[] = {
      params->supply_volts,        params->winding_ohms,      params->back_emf_vs_rad,
      params->rotor_inertia_kgm2,  params->drum_inertia_kgm2, params->static_friction_nm,
      params->kinetic_friction_nm, params->viscous_nm_s_rad,  params->gear_ratio};
  for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
    if (!isfinite(all[i])) {
      return 0;
    }
  }
  return params->supply_volts >= 0.0 && params->winding_ohms > 0.0 &&
         params->back_emf_vs_rad >= 0.0 && params->rotor_inertia_kgm2 >= 0.0 &&
         params->drum_inertia_kgm2 >= 0.0 &&
         params->rotor_inertia_kgm2 + params->drum_inertia_kgm2 > 0.0 &&
         params->static_friction_nm >= 0.0 && params->kinetic_friction_nm >= 0.0 &&
         params->viscous_nm_s_rad >= 0.0 && params->gear_ratio >= 1.0;
}

int sfemu_motor_init(sfemu_motor *motor, const sfemu_motor_params *params) {
  memset(motor, 0, sizeof(*motor));
  motor->mode = SFEMU_MOTOR_COAST;
  if (!sfemu_motor_params_valid(params)) {
    /* A motor with unusable numbers stays inert: stepping it does nothing,
     * so a bad parameter cannot spread NaN into speed and angle. */
    return -1;
  }
  motor->params = *params;
  motor->valid = true;
  return 0;
}

void sfemu_motor_set_drive(sfemu_motor *motor, double duty) {
  motor->mode = SFEMU_MOTOR_DRIVE;
  /* A negative duty drives the other way. A NaN lands on zero instead of
   * slipping past both clamps and poisoning every later step. */
  if (isnan(duty)) {
    duty = 0.0;
  }
  if (duty > 1.0) {
    duty = 1.0;
  }
  if (duty < -1.0) {
    duty = -1.0;
  }
  motor->drive_duty = duty;
}

void sfemu_motor_brake(sfemu_motor *motor) { motor->mode = SFEMU_MOTOR_BRAKE; }

void sfemu_motor_coast(sfemu_motor *motor) { motor->mode = SFEMU_MOTOR_COAST; }

double sfemu_motor_terminal_volts(const sfemu_motor *motor) {
  if (motor->mode == SFEMU_MOTOR_DRIVE) {
    return motor->drive_duty * motor->params.supply_volts;
  }
  return 0.0;
}

void sfemu_motor_step(sfemu_motor *motor, vclock_time_t dt_ns) {
  if (!motor->valid) {
    return;
  }
  const sfemu_motor_params *p = &motor->params;
  const double dt = (double)dt_ns * 1e-9;
  if (dt <= 0.0) {
    return;
  }

  const double terminal = sfemu_motor_terminal_volts(motor);

  /* Quasi-static current and electromagnetic torque. Coast disconnects the
   * winding, so no current flows no matter what the back-EMF is. */
  if (motor->mode == SFEMU_MOTOR_COAST) {
    motor->current_amps = 0.0;
  } else {
    motor->current_amps = (terminal - p->back_emf_vs_rad * motor->speed_rad_s) / p->winding_ohms;
  }
  const double drive_torque = p->back_emf_vs_rad * motor->current_amps;
  const double old_speed = motor->speed_rad_s;

  /* Static friction holds the shaft at rest while the driving torque cannot
   * break away; the holding torque cancels the drive exactly. */
  double direction;
  if (old_speed == 0.0) {
    if (fabs(drive_torque) <= p->static_friction_nm) {
      return;
    }
    direction = drive_torque > 0.0 ? 1.0 : -1.0;
  } else {
    direction = old_speed > 0.0 ? 1.0 : -1.0;
  }

  /* While the shaft turns one way the motion is linear in the speed:
   * J w' = forcing - damping * w, with the winding's ke^2 / R (when it is
   * connected) and the viscous term as damping, and the drive's ke * V / R
   * less the kinetic friction as forcing. The step uses the exact solution,
   * so it is accurate and stable whatever its length, even far beyond the
   * mechanical time constant of a few milliseconds. */
  const double total_inertia =
      p->rotor_inertia_kgm2 + p->drum_inertia_kgm2 / (p->gear_ratio * p->gear_ratio);
  const bool connected = motor->mode != SFEMU_MOTOR_COAST;
  const double ke = p->back_emf_vs_rad;
  const double damping = (connected ? ke * ke / p->winding_ohms : 0.0) + p->viscous_nm_s_rad;
  const double forcing =
      (connected ? ke * terminal / p->winding_ohms : 0.0) - direction * p->kinetic_friction_nm;
  const double rate = damping / total_inertia;  /* 1 / time constant */
  const double accel = forcing / total_inertia; /* w' at w = 0 */

  double new_speed;
  double travelled;
  if (rate > 0.0) {
    const double settled = accel / rate;
    const double decay = exp(-rate * dt);
    new_speed = settled + (old_speed - settled) * decay;
    travelled = settled * dt + (old_speed - settled) * (1.0 - decay) / rate;
  } else {
    new_speed = old_speed + accel * dt;
    travelled = old_speed * dt + 0.5 * accel * dt * dt;
  }

  /* A step that carries the speed through zero leaves the shaft at rest at the
   * instant it stopped, however long the step: whether the drive then breaks
   * away in the other direction is decided by the next step, at speed zero,
   * against the static friction. */
  if ((direction > 0.0 && new_speed <= 0.0) || (direction < 0.0 && new_speed >= 0.0)) {
    double stop_s;
    if (rate > 0.0) {
      const double settled = accel / rate;
      stop_s = log((old_speed - settled) / (-settled)) / rate;
      travelled = settled * stop_s + (old_speed - settled) * (1.0 - exp(-rate * stop_s)) / rate;
    } else {
      stop_s = -old_speed / accel;
      travelled = old_speed * stop_s + 0.5 * accel * stop_s * stop_s;
    }
    new_speed = 0.0;
  }

  motor->angle_rad += travelled;
  motor->speed_rad_s = new_speed;
}

double sfemu_motor_speed_rad_s(const sfemu_motor *motor) { return motor->speed_rad_s; }

double sfemu_motor_current_amps(const sfemu_motor *motor) { return motor->current_amps; }

double sfemu_motor_angle_rad(const sfemu_motor *motor) { return motor->angle_rad; }

double sfemu_motor_output_angle_rad(const sfemu_motor *motor) {
  return motor->valid ? motor->angle_rad / motor->params.gear_ratio : 0.0;
}
