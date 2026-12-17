/* Motor model tests: analytic speed and current, the start-up threshold from
 * static friction, brake versus coast overshoot (plan P3.1). */

#include "acutest.h"
#include "motor.h"
#include "vclock.h"

#include <math.h>

/* Ten microseconds of virtual time per step, the module process's physics
 * step; the mechanical time constant (J*R/ke^2 ~ 3.2 ms with zero friction)
 * is over 300 of them, so the integration error stays below a percent. */
#define DT_NS 10000LL

static void step_for(sfemu_motor *motor, long steps) {
  for (long i = 0; i < steps; i++) {
    sfemu_motor_step(motor, DT_NS);
  }
}

/* A frictionless parameter set for the analytic closed forms. */
static void frictionless_params(sfemu_motor_params *params) {
  sfemu_motor_params_default(params);
  params->static_friction_nm = 0.0;
  params->kinetic_friction_nm = 0.0;
  params->viscous_nm_s_rad = 0.0;
}

static void test_stall_current_and_rest_with_stiction(void) {
  sfemu_motor_params params;
  sfemu_motor_params_default(&params);
  sfemu_motor motor;
  sfemu_motor_init(&motor, &params);

  sfemu_motor_set_drive(&motor, 0.05);
  sfemu_motor_step(&motor, DT_NS);
  /* Locked-rotor current is terminal voltage over winding resistance. */
  TEST_CHECK(fabs(sfemu_motor_current_amps(&motor) - (0.05 * 12.0 / 6.0)) < 0.01);
  /* A 5 % duty applies 0.36 mNm, below the 0.82 mNm break-away torque (and
   * below even the weakest friction a module's +-10 % draw leaves). */
  step_for(&motor, 2000);
  TEST_CHECK(sfemu_motor_speed_rad_s(&motor) == 0.0);
  TEST_CHECK(sfemu_motor_angle_rad(&motor) == 0.0);
}

/* The firmware's duties: slow 20 %, home 25 % and fast 40 %. Every move and
 * every homing starts at the slow duty, so 20 % has to break away. */
static void test_firmware_default_duties_start_from_rest(void) {
  const double duties[] = {0.20, 0.25, 0.40};
  for (size_t i = 0; i < sizeof(duties) / sizeof(duties[0]); i++) {
    sfemu_motor_params params;
    sfemu_motor_params_default(&params);
    sfemu_motor motor;
    sfemu_motor_init(&motor, &params);

    sfemu_motor_set_drive(&motor, duties[i]);
    step_for(&motor, 500);
    if (!TEST_CHECK(sfemu_motor_speed_rad_s(&motor) > 0.0)) {
      TEST_MSG("duty %.2f did not break away", duties[i]);
    }
  }
}

/* The start-up threshold is exactly where static friction equals the applied
 * torque ke * duty * V / R: just under it the shaft holds, just over it
 * turns. This ties the behaviour to the parameters rather than to a duty. */
static void test_breakaway_threshold_is_static_friction_over_torque_per_duty(void) {
  sfemu_motor_params params;
  sfemu_motor_params_default(&params);
  const double torque_per_duty = params.back_emf_vs_rad * params.supply_volts / params.winding_ohms;
  const double threshold = params.static_friction_nm / torque_per_duty;
  /* The default sits well below the firmware's 20 % slow duty and above
   * zero, so a stalled drive is still possible. */
  TEST_CHECK(threshold > 0.05);
  TEST_CHECK(threshold < 0.20 / 1.4);

  const double factors[] = {0.98, 1.02};
  for (int i = 0; i < 2; i++) {
    sfemu_motor motor;
    sfemu_motor_init(&motor, &params);
    sfemu_motor_set_drive(&motor, threshold * factors[i]);
    step_for(&motor, 500);
    TEST_CHECK((sfemu_motor_speed_rad_s(&motor) > 0.0) == (i == 1));
  }
}

/* Running friction never exceeds break-away friction, and a running shaft
 * needs less than a stopped one to be driven: the default is consistent with
 * the bench running torque of about ke * 89 mA = 0.32 mNm (core/current.h). */
static void test_default_friction_ordering_and_running_torque(void) {
  sfemu_motor_params params;
  sfemu_motor_params_default(&params);
  TEST_CHECK(params.kinetic_friction_nm <= params.static_friction_nm);
  TEST_CHECK(params.kinetic_friction_nm > 0.0);
  const double running_nm = params.back_emf_vs_rad * 0.089;
  TEST_CHECK(params.kinetic_friction_nm <= running_nm);
  TEST_CHECK(params.kinetic_friction_nm >= 0.5 * running_nm);
  TEST_CHECK(params.viscous_nm_s_rad <= 5.0e-6);
}

