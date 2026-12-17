/* Per-module description, seeded variation and the hidden-mechanics
 * guarantee (plan P3.4). */

#include "acutest.h"
#include "module.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* Field-wise comparison: the parameter structs carry padding, so memcmp on
 * the whole struct would compare bytes that mean nothing. */
static int motor_params_equal(const sfemu_motor_params *a, const sfemu_motor_params *b) {
  return a->supply_volts == b->supply_volts && a->winding_ohms == b->winding_ohms &&
         a->back_emf_vs_rad == b->back_emf_vs_rad &&
         a->rotor_inertia_kgm2 == b->rotor_inertia_kgm2 &&
         a->drum_inertia_kgm2 == b->drum_inertia_kgm2 &&
         a->static_friction_nm == b->static_friction_nm &&
         a->kinetic_friction_nm == b->kinetic_friction_nm &&
         a->viscous_nm_s_rad == b->viscous_nm_s_rad && a->gear_ratio == b->gear_ratio;
}

static int drum_params_equal(const sfemu_drum_params *a, const sfemu_drum_params *b) {
  return a->counts_per_revolution == b->counts_per_revolution && a->flaps == b->flaps &&
         a->hall_edge_to_flap0_deg == b->hall_edge_to_flap0_deg &&
         a->hall_magnet_width_deg == b->hall_magnet_width_deg &&
         a->backlash_deg == b->backlash_deg && a->slip_ratio == b->slip_ratio &&
         a->direction == b->direction;
}

static int current_params_equal(const sfemu_current_params *a, const sfemu_current_params *b) {
  return a->shunt_ohms == b->shunt_ohms && a->adc_bits == b->adc_bits &&
         a->adc_full_scale_v == b->adc_full_scale_v &&
         a->unramped_start_amps == b->unramped_start_amps &&
         a->ramped_move_peak_amps == b->ramped_move_peak_amps &&
         a->full_duty_move_amps == b->full_duty_move_amps && a->stall_amps == b->stall_amps &&
         a->stall_timeout_ns == b->stall_timeout_ns && a->start_inrush_ns == b->start_inrush_ns;
}

static int truth_equal(const sfemu_module_truth *a, const sfemu_module_truth *b) {
  return memcmp(a->uid, b->uid, SFEMU_UID_BYTES) == 0 && a->size == b->size &&
         motor_params_equal(&a->motor, &b->motor) && drum_params_equal(&a->drum, &b->drum) &&
         current_params_equal(&a->current, &b->current);
}

static void test_variation_is_reproducible_and_seed_dependent(void) {
  sfemu_module_desc desc;
  sfemu_module_desc_defaults(&desc, SFEMU_SIZE_33MM);

  sfemu_module_truth first;
  sfemu_module_truth again;
  sfemu_module_truth other_seed;
  sfemu_module_truth other_index;
  TEST_CHECK(sfemu_module_realize(&first, &desc, 1234u, 0) == 0);
  TEST_CHECK(sfemu_module_realize(&again, &desc, 1234u, 0) == 0);
  TEST_CHECK(sfemu_module_realize(&other_seed, &desc, 1235u, 0) == 0);
  TEST_CHECK(sfemu_module_realize(&other_index, &desc, 1234u, 1) == 0);

  /* Same seed and index: identical, however often it is drawn. */
  TEST_CHECK(truth_equal(&first, &again));
  /* A different seed, or a different module under one seed, differs. */
  TEST_CHECK(!truth_equal(&first, &other_seed));
  TEST_CHECK(!truth_equal(&first, &other_index));
  TEST_CHECK(first.motor.winding_ohms != other_seed.motor.winding_ohms);
  TEST_CHECK(first.drum.backlash_deg != other_index.drum.backlash_deg);
}

static void test_variation_stays_inside_the_spread(void) {
  sfemu_module_desc desc;
  sfemu_module_desc_defaults(&desc, SFEMU_SIZE_33MM);

  for (uint32_t index = 0; index < 500; index++) {
    sfemu_module_truth truth;
    TEST_CHECK(sfemu_module_realize(&truth, &desc, 99u, index) == 0);

    double ohms = truth.motor.winding_ohms / desc.motor.winding_ohms;
    TEST_CHECK(fabs(ohms - 1.0) <= desc.variation.winding_ohms_fraction + 1e-12);
    double emf = truth.motor.back_emf_vs_rad / desc.motor.back_emf_vs_rad;
    TEST_CHECK(fabs(emf - 1.0) <= desc.variation.back_emf_fraction + 1e-12);
    double friction = truth.motor.static_friction_nm / desc.motor.static_friction_nm;
    TEST_CHECK(fabs(friction - 1.0) <= desc.variation.friction_fraction + 1e-12);
    /* One friction draw scales both, so the ratio the bench tuned survives. */
    TEST_CHECK(fabs(truth.motor.kinetic_friction_nm / truth.motor.static_friction_nm -
                    desc.motor.kinetic_friction_nm / desc.motor.static_friction_nm) < 1e-12);
    TEST_CHECK(fabs(truth.drum.hall_edge_to_flap0_deg - desc.hall_offset_degrees) <=
               desc.variation.hall_offset_degrees + 1e-12);
    TEST_CHECK(truth.drum.backlash_deg >= 0.0);
  }
}

