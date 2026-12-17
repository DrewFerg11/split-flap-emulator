/* One module's description, its seeded true values, and the assembled model
 * (plan P3.4).
 *
 * A module description names what a module is: its size class, flaps,
 * encoder counts per revolution, direction, hall position, backlash, motor
 * and friction parameters, and its 96-bit UID. No two real modules match
 * their nominal values exactly, so a description also carries the spread
 * the variation draws from. Realizing a description against a scenario seed
 * and the module's index produces that module's true values: the nominal
 * numbers moved by seeded draws, fixed for the whole run.
 *
 * The true values are what the physics reads. Firmware settings are a
 * separate, much smaller surface (a duty ceiling and whether starts ramp):
 * they shape what the firmware commands and never touch the true values, so
 * a firmware that is wrong about its hardware stays wrong in the model.
 */

#ifndef SFEMU_MODULE_H
#define SFEMU_MODULE_H

#include <stdbool.h>
#include <stdint.h>

#include "current.h"
#include "drum.h"
#include "hwconfig.h"
#include "motor.h"
#include "vclock.h"

/* How far one module may differ from nominal. Relative spreads are
 * fractions: a value p varies uniformly within p * (1 +/- fraction), and a
 * fraction of 0 means no variation. */
typedef struct sfemu_variation {
  double winding_ohms_fraction;
  double back_emf_fraction;
  /* One draw scales static and kinetic friction together, so kinetic never
   * overtakes static. */
  double friction_fraction;
  double backlash_fraction;
  /* Absolute spread of the hall position, in degrees either way. */
  double hall_offset_degrees;
} sfemu_variation;

/* What a module is, before the seed makes it one particular module. */
typedef struct sfemu_module_desc {
  uint8_t uid[SFEMU_UID_BYTES];
  sfemu_size_class size;
  int32_t flaps;
  int32_t counts_per_revolution;
  /* +1 or -1 (swapped encoder wires). */
  int32_t direction;
  /* Degrees from the magnet's falling edge to flap zero's center. */
  double hall_offset_degrees;
  double backlash_degrees;
  sfemu_motor_params motor;
  sfemu_current_params current;
  sfemu_variation variation;
} sfemu_module_desc;

/* One module's true values: the description's numbers after variation. */
typedef struct sfemu_module_truth {
  uint8_t uid[SFEMU_UID_BYTES];
  sfemu_size_class size;
  sfemu_motor_params motor;
  sfemu_drum_params drum;
  sfemu_current_params current;
} sfemu_module_truth;

/* What the firmware may configure. Nothing here changes a true value. */
typedef struct sfemu_module_settings {
  /* Ceiling on the drive duty the firmware may command, in [0, 1]. */
  double duty_limit;
  /* Whether the firmware ramps its starts (the sense reads the ramped
   * table when it does). */
  bool ramp_starts;
} sfemu_module_settings;

/* A module's models wired together. truth is set once at init and never
 * written again. */
typedef struct sfemu_module {
  sfemu_module_truth truth;
  sfemu_motor motor;
  sfemu_drum drum;
  sfemu_current_sense current;
  sfemu_module_settings settings;
  bool jammed;
  bool motor_disconnected;
} sfemu_module;

/* The nominal description for a size class: bench defaults, the size's
 * current table row, a small standard variation, and a zero UID. */
void sfemu_module_desc_defaults(sfemu_module_desc *desc, sfemu_size_class size);

/* Build a description from one hardware-config module. A module whose file
 * entry has no UID gets one derived from the scenario seed and its index, so
 * identities are reproducible too. Returns 0, or -1 when a number does not
 * fit the model (counts per revolution beyond a 32-bit encoder). */
int sfemu_module_desc_from_hw(sfemu_module_desc *desc, const sfemu_hw_module *hw,
                              uint32_t scenario_seed, uint32_t module_index);

/* Check a description's numbers; returns 0 when the model can use it. */
int sfemu_module_desc_validate(const sfemu_module_desc *desc);

/* Draw one module's true values. Pure and deterministic: the same
 * description, scenario seed and index always give the same values, and
 * different seeds or indexes give different ones. Returns -1 for a
 * description that fails validation. */
int sfemu_module_realize(sfemu_module_truth *truth, const sfemu_module_desc *desc,
                         uint32_t scenario_seed, uint32_t module_index);

/* Assemble a module's models from its true values, with default settings. */
/* Returns -1 for invalid motor or current parameters and leaves module unchanged. */
int sfemu_module_init(sfemu_module *module, const sfemu_module_truth *truth);

/* Replace the firmware settings (values clamp into range). */
void sfemu_module_apply_settings(sfemu_module *module, const sfemu_module_settings *settings);

/* Command a drive duty, negative for reverse; the duty ceiling applies to its
 * size either way. */
void sfemu_module_set_drive(sfemu_module *module, double duty);

/* Advance the motor, drum and current sense by one step of virtual time. */
void sfemu_module_step(sfemu_module *module, vclock_time_t dt_ns);

#endif /* SFEMU_MODULE_H */
