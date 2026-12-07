#include "enum-chain.h"

#include <stdint.h>
#include <stdlib.h>

int sfemu_enum_chain_init(sfemu_enum_chain *chain, const size_t *row_lengths, size_t row_count,
                          bool head_wired) {
  if (row_count == 0 || row_lengths == NULL) {
    return -1;
  }
  size_t total = 0;
  for (size_t row = 0; row < row_count; row++) {
    size_t length = row_lengths[row];
    if (length == 0 || length > SIZE_MAX / sizeof(sfemu_enum_module) - total) {
      return -1;
    }
    total += length;
  }
  sfemu_enum_module *modules = calloc(total, sizeof(*modules));
  if (modules == NULL) {
    return -1;
  }
  size_t module = 0;
  for (size_t row = 0; row < row_count; row++) {
    for (size_t column = 0; column < row_lengths[row]; column++, module++) {
      modules[module].upstream = column == 0 ? SIZE_MAX : module - 1;
    }
  }
  *chain = (sfemu_enum_chain){.modules = modules, .count = total, .head_wired = head_wired};
  return 0;
}

void sfemu_enum_chain_free(sfemu_enum_chain *chain) {
  free(chain->modules);
  *chain = (sfemu_enum_chain){0};
}

void sfemu_enum_set_head(sfemu_enum_chain *chain, bool high) { chain->head_high = high; }

int sfemu_enum_set_output(sfemu_enum_chain *chain, size_t module, bool high) {
  if (module >= chain->count) {
    return -1;
  }
  chain->modules[module].output = high;
  return 0;
}

bool sfemu_enum_input(const sfemu_enum_chain *chain, size_t module) {
  if (module >= chain->count) {
    return false;
  }
  size_t upstream = chain->modules[module].upstream;
  if (upstream == SIZE_MAX) {
    return !chain->head_wired || chain->head_high;
  }
  return chain->modules[upstream].output;
}