static void test_zero_spread_gives_the_nominal_module(void) {
  sfemu_module_desc desc;
  sfemu_module_desc_defaults(&desc, SFEMU_SIZE_33MM);
  memset(&desc.variation, 0, sizeof(desc.variation));

  sfemu_module_truth truth;
  TEST_CHECK(sfemu_module_realize(&truth, &desc, 7u, 3) == 0);
  TEST_CHECK(motor_params_equal(&truth.motor, &desc.motor));
  TEST_CHECK(truth.drum.hall_edge_to_flap0_deg == desc.hall_offset_degrees);
  TEST_CHECK(truth.drum.backlash_deg == desc.backlash_degrees);
}

static void test_size_classes_select_their_table_row(void) {
  sfemu_module_desc small;
  sfemu_module_desc large;
  sfemu_module_desc_defaults(&small, SFEMU_SIZE_33MM);
  sfemu_module_desc_defaults(&large, SFEMU_SIZE_200MM);

  TEST_CHECK(small.current.full_duty_move_amps == 0.089);
  TEST_CHECK(large.current.full_duty_move_amps == 0.130);

  sfemu_module_truth truth;
  TEST_CHECK(sfemu_module_realize(&truth, &large, 5u, 0) == 0);
  TEST_CHECK(truth.size == SFEMU_SIZE_200MM);
  TEST_CHECK(truth.current.full_duty_move_amps == 0.130);
}

static void test_invalid_descriptions_are_rejected(void) {
  sfemu_module_truth truth;
  sfemu_module_desc desc;

  sfemu_module_desc_defaults(&desc, SFEMU_SIZE_33MM);
  desc.direction = 2;
  TEST_CHECK(sfemu_module_realize(&truth, &desc, 1u, 0) == -1);

  sfemu_module_desc_defaults(&desc, SFEMU_SIZE_33MM);
  desc.flaps = 0;
  TEST_CHECK(sfemu_module_desc_validate(&desc) == -1);

  sfemu_module_desc_defaults(&desc, SFEMU_SIZE_33MM);
  desc.variation.friction_fraction = 0.9;
  TEST_CHECK(sfemu_module_desc_validate(&desc) == -1);

  sfemu_module_desc_defaults(&desc, SFEMU_SIZE_33MM);
  desc.motor.winding_ohms = 0.0;
  TEST_CHECK(sfemu_module_desc_validate(&desc) == -1);

  sfemu_module_desc_defaults(&desc, SFEMU_SIZE_33MM);
  desc.current.adc_bits = 17;
  TEST_CHECK(sfemu_module_realize(&truth, &desc, 1u, 0) == -1);

  sfemu_module_desc_defaults(&desc, SFEMU_SIZE_33MM);
  desc.motor.static_friction_nm = -1.0;
  TEST_CHECK(sfemu_module_realize(&truth, &desc, 1u, 0) == -1);

  sfemu_module_desc_defaults(&desc, SFEMU_SIZE_33MM);
  TEST_ASSERT(sfemu_module_realize(&truth, &desc, 1u, 0) == 0);
  sfemu_module module;
  TEST_ASSERT(sfemu_module_init(&module, &truth) == 0);
  truth.current.adc_bits = 17;
  TEST_CHECK(sfemu_module_init(&module, &truth) == -1);
  TEST_CHECK(module.truth.current.adc_bits == 12);
  truth.current.adc_bits = 12;
  truth.motor.rotor_inertia_kgm2 = -1.0;
  TEST_CHECK(sfemu_module_init(&module, &truth) == -1);
}

