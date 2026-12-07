/* QEMU launcher: loads the pinned QEMU library, registers the callback table
 * before qemu_init, and runs QEMU's main loop in this process.
 *
 * QEMU is used unmodified as a shared library (qemu/build.sh), and the model
 * lives in this process so it can read QEMU's virtual clock directly (plan
 * phase P8.3). The launcher therefore owns the entry point the library
 * deliberately leaves out. The callbacks registered here are placeholders
 * that discard events; the bus attachment replaces them in P8.3.
 *
 * Usage:
 *   launcher --version [--lib PATH]
 *   launcher [--lib PATH] [--] <qemu arguments...>
 *
 * The library path comes from --lib, else $SFEMU_QEMU_LIB, else
 * libqemu-xtensa.so resolved by the dynamic loader.
 *
 * Exit codes: 0 success, 2 usage, 3 library or symbol could not be loaded,
 * otherwise QEMU's own exit status. */
#define _POSIX_C_SOURCE 200809L

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "abi.h"

#ifndef SFEMU_QEMU_PIN
#define SFEMU_QEMU_PIN "unknown"
#endif

#define DEFAULT_LIBRARY "libqemu-xtensa.so"

/* Placeholder callbacks: accept every event and do nothing. */
static void on_write_pin(int pin, int value) {
  (void)pin;
  (void)value;
}

static void on_dir_pin(int pin, int value) {
  (void)pin;
  (void)value;
}

static int on_i2c_event(const uint8_t id, const uint8_t addr, const uint16_t event) {
  (void)id;
  (void)addr;
  (void)event;
  return 0;
}

static uint8_t on_spi_event(const uint8_t id, const uint16_t event) {
  (void)id;
  (void)event;
  return 0;
}

static void on_uart_tx_event(const uint8_t id, const uint8_t value) {
  (void)id;
  (void)value;
}

static void on_rmt_event(const uint8_t channel, const uint32_t config0, const uint32_t value) {
  (void)channel;
  (void)config0;
  (void)value;
}

/* The pin map is count-prefixed: element 0 is the number of mapped pins, and
 * an empty map leaves every GPIO unwired until P8.3 names the real ones. */
static const short int empty_pinmap[1] = {0};

typedef void (*register_fn)(void *);
typedef void (*init_fn)(int, char **);
typedef int (*main_loop_fn)(void);
typedef void (*cleanup_fn)(int);

struct qemu_api {
  void *handle;
  register_fn register_callbacks;
  init_fn init;
  main_loop_fn main_loop;
  cleanup_fn cleanup;
};

/* Resolve one symbol, naming it on failure so a library that dropped an
 * export is reported precisely rather than as a crash later. */
static void *require_symbol(void *handle, const char *name) {
  void *symbol = dlsym(handle, name);
  if (symbol == NULL)
    fprintf(stderr, "launcher: library does not export '%s'\n", name);
  return symbol;
}

static int load_library(const char *path, struct qemu_api *api) {
  /* RTLD_GLOBAL: QEMU's modules resolve against the library's own symbols. */
  api->handle = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
  if (api->handle == NULL) {
    fprintf(stderr, "launcher: cannot load '%s': %s\n", path, dlerror());
    return -1;
  }
  /* Every export the ABI record lists (qemu/abi.json) that the launcher
   * itself calls or that later phases rely on is checked here. */
  static const char *const names[] = {
      "qemu_picsimlab_register_callbacks",
      "qemu_picsimlab_set_pin",
      "qemu_picsimlab_uart_receive",
      "qemu_picsimlab_get_internals",
      "qemu_init",
      "qemu_main_loop",
      "qemu_cleanup",
  };
  int missing = 0;
  for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
    if (require_symbol(api->handle, names[i]) == NULL)
      missing++;
  if (missing != 0)
    return -1;
  /* Function pointers from dlsym: the conversion POSIX guarantees works. */
  *(void **)&api->register_callbacks = dlsym(api->handle, "qemu_picsimlab_register_callbacks");
  *(void **)&api->init = dlsym(api->handle, "qemu_init");
  *(void **)&api->main_loop = dlsym(api->handle, "qemu_main_loop");
  *(void **)&api->cleanup = dlsym(api->handle, "qemu_cleanup");
  return 0;
}

static void usage(FILE *out) {
  fprintf(out, "usage: launcher --version [--lib PATH]\n"
               "       launcher [--lib PATH] [--] <qemu arguments...>\n");
}

int main(int argc, char **argv) {
  const char *library = getenv("SFEMU_QEMU_LIB");
  int want_version = 0;
  int first_qemu_arg = 1;

  if (library == NULL || library[0] == '\0')
    library = DEFAULT_LIBRARY;

  for (; first_qemu_arg < argc; first_qemu_arg++) {
    const char *arg = argv[first_qemu_arg];
    if (strcmp(arg, "--version") == 0) {
      want_version = 1;
    } else if (strcmp(arg, "--lib") == 0 && first_qemu_arg + 1 < argc) {
      library = argv[++first_qemu_arg];
    } else if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
      usage(stdout);
      return 0;
    } else if (strcmp(arg, "--") == 0) {
      first_qemu_arg++;
      break;
    } else {
      break;
    }
  }

  struct qemu_api api;
  if (load_library(library, &api) != 0)
    return 3;

  if (want_version) {
    printf("sfemu-qemu-launcher: callback ABI %d, QEMU pin %s, library %s\n",
           SFEMU_QEMU_ABI_VERSION, SFEMU_QEMU_PIN, library);
    return 0;
  }
  if (first_qemu_arg >= argc) {
    usage(stderr);
    return 2;
  }

  static const callbacks_t callbacks = {
      .picsimlab_write_pin = on_write_pin,
      .picsimlab_dir_pin = on_dir_pin,
      .picsimlab_i2c_event = on_i2c_event,
      .picsimlab_spi_event = on_spi_event,
      .picsimlab_uart_tx_event = on_uart_tx_event,
      .pinmap = empty_pinmap,
      .picsimlab_rmt_event = on_rmt_event,
  };
  /* The table must be registered before qemu_init builds the machine, since
   * the machine reads the pin map while it wires GPIOs. */
  api.register_callbacks((void *)&callbacks);

  /* QEMU's argv[0] names the system emulator; the rest is passed through. */
  int qemu_argc = argc - first_qemu_arg + 1;
  char **qemu_argv = calloc((size_t)qemu_argc + 1, sizeof *qemu_argv);
  if (qemu_argv == NULL) {
    fprintf(stderr, "launcher: out of memory\n");
    return 1;
  }
  qemu_argv[0] = (char *)"qemu-system-xtensa";
  for (int i = 1; i < qemu_argc; i++)
    qemu_argv[i] = argv[first_qemu_arg + i - 1];

  api.init(qemu_argc, qemu_argv);
  int status = api.main_loop();
  api.cleanup(status);
  free(qemu_argv);
  return status;
}
