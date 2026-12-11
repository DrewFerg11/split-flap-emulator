/* World hub implementation: see hub.h for the contract. POSIX-only. */

/* POSIX interfaces (strdup, fork, sockets) live behind the feature-test
 * macro because the build keeps strict C11, no extensions. */
#define _POSIX_C_SOURCE 200809L

#include "hub.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Reports dispatched per client per service round. A module that reports a
 * burst per grant (bus-rate pacing) keeps making progress only while the hub
 * drains its reports, so a drain reads until the socket is empty rather than
 * stopping after one read. The cap is the fairness contract: one chatty
 * client delays the others by at most this many frames per round, and what
 * is left (in the socket or already in its framing buffer) is picked up by
 * the next round, which visits every client whether or not poll flagged it.
 * The order of events does not depend on any of this: equal-time events
 * order by source index in the queue. */
#define SFEMU_MAX_DRAIN_PER_ROUND 1024
/* Slice, in milliseconds, for bounded waits. */
#define SFEMU_WAIT_SLICE_MS 5
/* How long a SIGKILLed client may take to be reaped before the hub gives up
 * waiting for it. */
#define SFEMU_KILL_REAP_MS 1000

static void msleep(int milliseconds) {
  struct timespec ts = {milliseconds / 1000, (long)(milliseconds % 1000) * 1000000L};
  nanosleep(&ts, NULL);
}

void sfemu_hub_init(sfemu_hub *hub, vclock_t *clock) {
  hub->clock = clock;
  sfemu_equeue_init(&hub->events);
  hub->clients = NULL;
  hub->count = 0;
  hub->capacity = 0;
}

static void client_free_argv(sfemu_hub_client *client) {
  if (client->argv != NULL) {
    for (char **arg = client->argv; *arg != NULL; arg++) {
      free(*arg);
    }
    free(client->argv);
    client->argv = NULL;
  }
  free(client->program);
  client->program = NULL;
}

static void client_close_socket(sfemu_hub_client *client) {
  if (client->socket >= 0) {
    close(client->socket);
    client->socket = -1;
  }
}

/* Kill a client process and wait, boundedly, for the kernel to hand it back:
 * a killed child nobody waits for lingers as a zombie. */
static void client_kill_and_reap(sfemu_hub_client *client) {
  if (client->pid <= 0) {
    return;
  }
  kill(client->pid, SIGKILL);
  for (int waited = 0; waited <= SFEMU_KILL_REAP_MS; waited += SFEMU_WAIT_SLICE_MS) {
    int status = 0;
    pid_t result = waitpid(client->pid, &status, WNOHANG);
    if (result == client->pid || (result < 0 && errno == ECHILD)) {
      break;
    }
    msleep(SFEMU_WAIT_SLICE_MS);
  }
  client->pid = 0;
  client->alive = 0;
}

void sfemu_hub_free(sfemu_hub *hub) {
  for (size_t i = 0; i < hub->count; i++) {
    sfemu_hub_client *client = &hub->clients[i];
    if (client->alive) {
      client_kill_and_reap(client);
    }
    client_close_socket(client);
    client_free_argv(client);
  }
  free(hub->clients);
  hub->clients = NULL;
  hub->count = 0;
  hub->capacity = 0;
  sfemu_equeue_free(&hub->events);
}

