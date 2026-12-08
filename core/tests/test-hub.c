/* World hub tests: one scripted exchange with dummy module clients must run
 * identically on every run (plan P2.2's acceptance), the event queue must be
 * deterministic under equal timestamps, and the re-exec reset must keep the
 * hub's timeline while the client's local time restarts. */

/* kill and waitpid live behind the POSIX feature macro in strict C11. */
#define _POSIX_C_SOURCE 200809L

#include "acutest.h"
#include "hub.h"

#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/* The scenario runs against a handful of dummy modules. */
#define CLIENT_COUNT 3

typedef struct {
  char text[65536];
  size_t len;
} trace_t;

static void trace_append(trace_t *trace, const char *format, ...) {
  va_list args;
  va_start(args, format);
  size_t room = sizeof(trace->text) - trace->len;
  int added = vsnprintf(trace->text + trace->len, room, format, args);
  va_end(args);
  if (added > 0 && (size_t)added < room) {
    trace->len += (size_t)added;
  }
}

/* Wait until every living client has greeted at least `generations` times. */
static int wait_for_generations(sfemu_hub *hub, uint64_t generations, int timeout_ms) {
  int waited = 0;
  for (;;) {
    sfemu_hub_service(hub, 5);
    int ready = 1;
    for (size_t i = 0; i < hub->count; i++) {
      if (hub->clients[i].alive && hub->clients[i].generations < generations) {
        ready = 0;
        break;
      }
    }
    if (ready && hub->count > 0) {
      return 0;
    }
    if (waited >= timeout_ms) {
      return -1;
    }
    sfemu_hub_reap(hub);
    waited += 5;
  }
}

/* Wait until the queue holds `count` events, bounded: a module that dies
 * before its EVENT lands makes this fail with the hub's state in the trace
 * instead of hanging the test run. */
static int wait_for_events(sfemu_hub *hub, size_t count, int timeout_ms, trace_t *trace) {
  int waited = 0;
  while (sfemu_equeue_count(&hub->events) < count) {
    if (waited >= timeout_ms) {
      trace_append(trace, "timeout: %zu of %zu events queued\n", sfemu_equeue_count(&hub->events),
                   count);
      for (size_t i = 0; i < hub->count; i++) {
        trace_append(trace, "  client %zu alive=%d generations=%llu\n", i, hub->clients[i].alive,
                     (unsigned long long)hub->clients[i].generations);
      }
      return -1;
    }
    if (sfemu_hub_service(hub, 5) < 0) {
      return -1;
    }
    sfemu_hub_reap(hub);
    waited += 5;
  }
  return 0;
}

static void record_events(sfemu_hub *hub, trace_t *trace) {
  sfemu_event event;
  while (sfemu_hub_pop_event(hub, &event) == 0) {
    trace_append(trace, "event at=%lld type=%u size=%u payload=%.*s\n", (long long)event.at,
                 event.type, event.size, (int)event.size, (const char *)event.payload);
    free(event.payload);
  }
}

static int run_scenario(trace_t *trace) {
  vclock_t clock;
  vclock_init(&clock);
  sfemu_hub hub;
  sfemu_hub_init(&hub, &clock);

  char *argv0[3] = {SFEMU_TEST_DUMMY_PATH, "m0", NULL};
  char *argv1[3] = {SFEMU_TEST_DUMMY_PATH, "m1", NULL};
  char *argv2[3] = {SFEMU_TEST_DUMMY_PATH, "m2", NULL};
  if (sfemu_hub_add_program(&hub, "m0", SFEMU_TEST_DUMMY_PATH, argv0) < 0 ||
      sfemu_hub_add_program(&hub, "m1", SFEMU_TEST_DUMMY_PATH, argv1) < 0 ||
      sfemu_hub_add_program(&hub, "m2", SFEMU_TEST_DUMMY_PATH, argv2) < 0 ||
      sfemu_hub_start(&hub) != 0) {
    sfemu_hub_free(&hub);
    return -1;
  }

  if (wait_for_generations(&hub, 1, 5000) != 0) {
    sfemu_hub_shutdown(&hub, 5000);
    sfemu_hub_free(&hub);
    return -1;
  }

  /* Round one: every module reports at its granted local deadline. */
  if (sfemu_hub_deliver_advance(&hub, 1000) != 0) {
    sfemu_hub_shutdown(&hub, 5000);
    sfemu_hub_free(&hub);
    return -1;
  }
  if (wait_for_events(&hub, CLIENT_COUNT * 1, 5000, trace) != 0) {
    sfemu_hub_shutdown(&hub, 1000);
    sfemu_hub_free(&hub);
    return -1;
  }

  /* The hub clock follows its grants: at least the granted local time. */
  vclock_advance_to(&clock, 1000);

  /* Reset module 1 by re-exec; physical state stays with the hub. */
  if (sfemu_hub_reset_client(&hub, 1, 5000) != 0) {
    sfemu_hub_free(&hub);
    return -1;
  }

  /* Round two: the fresh module incarnation reports in lockstep too. */
  if (sfemu_hub_deliver_advance(&hub, 2000) != 0) {
    sfemu_hub_free(&hub);
    return -1;
  }
  if (wait_for_events(&hub, CLIENT_COUNT * 2, 5000, trace) != 0) {
    sfemu_hub_shutdown(&hub, 1000);
    sfemu_hub_free(&hub);
    return -1;
  }
  vclock_advance_to(&clock, 2000);

  record_events(&hub, trace);
  trace_append(trace, "clock-at=%lld\n", (long long)vclock_now(&clock));

  if (sfemu_hub_shutdown(&hub, 5000) != 0) {
    sfemu_hub_free(&hub);
    return -1;
  }
  sfemu_hub_free(&hub);
  return 0;
}

