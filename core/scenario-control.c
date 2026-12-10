#define _POSIX_C_SOURCE 200809L
#include "scenario-control.h"

#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

struct sfemu_scheduled_reset {
  vclock_time_t at;
  size_t index;
  struct sfemu_scheduled_reset *next;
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
  while (control->resets != NULL) {
    struct sfemu_scheduled_reset *reset = control->resets;
    control->resets = reset->next;
    free(reset);
  }
}

int sfemu_scenario_advance(sfemu_scenario_control *control, sfemu_world *world, vclock_time_t now) {
  while (control->resets != NULL && control->resets->at <= now) {
    struct sfemu_scheduled_reset *reset = control->resets;
    control->resets = reset->next;
    int status = sfemu_world_advance(world, reset->at);
    if (status == 0)
      status = sfemu_world_reset_module(world, reset->index, 5000);
    free(reset);
    if (status != 0)
      return -1;
  }
  return sfemu_world_advance(world, now);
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
  } else if (sscanf(request, "reset %u %" SCNd64 " %c", &module, &at, &extra) == 2 && module > 0 &&
             module <= world->module_count && at > world->now) {
    struct sfemu_scheduled_reset *reset = malloc(sizeof *reset);
    if (reset == NULL) {
      length = snprintf(reply, sizeof reply, "error cannot allocate scheduled reset");
    } else {
      struct sfemu_scheduled_reset **next = &control->resets;
      while (*next != NULL && (*next)->at <= at)
        next = &(*next)->next;
      *reset = (struct sfemu_scheduled_reset){.at = at, .index = module - 1, .next = *next};
      *next = reset;
      length = snprintf(reply, sizeof reply, "ok");
    }
  } else {
    length = snprintf(reply, sizeof reply, "error unknown module, invalid command or time in past");
  }
  (void)send(control->fd, reply, (size_t)length, MSG_DONTWAIT | MSG_NOSIGNAL);
}
