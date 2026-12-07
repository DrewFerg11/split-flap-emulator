/* A scripted client for the lockstep acknowledgement and INPUT tests.
 *
 * GREETs, then: every INPUT record is echoed back as an EVENT at the input's
 * own local time (so a test sees what the client received and when), every
 * ADVANCE is answered with a REACHED at the granted deadline, RESET re-execs
 * and SHUTDOWN exits. It models only the message flow a module process uses,
 * none of its physics. */

#define _POSIX_C_SOURCE 200809L

#include <string.h>
#include <unistd.h>

#include "client.h"

int main(int argc, char *argv[]) {
  (void)argc;
  uint8_t greet[SFEMU_PROTOCOL_UID_SIZE] = {'a', 'c', 'k'};
  if (sfemu_client_send(SFEMU_HUB_FD, SFEMU_MSG_GREET, 0, greet, sizeof(greet)) != 0) {
    return 3;
  }

  for (;;) {
    sfemu_client_message message;
    if (sfemu_client_receive(SFEMU_HUB_FD, &message) != 0) {
      return 3;
    }
    if (message.type == SFEMU_MSG_INPUT) {
      sfemu_record record;
      if (sfemu_proto_decode_record(message.payload, message.size, &record) != 0) {
        return 4;
      }
      if (sfemu_client_send_record(SFEMU_HUB_FD, message.time_ns, &record) != 0) {
        return 3;
      }
    } else if (message.type == SFEMU_MSG_ADVANCE) {
      if (sfemu_client_send(SFEMU_HUB_FD, SFEMU_MSG_REACHED, message.time_ns, NULL, 0) != 0) {
        return 3;
      }
    } else if (message.type == SFEMU_MSG_RESET) {
      execv(argv[0], argv);
      _exit(127);
    } else if (message.type == SFEMU_MSG_SHUTDOWN) {
      return 0;
    }
  }
}
