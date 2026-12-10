#include "Arduino.h"
#include "bench.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {
struct Queue {
  std::vector<int> order;
  bool usable = true;
};

void third(void *ctx, bool ok, const sfbus::Frame &) {
  auto &queue = *static_cast<Queue *>(ctx);
  queue.order.push_back(3);
  queue.usable &= ok;
}

void first(void *ctx, bool ok, const sfbus::Frame &) {
  auto &queue = *static_cast<Queue *>(ctx);
  queue.order.push_back(1);
  sfbus::Frame reply{};
  queue.usable &= ok && !sfctl::request(sfbus::ADDR_BCAST, sfbus::C_STATUS, reply);
  queue.usable &= sfctl::postRequest(sfbus::ADDR_BCAST, sfbus::C_STATUS, nullptr, 0, 1, third, ctx);
}

void second(void *ctx, bool ok, const sfbus::Frame &) {
  auto &queue = *static_cast<Queue *>(ctx);
  queue.order.push_back(2);
  queue.usable &= ok;
}

bool check_requests() {
  Queue queue;
  if (!sfctl::postRequest(sfbus::ADDR_BCAST, sfbus::C_STATUS, nullptr, 0, 1, first, &queue) ||
      !sfctl::postRequest(sfbus::ADDR_BCAST, sfbus::C_STATUS, nullptr, 0, 1, second, &queue) ||
      !queue.order.empty())
    return false;
  sfbus::Frame reply{};
  if (!sfctl::request(sfbus::ADDR_BCAST, sfbus::C_STATUS, reply) || !queue.usable ||
      queue.order != std::vector<int>{1, 2})
    return false;
  // The third request was posted by the first callback, behind the blocking
  // request. It completes only on the next explicit service call.
  return sfctl::serviceBus() && !sfctl::serviceBus() && queue.usable &&
         queue.order == std::vector<int>{1, 2, 3};
}

bool check_full_queue() {
  Queue queue;
  if (!sfctl::postRequest(sfbus::ADDR_BCAST, sfbus::C_STATUS, nullptr, 0, 1, first, &queue))
    return false;
  while (sfctl::postRequest(sfbus::ADDR_BCAST, sfbus::C_STATUS, nullptr, 0, 1, nullptr, nullptr)) {
  }
  sfbus::Frame reply{};
  // The first callback fills the slot it freed. The blocking call must keep
  // servicing the queue until it can enqueue and complete its own request.
  return sfctl::request(sfbus::ADDR_BCAST, sfbus::C_STATUS, reply) && queue.usable &&
         queue.order == std::vector<int>{1, 3} && !sfctl::serviceBus();
}
} // namespace

int main() {
  uint64_t now = 0;
  std::string output;
  sfemu::controller::configure({
                                   [&] { return now; },
                                   [&](uint64_t step) { now += step; },
                                   [](int, int) {},
                                   [](int, int) {},
                                   [](int) { return HIGH; },
                                   [](int, uint8_t) {},
                                   [&](const uint8_t *data, size_t size) {
                                     output.append(reinterpret_cast<const char *>(data), size);
                                   },
                               },
                               1);
  if (!sfctl::beginBench())
    return 1;
  Serial.receive('?');
  Serial.receive('\n');
  sfctl::serviceBench();
  sfctl::serviceBench();
  if (output.find("STOP ALL") == std::string::npos) {
    std::fputs(output.c_str(), stderr);
    return 1;
  }
  if (!check_requests()) {
    std::fputs("cooperative request dispatch violated FIFO or callback rules\n", stderr);
    return 1;
  }
  if (!check_full_queue()) {
    std::fputs("blocking request failed after a callback refilled the queue\n", stderr);
    return 1;
  }
  return 0;
}
