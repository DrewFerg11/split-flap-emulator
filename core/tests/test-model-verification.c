/* Model verification without firmware (plan P3.5): a scripted driver homes
 * the drum repeatedly and recovers the true counts per revolution from what
 * a firmware could see; flap alignment is repeatable; one seed gives one
 * trace; and the motor, drum and sense obey conservation and monotonicity
 * properties across seeds and both size classes. Everything here goes
 * through the assembled module, the same way a firmware-facing consumer
 * does, so a regression in any model layer shows up. */

#include "acutest.h"
#include "module.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

#define TWO_PI 6.28318530717958647692

/* 10 microseconds per step: fine enough that a step moves a few tens of
 * counts at the highest speed, so edge sampling error stays small. */
#define STEP_NS 10000
/* Revolutions' worth of hall edges the driver collects. */
#define EDGES 21
/* Forty seconds: at the 0.8 duty the driver uses the drum makes about one
 * revolution a second (the bench motor's 78 rpm at full duty), and a 0.8 slip
 * stretches the 20 revolutions further. */
#define MAX_STEPS 4000000
/* The stopping phase uses a coarser step: it only has to watch the speed fall. */
#define STOP_STEP_NS 200000

static void make_module(sfemu_module *module, sfemu_size_class size, uint32_t seed, uint32_t index,
                        int direction) {
  sfemu_module_desc desc;
  sfemu_module_desc_defaults(&desc, size);
  desc.direction = direction;
  sfemu_module_truth truth;
  sfemu_module_realize(&truth, &desc, seed, index);
  TEST_ASSERT(sfemu_module_init(module, &truth) == 0);
}

typedef struct {
  int found;
  int32_t counts[EDGES]; /* encoder count when the hall goes low */
  int32_t flaps[EDGES];  /* flap in the window at that moment */
} homing_t;

/* The scripted driver: spin forward at `duty` and note the encoder count and
 * flap each time the hall goes low (the firmware's homing edge). */
static void collect_home_edges(sfemu_module *module, double duty, homing_t *out) {
  memset(out, 0, sizeof(*out));
  sfemu_module_set_drive(module, duty);

  bool seen_high = false;
  for (int step = 0; step < MAX_STEPS && out->found < EDGES; step++) {
    sfemu_module_step(module, STEP_NS);
    bool low = sfemu_drum_hall_low(&module->drum);
    if (!low) {
      seen_high = true; /* the first edge counts only after one clear gap */
    } else if (seen_high) {
      out->counts[out->found] = sfemu_drum_encoder_count(&module->drum);
      out->flaps[out->found] = sfemu_drum_flap_index(&module->drum);
      out->found++;
      seen_high = false;
    }
  }
}

static double counts_per_revolution_seen(const homing_t *homing) {
  double span = (double)homing->counts[homing->found - 1] - (double)homing->counts[0];
  return fabs(span) / (double)(homing->found - 1);
}

static void test_homing_recovers_true_counts_per_revolution(void) {
  const sfemu_size_class sizes[] = {SFEMU_SIZE_33MM, SFEMU_SIZE_200MM};
  for (size_t s = 0; s < 2; s++) {
    for (uint32_t index = 0; index < 4; index++) {
      for (int direction = -1; direction <= 1; direction += 2) {
        sfemu_module module;
        make_module(&module, sizes[s], 31u, index, direction);

        homing_t homing;
        collect_home_edges(&module, 0.8, &homing);
        if (!TEST_CHECK(homing.found == EDGES)) {
          TEST_MSG("size %zu module %u direction %d found %d edges", s, index, direction,
                   homing.found);
          continue;
        }

        double seen = counts_per_revolution_seen(&homing);
        double truth = (double)module.truth.drum.counts_per_revolution;
        /* Sampling a step late costs at most a step's counts at each end,
         * averaged over the revolutions: two counts is comfortably above
         * that and far below one flap. */
        if (!TEST_CHECK(fabs(seen - truth) < 2.0)) {
          TEST_MSG("size %zu module %u direction %d: seen %.3f, true %.0f", s, index, direction,
                   seen, truth);
        }
      }
    }
  }
}

/* Analytic case: with the drum turning slip times the shaft, a drum
 * revolution takes counts_per_revolution / slip encoder counts. */
static void test_slip_scales_counts_per_drum_revolution(void) {
  sfemu_module_desc desc;
  sfemu_module_desc_defaults(&desc, SFEMU_SIZE_33MM);
  sfemu_module_truth truth;
  sfemu_module_realize(&truth, &desc, 8u, 0);
  truth.drum.slip_ratio = 0.8;

  sfemu_module module;
  TEST_ASSERT(sfemu_module_init(&module, &truth) == 0);
  homing_t homing;
  collect_home_edges(&module, 0.8, &homing);
  TEST_ASSERT(homing.found == EDGES);

  double expected = (double)truth.drum.counts_per_revolution / 0.8;
  double seen = counts_per_revolution_seen(&homing);
  if (!TEST_CHECK(fabs(seen - expected) < 2.5)) {
    TEST_MSG("seen %.3f, expected %.3f", seen, expected);
  }
}