int sfemu_hub_add_program(sfemu_hub *hub, const char *uid, const char *program,
                          char *const argv[]) {
  if (hub->count == hub->capacity) {
    size_t capacity = hub->capacity ? hub->capacity * 2 : 4;
    sfemu_hub_client *clients = realloc(hub->clients, capacity * sizeof(*clients));
    if (clients == NULL) {
      return -1;
    }
    hub->clients = clients;
    hub->capacity = capacity;
  }

  sfemu_hub_client *client = &hub->clients[hub->count];
  memset(client, 0, sizeof(*client));
  snprintf(client->uid, sizeof(client->uid), "%s", uid);
  client->pid = -1;
  client->socket = -1;

  client->program = strdup(program);
  if (client->program == NULL) {
    return -1;
  }
  size_t argc = 0;
  while (argv[argc] != NULL) {
    argc++;
  }
  client->argv = malloc((argc + 1) * sizeof(*client->argv));
  if (client->argv == NULL) {
    free(client->program);
    client->program = NULL;
    return -1;
  }
  for (size_t i = 0; i < argc; i++) {
    client->argv[i] = strdup(argv[i]);
    if (client->argv[i] == NULL) {
      client->argv[i] = NULL;
      client_free_argv(client);
      return -1;
    }
  }
  client->argv[argc] = NULL;

  hub->count++;
  return (int)(hub->count - 1);
}

static int write_all(int fd, const uint8_t *data, size_t size) {
  size_t written = 0;
  int waited_ms = 0;
  while (written < size) {
    /* send, not write: a module that has died must fail this call with
     * EPIPE, not raise SIGPIPE and take the whole hub down with it. */
    ssize_t sent = send(fd, data + written, size - written, MSG_NOSIGNAL);
    if (sent < 0) {
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN && waited_ms < 2000) {
        /* A full send buffer is transient (the module is mid-burst); wait
         * for writability instead of failing the grant. */
        struct pollfd writable = {fd, POLLOUT, 0};
        int ready = poll(&writable, 1, 20);
        if (ready > 0 && (writable.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
          return -1; /* the peer is gone: no point waiting for room */
        }
        waited_ms += 20;
        continue;
      }
      return -1;
    }
    written += (size_t)sent;
  }
  return 0;
}

static int send_message(int fd, uint32_t type, int64_t time_ns, const uint8_t *payload,
                        uint32_t size) {
  uint8_t header[SFEMU_PROTOCOL_HEADER_SIZE];
  sfemu_proto_encode_header(header, type, size, time_ns);
  if (write_all(fd, header, sizeof(header)) != 0) {
    return -1;
  }
  if (size > 0 && write_all(fd, payload, size) != 0) {
    return -1;
  }
  return 0;
}

int sfemu_hub_start(sfemu_hub *hub) {
  for (size_t i = 0; i < hub->count; i++) {
    sfemu_hub_client *client = &hub->clients[i];
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) {
      return -1;
    }

    /* The hub end must not leak into later exec'd clients, and must be
     * non-blocking: the service loop reads every client in index order
     * and relies on EAGAIN for the sockets without pending data. */
    int flags = fcntl(pair[0], F_GETFD);
    fcntl(pair[0], F_SETFD, flags | FD_CLOEXEC);
    flags = fcntl(pair[0], F_GETFL);
    fcntl(pair[0], F_SETFL, flags | O_NONBLOCK);

    pid_t pid = fork();
    if (pid < 0) {
      close(pair[0]);
      close(pair[1]);
      return -1;
    }
    if (pid == 0) {
      close(pair[0]);
      if (pair[1] != SFEMU_HUB_FD) {
        dup2(pair[1], SFEMU_HUB_FD);
        close(pair[1]);
      }
      execv(client->program, client->argv);
      _exit(127);
    }

    close(pair[1]);
    client->pid = pid;
    client->socket = pair[0];
    client->inlen = 0;
    client->alive = 1;
    client->boot = vclock_now(hub->clock);
  }
  return 0;
}

int sfemu_hub_reap(sfemu_hub *hub) {
  int stopped = 0;
  for (size_t i = 0; i < hub->count; i++) {
    sfemu_hub_client *client = &hub->clients[i];
    if (!client->alive || client->pid <= 0) {
      continue;
    }
    int status = 0;
    pid_t result = waitpid(client->pid, &status, WNOHANG);
    if (result == client->pid || (result < 0 && errno == ECHILD)) {
      client->alive = 0;
      client_close_socket(client);
      stopped++;
    }
    /* result == 0: still running. */
  }
  return stopped;
}

