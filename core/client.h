/* The client side of the hub protocol: what a spawned module process uses to
 * talk over its inherited socket (SFEMU_HUB_FD). Blocking, one message at a
 * time; the hub side lives in hub.c. */

#ifndef SFEMU_CLIENT_H
#define SFEMU_CLIENT_H

#include <stdint.h>

#include "protocol.h"

/* One message read from the hub. */
typedef struct sfemu_client_message {
  uint32_t type;
  int64_t time_ns;
  uint32_t size;
  uint8_t payload[SFEMU_PROTOCOL_MAX_PAYLOAD];
} sfemu_client_message;

/* Send one message. Returns 0, or -1 when the hub is gone. */
int sfemu_client_send(int fd, uint32_t type, int64_t time_ns, const uint8_t *payload,
                      uint32_t size);

/* Send a REPORT or other EVENT carrying one record. */
int sfemu_client_send_record(int fd, int64_t time_ns, const sfemu_record *record);

/* Block until a whole message arrives. Returns 0, or -1 on end of stream, a
 * read error or a malformed header. */
int sfemu_client_receive(int fd, sfemu_client_message *message);

#endif /* SFEMU_CLIENT_H */