static void test_no_load_speed_matches_analytic(void) {
  sfemu_motor_params params;
  frictionless_params(&params);
  sfemu_motor motor;
  sfemu_motor_init(&motor, &params);

  sfemu_motor_set_drive(&motor, 1.0);
  /* Mechanical time constant J*R/ke^2 with zero friction; speed climbs as
   * omega_inf * (1 - exp(-t/tau)). */
  const double inertia = params.rotor_inertia_kgm2 +
                         params.drum_inertia_kgm2 / (params.gear_ratio * params.gear_ratio);
  const double tau =
      inertia * params.winding_ohms / (params.back_emf_vs_rad * params.back_emf_vs_rad);
  /* Two time constants in: well short of the final speed, so the shape of
   * the rise is what is checked. */
  const double seconds = 2.0 * tau;
  const double expected =
      params.supply_volts / params.back_emf_vs_rad * (1.0 - exp(-seconds / tau));
  step_for(&motor, (long)(seconds / (DT_NS * 1e-9)));
  TEST_CHECK(fabs(sfemu_motor_speed_rad_s(&motor) - expected) < 0.01 * expected);
}

static void test_duty_maps_to_terminal_voltage(void) {
  sfemu_motor_params params;
  frictionless_params(&params);
  sfemu_motor motor;
  sfemu_motor_init(&motor, &params);

  sfemu_motor_set_drive(&motor, 0.1);
  TEST_CHECK(fabs(sfemu_motor_terminal_volts(&motor) - 1.2) < 1e-9);
  /* At steady state the back-EMF equals the terminal voltage, so the speed
   * is duty times the no-load speed; a 0.1 duty run against a 1.0 run
   * agrees with that ratio. */
  step_for(&motor, 400000);
  const double slow = sfemu_motor_speed_rad_s(&motor);
  TEST_CHECK(fabs(sfemu_motor_current_amps(&motor)) < 0.02);

  sfemu_motor_init(&motor, &params);
  sfemu_motor_set_drive(&motor, 1.0);
  step_for(&motor, 400000);
  const double fast = sfemu_motor_speed_rad_s(&motor);
  TEST_CHECK(fabs(slow / fast - 0.1) < 0.02);
}

static void test_brake_shorts_and_decays_analytically(void) {
  sfemu_motor_params params;
  frictionless_params(&params);
  sfemu_motor motor;
  sfemu_motor_init(&motor, &params);

  sfemu_motor_set_drive(&motor, 1.0);
  step_for(&motor, 400000);
  const double spun_up = sfemu_motor_speed_rad_s(&motor);

  sfemu_motor_brake(&motor);
  sfemu_motor_step(&motor, DT_NS);
  /* A shorted winding sees terminal voltage zero, so the current is
   * -ke*omega/R and the torque brakes with the same time constant. */
  const double expected_current = -params.back_emf_vs_rad * spun_up / params.winding_ohms;
  TEST_CHECK(fabs(sfemu_motor_current_amps(&motor) - expected_current) <
             0.01 * fabs(expected_current));

  const double inertia = params.rotor_inertia_kgm2 +
                         params.drum_inertia_kgm2 / (params.gear_ratio * params.gear_ratio);
  const double tau =
      inertia * params.winding_ohms / (params.back_emf_vs_rad * params.back_emf_vs_rad);
  const double after = 2.0 * tau;
  const long steps = (long)(after / (DT_NS * 1e-9));
  /* Run up first, then brake for 'after' seconds. */
  sfemu_motor_init(&motor, &params);
  sfemu_motor_set_drive(&motor, 1.0);
  step_for(&motor, 400000);
  sfemu_motor_brake(&motor);
  step_for(&motor, steps);
  const double expected = spun_up * exp(-after / tau);
  TEST_CHECK(fabs(sfemu_motor_speed_rad_s(&motor) - expected) < 0.02 * fabs(expected));
}

/* Braking and coasting bring a turning shaft to rest and stop there: the
 * speed never goes through zero into reverse, whatever the step size. */
