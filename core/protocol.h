/* Hub-to-client wire protocol.
 *
 * Every message is a 12-byte header followed by payload bytes:
 *
 *     bytes 0..3   type (little-endian uint32)
 *     bytes 4..7   payload length (little-endian uint32)
 *     bytes 8..15  time (little-endian uint64, signed nanoseconds)
 *
 * The time field is the client's local time (nanoseconds since its boot) in
 * every message, in both directions: what a client reports happened at, the
 * deadline a grant allows it to run to, and when an input reaches it. The hub
 * converts to and from the global timeline using the client's boot time.
 * Everything travels over
 * the hub-side socketpair end the child inherited at fd SFEMU_HUB_FD; the
 * socket survives the client's re-exec reset because its descriptor is
 * inherited across exec.
 *
 * Messages are one-directional commands or reports; the exchange itself stays
 * in lockstep - a module sends reports only after being granted an advance -
 * which keeps arrival ordering deterministic without extra framing (ADR 0001,
 * sections 2 and 3).
 */

#ifndef SFEMU_PROTOCOL_H
#define SFEMU_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

/* The descriptor a spawned module process finds its hub socket at. */
#define SFEMU_HUB_FD 3

/* Largest payload the protocol carries; bus-byte bursts batch above this
 * level in the bus model instead (P4). */
#define SFEMU_PROTOCOL_MAX_PAYLOAD 1024

/** Message type tags. */
typedef enum {
  /* Client to hub: announces (re)boot. Payload: 16-byte zero-padded uid. */
  SFEMU_MSG_GREET = 1,
  /* Hub to client: local time may run to the header time. No payload. */
  SFEMU_MSG_ADVANCE = 2,
  /* Client to hub: something happened at the header's local time.
   * Payload: opaque bytes (bus byte, pin edge, model tick detail). */
  SFEMU_MSG_EVENT = 3,
  /* Hub to client: re-exec yourself now. No payload. The header time is how
   * long the fresh instance stays unpowered before it boots (0 for an
   * ordinary reset), in the new instance's local nanoseconds. */
  SFEMU_MSG_RESET = 4,
  /* Hub to client: exit cleanly. No payload. */
  SFEMU_MSG_SHUTDOWN = 5,
  /* Hub to client: something reaches the client's pins at the header's local
   * time. Payload: one record (below). Inputs are sent in time order and
   * before the grant that lets the client run past their time; an input
   * stamped before the client's current local time is applied at once. */
  SFEMU_MSG_INPUT = 6,
  /* Client to hub: the client has run to the deadline of a grant and has
   * reported everything up to it. One REACHED answers each ADVANCE; the
   * header time is the deadline reached. Optional state payload for a scenario
   * client: uint32 flap count, uint32 position in millionths of a flap, and
   * uint64 local time through which the motor was last driving or moving.
   * The hub does not queue
   * it: it counts it, which is how the lockstep exchange knows a round is
   * complete (sfemu_hub_await_grants). */
  SFEMU_MSG_REACHED = 7,
} sfemu_msg_type;

/* Records carried by INPUT (hub to client) and by the EVENTs a module
 * process sends (client to hub): three bytes, the kind, a value, and flags.
 * The kind spaces are separate for the two directions.
 *
 * Inputs (the module's receivers and pins as the model drives them):
 *   BUS_BYTE  value = the byte the UART receiver clocked in; the time is the
 *             end of its stop bit. flags: FRAMING_ERROR, COLLISION. A byte
 *             with either flag still reaches the receive queue (the module's
 *             UART interrupt reads the data register whatever the error
 *             flags say); the flags are for the model's own bookkeeping.
 *   ENUM_IN   value = 0 or 1, the level on the module's ENUM_IN pin.
 *   MODULE_FAULT  value = a sfemu_module_fault applied at the stamped time.
 *
 * Reports (the module's outputs, each stamped with the local time it
 * happens at, which is never later than the grant it was reported under):
 *   BUS_DRIVER  value = 1 when the RS-485 driver enable asserts, 0 when it
 *               releases (after the last stop bit).
 *   BUS_BYTE    value = a byte whose start bit begins at the time. The bytes
 *               of one frame follow one byte time apart.
 *   ENUM_OUT    value = the level the module drives on ENUM_OUT.
 *   LED         value = 0 or 1, the status LED.
 * A module reports ENUM_OUT and LED once at boot, even when the level is
 * the default low, so the world learns the pins' level after a reset. */
#define SFEMU_RECORD_SIZE 3

typedef enum {
  SFEMU_INPUT_BUS_BYTE = 1,
  SFEMU_INPUT_ENUM_IN = 2,
  SFEMU_INPUT_MODULE_FAULT = 3,
} sfemu_input_kind;

typedef enum {
  SFEMU_FAULT_HALL_HIGH = 1,
  SFEMU_FAULT_HALL_LOW,
  SFEMU_FAULT_HALL_RESTORE,
  SFEMU_FAULT_MOTOR_JAM,
  SFEMU_FAULT_MOTOR_RESTORE,
  SFEMU_FAULT_MOTOR_DEAD,
  SFEMU_FAULT_HALL_NOISY,
} sfemu_module_fault;

typedef enum {
  SFEMU_REPORT_BUS_DRIVER = 1,
  SFEMU_REPORT_BUS_BYTE = 2,
  SFEMU_REPORT_ENUM_OUT = 3,
  SFEMU_REPORT_LED = 4,
} sfemu_report_kind;

/* Flags of an INPUT_BUS_BYTE record. */
#define SFEMU_INPUT_FLAG_FRAMING_ERROR 0x01u
#define SFEMU_INPUT_FLAG_COLLISION 0x02u

typedef struct sfemu_record {
  uint8_t kind;
  uint8_t value;
  uint8_t flags;
} sfemu_record;

#define SFEMU_PROTOCOL_HEADER_SIZE 16
#define SFEMU_REACHED_STATE_SIZE 16
/* GREET payload: a fixed 16-byte zero-padded identity. */
#define SFEMU_PROTOCOL_UID_SIZE 16

/* Encode/decode the fixed header (native struct layout is not wire-stable,
 * so fields move byte by byte through little-endian order). */
void sfemu_proto_encode_header(uint8_t *out, uint32_t type, uint32_t payload_size, int64_t time_ns);

/* Returns 0 and fills the three outputs when the header decodes cleanly. */
int sfemu_proto_decode_header(const uint8_t *in, uint32_t *type, uint32_t *payload_size,
                              int64_t *time_ns);

/* Records: encode fills SFEMU_RECORD_SIZE bytes; decode returns 0, or -1
 * when the payload is not exactly one record. */
void sfemu_proto_encode_record(uint8_t *out, const sfemu_record *record);
int sfemu_proto_decode_record(const uint8_t *in, uint32_t size, sfemu_record *record);

void sfemu_proto_encode_u32(uint8_t *out, uint32_t value);
uint32_t sfemu_proto_decode_u32(const uint8_t *in);
void sfemu_proto_encode_u64(uint8_t *out, uint64_t value);
uint64_t sfemu_proto_decode_u64(const uint8_t *in);

#endif /* SFEMU_PROTOCOL_H */
