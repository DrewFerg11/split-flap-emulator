/* A stand-in for the QEMU library that exports the same entry points, so the
 * launcher's load and registration order can be tested without building QEMU.
 * qemu_init checks that the callback table was registered before it ran, the
 * ordering the real machine depends on, and echoes what it was given. */
#include <stdint.h>
#include <stdio.h>

#include "abi.h"

static const callbacks_t *registered;

void qemu_picsimlab_register_callbacks(void *arg) { registered = (const callbacks_t *)arg; }

void qemu_picsimlab_set_pin(int pin, int value) {
  (void)pin;
  (void)value;
}

void qemu_picsimlab_uart_receive(const int id, const uint8_t *buf, int size) {
  (void)id;
  (void)buf;
  (void)size;
}

uint32_t *qemu_picsimlab_get_internals(int cfg) {
  (void)cfg;
  return NULL;
}

void qemu_init(int argc, char **argv) {
  printf("fake-qemu: init argc=%d argv0=%s registered=%d pinmap_count=%d\n", argc, argv[0],
         registered != NULL, registered != NULL && registered->pinmap ? registered->pinmap[0] : -1);
  for (int i = 1; i < argc; i++)
    printf("fake-qemu: arg %s\n", argv[i]);
  fflush(stdout);
}

int qemu_main_loop(void) { return 7; }

void qemu_cleanup(int status) { printf("fake-qemu: cleanup status=%d\n", status); }