static void test_scenario_is_identical_across_runs(void) {
  trace_t first = {{0}, 0};
  trace_t second = {{0}, 0};

  if (!TEST_CHECK(run_scenario(&first) == 0)) {
    TEST_MSG("first run trace:\n%s", first.text);
  }
  if (!TEST_CHECK(run_scenario(&second) == 0)) {
    TEST_MSG("second run trace:\n%s", second.text);
  }

  /* Same script, same hub, same result, both times. */
  TEST_CHECK(first.len == second.len);
  TEST_CHECK(memcmp(first.text, second.text, first.len) == 0);

  /* Six reports in deterministic order: the round-one events land at the
   * granted local deadline (all boots were at clock 0), and the round-two
   * events land at deadline plus each boot - the reset module re-booted at
   * 1000, so its report falls at 3000 while the others land at 2000. */
  if (!TEST_CHECK(strstr(first.text, "event at=1000 type=3 size") == first.text)) {
    TEST_MSG("trace was:\n%s", first.text);
  }
  TEST_CHECK(strstr(first.text, ":m0:0:0") != NULL);
  TEST_CHECK(strstr(first.text, ":m1:1:0") != NULL);
  TEST_CHECK(strstr(first.text, "event at=2000 type=3") != NULL);
  TEST_CHECK(strstr(first.text, "event at=3000 type=3") != NULL);
  TEST_CHECK(strstr(first.text, "clock-at=2000\n") != NULL);
}

/* A burst far larger than the socket buffer and the framing buffer: every
 * report must arrive, in order, with the hub draining as the modules write. */
static void test_burst_larger_than_the_buffers_drains_completely(void) {
  vclock_t clock;
  vclock_init(&clock);
  sfemu_hub hub;
  sfemu_hub_init(&hub, &clock);

  /* Bus-rate mode: one byte event per microsecond of granted local time. */
  char *argv0[5] = {SFEMU_TEST_DUMMY_PATH, "b0", "0", "1", NULL};
  char *argv1[5] = {SFEMU_TEST_DUMMY_PATH, "b1", "0", "1", NULL};
  TEST_CHECK(sfemu_hub_add_program(&hub, "b0", SFEMU_TEST_DUMMY_PATH, argv0) >= 0);
  TEST_CHECK(sfemu_hub_add_program(&hub, "b1", SFEMU_TEST_DUMMY_PATH, argv1) >= 0);
  TEST_CHECK(sfemu_hub_start(&hub) == 0);
  TEST_CHECK(wait_for_generations(&hub, 1, 5000) == 0);

  const long burst_us = 20000;
  TEST_CHECK(sfemu_hub_deliver_advance(&hub, burst_us * 1000L) == 0);

  trace_t trace = {{0}, 0};
  const size_t expected = 2 * (size_t)burst_us;
  if (!TEST_CHECK(wait_for_events(&hub, expected, 20000, &trace) == 0)) {
    TEST_MSG("%s", trace.text);
  }

  /* All of them, in time order, and equal times in source order. */
  size_t popped = 0;
  vclock_time_t last_at = -1;
  uint32_t last_source = 0;
  int ordered = 1;
  sfemu_event event;
  while (sfemu_hub_pop_event(&hub, &event) == 0) {
    if (event.at < last_at || (event.at == last_at && event.source < last_source)) {
      ordered = 0;
    }
    last_at = event.at;
    last_source = event.source;
    free(event.payload);
    popped++;
  }
  TEST_CHECK(popped == expected);
  TEST_CHECK(ordered);

  TEST_CHECK(sfemu_hub_shutdown(&hub, 5000) == 0);
  sfemu_hub_free(&hub);
}

