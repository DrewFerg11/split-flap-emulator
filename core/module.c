/* Module description, seeded variation and assembly: see module.h. */

#include "module.h"

#include <limits.h>
#include <math.h>
#include <string.h>

#include "rng.h"

/* The 200 mm class's full-duty move current from the bench table; the other
 * numbers stay at the shared defaults until the larger drum is calibrated. */
#define SFEMU_200MM_FULL_DUTY_MOVE_AMPS 0.130

void sfemu_module_desc_defaults(sfemu_module_desc *desc, sfemu_size_class size) {
  memset(desc, 0, sizeof(*desc));
  desc->size = size;

  sfemu_drum_params drum;
  sfemu_drum_params_default(&drum);
  desc->flaps = drum.flaps;
  desc->counts_per_revolution = drum.counts_per_revolution;
  desc->direction = drum.direction;
  desc->hall_offset_degrees = drum.hall_edge_to_flap0_deg;
  desc->backlash_degrees = drum.backlash_deg;

  sfemu_motor_params_default(&desc->motor);
  sfemu_current_params_default(&desc->current);
  if (size == SFEMU_SIZE_200MM) {
    desc->current.full_duty_move_amps = SFEMU_200MM_FULL_DUTY_MOVE_AMPS;
  }

  desc->variation.winding_ohms_fraction = 0.05;
  desc->variation.back_emf_fraction = 0.05;
  desc->variation.friction_fraction = 0.10;
  desc->variation.backlash_fraction = 0.20;
  desc->variation.hall_offset_degrees = 0.5;
}

int sfemu_module_desc_from_hw(sfemu_module_desc *desc, const sfemu_hw_module *hw,
                              uint32_t scenario_seed, uint32_t module_index) {
  if (!(hw->counts_per_revolution >= 1.0) || hw->counts_per_revolution > (double)INT32_MAX) {
    return -1;
  }

  sfemu_module_desc_defaults(desc, hw->size);
  desc->flaps = hw->flaps;
  desc->direction = hw->direction;
  desc->counts_per_revolution = (int32_t)lround(hw->counts_per_revolution);
  desc->hall_offset_degrees = hw->hall_offset_degrees;
  desc->backlash_degrees = hw->backlash_degrees;

  if (hw->has_uid) {
    memcpy(desc->uid, hw->uid, SFEMU_UID_BYTES);
  } else {
    /* Three words of a dedicated stream: reproducible, and independent of
     * the mechanics stream so a UID never shifts the variation draws. */
    sfemu_rng rng;
    sfemu_rng_init(&rng,
                   sfemu_rng_seed_for(scenario_seed, module_index, SFEMU_RNG_PURPOSE_MODULE_UID));
    for (size_t word = 0; word < SFEMU_UID_BYTES / 4; word++) {
      uint32_t value = sfemu_rng_next(&rng);
      for (size_t byte = 0; byte < 4; byte++) {
        desc->uid[4 * word + byte] = (uint8_t)(value >> (8 * byte));
      }
    }
  }
  return 0;
}

static int fraction_ok(double fraction) {
  return isfinite(fraction) && fraction >= 0.0 && fraction < 0.5;
}

int sfemu_module_desc_validate(const sfemu_module_desc *desc) {
  if (desc->size != SFEMU_SIZE_33MM && desc->size != SFEMU_SIZE_200MM) {
    return -1;
  }
  if (desc->flaps < 1 || desc->counts_per_revolution < 1) {
    return -1;
  }
  if (desc->direction != 1 && desc->direction != -1) {
    return -1;
  }
  if (!isfinite(desc->hall_offset_degrees) || !isfinite(desc->backlash_degrees) ||
      desc->backlash_degrees < 0.0) {
    return -1;
  }
  if (!sfemu_motor_params_valid(&desc->motor) || !sfemu_current_params_valid(&desc->current)) {
    return -1;
  }
  if (!fraction_ok(desc->variation.winding_ohms_fraction) ||
      !fraction_ok(desc->variation.back_emf_fraction) ||
      !fraction_ok(desc->variation.friction_fraction) ||
      !fraction_ok(desc->variation.backlash_fraction) ||
      !isfinite(desc->variation.hall_offset_degrees) || desc->variation.hall_offset_degrees < 0.0) {
    return -1;
  }
  return 0;
}

