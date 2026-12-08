/* Client side of the hub protocol: see client.h. POSIX-only. */

#define _POSIX_C_SOURCE 200809L

#include "client.h"

#include <errno.h>
#include <unistd.h>

static int read_full(int fd, uint8_t *data, size_t size) {
  size_t have = 0;
  while (have < size) {
    ssize_t got = read(fd, data + have, size - have);
    if (got < 0 && errno == EINTR) {
      continue;
    }
    if (got <= 0) {
      return -1;
    }
    have += (size_t)got;
  }
  return 0;
}

static int write_full(int fd, const uint8_t *data, size_t size) {
  size_t sent = 0;
  while (sent < size) {
    ssize_t put = write(fd, data + sent, size - sent);
    if (put < 0 && errno == EINTR) {
      continue;
    }
    if (put <= 0) {
      return -1;
    }
    sent += (size_t)put;
  }
  return 0;
}

int sfemu_client_send(int fd, uint32_t type, int64_t time_ns, const uint8_t *payload,
                      uint32_t size) {
  /* One buffer, one write: a frame is never interleaved or split by a
   * second writer, and costs one system call. */
  uint8_t frame[SFEMU_PROTOCOL_HEADER_SIZE + SFEMU_PROTOCOL_MAX_PAYLOAD];
  if (size > SFEMU_PROTOCOL_MAX_PAYLOAD) {
    return -1;
  }
  sfemu_proto_encode_header(frame, type, size, time_ns);
  for (uint32_t i = 0; i < size; i++) {
    frame[SFEMU_PROTOCOL_HEADER_SIZE + i] = payload[i];
  }
  return write_full(fd, frame, SFEMU_PROTOCOL_HEADER_SIZE + size);
}

int sfemu_client_send_record(int fd, int64_t time_ns, const sfemu_record *record) {
  uint8_t payload[SFEMU_RECORD_SIZE];
  sfemu_proto_encode_record(payload, record);
  return sfemu_client_send(fd, SFEMU_MSG_EVENT, time_ns, payload, sizeof(payload));
}

int sfemu_client_receive(int fd, sfemu_client_message *message) {
  uint8_t header[SFEMU_PROTOCOL_HEADER_SIZE];
  if (read_full(fd, header, sizeof(header)) != 0) {
    return -1;
  }
  if (sfemu_proto_decode_header(header, &message->type, &message->size, &message->time_ns) != 0) {
    return -1;
  }
  if (message->size > 0 && read_full(fd, message->payload, message->size) != 0) {
    return -1;
  }
  return 0;
}
