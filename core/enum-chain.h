#ifndef SFEMU_ENUM_CHAIN_H
#define SFEMU_ENUM_CHAIN_H

#include <stdbool.h>
#include <stddef.h>

typedef struct sfemu_enum_module {
  size_t upstream;
  bool output;
} sfemu_enum_module;

typedef struct sfemu_enum_chain {
  sfemu_enum_module *modules;
  size_t count;
  bool head_wired;
  bool head_high;
} sfemu_enum_chain;

/* Create nonempty rows, indexed in row-major order. Outputs start low.
 * An unwired controller ties every row head high. Returns 0 or -1. */
int sfemu_enum_chain_init(sfemu_enum_chain *chain, const size_t *row_lengths, size_t row_count,
                          bool head_wired);
void sfemu_enum_chain_free(sfemu_enum_chain *chain);
void sfemu_enum_set_head(sfemu_enum_chain *chain, bool high);
int sfemu_enum_set_output(sfemu_enum_chain *chain, size_t module, bool high);

/* Invalid or disconnected inputs read low. */
bool sfemu_enum_input(const sfemu_enum_chain *chain, size_t module);

#endif
