#include "Arduino.h"
#include "bench.h"

#include <cstdio>
#include <string>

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
  return 0;
}
