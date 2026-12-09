/*
 * Arduino API for Atom's Zephyr boards (Particle Argon and Xenon), so the
 * Atom SDK and sketches written for the ESP32 build here unchanged.
 * String, Print and Stream come from ArduinoCore-API; this file and
 * wiring.cpp supply the board half.
 *
 * Pins use Particle's numbering: D0-D13 are 0-13, A5-A0 are 14-19.
 */
#pragma once

#include <api/ArduinoAPI.h>
#include <cmsis_core.h>

#ifdef __cplusplus
using namespace arduino;
#endif

#define ARDUINO_ARCH_ZEPHYR 1

enum {
	D0 = 0, D1, D2, D3, D4, D5, D6, D7, D8, D9, D10, D11, D12, D13,
	A5 = 14, A4, A3, A2, A1, A0,
	D14 = A5, D15 = A4, D16 = A3, D17 = A2, D18 = A1, D19 = A0,
	/* The onboard status LED (active low) and the MODE button. */
	RGBR = 20, RGBG, RGBB, BTN,
};

#define NUM_DIGITAL_PINS 24
#define NUM_ANALOG_INPUTS 6
#define LED_BUILTIN D7
#define SDA D0
#define SCL D1
#define TX D9
#define RX D10
#define MISO D11
#define MOSI D12
#define SCK D13
#define SS A5

#define digitalPinToInterrupt(p) (p)
#define interrupts() __enable_irq()
#define noInterrupts() __disable_irq()

#ifdef __cplusplus
#include <sys/time.h>
extern "C" int settimeofday(const struct timeval *tv, const struct timezone *tz);
/* picolibc has it, but only declares it for POSIX builds. */
extern "C" struct tm *localtime_r(const time_t *t, struct tm *out);

/* Servo pulses of `us` microseconds at 50 Hz on up to four pins; 0 stops them. */
extern "C" void atomServo(pin_size_t pin, uint16_t us);

/* System.sleep() on the nRF52840. atomSleep() turns the radios off and waits
 * `ms` (0: no limit) for an edge or level (`modes` are RISING, FALLING,
 * CHANGE, HIGH, LOW) on a pin. It returns 1 when a pin woke the board,
 * setting *wakePin, 0 when time ran out, and -EINVAL for a pin that can't
 * wake it. atomHibernate() enters System OFF until a pin wakes it and
 * returns only for such a pin. */
extern "C" int atomSleep(uint32_t ms, const pin_size_t *pins, const int *modes, uint8_t count,
			 int *wakePin);
extern "C" void atomHibernate(const pin_size_t *pins, const int *modes, uint8_t count);

/* The nRF GPIO number (port * 32 + pin) of an Arduino pin. */
uint32_t atomPinGpio(pin_size_t pin);

/* The USB console, shared with the Zephyr shell. Output goes through the
 * log; input is the lines of the SDK's commands (wifi, cloud, status, ...),
 * which the shell hands over (src/arduino/console.cpp). */
class ConsoleSerial : public arduino::Stream {
public:
	void begin(unsigned long) {}
	void begin(unsigned long, uint16_t) {}
	void end() {}
	int available() override;
	int read() override;
	int peek() override;
	void flush() override {}
	size_t write(uint8_t c) override;
	size_t write(const uint8_t *buffer, size_t size) override;
	using Print::write;
	operator bool() { return true; }
};

extern ConsoleSerial Serial;
#endif
