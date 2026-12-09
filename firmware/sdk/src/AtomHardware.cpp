#include "AtomHardware.h"

#ifdef ARDUINO
#include <Arduino.h>

#ifdef ESP8266
#include <core_esp8266_waveform.h>
#endif

#ifndef IRAM_ATTR
#define IRAM_ATTR
#endif

namespace atom {
namespace hal {

namespace {

constexpr int kPulseSlots = 8;
constexpr int kQuadratureSlots = 4;

volatile uint32_t pulseCounts[kPulseSlots];
int pulsePins[kPulseSlots] = {-1, -1, -1, -1, -1, -1, -1, -1};

struct Quadrature {
  int pinA = -1;
  int pinB = -1;
  volatile uint8_t last = 0;
  volatile int32_t steps = 0;
};
Quadrature quadratures[kQuadratureSlots];

void IRAM_ATTR onPulse(void* arg) {
  volatile uint32_t& count = pulseCounts[reinterpret_cast<intptr_t>(arg)];
  count = count + 1;
}

// Every valid Gray-code transition moves one step; invalid ones (contact bounce) count as none.
void IRAM_ATTR onQuadrature(void* arg) {
  static const int8_t kStep[16] = {0, -1, 1, 0, 1, 0, 0, -1, -1, 0, 0, 1, 0, 1, -1, 0};
  Quadrature& q = quadratures[reinterpret_cast<intptr_t>(arg)];
  const uint8_t now = (digitalRead(q.pinA) << 1) | digitalRead(q.pinB);
  q.steps = q.steps + kStep[(q.last << 2) | now];
  q.last = now;
}

// attachInterruptArg() is ESP-only, so each slot gets its own argument-free handler, which
// every Arduino core's attachInterrupt() takes.
template <intptr_t Slot>
void IRAM_ATTR pulseSlot() {
  onPulse(reinterpret_cast<void*>(Slot));
}
template <intptr_t Slot>
void IRAM_ATTR quadratureSlot() {
  onQuadrature(reinterpret_cast<void*>(Slot));
}
using Isr = void (*)();
const Isr kPulseIsrs[kPulseSlots] = {pulseSlot<0>, pulseSlot<1>, pulseSlot<2>, pulseSlot<3>,
                                     pulseSlot<4>, pulseSlot<5>, pulseSlot<6>, pulseSlot<7>};
const Isr kQuadratureIsrs[kQuadratureSlots] = {
    quadratureSlot<0>, quadratureSlot<1>, quadratureSlot<2>, quadratureSlot<3>};

uint32_t atomically(volatile uint32_t& v) {
  noInterrupts();
  const uint32_t out = v;
  v = 0;
  interrupts();
  return out;
}

}  // namespace

void outputMode(uint8_t pin) { pinMode(pin, OUTPUT); }

void inputMode(uint8_t pin, bool pullUp) { pinMode(pin, pullUp ? INPUT_PULLUP : INPUT); }

void writeDigital(uint8_t pin, bool high) { digitalWrite(pin, high ? HIGH : LOW); }

void writePwm(uint8_t pin, uint8_t duty) { analogWrite(pin, duty); }

bool readDigital(uint8_t pin) { return digitalRead(pin) == HIGH; }

void tone(uint8_t pin, uint16_t hz) {
  if (hz == 0) {
    ::noTone(pin);
  } else {
    ::tone(pin, hz);
  }
}

void servo(uint8_t pin, uint16_t us) {
#if defined(ESP8266)
  if (us == 0) {
    stopWaveform(pin);
  } else {
    pinMode(pin, OUTPUT);
    startWaveform(pin, us, 20000 - us, 0);
  }
#elif defined(ESP32)
  // 50 Hz with 14-bit resolution: one count is about 1.2 us.
  const uint32_t duty = static_cast<uint32_t>(us) * 16384u / 20000u;
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  static uint64_t attached = 0;
  const uint64_t bit = 1ull << (pin & 63);
  if (!(attached & bit)) {
    ledcAttach(pin, 50, 14);
    attached |= bit;
  }
  ledcWrite(pin, duty);
#else
  // Core 2.x writes by channel: 8 and up, leaving the low channels to analogWrite().
  static int8_t channels[64];
  static uint8_t nextChannel = 8;
  static bool initialized = false;
  if (!initialized) {
    for (int8_t& c : channels) c = -1;
    initialized = true;
  }
  int8_t& channel = channels[pin & 63];
  if (channel < 0) {
    if (nextChannel >= 16) return;
    channel = static_cast<int8_t>(nextChannel++);
    ledcSetup(channel, 50, 14);
    ledcAttachPin(pin, channel);
  }
  ledcWrite(channel, duty);
#endif
#elif defined(__ZEPHYR__)
  atomServo(pin, us);
#else
  (void)pin;
  (void)us;
#endif
}

int attachPulseCounter(uint8_t pin, bool pullUp) {
  for (intptr_t slot = 0; slot < kPulseSlots; ++slot) {
    if (pulsePins[slot] != -1) continue;
    pulsePins[slot] = pin;
    pulseCounts[slot] = 0;
    pinMode(pin, pullUp ? INPUT_PULLUP : INPUT);
    attachInterrupt(digitalPinToInterrupt(pin), kPulseIsrs[slot], RISING);
    return static_cast<int>(slot);
  }
  return -1;
}

uint32_t takePulses(int slot) {
  if (slot < 0 || slot >= kPulseSlots) return 0;
  return atomically(pulseCounts[slot]);
}

int attachQuadrature(uint8_t pinA, uint8_t pinB, bool pullUp) {
  for (intptr_t slot = 0; slot < kQuadratureSlots; ++slot) {
    Quadrature& q = quadratures[slot];
    if (q.pinA != -1) continue;
    q.pinA = pinA;
    q.pinB = pinB;
    pinMode(pinA, pullUp ? INPUT_PULLUP : INPUT);
    pinMode(pinB, pullUp ? INPUT_PULLUP : INPUT);
    q.last = (digitalRead(pinA) << 1) | digitalRead(pinB);
    q.steps = 0;
    attachInterrupt(digitalPinToInterrupt(pinA), kQuadratureIsrs[slot], CHANGE);
    attachInterrupt(digitalPinToInterrupt(pinB), kQuadratureIsrs[slot], CHANGE);
    return static_cast<int>(slot);
  }
  return -1;
}

int32_t takeSteps(int slot) {
  if (slot < 0 || slot >= kQuadratureSlots) return 0;
  noInterrupts();
  const int32_t out = quadratures[slot].steps;
  quadratures[slot].steps = 0;
  interrupts();
  return out;
}

}  // namespace hal
}  // namespace atom
#endif
