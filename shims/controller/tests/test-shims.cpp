#include "Arduino.h"
#include "Preferences.h"
#include "acutest.h"

#include <array>
#include <cstdlib>
#include <string>
#include <vector>

namespace {
struct Bench {
  uint64_t now = 0;
  int mode = 0, pin = LOW;
  std::vector<uint64_t> sent_at;
  std::vector<uint8_t> bytes;
  std::string output;

  void start(uint32_t seed = 123) {
    sfemu::controller::configure({
                                     [this] { return now; },
                                     [this](uint64_t dt) {
                                       now += dt;
                                       Serial2.receive(99);
                                     },
                                     [this](int, int value) { mode = value; },
                                     [this](int, int value) { pin = value; },
                                     [this](int) { return pin; },
                                     [this](int port, uint8_t value) {
                                       TEST_CHECK(port == 2 && pin == HIGH);
                                       sent_at.push_back(now);
                                       bytes.push_back(value);
                                     },
                                     [this](const uint8_t *data, size_t size) {
                                       output.append(reinterpret_cast<const char *>(data), size);
                                     },
                                 },
                                 seed);
  }
};

void uart_flush_keeps_driver_enabled() {
  Bench bench;
  bench.start();
  Serial2.begin(250000, SERIAL_8N1, 16, 17);
  pinMode(4, OUTPUT);
  digitalWrite(4, HIGH);
  TEST_CHECK(bench.mode == OUTPUT);
  const uint8_t frame[] = {0xa5, 1, 2};
  TEST_CHECK(Serial2.write(frame, sizeof frame) == sizeof frame);
  TEST_CHECK(bench.bytes.empty());
  Serial2.flush();
  TEST_CHECK(bench.sent_at == std::vector<uint64_t>({0, 40000, 80000}));
  TEST_CHECK(bench.bytes == std::vector<uint8_t>({0xa5, 1, 2}));
  TEST_CHECK(micros() == 120);
  TEST_CHECK(Serial2.available() == 3);
  TEST_CHECK(Serial2.read() == 99);
  digitalWrite(4, LOW);
  TEST_CHECK(digitalRead(4) == LOW);
}

void virtual_clock_wraps_and_random_replays() {
  Bench bench;
  bench.start();
  const uint32_t first = esp_random();
  const uint32_t second = esp_random();
  bench.start();
  TEST_CHECK(esp_random() == first && esp_random() == second);
  bench.now = static_cast<uint64_t>(UINT32_MAX) * 1000000;
  TEST_CHECK(millis() == UINT32_MAX);
  delay(1);
  TEST_CHECK(millis() == 0);
  const auto previous = micros();
  delayMicroseconds(40);
  TEST_CHECK(static_cast<uint32_t>(micros() - previous) == 40);
}

void console_formats_and_reads_bytes() {
  Bench bench;
  bench.start();
  TEST_CHECK(!Serial && Serial.read() == -1);
  Serial.begin(115200);
  Serial.receive('?');
  TEST_CHECK(Serial && Serial.available() == 1 && Serial.read() == '?');
  Serial.printf("%u %.2f ", 2u, 0.25);
  Serial.println("done");
  TEST_CHECK(bench.output == "2 0.25 done\r\n");
}

void preferences_are_atomic_namespaced_blobs() {
  char directory[] = "/tmp/sfemu-prefs-XXXXXX";
  if (!TEST_CHECK(mkdtemp(directory) != nullptr))
    return;
  sfemu::controller::set_preferences_root(directory);
  Preferences writer, reader;
  const std::array value = {1u, 2u, 3u};
  std::array<unsigned, 3> copy{};
  TEST_CHECK(!reader.begin("../first", true));
  TEST_CHECK(writer.begin("../first"));
  TEST_CHECK(writer.putBytes("key", value.data(), sizeof value) == sizeof value);
  writer.end();
  TEST_CHECK(reader.begin("../first", true));
  TEST_CHECK(reader.getBytesLength("key") == sizeof value);
  TEST_CHECK(reader.getBytes("key", copy.data(), sizeof value - 1) == 0);
  TEST_CHECK(reader.getBytes("key", copy.data(), sizeof copy) == sizeof copy);
  TEST_CHECK(copy == value);
  TEST_CHECK(reader.putBytes("key", value.data(), sizeof value) == 0 && !reader.remove("key"));
  TEST_CHECK(writer.begin("other") && !writer.isKey("key"));
  writer.end();
  TEST_CHECK(writer.begin("../first") && writer.remove("key") && !reader.isKey("key"));
  std::filesystem::remove_all(directory);
}
} // namespace

TEST_LIST = {
    {"UART flush completes the last stop bit", uart_flush_keeps_driver_enabled},
    {"virtual clock wraps and random stream replays", virtual_clock_wraps_and_random_replays},
    {"console formats and reads byte streams", console_formats_and_reads_bytes},
    {"preferences persist namespaced byte blobs", preferences_are_atomic_namespaced_blobs},
    {nullptr, nullptr},
};