/* Dispatch one fully framed message from a client's buffer. Returns 1 when it
 * was consumed, 0 when no full frame is buffered, -1 on protocol violation or
 * allocation failure. */
static int client_dispatch_frame(sfemu_hub *hub, sfemu_hub_client *client) {
  uint32_t type = 0;
  uint32_t size = 0;
  int64_t time_ns = 0;
  if (sfemu_proto_decode_header(client->inbuf, &type, &size, &time_ns) != 0) {
    return -1;
  }
  if (client->inlen < SFEMU_PROTOCOL_HEADER_SIZE + (size_t)size) {
    return 0;
  }

  if (type == SFEMU_MSG_GREET) {
    /* (Re)boot: the hub's current time is this instance's boot time. */
    client->boot = vclock_now(hub->clock);
    client->generations++;
    client->grants_sent = 0;
    client->grants_acked = 0;
    client->flaps = 0;
  } else if (type == SFEMU_MSG_REACHED) {
    /* A lockstep acknowledgement: counted, never queued. */
    if (size == SFEMU_REACHED_STATE_SIZE) {
      const uint8_t *state = client->inbuf + SFEMU_PROTOCOL_HEADER_SIZE;
      client->flaps = sfemu_proto_decode_u32(state);
      client->microflaps = sfemu_proto_decode_u32(state + 4);
      const uint64_t busy = sfemu_proto_decode_u64(state + 8);
      if (time_ns < 0 || busy > (uint64_t)time_ns || busy > (uint64_t)(INT64_MAX - client->boot))
        return -1;
      client->motor_busy_until = client->boot + (vclock_time_t)busy;
    } else if (size != 0) {
      return -1;
    }
    client->grants_acked++;
  } else if (type == SFEMU_MSG_EVENT) {
    /* Convert the client's local time onto the global timeline. */
    vclock_client_t view = {client->boot};
    vclock_time_t global_at = vclock_client_target_global(&view, time_ns);
    uint8_t *payload = client->inbuf + SFEMU_PROTOCOL_HEADER_SIZE;
    /* The client index is the event's source: equal-time events from
     * different clients then order by index, whatever order their frames
     * arrived in. */
    uint32_t source = (uint32_t)(client - hub->clients);
    if (sfemu_equeue_push_from(&hub->events, global_at, source, type, payload, size) != 0) {
      return -1;
    }
  }
  /* Hub-to-client types arriving inbound are ignored, not trusted. */

  size_t consumed = SFEMU_PROTOCOL_HEADER_SIZE + (size_t)size;
  memmove(client->inbuf, client->inbuf + consumed, client->inlen - consumed);
  client->inlen -= consumed;
  return 1;
}

/* Read what arrived on one client's socket and dispatch complete frames.
 * Returns messages handled, 0 when nothing was pending, -1 on error. */
static int client_read_step(sfemu_hub *hub, size_t index) {
  sfemu_hub_client *client = &hub->clients[index];
  int handled = 0;

  /* The socket drains straight into the framing buffer, and complete frames
   * dispatch as their bytes land, which frees space for the next read: no
   * byte of a recv can ever be dropped, so the frame alignment survives any
   * burst. The loop ends when the socket says nothing more is pending
   * (EAGAIN, or a short read that is normally all of it). */
  bool drained = false;
  for (;;) {
    while (handled < SFEMU_MAX_DRAIN_PER_ROUND && client->inlen >= SFEMU_PROTOCOL_HEADER_SIZE) {
      int progressed = client_dispatch_frame(hub, client);
      if (progressed < 0) {
        return -1;
      }
      if (progressed == 0) {
        break;
      }
      handled++;
    }
    if (handled >= SFEMU_MAX_DRAIN_PER_ROUND || drained) {
      break;
    }

    size_t space = SFEMU_INBUF_SIZE - client->inlen;
    if (space == 0) {
      break; /* one partial frame fills the buffer: wait for dispatch room */
    }
    ssize_t received = recv(client->socket, client->inbuf + client->inlen, space, 0);
    if (received < 0) {
      if (errno == EINTR || errno == EAGAIN) {
        break;
      }
      return -1;
    }
    if (received == 0) {
      /* EOF: the client has gone; the reaper confirms the process exit. */
      client->alive = 0;
      client_close_socket(client);
      break;
    }
    client->inlen += (size_t)received;
    if ((size_t)received < space) {
      /* A short read usually means nothing more is pending right now. What
       * it brought still has to be dispatched, so go round once more without
       * reading again: returning here would leave a complete frame sitting
       * in the buffer until something else made the socket readable, and a
       * lockstep round (one REACHED per grant) would wait out the poll
       * timeout for nothing. */
      drained = true;
    }
  }
  return handled;
}