/* A module that has died must fail the grant, not kill the hub: writing to
 * its closed socket would raise SIGPIPE if the hub did not ask for EPIPE. */
static void test_grant_to_a_dead_module_fails_without_killing_the_hub(void) {
  vclock_t clock;
  vclock_init(&clock);
  sfemu_hub hub;
  sfemu_hub_init(&hub, &clock);

  char *argv0[3] = {SFEMU_TEST_DUMMY_PATH, "d0", NULL};
  TEST_CHECK(sfemu_hub_add_program(&hub, "d0", SFEMU_TEST_DUMMY_PATH, argv0) >= 0);
  TEST_CHECK(sfemu_hub_start(&hub) == 0);
  TEST_CHECK(wait_for_generations(&hub, 1, 5000) == 0);

  /* Kill it and reap it ourselves; the hub still believes it is alive. */
  pid_t pid = hub.clients[0].pid;
  kill(pid, SIGKILL);
  int status = 0;
  TEST_CHECK(waitpid(pid, &status, 0) == pid);

  /* The write fails (EPIPE) and says so; the process is still here. */
  TEST_CHECK(sfemu_hub_deliver_advance(&hub, 1000) == -1);

  sfemu_hub_free(&hub);
}

/* The INPUT record codec round-trips, and a payload of the wrong size is
 * refused. */
static void test_record_codec_round_trips(void) {
  const sfemu_record in = {SFEMU_INPUT_BUS_BYTE, 0xa5, SFEMU_INPUT_FLAG_COLLISION};
  uint8_t wire[SFEMU_RECORD_SIZE];
  sfemu_proto_encode_record(wire, &in);
  TEST_CHECK(wire[0] == SFEMU_INPUT_BUS_BYTE && wire[1] == 0xa5 &&
             wire[2] == SFEMU_INPUT_FLAG_COLLISION);

  sfemu_record out = {0, 0, 0};
  TEST_CHECK(sfemu_proto_decode_record(wire, sizeof(wire), &out) == 0);
  TEST_CHECK(out.kind == in.kind && out.value == in.value && out.flags == in.flags);
  TEST_CHECK(sfemu_proto_decode_record(wire, sizeof(wire) - 1, &out) == -1);
  TEST_CHECK(sfemu_proto_decode_record(wire, sizeof(wire) + 1, &out) == -1);
}

/* INPUT reaches the client with its local time and record intact; a grant is
 * acknowledged with REACHED, which the hub counts and never queues; per-client
 * grants and inputs go only to the client named. */
static void test_input_and_grant_acknowledgement(void) {
  vclock_t clock;
  vclock_init(&clock);
  sfemu_hub hub;
  sfemu_hub_init(&hub, &clock);

  char *argv0[2] = {SFEMU_TEST_ACK_PATH, NULL};
  TEST_CHECK(sfemu_hub_add_program(&hub, "a0", SFEMU_TEST_ACK_PATH, argv0) >= 0);
  TEST_CHECK(sfemu_hub_add_program(&hub, "a1", SFEMU_TEST_ACK_PATH, argv0) >= 0);
  TEST_CHECK(sfemu_hub_start(&hub) == 0);
  TEST_CHECK(wait_for_generations(&hub, 1, 5000) == 0);

  /* Nothing outstanding yet. */
  TEST_CHECK(sfemu_hub_await_grants(&hub, 1000) == 0);

  const sfemu_record byte = {SFEMU_INPUT_BUS_BYTE, 0x5a, SFEMU_INPUT_FLAG_FRAMING_ERROR};
  const sfemu_record level = {SFEMU_INPUT_ENUM_IN, 1, 0};
  TEST_CHECK(sfemu_hub_send_input(&hub, 1, 40000, &byte) == 0);
  TEST_CHECK(sfemu_hub_send_input(&hub, 1, 80000, &level) == 0);
  TEST_CHECK(sfemu_hub_send_advance(&hub, 0, 100000) == 0);
  TEST_CHECK(sfemu_hub_send_advance(&hub, 1, 200000) == 0);
  TEST_CHECK(sfemu_hub_send_advance(&hub, 1, 300000) == 0);
  TEST_CHECK(hub.clients[0].grants_sent == 1 && hub.clients[1].grants_sent == 2);
  TEST_CHECK(sfemu_hub_await_grants(&hub, 5000) == 0);
  TEST_CHECK(hub.clients[0].grants_acked == 1 && hub.clients[1].grants_acked == 2);

  /* Only the inputs, echoed by client 1 at their own times, are queued:
   * the acknowledgements are not events. */
  TEST_CHECK(sfemu_equeue_count(&hub.events) == 2);
  sfemu_event event;
  TEST_CHECK(sfemu_hub_pop_event(&hub, &event) == 0);
  TEST_CHECK(event.at == 40000 && event.source == 1 && event.size == SFEMU_RECORD_SIZE);
  TEST_CHECK(event.payload[0] == SFEMU_INPUT_BUS_BYTE && event.payload[1] == 0x5a &&
             event.payload[2] == SFEMU_INPUT_FLAG_FRAMING_ERROR);
  free(event.payload);
  TEST_CHECK(sfemu_hub_pop_event(&hub, &event) == 0);
  TEST_CHECK(event.at == 80000 && event.payload[0] == SFEMU_INPUT_ENUM_IN && event.payload[1] == 1);
  free(event.payload);

  /* Inputs and grants for unknown clients are refused. */
  TEST_CHECK(sfemu_hub_send_input(&hub, 2, 0, &byte) == -1);
  TEST_CHECK(sfemu_hub_send_advance(&hub, 2, 0) == -1);

  TEST_CHECK(sfemu_hub_shutdown(&hub, 5000) == 0);
  sfemu_hub_free(&hub);
}

