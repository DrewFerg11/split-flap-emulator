#include "stub-modules.h"

#include <cstring>
#include <new>
#include <vector>

#include "sfbus.h"

namespace {

constexpr vclock_time_t NS_PER_US = 1000;
constexpr vclock_time_t REPLY_DELAY_NS = 500 * NS_PER_US;
constexpr vclock_time_t SLOT_NS = sfbus::SLOT_US * NS_PER_US;
constexpr vclock_time_t NS_PER_MS = 1000000;

struct Reply {
  vclock_time_t start;
  uint8_t bytes[sfbus::MAX_FRAME];
  size_t length;
};

} // namespace

struct sfemu_stub_modules;

namespace {

struct Module {
  sfemu_stub_modules *owner = nullptr;
  size_t index = 0;
  int node = -1;
  uint32_t uid[3] = {};
  uint8_t address = sfbus::ADDR_NEW;
  sfbus::Parser parser;
  std::vector<Reply> outbox;
};

} // namespace

struct sfemu_stub_modules {
  sfemu_bus *bus = nullptr;
  sfemu_enum_chain *chain = nullptr;
  std::vector<Module> modules;
  uint64_t replies = 0;
  uint64_t late = 0;
};

namespace {

void queue_reply(Module &module, vclock_time_t start, uint8_t address, uint8_t command,
                 const void *payload, uint8_t size) {
  Reply reply;
  reply.start = start;
  reply.length = sfbus::encode(reply.bytes, address, static_cast<uint8_t>(command | sfbus::REPLY),
                               payload, size);
  module.outbox.push_back(reply);
}

void queue_ping(Module &module, vclock_time_t start, uint8_t command) {
  sfbus::Ping ping{};
  ping.fw = sfbus::FW_VERSION;
  std::memcpy(ping.uid, module.uid, sizeof(ping.uid));
  queue_reply(module, start, module.address, command, &ping, sizeof(ping));
}

/* Mirrors the module firmware's handleEnum() and handle(). */
void handle(Module &module, const sfbus::Frame &frame, vclock_time_t end) {
  sfemu_stub_modules &all = *module.owner;
  if (frame.cmd & sfbus::REPLY) {
    return;
  }
  const vclock_time_t reply_at = end + REPLY_DELAY_NS;

  if (frame.cmd == sfbus::C_DISCOVER || frame.cmd == sfbus::C_ASSIGN) {
    if (frame.addr != sfbus::ADDR_NEW || module.address != sfbus::ADDR_NEW ||
        !sfemu_enum_input(all.chain, module.index)) {
      return;
    }
    if (frame.cmd == sfbus::C_DISCOVER) {
      if (frame.len < 1) {
        return;
      }
      vclock_time_t slot = sfbus::discoverSlot(module.uid, frame.data[0]);
      queue_ping(module, reply_at + slot * SLOT_NS, frame.cmd);
    } else {
      if (frame.len < sizeof(sfbus::AssignMsg)) {
        return;
      }
      sfbus::AssignMsg assignment;
      std::memcpy(&assignment, frame.data, sizeof(assignment));
      if (std::memcmp(assignment.uid, module.uid, sizeof(module.uid)) != 0 || assignment.addr < 1 ||
          assignment.addr > sfbus::ADDR_MAX) {
        return;
      }
      module.address = assignment.addr;
      queue_ping(module, reply_at, frame.cmd);
    }
    return;
  }
  if (frame.cmd == sfbus::C_UNASSIGN) {
    if (frame.addr == sfbus::ADDR_BCAST) {
      module.address = sfbus::ADDR_NEW;
      (void)sfemu_enum_set_output(all.chain, module.index, false);
    }
    return;
  }
  if (frame.cmd == sfbus::C_ADVANCE) {
    if (frame.addr == sfbus::ADDR_BCAST && module.address != sfbus::ADDR_NEW) {
      (void)sfemu_enum_set_output(all.chain, module.index, true);
    }
    return;
  }
  if (module.address == sfbus::ADDR_NEW) {
    return;
  }
  if (frame.addr != module.address) {
    return; /* broadcasts (stop and so on) carry no reply and no mechanics here */
  }
  if (frame.cmd == sfbus::C_PING) {
    queue_ping(module, reply_at, frame.cmd);
  } else if (frame.cmd == sfbus::C_STATUS) {
    sfbus::Status status{};
    status.fw = sfbus::FW_VERSION;
    status.mode = sfbus::M_IDLE;
    status.flags = sfbus::F_FRESH;
    status.target = 255;
    status.flapX100 = -1;
    status.stop = sfbus::R_NONE;
    queue_reply(module, reply_at, module.address, frame.cmd, &status, sizeof(status));
  }
}

void listen(void *context, const sfemu_bus_byte *byte) {
  Module &module = *static_cast<Module *>(context);
  if (module.parser.feed(byte->value, static_cast<uint32_t>(byte->end / NS_PER_MS))) {
    handle(module, module.parser.frame(), byte->end);
  }
}

} // namespace

extern "C" {

sfemu_stub_modules *sfemu_stub_modules_create(sfemu_bus *bus, sfemu_enum_chain *chain,
                                              size_t count) {
  if (bus == nullptr || chain == nullptr || count == 0 || chain->count != count) {
    return nullptr;
  }
  auto *all = new (std::nothrow) sfemu_stub_modules;
  if (all == nullptr) {
    return nullptr;
  }
  all->bus = bus;
  all->chain = chain;
  /* Reserved up front: each bus listener holds a pointer into this vector. */
  all->modules.resize(count);
  for (size_t i = 0; i < count; i++) {
    Module &module = all->modules[i];
    module.owner = all;
    module.index = i;
    module.uid[0] = static_cast<uint32_t>(i + 1);
    module.uid[1] = 0x43484149u;
    module.uid[2] = static_cast<uint32_t>((i + 1) * 573u);
    module.node = sfemu_bus_attach(bus, listen, &module, false);
    if (module.node < 0) {
      delete all;
      return nullptr;
    }
  }
  return all;
}

void sfemu_stub_modules_destroy(sfemu_stub_modules *modules) { delete modules; }

void sfemu_stub_modules_settled(void *context, vclock_time_t now) {
  (void)now;
  auto *all = static_cast<sfemu_stub_modules *>(context);
  for (Module &module : all->modules) {
    for (const Reply &reply : module.outbox) {
      sfemu_bus_node &node = all->bus->nodes[module.node];
      vclock_time_t start = reply.start;
      if (start < all->bus->settled) {
        start = all->bus->settled;
        all->late++;
      }
      if (start < node.next_free) {
        start = node.next_free;
      }
      vclock_time_t end =
          start + static_cast<vclock_time_t>(reply.length) * sfemu_bus_byte_ns(all->bus);
      if (sfemu_bus_set_driver(all->bus, module.node, true, start) == 0 &&
          sfemu_bus_send_frame(all->bus, module.node, reply.bytes, reply.length, start) == 0 &&
          sfemu_bus_set_driver(all->bus, module.node, false, end) == 0) {
        all->replies++;
      }
    }
    module.outbox.clear();
  }
}

uint8_t sfemu_stub_modules_address(const sfemu_stub_modules *modules, size_t index) {
  return index < modules->modules.size() ? modules->modules[index].address : 0;
}

uint64_t sfemu_stub_modules_replies(const sfemu_stub_modules *modules) { return modules->replies; }

uint64_t sfemu_stub_modules_late_replies(const sfemu_stub_modules *modules) {
  return modules->late;
}

} // extern "C"