static void test_brake_and_coast_stop_without_reversing(void) {
  const vclock_time_t steps_ns[] = {DT_NS, 200000LL, 5000000LL};
  const sfemu_motor_mode modes[] = {SFEMU_MOTOR_BRAKE, SFEMU_MOTOR_COAST};
  for (size_t s = 0; s < 3; s++) {
    for (size_t m = 0; m < 2; m++) {
      sfemu_motor_params params;
      sfemu_motor_params_default(&params);
      sfemu_motor motor;
      sfemu_motor_init(&motor, &params);
      sfemu_motor_set_drive(&motor, 1.0);
      step_for(&motor, 3000);
      TEST_CHECK(sfemu_motor_speed_rad_s(&motor) > 100.0);

      if (modes[m] == SFEMU_MOTOR_BRAKE) {
        sfemu_motor_brake(&motor);
      } else {
        sfemu_motor_coast(&motor);
      }
      int reversed = 0;
      for (long i = 0; i < 4000000 && sfemu_motor_speed_rad_s(&motor) != 0.0; i++) {
        sfemu_motor_step(&motor, steps_ns[s]);
        if (sfemu_motor_speed_rad_s(&motor) < 0.0) {
          reversed = 1;
          break;
        }
      }
      if (!TEST_CHECK(!reversed && sfemu_motor_speed_rad_s(&motor) == 0.0)) {
        TEST_MSG("step %lld ns mode %d: speed %.9g", (long long)steps_ns[s], (int)modes[m],
                 sfemu_motor_speed_rad_s(&motor));
      }
    }
  }
}

/* The clamp holds for a step as long as the mechanical time constant: a
 * strong brake at saturated speed must stop at zero, not jump through it. */
static void test_large_step_brake_and_coast_clamp_to_rest(void) {
  for (int bench = 0; bench < 2; bench++) {
    for (int coast = 0; coast < 2; coast++) {
      /* Without friction a coasting shaft never slows, so there is no zero to
       * cross: coasting is only checked with the bench friction. */
      if (coast && !bench) {
        continue;
      }
      sfemu_motor_params params;
      if (bench) {
        sfemu_motor_params_default(&params);
      } else {
        frictionless_params(&params);
      }
      sfemu_motor motor;
      TEST_CHECK(sfemu_motor_init(&motor, &params) == 0);
      sfemu_motor_set_drive(&motor, 1.0);
      step_for(&motor, 400000);
      TEST_CHECK(sfemu_motor_speed_rad_s(&motor) > 100.0);

      /* A brake at saturated speed stops the shaft within milliseconds, so a
       * single step of five seconds, far longer than the 3.2 ms mechanical
       * time constant, must land on zero rather than jump through it, with
       * or without friction. Friction alone, coasting, gets a longer step. */
      vclock_time_t big_step = 5000000000LL;
      if (coast) {
        sfemu_motor_coast(&motor);
        big_step = 100000000000LL;
      } else {
        sfemu_motor_brake(&motor);
      }
      sfemu_motor_step(&motor, big_step);
      if (!TEST_CHECK(sfemu_motor_speed_rad_s(&motor) == 0.0)) {
        TEST_MSG("bench %d coast %d: speed %.9g", bench, coast, sfemu_motor_speed_rad_s(&motor));
      }
      /* And it stays at rest on the next step. */
      sfemu_motor_step(&motor, big_step);
      TEST_CHECK(sfemu_motor_speed_rad_s(&motor) == 0.0);
    }
  }
}

static void test_non_finite_duty_cannot_poison_the_state(void) {
  sfemu_motor_params params;
  sfemu_motor_params_default(&params);
  sfemu_motor motor;
  TEST_CHECK(sfemu_motor_init(&motor, &params) == 0);

  sfemu_motor_set_drive(&motor, NAN);
  TEST_CHECK(motor.drive_duty == 0.0);
  step_for(&motor, 100);
  TEST_CHECK(sfemu_motor_speed_rad_s(&motor) == 0.0);
  TEST_CHECK(sfemu_motor_angle_rad(&motor) == 0.0);

  sfemu_motor_set_drive(&motor, INFINITY);
  TEST_CHECK(motor.drive_duty == 1.0);
  sfemu_motor_set_drive(&motor, -INFINITY);
  TEST_CHECK(motor.drive_duty == -1.0);
}

static void test_invalid_parameters_leave_the_motor_inert(void) {
  sfemu_motor_params good;
  sfemu_motor_params_default(&good);
  TEST_CHECK(sfemu_motor_params_valid(&good));

  sfemu_motor_params bad[5];
  for (int i = 0; i < 5; i++) {
    bad[i] = good;
  }
  bad[0].winding_ohms = NAN;
  bad[1].winding_ohms = 0.0;
  bad[2].static_friction_nm = -0.001;
  bad[3].supply_volts = INFINITY;
  bad[4].rotor_inertia_kgm2 = 0.0;
  bad[4].drum_inertia_kgm2 = 0.0;

  for (int i = 0; i < 5; i++) {
    TEST_CHECK(!sfemu_motor_params_valid(&bad[i]));
    sfemu_motor motor;
    TEST_CHECK(sfemu_motor_init(&motor, &bad[i]) == -1);
    TEST_CHECK(!motor.valid);
    sfemu_motor_set_drive(&motor, 1.0);
    step_for(&motor, 1000);
    /* Inert: nothing moves, and nothing became NaN. */
    TEST_CHECK(sfemu_motor_speed_rad_s(&motor) == 0.0);
    TEST_CHECK(sfemu_motor_angle_rad(&motor) == 0.0);
    TEST_CHECK(sfemu_motor_current_amps(&motor) == 0.0);
  }
}

