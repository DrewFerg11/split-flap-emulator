/* Spike for #53: can a stock ESP32-S3 machine, with QEMU unmodified, show a
 * launcher everything the bus attachment needs from the guest?
 *
 * The attachment (qemu/attach.h) needs four things: the bytes the guest writes
 * to the bus UART, changes of the driver-enable and ENUM-head pins, the virtual
 * clock, and a way to inject received bytes. The ESP32 machine gives them
 * through the PICSimLab callbacks; the stock S3 machine has none. This probe
 * gets them from the stock machine, from outside, and prints what it sees with
 * the virtual time of each event:
 *
 *   - Pins: the GPIO device has a named output line per pin ("esp32_gpios"). The
 *     probe finds the device by type and connects a handler to those lines after
 *     qemu_init builds the machine, so every change arrives synchronously.
 *   - Bus UART (UART1): its chardev is a socket the probe owns; QEMU's main loop
 *     calls the probe's read handler when the guest has written bytes.
 *
 * Usage: s3probe LIB PIN... -- <qemu arguments, including -M esp32s3>
 *   PIN is a GPIO number to watch. UART0 goes wherever the arguments send it;
 *   the probe appends "-serial chardev:bus" for UART1 itself.
 *
 * Built by hand (gcc -o s3probe s3probe.c -ldl); not part of the build. */
#define _POSIX_C_SOURCE 200809L

#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CLOCK_VIRTUAL 1

typedef void (*irq_handler)(void *opaque, int n, int level);

static int64_t (*clock_get_ns)(int);
static void *(*object_resolve_path_type)(const char *, const char *, bool *);
static void *(*allocate_irq)(irq_handler, void *, int);
static void (*connect_gpio_out_named)(void *, const char *, int, void *);
static void (*set_fd_handler)(int, void (*)(void *), void (*)(void *), void *);

static int uart_fd;
static uint64_t uart_bytes;
static uint64_t pin_events;

static void on_pin(void *opaque, int n, int level) {
  (void)n;
  pin_events++;
  printf("%12lld ns  gpio%-2d -> %d\n", (long long)clock_get_ns(CLOCK_VIRTUAL),
         (int)(intptr_t)opaque, level);
  fflush(stdout);
}

static void on_uart(void *opaque) {
  (void)opaque;
  uint8_t buf[512];
  ssize_t n = read(uart_fd, buf, sizeof buf);
  if (n <= 0)
    return;
  uart_bytes += (uint64_t)n;
  printf("%12lld ns  uart1 tx %3zd bytes:", (long long)clock_get_ns(CLOCK_VIRTUAL), n);
  for (ssize_t i = 0; i < n && i < 24; i++)
    printf(" %02x", buf[i]);
  printf("%s\n", n > 24 ? " ..." : "");
  fflush(stdout);
}

static void *need(void *lib, const char *name) {
  void *symbol = dlsym(lib, name);
  if (symbol == NULL) {
    fprintf(stderr, "s3probe: the library does not export '%s'\n", name);
    exit(3);
  }
  return symbol;
}

int main(int argc, char **argv) {
  if (argc < 4) {
    fprintf(stderr, "usage: s3probe LIB PIN... -- <qemu args>\n");
    return 2;
  }
  int separator = 0;
  for (int i = 2; i < argc; i++)
    if (strcmp(argv[i], "--") == 0)
      separator = i;
  if (separator < 3) {
    fprintf(stderr, "s3probe: need at least one PIN, then --\n");
    return 2;
  }

  void *lib = dlopen(argv[1], RTLD_NOW | RTLD_GLOBAL);
  if (lib == NULL) {
    fprintf(stderr, "s3probe: %s\n", dlerror());
    return 3;
  }
  void (*init)(int, char **);
  int (*main_loop)(void);
  void (*cleanup)(int);
  *(void **)&init = need(lib, "qemu_init");
  *(void **)&main_loop = need(lib, "qemu_main_loop");
  *(void **)&cleanup = need(lib, "qemu_cleanup");
  *(void **)&clock_get_ns = need(lib, "qemu_clock_get_ns");
  *(void **)&object_resolve_path_type = need(lib, "object_resolve_path_type");
  *(void **)&allocate_irq = need(lib, "qemu_allocate_irq");
  *(void **)&connect_gpio_out_named = need(lib, "qdev_connect_gpio_out_named");
  *(void **)&set_fd_handler = need(lib, "qemu_set_fd_handler");

  /* The library's ESP32 machine reads a callback table while it builds; the
   * stock S3 machine never does, but registering a table of no-ops is harmless
   * and keeps this probe usable with either. Not needed here: skipped. */

  int pair[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) {
    perror("socketpair");
    return 1;
  }
  uart_fd = pair[0];

  int user_args = argc - (separator + 1);
  char **qemu_argv = calloc((size_t)user_args + 8, sizeof *qemu_argv);
  int qemu_argc = 0;
  qemu_argv[qemu_argc++] = (char *)"qemu-system-xtensa";
  for (int i = 0; i < user_args; i++)
    qemu_argv[qemu_argc++] = argv[separator + 1 + i];
  char chardev[64];
  snprintf(chardev, sizeof chardev, "socket,id=bus,fd=%d", pair[1]);
  /* S3PROBE_NO_UART and S3PROBE_NO_ICOUNT switch the two additions off, to tell
   * which one changes the guest's behaviour. */
  if (getenv("S3PROBE_NO_UART") == NULL) {
    qemu_argv[qemu_argc++] = (char *)"-chardev";
    qemu_argv[qemu_argc++] = chardev;
    qemu_argv[qemu_argc++] = (char *)"-serial";
    qemu_argv[qemu_argc++] = (char *)"chardev:bus";
  }
  if (getenv("S3PROBE_NO_ICOUNT") == NULL) {
    qemu_argv[qemu_argc++] = (char *)"-icount";
    qemu_argv[qemu_argc++] = (char *)"shift=3,sleep=off";
  }

  init(qemu_argc, qemu_argv);

  bool ambiguous = false;
  void *gpio = object_resolve_path_type("", "esp32s3.gpio", &ambiguous);
  printf("gpio device: %s\n", gpio ? (ambiguous ? "AMBIGUOUS" : "found") : "NOT FOUND");
  if (gpio == NULL || ambiguous)
    return 1;
  for (int i = 2; i < separator; i++) {
    /* "all" watches every pin of the first bank. */
    bool all = strcmp(argv[i], "all") == 0;
    int first = all ? 0 : atoi(argv[i]);
    int last = all ? 31 : first;
    for (int pin = first; pin <= last; pin++)
      connect_gpio_out_named(gpio, "esp32_gpios", pin,
                             allocate_irq(on_pin, (void *)(intptr_t)pin, pin));
    printf("watching gpio%d..%d\n", first, last);
  }
  set_fd_handler(uart_fd, on_uart, NULL, NULL);
  fflush(stdout);

  int status = main_loop();
  printf("done: %llu pin events, %llu uart bytes\n", (unsigned long long)pin_events,
         (unsigned long long)uart_bytes);
  cleanup(status);
  return status;
}
