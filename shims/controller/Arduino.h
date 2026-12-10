#ifndef SFEMU_CONTROLLER_ARDUINO_H
#define SFEMU_CONTROLLER_ARDUINO_H

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <vector>

constexpr int LOW = 0;
constexpr int HIGH = 1;
constexpr int OUTPUT = 3;
constexpr int INPUT_PULLUP = 5;
constexpr uint32_t SERIAL_8N1 = 0x800001c;

namespace sfemu::controller {

/* The owner advances one clock and delivers incoming events during waits.
 * UART output is reported at each start bit while the virtual DE pin is high. */
struct Peripherals {
  std::function<uint64_t()> now_ns;
  std::function<void(uint64_t)> advance_ns;
  std::function<void(int, int)> pin_mode;
  std::function<void(int, int)> pin_write;
  std::function<int(int)> pin_read;
  std::function<void(int, uint8_t)> transmit;
  std::function<void(const uint8_t *, size_t)> console_write;
};

void configure(Peripherals peripherals, uint32_t seed);

} // namespace sfemu::controller

class HardwareSerial {
public:
  explicit HardwareSerial(int port) : port_(port) {}
  void begin(unsigned long baud, uint32_t config, int rx, int tx);
  explicit operator bool() const { return byte_ns_ != 0; }
  int available() const;
  int read();
  size_t write(const uint8_t *data, size_t size);
  void flush();
  void receive(uint8_t byte);
  void reset();

private:
  int port_;
  uint64_t byte_ns_ = 0;
  std::deque<uint8_t> rx_;
  std::vector<uint8_t> tx_;
};

class ConsoleSerial {
public:
  void begin(unsigned long baud);
  explicit operator bool() const;
  int available() const;
  int read();
  size_t write(const uint8_t *data, size_t size);
  size_t print(const char *text);
  size_t println(const char *text = "");
  size_t printf(const char *format, ...);
  void receive(uint8_t byte);
  void reset();

private:
  bool started_ = false;
  std::deque<uint8_t> input_;
};

extern ConsoleSerial Serial;
extern HardwareSerial Serial1;
extern HardwareSerial Serial2;

uint32_t millis();
uint32_t micros();
void delay(uint32_t milliseconds);
void delayMicroseconds(uint32_t microseconds);
uint32_t esp_random();
void pinMode(int pin, int mode);
void digitalWrite(int pin, int value);
int digitalRead(int pin);

template <typename Value, typename Min, typename Max>
constexpr Value constrain(Value value, Min min, Max max) {
  return value < min ? static_cast<Value>(min) : value > max ? static_cast<Value>(max) : value;
}

#endif