/* The service call that reads a short frame also dispatches it. A lockstep
 * round sends a grant and waits for one small REACHED; if the read that woke
 * the poll left the frame in the buffer, the round would sit out the poll
 * timeout (milliseconds per grant) for a message already received. */
static void test_a_short_read_is_dispatched_by_the_call_that_made_it(void) {
  vclock_t clock;
  vclock_init(&clock);
  sfemu_hub hub;
  sfemu_hub_init(&hub, &clock);
  char *argv0[2] = {SFEMU_TEST_ACK_PATH, NULL};
  TEST_CHECK(sfemu_hub_add_program(&hub, "a0", SFEMU_TEST_ACK_PATH, argv0) >= 0);
  TEST_CHECK(sfemu_hub_start(&hub) == 0);
  TEST_CHECK(wait_for_generations(&hub, 1, 5000) == 0);

  for (int round = 0; round < 20; round++) {
    TEST_CHECK(sfemu_hub_send_advance(&hub, 0, 1000 * (round + 1)) == 0);
    /* One call, a generous timeout: it returns when the acknowledgement
     * arrives, and must already have counted it. */
    TEST_CHECK(sfemu_hub_service(&hub, 5000) == 1);
    TEST_CHECK(hub.clients[0].grants_acked == (uint64_t)(round + 1));
  }

  TEST_CHECK(sfemu_hub_shutdown(&hub, 5000) == 0);
  sfemu_hub_free(&hub);
}

/* A reset discards the grants the previous instance owed, so the wait never
 * hangs on them; the fresh instance then acknowledges as usual. */
static void test_reset_clears_outstanding_grants(void) {
  vclock_t clock;
  vclock_init(&clock);
  sfemu_hub hub;
  sfemu_hub_init(&hub, &clock);

  char *argv0[2] = {SFEMU_TEST_ACK_PATH, NULL};
  TEST_CHECK(sfemu_hub_add_program(&hub, "a0", SFEMU_TEST_ACK_PATH, argv0) >= 0);
  TEST_CHECK(sfemu_hub_start(&hub) == 0);
  TEST_CHECK(wait_for_generations(&hub, 1, 5000) == 0);

  TEST_CHECK(sfemu_hub_send_advance(&hub, 0, 1000) == 0);
  TEST_CHECK(sfemu_hub_await_grants(&hub, 5000) == 0);
  TEST_CHECK(sfemu_hub_reset_client(&hub, 0, 5000) == 0);
  TEST_CHECK(hub.clients[0].grants_sent == 0 && hub.clients[0].grants_acked == 0);

  TEST_CHECK(sfemu_hub_send_advance(&hub, 0, 500) == 0);
  TEST_CHECK(sfemu_hub_await_grants(&hub, 5000) == 0);
  TEST_CHECK(hub.clients[0].grants_acked == 1);

  TEST_CHECK(sfemu_hub_shutdown(&hub, 5000) == 0);
  sfemu_hub_free(&hub);
}

/* A client that never acknowledges leaves its grant outstanding, and the
 * wait gives up instead of hanging. */
