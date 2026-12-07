/* Hardware configuration loader (plan P2.3).
 *
 * The C core receives the hardware description as JSON, produced by the
 * Python side after its own validation (the full schema arrives with P6.1);
 * this loader turns the validated description into core structures and
 * enforces a versioned schema so an older build reading a newer file fails
 * loudly instead of guessing.
 *
 * Schema version 1:
 *
 *     {
 *       "schema": 1,
 *       "rows": 2,
 *       "modules": [
 *         {
 *           "row": 0,
 *           "counts_per_revolution": 24.0,
 *           "hall_offset_degrees": 1.5,
 *           "backlash_degrees": 0.8,
 *           "size": "33mm",
 *           "flaps": 52,
 *           "direction": 1,
 *           "uid": "0123456789abcdef01234567"
 *         }
 *       ]
 *     }
 *
 * Every module carries its row, and per-module mechanics the model (P3)
 * builds on. Every number must be finite; counts_per_revolution must be at
 * least 1, backlash_degrees at least 0 (slack in the gear train cannot be
 * negative), and hall_offset_degrees may be negative (the magnet can sit on
 * either side of flap zero). The last four keys are optional (P3.4): size is
 * "33mm" (the default) or "200mm", flaps defaults to 52, direction to 1 (-1
 * swaps the encoder wires), and uid is the 96-bit module identity as 24 hex
 * digits; a module without one gets an identity derived from the scenario
 * seed. The full module description, and how the seeded variation turns it
 * into one module's true values, is in docs/module-model.md. Unknown keys
 * are ignored (forward compatible); unknown schema versions are rejected.
 */

#ifndef SFEMU_HW_CONFIG_H
#define SFEMU_HW_CONFIG_H

#include <stddef.h>
#include <stdint.h>

#include "json.h"

#define SFEMU_HW_SCHEMA_VERSION 1
#define SFEMU_HW_MAX_MODULES 4096
#define SFEMU_HW_MAX_ROWS 256

/** The module size classes; each selects its row of the bench tables. */
typedef enum sfemu_size_class {
  SFEMU_SIZE_33MM = 0,
  SFEMU_SIZE_200MM = 1,
} sfemu_size_class;

/** Bytes in a module UID (96 bits). */
#define SFEMU_UID_BYTES 12

/** Per-module mechanics the physical model reads (P3). */
typedef struct sfemu_hw_module {
  uint32_t row;
  double counts_per_revolution;
  double hall_offset_degrees;
  double backlash_degrees;
  sfemu_size_class size;
  int32_t flaps;
  int32_t direction;
  /* has_uid is false when the file gave none; uid is then all zero. */
  int has_uid;
  uint8_t uid[SFEMU_UID_BYTES];
} sfemu_hw_module;

typedef struct sfemu_hw_config {
  uint32_t schema;
  uint32_t row_count;
  sfemu_hw_module *modules;
  uint32_t module_count;
} sfemu_hw_config;

/* Parse and validate a hardware description. On success returns 0 and fills
 * *out (freed with sfemu_hw_config_free). On failure returns -1 and, when
 * error is not NULL, writes a one-line reason (with the failure position,
 * when the JSON itself was malformed). */
int sfemu_hw_load(sfemu_hw_config *out, const char *text, size_t length, char *error,
                  size_t error_size);

/* Release a loaded configuration. NULL is allowed. */
void sfemu_hw_config_free(sfemu_hw_config *config);

#endif /* SFEMU_HW_CONFIG_H */
