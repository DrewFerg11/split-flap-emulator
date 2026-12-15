/* QEMU launcher: loads the pinned QEMU library, registers the callback table
 * before qemu_init, and runs QEMU's main loop in this process.
 *
 * QEMU is used unmodified as a shared library (qemu/build.sh), and the model
 * lives in this process so it can read QEMU's virtual clock directly (plan
 * phase P8.3). The launcher therefore owns the entry point the library
 * deliberately leaves out.
 *
 * Without --modules or --native-modules the registered callbacks are
 * placeholders that discard events. With --modules N the launcher attaches the
 * guest's UART2 and two GPIOs to the bus model with N protocol-level stand-in
 * modules (qemu/glue.h) and runs QEMU with -icount shift=3,sleep=off, so the
 * model and the guest share one instruction-driven virtual clock. With
 * --native-modules the same attachment is answered by one native module
 * process per module of a hardware description (shims/module), which run in
 * lockstep to that virtual clock (core/world.h): QEMU stays the clock
 * authority.
 *
 * On the stock ESP32-S3 machine (-M esp32s3) the library has no callbacks, so the
 * launcher takes the same three things from outside (qemu/s3.h): the pins from
 * the GPIO model's output lines, the bus UART's bytes from a socket chardev it
 * binds as the second -serial (the first is the console and is the caller's to
 * give), and received bytes through that chardev.
 *
 * Usage:
 *   launcher --version [--lib PATH]
 *   launcher [--lib PATH] [--modules N] [--] <qemu arguments...>
 *   launcher [--lib PATH] --native-modules HARDWARE.json [--module-bin PATH]
 *            [--module-seed N] [--idle-window-us N] [--] <qemu arguments...>
 *
 * The library path comes from --lib, else $SFEMU_QEMU_LIB, else
 * libqemu-xtensa.so resolved by the dynamic loader. The module program comes
 * from --module-bin, else $SFEMU_MODULE, else the sfemu-module of the same
 * build tree (shims/module/sfemu-module next to this program's directory).
 *
 * Exit codes: 0 success, 2 usage, 3 library or symbol could not be loaded,
 * 4 a native module stopped answering, otherwise QEMU's own exit status. */
#define _POSIX_C_SOURCE 200809L

#include <dlfcn.h>
#include <libgen.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "abi.h"
#include "glue.h"
#include "s3.h"

#ifndef SFEMU_QEMU_PIN
#define SFEMU_QEMU_PIN "unknown"
#endif

#define DEFAULT_LIBRARY "libqemu-xtensa.so"
#define MAX_MODULES 247

/* Placeholder callbacks for a run with no bus attached: accept every event and
 * do nothing. */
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
 * an empty map leaves every GPIO unwired. */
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
  struct sfemu_glue_qemu glue;
};

/* Resolve one symbol, naming it on failure so a library that dropped an
 * export is reported precisely rather than as a crash later. */
static void *require_symbol(void *handle, const char *name) {
  void *symbol = dlsym(handle, name);
  if (symbol == NULL)
    fprintf(stderr, "launcher: library does not export '%s'\n", name);
  return symbol;
}

static int require_all(void *handle, const char *const *names, size_t count) {
  int missing = 0;
  for (size_t i = 0; i < count; i++)
    if (require_symbol(handle, names[i]) == NULL)
      missing++;
  return missing == 0 ? 0 : -1;
}

static int load_library(const char *path, struct qemu_api *api) {
  /* RTLD_GLOBAL: QEMU's modules resolve against the library's own symbols. */
  api->handle = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
  if (api->handle == NULL) {
    fprintf(stderr, "launcher: cannot load '%s': %s\n", path, dlerror());
    return -1;
  }
  /* Every export the ABI record lists (qemu/abi.json) is checked here, so a
   * library that dropped one is reported by name. */
  static const char *const names[] = {
      "qemu_picsimlab_register_callbacks",
      "qemu_picsimlab_set_pin",
      "qemu_picsimlab_uart_receive",
      "qemu_picsimlab_get_internals",
      "qemu_init",
      "qemu_main_loop",
      "qemu_cleanup",
      "qemu_clock_get_ns",
      "timer_init_full",
      "timer_mod_ns",
      "timer_del",
  };
  if (require_all(api->handle, names, sizeof names / sizeof names[0]) != 0)
    return -1;
  /* Function pointers from dlsym: the conversion POSIX guarantees works. */
  *(void **)&api->register_callbacks = dlsym(api->handle, "qemu_picsimlab_register_callbacks");
  *(void **)&api->init = dlsym(api->handle, "qemu_init");
  *(void **)&api->main_loop = dlsym(api->handle, "qemu_main_loop");
  *(void **)&api->cleanup = dlsym(api->handle, "qemu_cleanup");
  *(void **)&api->glue.clock_get_ns = dlsym(api->handle, "qemu_clock_get_ns");
  *(void **)&api->glue.timer_init_full = dlsym(api->handle, "timer_init_full");
  *(void **)&api->glue.timer_mod_ns = dlsym(api->handle, "timer_mod_ns");
  *(void **)&api->glue.uart_receive = dlsym(api->handle, "qemu_picsimlab_uart_receive");
  return 0;
}

