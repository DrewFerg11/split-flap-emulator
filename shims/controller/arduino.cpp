#include "Arduino.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

extern "C" {
#include "rng.h"
}

namespace {
sfemu::controller::Peripherals io;
sfemu_rng random_stream;

int available(const std::deque<uint8_t> &queue) {
  return static_cast<int>(
      std::min(queue.size(), static_cast<size_t>(std::numeric_limits<int>::max())));
}

int read_byte(std::deque<uint8_t> &queue) {
  if (queue.empty())
    return -1;
  int byte = queue.front();
  queue.pop_front();
  return byte;
}
} // namespace

ConsoleSerial Serial;
HardwareSerial Serial1(1);
HardwareSerial Serial2(2);

void sfemu::controller::configure(Peripherals peripherals, uint32_t seed) {
  if (!peripherals.now_ns || !peripherals.advance_ns || !peripherals.transmit ||
      !peripherals.console_write || !peripherals.pin_mode || !peripherals.pin_read ||
      !peripherals.pin_write)
    throw std::invalid_argument("controller peripheral callbacks must be connected");
  io = std::move(peripherals);
  sfemu_rng_init(&random_stream, seed);
  Serial.reset();
  Serial1.reset();
  Serial2.reset();
}

void HardwareSerial::begin(unsigned long baud, uint32_t config, int, int) {
  constexpr uint64_t frame_ns = 10000000000;
  if (config != SERIAL_8N1 || baud == 0 || frame_ns % baud != 0)
    throw std::invalid_argument("UART requires 8N1 with a whole number of nanoseconds per frame");
  reset();
  byte_ns_ = frame_ns / baud;
}

int HardwareSerial::available() const { return ::available(rx_); }
int HardwareSerial::read() { return read_byte(rx_); }
void HardwareSerial::receive(uint8_t byte) { rx_.push_back(byte); }

size_t HardwareSerial::write(const uint8_t *data, size_t size) {
  if (!byte_ns_ || !size || !data)
    return 0;
  tx_.insert(tx_.end(), data, data + size);
  return size;
}

void HardwareSerial::flush() {
  for (uint8_t byte : tx_) {
    io.transmit(port_, byte);
    io.advance_ns(byte_ns_);
  }
  tx_.clear();
}

void HardwareSerial::reset() {
  byte_ns_ = 0;
  rx_.clear();
  tx_.clear();
}

void ConsoleSerial::begin(unsigned long baud) { started_ = baud != 0; }
ConsoleSerial::operator bool() const { return started_; }
int ConsoleSerial::available() const { return ::available(input_); }
int ConsoleSerial::read() { return read_byte(input_); }
void ConsoleSerial::receive(uint8_t byte) { input_.push_back(byte); }

size_t ConsoleSerial::write(const uint8_t *data, size_t size) {
  if (!started_ || !size || !data)
    return 0;
  io.console_write(data, size);
  return size;
}

size_t ConsoleSerial::print(const char *text) {
  return text ? write(reinterpret_cast<const uint8_t *>(text), std::strlen(text)) : 0;
}

size_t ConsoleSerial::println(const char *text) {
  const size_t size = print(text);
  return size + print("\r\n");
}

size_t ConsoleSerial::printf(const char *format, ...) {
  va_list args, copy;
  va_start(args, format);
  va_copy(copy, args);
  int count = std::vsnprintf(nullptr, 0, format, copy);
  va_end(copy);
  if (count < 0) {
    va_end(args);
    return 0;
  }
  std::vector<char> result(static_cast<size_t>(count) + 1);
  std::vsnprintf(result.data(), result.size(), format, args);
  va_end(args);
  return write(reinterpret_cast<const uint8_t *>(result.data()), static_cast<size_t>(count));
}

void ConsoleSerial::reset() {
  started_ = false;
  input_.clear();
}

uint32_t millis() { return static_cast<uint32_t>(io.now_ns() / 1000000); }
uint32_t micros() { return static_cast<uint32_t>(io.now_ns() / 1000); }
void delay(uint32_t milliseconds) { io.advance_ns(static_cast<uint64_t>(milliseconds) * 1000000); }
void delayMicroseconds(uint32_t microseconds) {
  io.advance_ns(static_cast<uint64_t>(microseconds) * 1000);
}
uint32_t esp_random() { return sfemu_rng_next(&random_stream); }
void pinMode(int pin, int mode) { io.pin_mode(pin, mode); }
void digitalWrite(int pin, int value) { io.pin_write(pin, value); }
int digitalRead(int pin) { return io.pin_read(pin); }