/* Flap alignment, stated without reference to where inside its window the
 * hall edge falls: the same flap shows at every home edge, and flaps advance
 * in order, one per counts_per_revolution / flaps counts. */
static void test_flap_alignment_is_repeatable_and_evenly_spaced(void) {
  for (uint32_t index = 0; index < 4; index++) {
    sfemu_module module;
    make_module(&module, SFEMU_SIZE_33MM, 47u, index, 1);

    homing_t homing;
    collect_home_edges(&module, 0.8, &homing);
    TEST_CHECK(homing.found == EDGES);
    for (int edge = 1; edge < homing.found; edge++) {
      TEST_CHECK(homing.flaps[edge] == homing.flaps[0]);
    }

    /* Walk one more revolution at a fine step, recording each flap change. */
    const int32_t flaps = module.truth.drum.flaps;
    int32_t previous_flap = sfemu_drum_flap_index(&module.drum);
    int32_t last_change_count = 0;
    int changes = 0;
    double spacing_sum = 0.0;
    for (int step = 0; step < MAX_STEPS && changes < 2 * flaps; step++) {
      sfemu_module_step(&module, STEP_NS);
      int32_t flap = sfemu_drum_flap_index(&module.drum);
      if (flap != previous_flap) {
        TEST_CHECK(flap == (previous_flap + 1) % flaps);
        int32_t count = sfemu_drum_encoder_count(&module.drum);
        if (changes > 0) {
          spacing_sum += fabs((double)(count - last_change_count));
        }
        last_change_count = count;
        changes++;
        previous_flap = flap;
      }
    }
    TEST_CHECK(changes == 2 * flaps);
    double mean_spacing = spacing_sum / (double)(changes - 1);
    double expected = (double)module.truth.drum.counts_per_revolution / (double)flaps;
    if (!TEST_CHECK(fabs(mean_spacing - expected) < 1.0)) {
      TEST_MSG("module %u: mean flap spacing %.3f, expected %.3f", index, mean_spacing, expected);
    }
  }
}

/* FNV-1a over what a firmware can read each step. */
static uint64_t fold(uint64_t hash, uint64_t value) {
  for (int byte = 0; byte < 8; byte++) {
    hash ^= (value >> (8 * byte)) & 0xffu;
    hash *= 0x100000001b3ull;
  }
  return hash;
}

static uint64_t scripted_trace_hash(uint32_t seed, uint32_t index) {
  sfemu_module module;
  make_module(&module, SFEMU_SIZE_200MM, seed, index, 1);

  uint64_t hash = 0xcbf29ce484222325ull;
  /* Drive, ramp up, brake, drive on again, coast: every mode appears. */
  const struct {
    double duty;
    int mode; /* 0 drive, 1 brake, 2 coast */
    int steps;
  } script[] = {{0.3, 0, 4000},  {0.9, 0, 12000}, {0.0, 1, 3000},
                {0.6, 0, 10000}, {0.0, 2, 6000},  {1.0, 0, 8000}};
  for (size_t i = 0; i < sizeof(script) / sizeof(script[0]); i++) {
    if (script[i].mode == 0) {
      sfemu_module_set_drive(&module, script[i].duty);
    } else if (script[i].mode == 1) {
      sfemu_motor_brake(&module.motor);
    } else {
      sfemu_motor_coast(&module.motor);
    }
    for (int step = 0; step < script[i].steps; step++) {
      sfemu_module_step(&module, STEP_NS);
      hash = fold(hash, (uint64_t)(uint32_t)sfemu_drum_encoder_count(&module.drum));
      hash = fold(hash, (uint64_t)sfemu_drum_hall_low(&module.drum));
      hash = fold(hash, (uint64_t)sfemu_drum_flap_index(&module.drum));
      hash = fold(hash, (uint64_t)sfemu_current_sense_raw(&module.current));
    }
  }
  return hash;
}

static void test_same_seed_gives_identical_traces(void) {
  uint64_t first = scripted_trace_hash(2024u, 3);
  uint64_t again = scripted_trace_hash(2024u, 3);
  TEST_CHECK(first == again);

  /* A different seed, or another module under the same seed, is another
   * module: its trace differs. */
  TEST_CHECK(scripted_trace_hash(2025u, 3) != first);
  TEST_CHECK(scripted_trace_hash(2024u, 4) != first);
}