int sfemu_hub_service(sfemu_hub *hub, int timeout_ms) {
  struct pollfd *polls = calloc(hub->count, sizeof(*polls));
  if (polls == NULL) {
    return -1;
  }
  size_t polled = 0;
  for (size_t i = 0; i < hub->count; i++) {
    if (hub->clients[i].socket >= 0) {
      polls[polled].fd = hub->clients[i].socket;
      polls[polled].events = POLLIN;
      polls[polled].revents = 0;
      polled++;
    }
  }
  if (polled == 0) {
    free(polls);
    return 0;
  }

  int ready = poll(polls, (nfds_t)polled, timeout_ms);
  if (ready < 0) {
    int interrupted = errno == EINTR;
    free(polls);
    return interrupted ? 0 : -1;
  }

  /* Dispatch in client index order. Determinism of the event order does not
   * depend on this (equal-time events order by source index in the queue);
   * it only keeps one round's handling stable. */
  int handled = 0;
  for (size_t i = 0; i < hub->count; i++) {
    if (hub->clients[i].socket < 0) {
      continue;
    }
    int counted = client_read_step(hub, i);
    if (counted < 0) {
      free(polls);
      return -1;
    }
    handled += counted;
  }
  free(polls);
  return handled;
}

int sfemu_hub_send_advance(sfemu_hub *hub, size_t index, vclock_time_t local_deadline) {
  if (index >= hub->count) {
    return -1;
  }
  sfemu_hub_client *client = &hub->clients[index];
  if (!client->alive || client->socket < 0 ||
      send_message(client->socket, SFEMU_MSG_ADVANCE, local_deadline, NULL, 0) != 0) {
    return -1;
  }
  client->grants_sent++;
  return 0;
}

int sfemu_hub_deliver_advance(sfemu_hub *hub, vclock_time_t local_deadline) {
  for (size_t i = 0; i < hub->count; i++) {
    sfemu_hub_client *client = &hub->clients[i];
    if (!client->alive || client->socket < 0) {
      continue;
    }
    if (sfemu_hub_send_advance(hub, i, local_deadline) != 0) {
      return -1;
    }
  }
  return 0;
}

int sfemu_hub_send_input(sfemu_hub *hub, size_t index, vclock_time_t local_at,
                         const sfemu_record *record) {
  if (index >= hub->count) {
    return -1;
  }
  sfemu_hub_client *client = &hub->clients[index];
  if (!client->alive || client->socket < 0) {
    return -1;
  }
  uint8_t payload[SFEMU_RECORD_SIZE];
  sfemu_proto_encode_record(payload, record);
  return send_message(client->socket, SFEMU_MSG_INPUT, local_at, payload, sizeof(payload));
}

static int64_t monotonic_ms(void) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