/* The acceptance test: whatever the firmware does, the true values stay. */
static void test_firmware_settings_never_change_true_values(void) {
  sfemu_module_desc desc;
  sfemu_module_desc_defaults(&desc, SFEMU_SIZE_200MM);

  sfemu_module_truth truth;
  TEST_CHECK(sfemu_module_realize(&truth, &desc, 2024u, 5) == 0);
  sfemu_module_truth before = truth;

  sfemu_module module;
  TEST_ASSERT(sfemu_module_init(&module, &truth) == 0);

  const sfemu_module_settings variants[] = {
      {0.2, false}, {1.0, true}, {0.0, false}, {5.0, true}, {-3.0, false},
  };
  const vclock_time_t step_ns = 1000000; /* 1 ms */

  for (size_t v = 0; v < sizeof(variants) / sizeof(variants[0]); v++) {
    sfemu_module_apply_settings(&module, &variants[v]);
    sfemu_module_set_drive(&module, 1.0);

    /* The settings do take effect: the duty ceiling bounds the command. */
    TEST_CHECK(module.motor.drive_duty <= module.settings.duty_limit + 1e-12);

    for (int i = 0; i < 400; i++) {
      sfemu_module_step(&module, step_ns);
    }
    sfemu_motor_brake(&module.motor);
    for (int i = 0; i < 50; i++) {
      sfemu_module_step(&module, step_ns);
    }
    sfemu_motor_coast(&module.motor);
    sfemu_module_set_drive(&module, -1.0);
    for (int i = 0; i < 50; i++) {
      sfemu_module_step(&module, step_ns);
    }

    /* The module's own record and the parameters inside each model are
     * exactly the realized values, after every firmware operation. */
    TEST_CHECK(truth_equal(&module.truth, &before));
    TEST_CHECK(motor_params_equal(&module.motor.params, &before.motor));
    TEST_CHECK(drum_params_equal(&module.drum.params, &before.drum));
    TEST_CHECK(current_params_equal(&module.current.params, &before.current));
  }

  /* The ceiling is a real setting: 0.2 limits what 1.0 commands. */
  sfemu_module_settings limited = {0.2, false};
  sfemu_module_apply_settings(&module, &limited);
  sfemu_module_set_drive(&module, 1.0);
  TEST_CHECK(module.motor.drive_duty == 0.2);

  /* Out-of-range settings clamp rather than pass through. */
  sfemu_module_settings wild = {5.0, true};
  sfemu_module_apply_settings(&module, &wild);
  TEST_CHECK(module.settings.duty_limit == 1.0);
}

static void test_module_description_loads_from_hardware_config(void) {
  const char *text = "{\"schema\":1,\"rows\":1,\"modules\":["
                     "{\"row\":0,\"counts_per_revolution\":10856,\"hall_offset_degrees\":-2.0,"
                     "\"backlash_degrees\":0.5,\"size\":\"200mm\",\"flaps\":40,\"direction\":-1,"
                     "\"uid\":\"0123456789abcdef01234567\"},"
                     "{\"row\":0,\"counts_per_revolution\":10856,\"hall_offset_degrees\":-2.0,"
                     "\"backlash_degrees\":0.5}]}";

  sfemu_hw_config config;
  char error[160];
  TEST_CHECK(sfemu_hw_load(&config, text, strlen(text), error, sizeof(error)) == 0);
  TEST_MSG("%s", error);
  TEST_CHECK(config.module_count == 2);

  sfemu_module_desc described;
  TEST_CHECK(sfemu_module_desc_from_hw(&described, &config.modules[0], 11u, 0) == 0);
  TEST_CHECK(described.size == SFEMU_SIZE_200MM);
  TEST_CHECK(described.flaps == 40);
  TEST_CHECK(described.direction == -1);
  TEST_CHECK(described.current.full_duty_move_amps == 0.130);
  const uint8_t expected_uid[SFEMU_UID_BYTES] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xab,
                                                 0xcd, 0xef, 0x01, 0x23, 0x45, 0x67};
  TEST_CHECK(memcmp(described.uid, expected_uid, SFEMU_UID_BYTES) == 0);

  /* The second entry gives no optional keys: the documented defaults. */
  sfemu_module_desc defaulted;
  sfemu_module_desc defaulted_again;
  sfemu_module_desc defaulted_other;
  TEST_CHECK(sfemu_module_desc_from_hw(&defaulted, &config.modules[1], 11u, 1) == 0);
  TEST_CHECK(defaulted.size == SFEMU_SIZE_33MM);
  TEST_CHECK(defaulted.flaps == 52);
  TEST_CHECK(defaulted.direction == 1);

  /* Its UID is derived from seed and index: reproducible, and distinct. */
  TEST_CHECK(sfemu_module_desc_from_hw(&defaulted_again, &config.modules[1], 11u, 1) == 0);
  TEST_CHECK(sfemu_module_desc_from_hw(&defaulted_other, &config.modules[1], 12u, 1) == 0);
  TEST_CHECK(memcmp(defaulted.uid, defaulted_again.uid, SFEMU_UID_BYTES) == 0);
  TEST_CHECK(memcmp(defaulted.uid, defaulted_other.uid, SFEMU_UID_BYTES) != 0);

  sfemu_hw_config_free(&config);
}

