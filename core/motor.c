/* DC motor and H-bridge implementation: see motor.h for the model. */

#include "motor.h"

#include <math.h>
#include <string.h>

void sfemu_motor_params_default(sfemu_motor_params *params) {
  params->supply_volts = 12.0;
  params->winding_ohms = 6.0;
  params->back_emf_vs_rad = 0.011;
  params->rotor_inertia_kgm2 = 2.0e-6;
  params->drum_inertia_kgm2 = 5.0e-5;
  /* Static friction: what a duty must overcome to start from rest. The
   * module firmware drives slow decay and starts every move at its slow duty
   * (20 %), and the bench modules start at 20 % and 25 %. At 20 % the motor
   * applies ke * 0.2 * 12 V / 6 ohm = 4.4 mNm (3.98 mNm for the worst
   * module the variation produces: winding +5 %, back-EMF -5 %), so 2.5 mNm
   * (2.75 mNm with the friction draw at +10 %) starts with a margin of 1.45
   * in that worst case. The bench only bounds this from above; nothing
   * measured says how low a duty still starts, so the value is kept near the
   * low side of what 20 % allows, and docs/module-model.md says which bench
   * reading would pin it down.
   *
   * Kinetic friction: the table in current.h reads about 89 mA moving at full
   * duty, which is ke * 89 mA = 1.0 mNm of running torque; viscous friction
   * takes about 0.2 mNm of it at the speeds a drum turns at, leaving
   * 0.8 mNm. */
  params->static_friction_nm = 0.0025;
  params->kinetic_friction_nm = 0.0008;
  params->viscous_nm_s_rad = 2.0e-6;
}

static double friction_torque(const sfemu_motor *motor, double speed) {
  const sfemu_motor_params *p = &motor->params;
  if (speed > 0.0) {
    return -(p->kinetic_friction_nm + p->viscous_nm_s_rad * speed);
  }
  if (speed < 0.0) {
    return p->kinetic_friction_nm - p->viscous_nm_s_rad * speed;
  }
  return 0.0;
}

int sfemu_motor_params_valid(const sfemu_motor_params *params) {
  const double all[] = {params->supply_volts,        params->winding_ohms,
                        params->back_emf_vs_rad,     params->rotor_inertia_kgm2,
                        params->drum_inertia_kgm2,   params->static_friction_nm,
                        params->kinetic_friction_nm, params->viscous_nm_s_rad};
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
         params->viscous_nm_s_rad >= 0.0;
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
  /* Written so a NaN fails the comparison and lands on zero, instead of
   * slipping past both clamps and poisoning every later step. */
  if (!(duty >= 0.0)) {
    duty = 0.0;
  }
  if (duty > 1.0) {
    duty = 1.0;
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

  /* Static friction holds the shaft at rest while the driving torque cannot
   * break away; the holding torque cancels the drive exactly. */
  double friction;
  if (motor->speed_rad_s == 0.0) {
    if (fabs(drive_torque) <= p->static_friction_nm) {
      friction = -drive_torque;
    } else {
      friction = drive_torque > 0.0 ? -p->static_friction_nm : p->static_friction_nm;
    }
  } else {
    friction = friction_torque(motor, motor->speed_rad_s);
  }

  const double total_inertia = p->rotor_inertia_kgm2 + p->drum_inertia_kgm2;
  const double angular_acceleration = (drive_torque + friction) / total_inertia;
  const double old_speed = motor->speed_rad_s;
  double new_speed = old_speed + angular_acceleration * dt;

  /* A step that would carry the speed through zero leaves the shaft at rest,
   * whatever the torque and however long the step: the linear step cannot
   * know where inside it the speed reached zero, so it stops there. Whether
   * the drive then breaks away in the other direction is decided by the next
   * step, at speed zero, against the static friction. Clamping on the sign
   * change alone (rather than on the torque) is what keeps this true for a
   * large step, where a strong brake would otherwise jump straight through. */
  if ((old_speed > 0.0 && new_speed <= 0.0) || (old_speed < 0.0 && new_speed >= 0.0)) {
    new_speed = 0.0;
  }

  /* Trapezoidal angle integration over the step. */
  motor->angle_rad += 0.5 * (old_speed + new_speed) * dt;
  motor->speed_rad_s = new_speed;
}

double sfemu_motor_speed_rad_s(const sfemu_motor *motor) { return motor->speed_rad_s; }

double sfemu_motor_current_amps(const sfemu_motor *motor) { return motor->current_amps; }

double sfemu_motor_angle_rad(const sfemu_motor *motor) { return motor->angle_rad; }
