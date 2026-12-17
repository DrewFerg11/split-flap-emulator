#define _POSIX_C_SOURCE 200809L
#include "scenario-control.h"

#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* Longest supply loss a scenario may schedule: ten virtual minutes. */
#define SFEMU_MAX_POWER_LOSS_NS INT64_C(600000000000)

struct sfemu_scheduled_module_event {
  vclock_time_t at;
  size_t index;
  int fault;          /* zero means a firmware reset or, with dark, a power cycle */
  vclock_time_t dark; /* nonzero: the module is unpowered this long */
  struct sfemu_scheduled_module_event *next;
};

int sfemu_scenario_control_open(sfemu_scenario_control *control, int fd) {
  *control = (sfemu_scenario_control){.fd = -1};
  if (fd >= 0) {
    int type;
    socklen_t length = sizeof type;
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length) != 0 || type != SOCK_DGRAM ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) != 0)
      return -1;
    control->fd = fd;
  }
  return 0;
}

void sfemu_scenario_control_close(sfemu_scenario_control *control) {
  if (control->fd >= 0)
    close(control->fd);
  control->fd = -1;
  while (control->pending != NULL) {
    struct sfemu_scheduled_module_event *reset = control->pending;
    control->pending = reset->next;
    free(reset);
  }
}

int sfemu_scenario_advance(sfemu_scenario_control *control, sfemu_world *world, vclock_time_t now) {
  while (control->pending != NULL && control->pending->at <= now) {
    struct sfemu_scheduled_module_event *reset = control->pending;
    control->pending = reset->next;
    int status = sfemu_world_advance(world, reset->at);
    if (status == 0)
      status = reset->fault
                   ? sfemu_world_fault_module(world, reset->index, reset->fault)
                   : sfemu_world_power_cycle_module(world, reset->index, reset->dark, 5000);
    free(reset);
    if (status != 0)
      return -1;
  }
  return sfemu_world_advance(world, now);
}

static int fault_from_name(const char *name) {
  static const char *const names[] = {
      "hall_stuck_high", "hall_stuck_low", "hall_restore", "motor_jam",
      "motor_restore",   "motor_dead",     "hall_noisy",
  };
  for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
    if (strcmp(name, names[i]) == 0)
      return (int)i + SFEMU_FAULT_HALL_HIGH;
  return -1;
}

void sfemu_scenario_request(sfemu_scenario_control *control, const sfemu_world *world) {
  if (control->fd < 0)
    return;
  char request[96], reply[128];
  ssize_t size = recv(control->fd, request, sizeof request - 1, MSG_DONTWAIT);
  if (size <= 0)
    return;
  request[size] = '\0';
  unsigned module;
  int64_t at;
  char extra;
  char fault_name[32];
  int fault = 0;
  int64_t dark = 0;
  uint64_t seed;
  sfemu_bus_noise noise;
  int length;
  if (sscanf(request, "state %u %c", &module, &extra) == 1 && module <= world->module_count) {
    vclock_time_t busy_until = control->bus_busy_until;
    for (size_t i = 0; i < world->module_count; i++) {
      const sfemu_hub_client *client = &world->hub.clients[i];
      vclock_time_t busy = client->flaps ? client->motor_busy_until : world->now;
      if (busy > busy_until)
        busy_until = busy;
    }
    const sfemu_hub_client *client = module ? &world->hub.clients[module - 1] : NULL;
    length = snprintf(reply, sizeof reply, "ok %" PRId64 " %" PRId64 " %u %u %" PRIu64, world->now,
                      world->now - busy_until, client ? client->flaps : 0,
                      client ? client->microflaps : 0, client ? client->generations : 0);
  } else if (strcmp(request, "bus") == 0) {
    length = snprintf(reply, sizeof reply, "ok %" PRIu64 " %" PRIu64, world->bus->stats.delivered,
                      world->bus->stats.collisions);
  } else if (sscanf(request, "noise %10" SCNu64 " %7" SCNu32 " %7" SCNu32 " %7" SCNu32 " %c", &seed,
                    &noise.drop_ppm, &noise.duplicate_ppm, &noise.bit_flip_ppm, &extra) == 4) {
    if (seed > UINT32_MAX || sfemu_bus_set_noise(world->bus, (uint32_t)seed, &noise) != 0)
      length = snprintf(reply, sizeof reply, "error invalid bus noise seed or rate");
    else
      length = snprintf(reply, sizeof reply, "ok");
  } else if ((sscanf(request, "reset %u %" SCNd64 " %c", &module, &at, &extra) == 2 ||
              (sscanf(request, "power %u %" SCNd64 " %" SCNd64 " %c", &module, &at, &dark,
                      &extra) == 3 &&
               dark > 0 && dark <= SFEMU_MAX_POWER_LOSS_NS) ||
              (sscanf(request, "fault %u %" SCNd64 " %31s %c", &module, &at, fault_name, &extra) ==
                   3 &&
               (fault = fault_from_name(fault_name)) > 0)) &&
             module > 0 && module <= world->module_count && at > world->now) {
    struct sfemu_scheduled_module_event *reset = malloc(sizeof *reset);
    if (reset == NULL) {
      length = snprintf(reply, sizeof reply, "error cannot allocate scheduled fault");
    } else {
      struct sfemu_scheduled_module_event **next = &control->pending;
      while (*next != NULL && (*next)->at <= at)
        next = &(*next)->next;
      *reset = (struct sfemu_scheduled_module_event){
          .at = at, .index = module - 1, .fault = fault, .dark = dark, .next = *next};
      *next = reset;
      length = snprintf(reply, sizeof reply, "ok");
    }
  } else if (strncmp(request, "power ", 6) == 0) {
    length = snprintf(reply, sizeof reply,
                      "error power needs a known module, a time in the future and a duration "
                      "above zero within the limit");
  } else {
    length = snprintf(reply, sizeof reply, "error unknown module, invalid command or time in past");
  }
  (void)send(control->fd, reply, (size_t)length, MSG_DONTWAIT | MSG_NOSIGNAL);
}
