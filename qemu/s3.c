#define _POSIX_C_SOURCE 200809L

#include "s3.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

#include "glue.h"

#define CHARDEV_ID "sfemu-bus"

typedef void (*irq_handler)(void *opaque, int n, int level);

static struct {
  void *(*resolve_path_type)(const char *path, const char *type, bool *ambiguous);
  void *(*allocate_irq)(irq_handler handler, void *opaque, int n);
  void (*connect_gpio_out_named)(void *dev, const char *name, int n, void *irq);
  void *(*chr_find)(const char *id);
  int (*chr_be_write)(void *chr, const uint8_t *buffer, int length);
  /* The socket's two ends: the guest side is handed to QEMU, this side is ours. */
  int fd;
  int guest_fd;
  const callbacks_t *callbacks;
  void *chr;
} s3 = {.fd = -1, .guest_fd = -1};

static void *need(void *handle, const char *name) {
  void *symbol = dlsym(handle, name);
  if (symbol == NULL)
    fprintf(stderr, "launcher: library does not export '%s'\n", name);
  return symbol;
}

int sfemu_s3_load(void *handle) {
  *(void **)&s3.resolve_path_type = need(handle, "object_resolve_path_type");
  *(void **)&s3.allocate_irq = need(handle, "qemu_allocate_irq");
  *(void **)&s3.connect_gpio_out_named = need(handle, "qdev_connect_gpio_out_named");
  *(void **)&s3.chr_find = need(handle, "qemu_chr_find");
  *(void **)&s3.chr_be_write = need(handle, "qemu_chr_be_write");
  return s3.resolve_path_type && s3.allocate_irq && s3.connect_gpio_out_named && s3.chr_find &&
                 s3.chr_be_write
             ? 0
             : -1;
}

int sfemu_s3_open(char *spec, size_t size) {
  int pair[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) {
    perror("launcher: socketpair");
    return -1;
  }
  s3.fd = pair[0];
  s3.guest_fd = pair[1];
  /* Reads must never block: the glue reads on the guest's thread. */
  fcntl(s3.fd, F_SETFL, fcntl(s3.fd, F_GETFL) | O_NONBLOCK);
  snprintf(spec, size, "socket,id=%s,fd=%d", CHARDEV_ID, s3.guest_fd);
  return 0;
}

/* A pin line: runs on the guest's thread at the instant the guest wrote the pin. */
static void on_gpio(void *opaque, int n, int level) {
  (void)n;
  s3.callbacks->picsimlab_write_pin((int)(intptr_t)opaque, level);
}

int sfemu_s3_connect(const callbacks_t *callbacks) {
  bool ambiguous = false;
  void *gpio = s3.resolve_path_type("", "esp32s3.gpio", &ambiguous);
  if (gpio == NULL || ambiguous) {
    fprintf(stderr,
            "launcher: the machine has no single esp32s3.gpio device (is it -M esp32s3?)\n");
    return -1;
  }
  s3.callbacks = callbacks;
  static const struct {
    int gpio;
    int pin;
  } wiring[] = {{SFEMU_S3_GPIO_DRIVER_ENABLE, SFEMU_GLUE_PIN_DRIVER_ENABLE},
                {SFEMU_S3_GPIO_ENUM_HEAD, SFEMU_GLUE_PIN_ENUM_HEAD}};
  for (size_t i = 0; i < sizeof(wiring) / sizeof(wiring[0]); i++)
    s3.connect_gpio_out_named(
        gpio, "esp32_gpios", wiring[i].gpio,
        s3.allocate_irq(on_gpio, (void *)(intptr_t)wiring[i].pin, wiring[i].pin));
  s3.chr = s3.chr_find(CHARDEV_ID);
  if (s3.chr == NULL) {
    fprintf(stderr, "launcher: the bus chardev '%s' was not created\n", CHARDEV_ID);
    return -1;
  }
  return 0;
}

ssize_t sfemu_s3_read_uart(uint8_t *buffer, size_t max) {
  ssize_t count = read(s3.fd, buffer, max);
  if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
    return 0;
  return count < 0 ? 0 : count;
}

void sfemu_s3_uart_receive(const int id, const uint8_t *buffer, int size) {
  (void)id;
  if (s3.chr != NULL)
    s3.chr_be_write(s3.chr, buffer, size);
}