/* A draw in [-1, 1] with a fixed resolution, so the value is exactly the
 * same on every platform. */
static double draw_signed(sfemu_rng *rng) {
  return ((double)sfemu_rng_below(rng, 2000001u) - 1000000.0) / 1000000.0;
}

int sfemu_module_realize(sfemu_module_truth *truth, const sfemu_module_desc *desc,
                         uint32_t scenario_seed, uint32_t module_index) {
  if (sfemu_module_desc_validate(desc) != 0) {
    return -1;
  }

  sfemu_rng rng;
  sfemu_rng_init(
      &rng, sfemu_rng_seed_for(scenario_seed, module_index, SFEMU_RNG_PURPOSE_MECHANICS_VARIATION));

  /* The draws are taken in a fixed order, every time, even for a spread of
   * zero, so adding a variation later never reshuffles the existing ones. */
  double ohms = draw_signed(&rng);
  double emf = draw_signed(&rng);
  double friction = draw_signed(&rng);
  double backlash = draw_signed(&rng);
  double hall = draw_signed(&rng);

  memset(truth, 0, sizeof(*truth));
  memcpy(truth->uid, desc->uid, SFEMU_UID_BYTES);
  truth->size = desc->size;

  truth->motor = desc->motor;
  truth->motor.winding_ohms *= 1.0 + desc->variation.winding_ohms_fraction * ohms;
  truth->motor.back_emf_vs_rad *= 1.0 + desc->variation.back_emf_fraction * emf;
  double friction_scale = 1.0 + desc->variation.friction_fraction * friction;
  truth->motor.static_friction_nm *= friction_scale;
  truth->motor.kinetic_friction_nm *= friction_scale;

  sfemu_drum_params_default(&truth->drum);
  truth->drum.counts_per_revolution = desc->counts_per_revolution;
  truth->drum.flaps = desc->flaps;
  truth->drum.direction = desc->direction;
  truth->drum.hall_edge_to_flap0_deg =
      desc->hall_offset_degrees + desc->variation.hall_offset_degrees * hall;
  truth->drum.backlash_deg =
      desc->backlash_degrees * (1.0 + desc->variation.backlash_fraction * backlash);

  truth->current = desc->current;
  return sfemu_motor_params_valid(&truth->motor) ? 0 : -1;
}

int sfemu_module_init(sfemu_module *module, const sfemu_module_truth *truth) {
  sfemu_module initialized = {0};
  if (sfemu_motor_init(&initialized.motor, &truth->motor) != 0 ||
      sfemu_current_init(&initialized.current, &truth->current) != 0) {
    return -1;
  }
  initialized.truth = *truth;
  sfemu_drum_init(&initialized.drum, &truth->drum);
  initialized.settings.duty_limit = 1.0;
  initialized.settings.ramp_starts = true;
  *module = initialized;
  return 0;
}

void sfemu_module_apply_settings(sfemu_module *module, const sfemu_module_settings *settings) {
  double limit = settings->duty_limit;
  if (!(limit >= 0.0)) {
    limit = 0.0;
  } else if (limit > 1.0) {
    limit = 1.0;
  }
  module->settings.duty_limit = limit;
  module->settings.ramp_starts = settings->ramp_starts;
}

void sfemu_module_set_drive(sfemu_module *module, double duty) {
  const double limit = module->settings.duty_limit;
  if (duty > limit) {
    duty = limit;
  } else if (duty < -limit) {
    duty = -limit;
  }
  sfemu_motor_set_drive(&module->motor, duty);
}

void sfemu_module_step(sfemu_module *module, vclock_time_t dt_ns) {
  const sfemu_motor_mode mode = module->motor.mode;
  const double duty = module->motor.drive_duty;
  if (module->motor_disconnected)
    sfemu_motor_coast(&module->motor);
  if (module->jammed)
    module->motor.speed_rad_s = 0.0;
  else
    sfemu_motor_step(&module->motor, dt_ns);
  sfemu_drum_follow(&module->drum, sfemu_motor_output_angle_rad(&module->motor));
  sfemu_current_sense_update(&module->current, &module->motor, module->settings.ramp_starts, dt_ns);
  if (module->motor_disconnected) {
    module->motor.mode = mode;
    module->motor.drive_duty = duty;
  }
}