static void test_await_grants_times_out_for_a_silent_client(void) {
  vclock_t clock;
  vclock_init(&clock);
  sfemu_hub hub;
  sfemu_hub_init(&hub, &clock);

  char *argv0[3] = {SFEMU_TEST_DUMMY_PATH, "d0", NULL};
  TEST_CHECK(sfemu_hub_add_program(&hub, "d0", SFEMU_TEST_DUMMY_PATH, argv0) >= 0);
  TEST_CHECK(sfemu_hub_start(&hub) == 0);
  TEST_CHECK(wait_for_generations(&hub, 1, 5000) == 0);

  TEST_CHECK(sfemu_hub_send_advance(&hub, 0, 1000) == 0);
  TEST_CHECK(sfemu_hub_await_grants(&hub, 100) == -1);

  TEST_CHECK(sfemu_hub_shutdown(&hub, 5000) == 0);
  sfemu_hub_free(&hub);
}

static void test_event_queue_orders_by_time_then_submission(void) {
  sfemu_event_queue queue;
  sfemu_equeue_init(&queue);

  TEST_CHECK(sfemu_equeue_push(&queue, 30, 1, (const uint8_t *)"late", 4) == 0);
  TEST_CHECK(sfemu_equeue_push(&queue, 10, 1, (const uint8_t *)"one", 3) == 0);
  TEST_CHECK(sfemu_equeue_push(&queue, 20, 2, (const uint8_t *)"two", 3) == 0);
  TEST_CHECK(sfemu_equeue_push(&queue, 10, 1, (const uint8_t *)"three", 5) == 0);

  sfemu_event event;
  TEST_CHECK(sfemu_equeue_pop(&queue, &event) == 0);
  TEST_CHECK(event.at == 10 && memcmp(event.payload, "one", 3) == 0);
  free(event.payload);
  TEST_CHECK(sfemu_equeue_pop(&queue, &event) == 0);
  /* The equal-timestamp tiebreak is submission order. */
  TEST_CHECK(event.at == 10 && memcmp(event.payload, "three", 5) == 0);
  free(event.payload);
  TEST_CHECK(sfemu_equeue_pop(&queue, &event) == 0);
  TEST_CHECK(event.type == 2 && event.at == 20);
  free(event.payload);
  TEST_CHECK(sfemu_equeue_pop(&queue, &event) == 0);
  TEST_CHECK(event.at == 30);
  free(event.payload);
  TEST_CHECK(sfemu_equeue_pop(&queue, &event) == -1);

  sfemu_equeue_free(&queue);
}

static void test_event_queue_orders_equal_times_by_source(void) {
  sfemu_event_queue queue;
  sfemu_equeue_init(&queue);

  /* Pushed in the opposite order to their sources, as if frames from a later
   * client arrived first: the order must not follow arrival. */
  TEST_CHECK(sfemu_equeue_push_from(&queue, 10, 2, 1, (const uint8_t *)"c", 1) == 0);
  TEST_CHECK(sfemu_equeue_push_from(&queue, 10, 0, 1, (const uint8_t *)"a", 1) == 0);
  TEST_CHECK(sfemu_equeue_push_from(&queue, 10, 1, 1, (const uint8_t *)"b", 1) == 0);
  TEST_CHECK(sfemu_equeue_push_from(&queue, 10, 1, 1, (const uint8_t *)"B", 1) == 0);

  const char *expected = "abBc";
  for (size_t i = 0; i < 4; i++) {
    sfemu_event event;
    TEST_CHECK(sfemu_equeue_pop(&queue, &event) == 0);
    TEST_CHECK(event.payload[0] == (uint8_t)expected[i]);
    free(event.payload);
  }

  sfemu_equeue_free(&queue);
}

TEST_LIST = {
    {"scenario identical across runs", test_scenario_is_identical_across_runs},
    {"burst larger than the buffers drains completely",
     test_burst_larger_than_the_buffers_drains_completely},
    {"grant to a dead module fails without killing the hub",
     test_grant_to_a_dead_module_fails_without_killing_the_hub},
    {"record codec round trips", test_record_codec_round_trips},
    {"input and grant acknowledgement", test_input_and_grant_acknowledgement},
    {"a short read is dispatched by the call that made it",
     test_a_short_read_is_dispatched_by_the_call_that_made_it},
    {"reset clears outstanding grants", test_reset_clears_outstanding_grants},
    {"await grants times out for a silent client", test_await_grants_times_out_for_a_silent_client},
    {"event queue equal times by source", test_event_queue_orders_equal_times_by_source},
    {"event queue time then submission", test_event_queue_orders_by_time_then_submission},
    {NULL, NULL}};