/* A negative duty is the same drive the other way: the shaft turns backward
 * exactly as fast as the forward duty turns it forward, and a brake stops it
 * at zero without carrying it on into forward rotation. */
static void test_reverse_duty_mirrors_forward(void) {
  sfemu_motor_params params;
  sfemu_motor_params_default(&params);
  sfemu_motor forward;
  sfemu_motor reverse;
  sfemu_motor_init(&forward, &params);
  sfemu_motor_init(&reverse, &params);
  sfemu_motor_set_drive(&forward, 0.3);
  sfemu_motor_set_drive(&reverse, -0.3);
  step_for(&forward, 5000);
  step_for(&reverse, 5000);
  TEST_CHECK(sfemu_motor_speed_rad_s(&forward) > 100.0);
  TEST_CHECK(sfemu_motor_speed_rad_s(&reverse) == -sfemu_motor_speed_rad_s(&forward));
  TEST_CHECK(sfemu_motor_angle_rad(&reverse) == -sfemu_motor_angle_rad(&forward));
  TEST_CHECK(sfemu_motor_current_amps(&reverse) == -sfemu_motor_current_amps(&forward));

  sfemu_motor_brake(&reverse);
  step_for(&reverse, 5000);
  TEST_CHECK(sfemu_motor_speed_rad_s(&reverse) == 0.0);
}

static void test_coast_overshoots_brake(void) {
  sfemu_motor_params params;
  frictionless_params(&params);
  sfemu_motor motor;

  sfemu_motor_init(&motor, &params);
  sfemu_motor_set_drive(&motor, 1.0);
  step_for(&motor, 400000);
  const double spun_up = sfemu_motor_speed_rad_s(&motor);
  const double stopped_speed = spun_up * 0.01;

  /* From the same speed: brake until the dynamic braking has done its work
   * (speed under 1% of the spin-up), and coast the same number of steps
   * with the winding disconnected. The kept speed is the overshoot: the
   * coasting shaft never loses torque to the shorted winding, so it
   * travels several times farther. */
  sfemu_motor_brake(&motor);
  const double angle_at_brake = sfemu_motor_angle_rad(&motor);
  long steps = 0;
  while (steps < 40000 && sfemu_motor_speed_rad_s(&motor) > stopped_speed) {
    sfemu_motor_step(&motor, DT_NS);
    steps++;
  }
  TEST_CHECK(sfemu_motor_speed_rad_s(&motor) <= stopped_speed);
  const double braked_distance = sfemu_motor_angle_rad(&motor) - angle_at_brake;

  sfemu_motor_init(&motor, &params);
  sfemu_motor_set_drive(&motor, 1.0);
  step_for(&motor, 400000);
  const double angle_at_coast = sfemu_motor_angle_rad(&motor);
  sfemu_motor_coast(&motor);
  for (long i = 0; i < steps; i++) {
    sfemu_motor_step(&motor, DT_NS);
  }
  const double coasted_distance = sfemu_motor_angle_rad(&motor) - angle_at_coast;

  TEST_CHECK(steps > 1000);
  if (!TEST_CHECK(coasted_distance > 2.0 * braked_distance)) {
    TEST_MSG("steps=%ld braked_distance=%.6f coasted_distance=%.6f", steps, braked_distance,
             coasted_distance);
  }
}

TEST_LIST = {
    {"stall current and rest with stiction", test_stall_current_and_rest_with_stiction},
    {"firmware default duties start from rest", test_firmware_default_duties_start_from_rest},
    {"break-away threshold is static friction over torque per duty",
     test_breakaway_threshold_is_static_friction_over_torque_per_duty},
    {"default friction ordering and running torque",
     test_default_friction_ordering_and_running_torque},
    {"no-load speed matches analytic", test_no_load_speed_matches_analytic},
    {"duty maps to terminal voltage", test_duty_maps_to_terminal_voltage},
    {"brake shorts and decays analytically", test_brake_shorts_and_decays_analytically},
    {"brake and coast stop without reversing", test_brake_and_coast_stop_without_reversing},
    {"large step brake and coast clamp to rest", test_large_step_brake_and_coast_clamp_to_rest},
    {"non finite duty cannot poison the state", test_non_finite_duty_cannot_poison_the_state},
    {"invalid parameters leave the motor inert", test_invalid_parameters_leave_the_motor_inert},
    {"reverse duty mirrors forward", test_reverse_duty_mirrors_forward},
    {"coast overshoots brake", test_coast_overshoots_brake},
    {NULL, NULL}};