static void test_forward_drive_is_monotonic_and_bounded(void) {
  const sfemu_size_class sizes[] = {SFEMU_SIZE_33MM, SFEMU_SIZE_200MM};
  for (size_t s = 0; s < 2; s++) {
    for (uint32_t index = 0; index < 6; index++) {
      for (int direction = -1; direction <= 1; direction += 2) {
        sfemu_module module;
        make_module(&module, sizes[s], 77u, index, direction);
        const double duty = 0.7;
        sfemu_module_set_drive(&module, duty);

        /* The analytic no-load speed is a ceiling: friction and the
         * winding only lower it, and nothing in the model adds energy. */
        const double ceiling =
            module.truth.motor.supply_volts * duty / module.truth.motor.back_emf_vs_rad;
        double previous_shaft = 0.0;
        int32_t previous_count = 0;
        int ok = 1;
        for (int step = 0; step < 30000 && ok; step++) {
          sfemu_module_step(&module, STEP_NS);
          double shaft = sfemu_motor_angle_rad(&module.motor);
          double speed = sfemu_motor_speed_rad_s(&module.motor);
          int32_t count = sfemu_drum_encoder_count(&module.drum);
          ok = shaft >= previous_shaft && speed >= 0.0 && speed <= ceiling + 1e-9 &&
               (direction > 0 ? count >= previous_count : count <= previous_count);
          previous_shaft = shaft;
          previous_count = count;
        }
        if (!TEST_CHECK(ok)) {
          TEST_MSG("size %zu module %u direction %d broke monotonicity or the speed ceiling", s,
                   index, direction);
        }
        /* And it did move: the checks above are not vacuous. */
        TEST_CHECK(previous_shaft > 1.0);
      }
    }
  }
}

static void test_braking_and_coasting_never_add_speed(void) {
  for (uint32_t index = 0; index < 6; index++) {
    for (int mode = 1; mode <= 2; mode++) {
      sfemu_module module;
      make_module(&module, SFEMU_SIZE_33MM, 90u, index, 1);
      sfemu_module_set_drive(&module, 1.0);
      for (int step = 0; step < 8000; step++) {
        sfemu_module_step(&module, STEP_NS);
      }
      double speed = sfemu_motor_speed_rad_s(&module.motor);
      TEST_CHECK(speed > 1.0);

      if (mode == 1) {
        sfemu_motor_brake(&module.motor);
      } else {
        sfemu_motor_coast(&module.motor);
      }
      int ok = 1;
      int bad_step = -1;
      double before = speed;
      for (int step = 0; step < 60000 && ok; step++) {
        sfemu_module_step(&module, STOP_STEP_NS);
        double now = sfemu_motor_speed_rad_s(&module.motor);
        /* Never faster, and never reversed, once the drive is gone. */
        ok = now <= speed + 1e-9 && now >= 0.0;
        if (!ok) {
          bad_step = step;
          before = speed;
          speed = now;
        } else {
          speed = now;
        }
      }
      if (!TEST_CHECK(ok)) {
        TEST_MSG("module %u mode %d: step %d, speed %.9g -> %.9g", index, mode, bad_step, before,
                 speed);
      }
      /* Friction brings it to rest in the end. */
      TEST_CHECK(ok && speed < 1e-6);
    }
  }
}

/* Counts follow the drum exactly: the encoder is a measuring instrument, so
 * over any span it equals the output shaft's rotation (the motor shaft's over
 * the gear ratio) times counts per drum turn. */
static void test_encoder_count_tracks_the_shaft(void) {
  sfemu_module module;
  make_module(&module, SFEMU_SIZE_33MM, 5u, 0, 1);
  sfemu_module_set_drive(&module, 0.9);
  for (int step = 0; step < 20000; step++) {
    sfemu_module_step(&module, STEP_NS);
    double expected = sfemu_motor_output_angle_rad(&module.motor) *
                      (double)module.truth.drum.counts_per_revolution / TWO_PI;
    if (fabs((double)sfemu_drum_encoder_count(&module.drum) - expected) > 0.5 + 1e-9) {
      TEST_CHECK(false);
      TEST_MSG("step %d: count %d, shaft says %.3f", step,
               (int)sfemu_drum_encoder_count(&module.drum), expected);
      break;
    }
  }
}

TEST_LIST = {
    {"homing recovers true counts per revolution", test_homing_recovers_true_counts_per_revolution},
    {"slip scales counts per drum revolution", test_slip_scales_counts_per_drum_revolution},
    {"flap alignment repeatable and evenly spaced",
     test_flap_alignment_is_repeatable_and_evenly_spaced},
    {"same seed gives identical traces", test_same_seed_gives_identical_traces},
    {"forward drive monotonic and bounded", test_forward_drive_is_monotonic_and_bounded},
    {"braking and coasting never add speed", test_braking_and_coasting_never_add_speed},
    {"encoder count tracks the shaft", test_encoder_count_tracks_the_shaft},
    {NULL, NULL},
};