static void usage(FILE *out) {
  fprintf(out, "usage: launcher --version [--lib PATH]\n"
               "       launcher [--lib PATH] [--modules N] [--] <qemu arguments...>\n"
               "       launcher [--lib PATH] --native-modules HARDWARE.json [--module-bin PATH]\n"
               "                [--module-seed N] [--idle-window-us N] [--scenario-fd FD]\n"
               "                [--] <qemu arguments...>\n");
}

/* The sfemu-module of this launcher's build tree: qemu/sfemu-qemu-launcher
 * sits beside shims/module/sfemu-module. */
static int find_module_program(char *out, size_t size) {
  char self[PATH_MAX];
  ssize_t length = readlink("/proc/self/exe", self, sizeof(self) - 1);
  if (length <= 0)
    return -1;
  self[length] = '\0';
  char *directory = dirname(self);
  static const char *const relative[] = {"../shims/module/sfemu-module", "sfemu-module"};
  for (size_t i = 0; i < sizeof(relative) / sizeof(relative[0]); i++) {
    snprintf(out, size, "%s/%s", directory, relative[i]);
    if (access(out, X_OK) == 0)
      return 0;
  }
  return -1;
}

/* True when a machine option's value names the stock ESP32-S3 machine: QEMU's
 * documented form is [type=]name followed by ",option=value" pairs. */
static int is_s3_machine(const char *value) {
  if (strncmp(value, "type=", 5) == 0)
    value += 5;
  return strncmp(value, "esp32s3", 7) == 0 && (value[7] == '\0' || value[7] == ',');
}

/* True when the arguments select the stock ESP32-S3 machine, spelled "-M NAME",
 * "-machine NAME" or the attached "-MNAME". Missing one would leave the bus
 * wired to nothing, so every spelling QEMU accepts is matched. */
static int selects_s3(int argc, char **argv, int first) {
  for (int i = first; i < argc; i++) {
    const int has_value = i + 1 < argc;
    if ((strcmp(argv[i], "-M") == 0 || strcmp(argv[i], "-machine") == 0) && has_value &&
        is_s3_machine(argv[i + 1]))
      return 1;
    if (strncmp(argv[i], "-M", 2) == 0 && argv[i][2] != '\0' && is_s3_machine(argv[i] + 2))
      return 1;
  }
  return 0;
}

/* The number of -serial options the user gave: the S3 console is the first. */
static int count_serial(int argc, char **argv, int first) {
  int count = 0;
  for (int i = first; i < argc; i++)
    if (strcmp(argv[i], "-serial") == 0)
      count++;
  return count;
}

/* True when the user already chose an -icount setting. */
static int has_icount(int argc, char **argv, int first) {
  for (int i = first; i < argc; i++)
    if (strcmp(argv[i], "-icount") == 0)
      return 1;
  return 0;
}

