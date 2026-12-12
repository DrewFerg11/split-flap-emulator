#ifndef SFEMU_SCENARIO_CONTROL_H
#define SFEMU_SCENARIO_CONTROL_H

#include "world.h"

struct sfemu_scheduled_module_event;

typedef struct sfemu_scenario_control {
  int fd;
  vclock_time_t bus_busy_until;
  struct sfemu_scheduled_module_event *pending;
} sfemu_scenario_control;

/* A negative fd disables the channel. A successful open takes ownership. */
int sfemu_scenario_control_open(sfemu_scenario_control *control, int fd);
void sfemu_scenario_control_close(sfemu_scenario_control *control);
int sfemu_scenario_advance(sfemu_scenario_control *control, sfemu_world *world, vclock_time_t now);
/* Service at most one request after pumping the world. */
void sfemu_scenario_request(sfemu_scenario_control *control, const sfemu_world *world);

#endif