static void test_bad_optional_keys_are_rejected(void) {
  const char *cases[] = {
      "\"size\":\"500mm\"",
      "\"size\":33",
      "\"flaps\":0",
      "\"flaps\":2.5",
      "\"direction\":0",
      "\"uid\":\"0123\"",
      "\"uid\":\"zz23456789abcdef01234567\"",
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    char text[512];
    snprintf(text, sizeof(text),
             "{\"schema\":1,\"rows\":1,\"modules\":[{\"row\":0,\"counts_per_revolution\":24,"
             "\"hall_offset_degrees\":1,\"backlash_degrees\":1,%s}]}",
             cases[i]);
    sfemu_hw_config config;
    char error[160];
    if (!TEST_CHECK(sfemu_hw_load(&config, text, strlen(text), error, sizeof(error)) == -1)) {
      TEST_MSG("accepted: %s", cases[i]);
      sfemu_hw_config_free(&config);
    }
  }
}

/* Whether a module's drum turns at all within half a second of virtual time
 * at a drive duty, from rest. */
static int module_starts_at(const sfemu_module_truth *truth, double duty) {
  sfemu_module module;
  if (sfemu_module_init(&module, truth) != 0) {
    return -1;
  }
  sfemu_module_set_drive(&module, duty);
  for (int step = 0; step < 500; step++) {
    sfemu_module_step(&module, 1000000LL);
  }
  return sfemu_motor_speed_rad_s(&module.motor) > 0.0;
}

/* The firmware starts every move and every homing at its slow duty (20 %),
 * and the bench modules start there. Every module the default variation can
 * produce must break away at that duty, including the worst corner (winding
 * +5 %, back-EMF -5 %, friction +10 %) with margin, and none may start at a
 * duty far below it. */
static void test_every_module_starts_at_the_firmware_slow_duty(void) {
  sfemu_module_desc desc;
  sfemu_module_desc_defaults(&desc, SFEMU_SIZE_33MM);

  for (uint32_t index = 0; index < 300; index++) {
    sfemu_module_truth truth;
    TEST_CHECK(sfemu_module_realize(&truth, &desc, 4242u, index) == 0);
    TEST_CHECK(truth.motor.kinetic_friction_nm <= truth.motor.static_friction_nm);
    if (!TEST_CHECK(module_starts_at(&truth, 0.20) == 1)) {
      TEST_MSG("module %u does not start at 20 %%", index);
    }
    if (!TEST_CHECK(module_starts_at(&truth, 0.05) == 0)) {
      TEST_MSG("module %u starts at 5 %%", index);
    }
  }

  /* The worst corner of the spread, built by hand, keeps a margin of 1.3:
   * 20 % applies at least 1.3 times the break-away torque. */
  sfemu_module_truth worst;
  TEST_CHECK(sfemu_module_realize(&worst, &desc, 1u, 0) == 0);
  worst.motor = desc.motor;
  worst.motor.winding_ohms *= 1.0 + desc.variation.winding_ohms_fraction;
  worst.motor.back_emf_vs_rad *= 1.0 - desc.variation.back_emf_fraction;
  worst.motor.static_friction_nm *= 1.0 + desc.variation.friction_fraction;
  worst.motor.kinetic_friction_nm *= 1.0 + desc.variation.friction_fraction;
  const double applied =
      worst.motor.back_emf_vs_rad * 0.20 * worst.motor.supply_volts / worst.motor.winding_ohms;
  TEST_CHECK(applied >= 1.3 * worst.motor.static_friction_nm);
  TEST_CHECK(module_starts_at(&worst, 0.20) == 1);
}

TEST_LIST = {
    {"every module starts at the firmware slow duty",
     test_every_module_starts_at_the_firmware_slow_duty},
    {"variation reproducible and seed dependent",
     test_variation_is_reproducible_and_seed_dependent},
    {"variation stays inside the spread", test_variation_stays_inside_the_spread},
    {"zero spread gives the nominal module", test_zero_spread_gives_the_nominal_module},
    {"size classes select their table row", test_size_classes_select_their_table_row},
    {"invalid descriptions rejected", test_invalid_descriptions_are_rejected},
    {"firmware settings never change true values", test_firmware_settings_never_change_true_values},
    {"description loads from hardware config", test_module_description_loads_from_hardware_config},
    {"bad optional keys rejected", test_bad_optional_keys_are_rejected},
    {NULL, NULL},
};