int main(int argc, char **argv) {
  const char *library = getenv("SFEMU_QEMU_LIB");
  int want_version = 0;
  int first_qemu_arg = 1;
  long module_count = 0;
  const char *hardware = NULL;
  const char *module_program = NULL;
  uint32_t module_seed = 1;
  int64_t idle_window_ns = 0;
  int scenario_fd = -1;
  char module_path[PATH_MAX];

  if (library == NULL || library[0] == '\0')
    library = DEFAULT_LIBRARY;

  for (; first_qemu_arg < argc; first_qemu_arg++) {
    const char *arg = argv[first_qemu_arg];
    if (strcmp(arg, "--version") == 0) {
      want_version = 1;
    } else if (strcmp(arg, "--lib") == 0 && first_qemu_arg + 1 < argc) {
      library = argv[++first_qemu_arg];
    } else if (strcmp(arg, "--scenario-fd") == 0 && first_qemu_arg + 1 < argc) {
      char *end = NULL;
      long fd = strtol(argv[++first_qemu_arg], &end, 10);
      if (*end != '\0' || fd < 3 || fd > INT_MAX) {
        usage(stderr);
        return 2;
      }
      scenario_fd = (int)fd;
    } else if (strcmp(arg, "--modules") == 0 && first_qemu_arg + 1 < argc) {
      char *end = NULL;
      module_count = strtol(argv[++first_qemu_arg], &end, 10);
      if (*end != '\0' || module_count < 1 || module_count > MAX_MODULES) {
        fprintf(stderr, "launcher: --modules takes a count from 1 to %d\n", MAX_MODULES);
        return 2;
      }
    } else if (strcmp(arg, "--native-modules") == 0 && first_qemu_arg + 1 < argc) {
      hardware = argv[++first_qemu_arg];
    } else if (strcmp(arg, "--module-bin") == 0 && first_qemu_arg + 1 < argc) {
      module_program = argv[++first_qemu_arg];
    } else if (strcmp(arg, "--module-seed") == 0 && first_qemu_arg + 1 < argc) {
      char *end = NULL;
      long seed = strtol(argv[++first_qemu_arg], &end, 10);
      if (*end != '\0' || seed < 0 || seed > UINT32_MAX) {
        fprintf(stderr, "launcher: --module-seed takes a number from 0 to 4294967295\n");
        return 2;
      }
      module_seed = (uint32_t)seed;
    } else if (strcmp(arg, "--idle-window-us") == 0 && first_qemu_arg + 1 < argc) {
      char *end = NULL;
      long width = strtol(argv[++first_qemu_arg], &end, 10);
      if (*end != '\0' || width < 40 || width > 1000000) {
        fprintf(stderr, "launcher: --idle-window-us takes 40 to 1000000\n");
        return 2;
      }
      idle_window_ns = (int64_t)width * 1000;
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
  if (hardware != NULL && module_count > 0) {
    fprintf(stderr, "launcher: --modules and --native-modules are alternatives\n");
    return 2;
  }
  if (hardware == NULL &&
      (module_program != NULL || module_seed != 1 || idle_window_ns != 0 || scenario_fd >= 0)) {
    fprintf(stderr,
            "launcher: --module-bin, --module-seed, --idle-window-us and --scenario-fd need "
            "--native-modules\n");
    return 2;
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

  static const callbacks_t placeholder = {
      .picsimlab_write_pin = on_write_pin,
      .picsimlab_dir_pin = on_dir_pin,
      .picsimlab_i2c_event = on_i2c_event,
      .picsimlab_spi_event = on_spi_event,
      .picsimlab_uart_tx_event = on_uart_tx_event,
      .pinmap = empty_pinmap,
      .picsimlab_rmt_event = on_rmt_event,
  };
  const callbacks_t *callbacks = &placeholder;
  const int attach_bus = module_count > 0 || hardware != NULL;
  const int s3 = attach_bus && selects_s3(argc, argv, first_qemu_arg);
  char s3_chardev[64];
  if (s3) {
    /* The bus is the second serial port; with no console given first it would
     * be taken for the console. */
    if (count_serial(argc, argv, first_qemu_arg) != 1) {
      fprintf(stderr, "launcher: -M esp32s3 with a bus needs exactly one -serial, the console "
                      "(for example -serial null); the launcher adds the bus as the second\n");
      return 2;
    }
    if (sfemu_s3_load(api.handle) != 0 || sfemu_s3_open(s3_chardev, sizeof(s3_chardev)) != 0)
      return 3;
    api.glue.read_uart = sfemu_s3_read_uart;
    api.glue.uart_receive = sfemu_s3_uart_receive;
  }
  if (attach_bus) {
    struct sfemu_glue_config config = {.stub_modules = (size_t)module_count,
                                       .scenario_fd = scenario_fd};
    if (hardware != NULL) {
      if (module_program == NULL)
        module_program = getenv("SFEMU_MODULE");
      if ((module_program == NULL || module_program[0] == '\0') &&
          find_module_program(module_path, sizeof(module_path)) == 0)
        module_program = module_path;
      if (module_program == NULL || module_program[0] == '\0') {
        fprintf(stderr, "launcher: no sfemu-module found; give --module-bin or set SFEMU_MODULE\n");
        return 2;
      }
      config.hardware_path = hardware;
      config.module_program = module_program;
      config.seed = module_seed;
      config.idle_window_ns = idle_window_ns;
    }
    if (sfemu_glue_start(&api.glue, &config) != 0) {
      fprintf(stderr, "launcher: cannot start the bus attachment\n");
      return 1;
    }
    callbacks = sfemu_glue_callbacks();
  }
  /* The table must be registered before qemu_init builds the machine, since
   * the machine reads the pin map while it wires GPIOs. */
  api.register_callbacks((void *)callbacks);

  /* QEMU's argv[0] names the system emulator; the rest is passed through,
   * followed by the virtual-clock setting when a bus is attached. */
  int user_args = argc - first_qemu_arg;
  int add_icount =
      (module_count > 0 || hardware != NULL) && !has_icount(argc, argv, first_qemu_arg);
  int qemu_argc = 1 + user_args + (add_icount ? 2 : 0) + (s3 ? 4 : 0);
  char **qemu_argv = calloc((size_t)qemu_argc + 1, sizeof *qemu_argv);
  if (qemu_argv == NULL) {
    fprintf(stderr, "launcher: out of memory\n");
    return 1;
  }
  qemu_argv[0] = (char *)"qemu-system-xtensa";
  for (int i = 0; i < user_args; i++)
    qemu_argv[1 + i] = argv[first_qemu_arg + i];
  int next = 1 + user_args;
  if (add_icount) {
    qemu_argv[next++] = (char *)"-icount";
    qemu_argv[next++] = (char *)"shift=3,sleep=off";
  }
  if (s3) {
    qemu_argv[next++] = (char *)"-chardev";
    qemu_argv[next++] = s3_chardev;
    qemu_argv[next++] = (char *)"-serial";
    qemu_argv[next++] = (char *)"chardev:sfemu-bus";
  }

  api.init(qemu_argc, qemu_argv);
  if (s3 && sfemu_s3_connect(callbacks) != 0)
    return 3;
  int status = api.main_loop();
  api.cleanup(status);
  free(qemu_argv);
  sfemu_glue_stop();
  return status;
}