int sfemu_hub_await_grants(sfemu_hub *hub, int timeout_ms) {
  /* Host time, not the virtual clock: this bounds how long the test or
   * runner waits for a process to answer, and never enters the model. */
  const int64_t give_up = monotonic_ms() + timeout_ms;
  for (;;) {
    int outstanding = 0;
    for (size_t i = 0; i < hub->count; i++) {
      const sfemu_hub_client *client = &hub->clients[i];
      if (client->grants_acked < client->grants_sent) {
        if (!client->alive) {
          return -1;
        }
        outstanding = 1;
      }
    }
    if (!outstanding) {
      return 0;
    }
    if (monotonic_ms() >= give_up) {
      return -1;
    }
    if (sfemu_hub_service(hub, SFEMU_WAIT_SLICE_MS) < 0) {
      return -1;
    }
    sfemu_hub_reap(hub);
  }
}

int sfemu_hub_deliver_shutdown(sfemu_hub *hub) {
  for (size_t i = 0; i < hub->count; i++) {
    sfemu_hub_client *client = &hub->clients[i];
    if (client->alive && client->socket >= 0) {
      if (send_message(client->socket, SFEMU_MSG_SHUTDOWN, 0, NULL, 0) != 0) {
        return -1;
      }
    }
  }
  return 0;
}

int sfemu_hub_reset_client(sfemu_hub *hub, size_t index, int timeout_ms) {
  return sfemu_hub_power_cycle_client(hub, index, 0, timeout_ms);
}

int sfemu_hub_power_cycle_client(sfemu_hub *hub, size_t index, vclock_time_t dark_ns,
                                 int timeout_ms) {
  if (index >= hub->count || dark_ns < 0) {
    return -1;
  }
  sfemu_hub_client *client = &hub->clients[index];
  if (!client->alive || client->socket < 0) {
    return -1;
  }

  uint64_t generations_before = client->generations;
  if (send_message(client->socket, SFEMU_MSG_RESET, dark_ns, NULL, 0) != 0) {
    return -1;
  }

  /* The fresh instance GREETs once exec has replaced it, bumping its
   * generation; bounded polling of the sockets detects it. */
  int waited = 0;
  while (client->generations == generations_before && client->alive) {
    if (waited >= timeout_ms) {
      return -1;
    }
    sfemu_hub_service(hub, SFEMU_WAIT_SLICE_MS);
    sfemu_hub_reap(hub);
    waited += SFEMU_WAIT_SLICE_MS;
  }
  return client->generations != generations_before ? 0 : -1;
}

static int any_socket_open(const sfemu_hub *hub) {
  for (size_t i = 0; i < hub->count; i++) {
    if (hub->clients[i].socket >= 0) {
      return 1;
    }
  }
  return 0;
}

int sfemu_hub_shutdown(sfemu_hub *hub, int timeout_ms) {
  sfemu_hub_deliver_shutdown(hub);

  int waited = 0;
  while (waited < timeout_ms) {
    sfemu_hub_reap(hub);
    size_t alive = 0;
    for (size_t i = 0; i < hub->count; i++) {
      if (hub->clients[i].alive) {
        alive++;
      }
    }
    if (alive == 0) {
      return 0;
    }
    /* Service the sockets during the grace window so a client's last frames
     * are framed, not discarded; with no socket left to watch, just wait. */
    int serviced = sfemu_hub_service(hub, SFEMU_WAIT_SLICE_MS);
    if (serviced < 0 || !any_socket_open(hub)) {
      msleep(SFEMU_WAIT_SLICE_MS);
    }
    waited += SFEMU_WAIT_SLICE_MS;
  }

  /* Stragglers: kill them and reap, so none is left as a zombie. */
  for (size_t i = 0; i < hub->count; i++) {
    sfemu_hub_client *client = &hub->clients[i];
    if (client->alive && client->pid > 0) {
      client_kill_and_reap(client);
      client_close_socket(client);
    }
  }
  return -1;
}

int sfemu_hub_pop_event(sfemu_hub *hub, sfemu_event *out) {
  return sfemu_equeue_pop(&hub->events, out);
}
