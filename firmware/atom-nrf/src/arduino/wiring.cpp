/* The board half of the Arduino API on Particle Gen3 boards (nRF52840). */

#include <Arduino.h>

#include <hal/nrf_gpio.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/dt-bindings/adc/nrf-saadc.h>
#include <zephyr/kernel.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/clock.h>
#include <zephyr/sys/poweroff.h>
#include <sys/time.h>
#include <zephyr/sys/printk.h>

namespace {

struct PinInfo {
	uint8_t port;
	uint8_t pin;
	uint8_t ain; /* SAADC input, 0 if none */
};

/* Particle's Gen3 feather pinout, the same on the Argon and the Xenon. */
constexpr PinInfo kPins[NUM_DIGITAL_PINS] = {
	{0, 26, 0}, {0, 27, 0}, {1, 1, 0},  {1, 2, 0},  {1, 8, 0},  {1, 10, 0}, {1, 11, 0},
	{1, 12, 0}, {1, 3, 0},  {0, 6, 0},  {0, 8, 0},  {1, 14, 0}, {1, 13, 0}, {1, 15, 0},
	{0, 31, NRF_SAADC_AIN7}, {0, 30, NRF_SAADC_AIN6}, {0, 29, NRF_SAADC_AIN5},
	{0, 28, NRF_SAADC_AIN4}, {0, 4, NRF_SAADC_AIN2},  {0, 3, NRF_SAADC_AIN1},
	{0, 13, 0}, {0, 14, 0}, {0, 15, 0}, {0, 11, 0},
};

const struct device *const kPorts[] = {DEVICE_DT_GET(DT_NODELABEL(gpio0)),
				       DEVICE_DT_GET(DT_NODELABEL(gpio1))};

bool valid(pin_size_t p)
{
	return p < NUM_DIGITAL_PINS;
}

const struct device *port(pin_size_t p)
{
	return kPorts[kPins[p].port];
}

uint32_t absolute(pin_size_t p)
{
	return NRF_GPIO_PIN_MAP(kPins[p].port, kPins[p].pin);
}

/* --- PWM: analogWrite(), tone() and servos drive the nRF PWM peripherals
 * directly, since Zephyr's PWM driver fixes its pins in the devicetree. Each
 * of the four peripherals has four channels sharing one period. PWM0-1 run
 * analogWrite() at about 1 kHz, PWM2 plays one tone() at a time, and PWM3
 * drives up to four servos at 50 Hz with 1 us steps. */

NRF_PWM_Type *const kPwm[] = {NRF_PWM0, NRF_PWM1, NRF_PWM2, NRF_PWM3};
constexpr int kAnalogPwms = 2; /* PWM0-1: 8 analogWrite() pins */
constexpr uint16_t kTop = 255;

struct AnalogPwm {
	int8_t pins[4] = {-1, -1, -1, -1};
	uint16_t seq[4] = {};
};
AnalogPwm analog[kAnalogPwms];
int8_t tonePin[1] = {-1}; /* on PWM2 */
uint16_t toneSeq[1][4];
AnalogPwm servos; /* on PWM3 */

void pwmStart(NRF_PWM_Type *pwm, const uint16_t *seq, const int8_t *pins, uint16_t top,
	      uint8_t prescaler, uint32_t decoder)
{
	pwm->ENABLE = 0;
	for (int ch = 0; ch < 4; ch++) {
		pwm->PSEL.OUT[ch] = pins[ch] >= 0 ? absolute(pins[ch]) : 0xFFFFFFFF;
	}
	pwm->MODE = PWM_MODE_UPDOWN_Up;
	pwm->PRESCALER = prescaler;
	pwm->COUNTERTOP = top;
	pwm->LOOP = 0;
	pwm->DECODER = decoder;
	pwm->SEQ[0].PTR = (uint32_t)seq;
	pwm->SEQ[0].CNT = decoder == PWM_DECODER_LOAD_Individual ? 4 : 1;
	pwm->SEQ[0].REFRESH = 0;
	pwm->SEQ[0].ENDDELAY = 0;
	pwm->SHORTS = 0;
	pwm->ENABLE = 1;
	pwm->TASKS_SEQSTART[0] = 1;
}

/* A new duty cycle takes effect at the next period, without stopping the
 * other channels; only a change of pins restarts the peripheral. */
void pwmUpdate(NRF_PWM_Type *pwm, const uint16_t *seq, const int8_t *pins, uint16_t top,
	       uint8_t prescaler, bool pinsChanged)
{
	if (pinsChanged || !pwm->ENABLE) {
		pwmStart(pwm, seq, pins, top, prescaler, PWM_DECODER_LOAD_Individual);
	} else {
		pwm->TASKS_SEQSTART[0] = 1;
	}
}

void servoDetach(pin_size_t p)
{
	for (int ch = 0; ch < 4; ch++) {
		if (servos.pins[ch] == (int8_t)p) {
			servos.pins[ch] = -1;
			pwmUpdate(NRF_PWM3, servos.seq, servos.pins, 20000,
				  PWM_PRESCALER_PRESCALER_DIV_16, true);
		}
	}
}

/* Frees a pin from analogWrite() and servo pulses, for another use. */
void analogDetach(pin_size_t p)
{
	servoDetach(p);
	for (auto &a : analog) {
		for (int ch = 0; ch < 4; ch++) {
			if (a.pins[ch] == (int8_t)p) {
				a.pins[ch] = -1;
				int idx = &a - analog;
				pwmStart(kPwm[idx], a.seq, a.pins, kTop, PWM_PRESCALER_PRESCALER_DIV_64,
					 PWM_DECODER_LOAD_Individual);
			}
		}
	}
}

/* --- interrupts --- */

struct PinIrq {
	struct gpio_callback cb;
	voidFuncPtrParam fn;
	void *arg;
	gpio_flags_t trigger;
};
PinIrq irqs[NUM_DIGITAL_PINS];

void onPinIrq(const struct device *, struct gpio_callback *cb, uint32_t)
{
	auto *irq = CONTAINER_OF(cb, PinIrq, cb);
	if (irq->fn) {
		irq->fn(irq->arg);
	}
}

void callPlain(void *fn)
{
	reinterpret_cast<voidFuncPtr>(fn)();
}

/* --- ADC --- */

const struct device *const adc = DEVICE_DT_GET(DT_NODELABEL(adc));
K_MUTEX_DEFINE(adc_lock);

} // namespace

/* The wall clock behind time(), which the Atom SDK sets from the server. */
extern "C" int gettimeofday(struct timeval *tv, void *)
{
	struct timespec ts;
	sys_clock_gettime(SYS_CLOCK_REALTIME, &ts);
	tv->tv_sec = ts.tv_sec;
	tv->tv_usec = ts.tv_nsec / 1000;
	return 0;
}

extern "C" int settimeofday(const struct timeval *tv, const struct timezone *)
{
	const struct timespec ts = {.tv_sec = tv->tv_sec, .tv_nsec = tv->tv_usec * 1000};
	return sys_clock_settime(SYS_CLOCK_REALTIME, &ts);
}

uint32_t atomPinGpio(pin_size_t p)
{
	return valid(p) ? absolute(p) : 0xFFFFFFFF;
}

extern "C" {

unsigned long millis(void)
{
	return (unsigned long)k_uptime_get();
}

unsigned long micros(void)
{
	return (unsigned long)k_ticks_to_us_floor64(k_uptime_ticks());
}

void delay(unsigned long ms)
{
	k_msleep(ms);
}

void delayMicroseconds(unsigned int us)
{
	k_busy_wait(us);
}

void yield(void)
{
	k_yield();
}

void pinMode(pin_size_t p, PinMode mode)
{
	if (!valid(p)) {
		return;
	}
	analogDetach(p);
	gpio_flags_t flags = GPIO_INPUT;
	switch (mode) {
	case OUTPUT:
		flags = GPIO_OUTPUT;
		break;
	case INPUT_PULLUP:
		flags = GPIO_INPUT | GPIO_PULL_UP;
		break;
	case INPUT_PULLDOWN:
		flags = GPIO_INPUT | GPIO_PULL_DOWN;
		break;
	case OUTPUT_OPENDRAIN:
		flags = GPIO_OUTPUT | GPIO_OPEN_DRAIN;
		break;
	default:
		break;
	}
	gpio_pin_configure(port(p), kPins[p].pin, flags);
}

void digitalWrite(pin_size_t p, PinStatus status)
{
	if (valid(p)) {
		analogDetach(p);
		gpio_pin_set_raw(port(p), kPins[p].pin, status == HIGH);
	}
}

PinStatus digitalRead(pin_size_t p)
{
	if (!valid(p)) {
		return LOW;
	}
	/* The input buffer reads the pad even when the pin is an output. */
	return nrf_gpio_pin_read(absolute(p)) ? HIGH : LOW;
}

int analogRead(pin_size_t p)
{
	if (!valid(p) || !kPins[p].ain || !device_is_ready(adc)) {
		return 0;
	}
	struct adc_channel_cfg cfg = {};
	cfg.gain = ADC_GAIN_1_6;
	cfg.reference = ADC_REF_INTERNAL; /* 0.6 V x 6 = 3.6 V full scale */
	cfg.acquisition_time = ADC_ACQ_TIME(ADC_ACQ_TIME_MICROSECONDS, 10);
	cfg.channel_id = 0;
	cfg.input_positive = kPins[p].ain;

	int16_t sample = 0;
	struct adc_sequence seq = {};
	seq.channels = BIT(0);
	seq.buffer = &sample;
	seq.buffer_size = sizeof(sample);
	seq.resolution = 12; /* 0-4095, as on Particle */

	k_mutex_lock(&adc_lock, K_FOREVER);
	int err = adc_channel_setup(adc, &cfg) || adc_read(adc, &seq);
	k_mutex_unlock(&adc_lock);
	return err || sample < 0 ? 0 : sample;
}

void analogReference(uint8_t) {}

void analogWrite(pin_size_t p, int value)
{
	if (!valid(p)) {
		return;
	}
	value = CLAMP(value, 0, 255);
	AnalogPwm *slot = nullptr;
	int ch = -1;
	for (auto &a : analog) {
		for (int c = 0; c < 4 && !slot; c++) {
			if (a.pins[c] == (int8_t)p) {
				slot = &a;
				ch = c;
			}
		}
	}
	for (auto &a : analog) {
		for (int c = 0; c < 4 && !slot; c++) {
			if (a.pins[c] < 0) {
				slot = &a;
				ch = c;
			}
		}
	}
	if (!slot) {
		digitalWrite(p, value >= 128 ? HIGH : LOW); /* every channel is taken */
		return;
	}
	const bool added = slot->pins[ch] != (int8_t)p;
	if (added) {
		servoDetach(p);
		gpio_pin_configure(port(p), kPins[p].pin, GPIO_OUTPUT_LOW);
		slot->pins[ch] = p;
	}
	/* Bit 15 sets the polarity: the pin is high for `value` counts. */
	slot->seq[ch] = (uint16_t)(value | 0x8000);
	pwmUpdate(kPwm[slot - analog], slot->seq, slot->pins, kTop, PWM_PRESCALER_PRESCALER_DIV_64,
		  added);
}

void atomServo(pin_size_t p, uint16_t us)
{
	if (!valid(p)) {
		return;
	}
	int ch = -1;
	for (int c = 0; c < 4 && ch < 0; c++) {
		if (servos.pins[c] == (int8_t)p) {
			ch = c;
		}
	}
	if (us == 0) {
		if (ch >= 0) {
			servoDetach(p);
			gpio_pin_set_raw(port(p), kPins[p].pin, 0);
		}
		return;
	}
	const bool added = ch < 0;
	for (int c = 0; c < 4 && ch < 0; c++) {
		if (servos.pins[c] < 0) {
			ch = c;
		}
	}
	if (ch < 0) {
		return; /* four servos already */
	}
	if (added) {
		analogDetach(p);
		gpio_pin_configure(port(p), kPins[p].pin, GPIO_OUTPUT_LOW);
		servos.pins[ch] = p;
	}
	/* 16 MHz / 16 = 1 MHz: one count is one microsecond, 20000 is 50 Hz. */
	servos.seq[ch] = (uint16_t)(MIN(us, 20000) | 0x8000);
	pwmUpdate(NRF_PWM3, servos.seq, servos.pins, 20000, PWM_PRESCALER_PRESCALER_DIV_16, added);
}

void attachInterruptParam(pin_size_t p, voidFuncPtrParam fn, PinStatus mode, void *arg)
{
	if (!valid(p)) {
		return;
	}
	gpio_flags_t trigger = GPIO_INT_EDGE_BOTH;
	if (mode == RISING) {
		trigger = GPIO_INT_EDGE_RISING;
	} else if (mode == FALLING) {
		trigger = GPIO_INT_EDGE_FALLING;
	} else if (mode == LOW) {
		trigger = GPIO_INT_LEVEL_LOW;
	} else if (mode == HIGH) {
		trigger = GPIO_INT_LEVEL_HIGH;
	}
	PinIrq &irq = irqs[p];
	gpio_pin_interrupt_configure(port(p), kPins[p].pin, GPIO_INT_DISABLE);
	gpio_remove_callback(port(p), &irq.cb);
	irq.fn = fn;
	irq.arg = arg;
	irq.trigger = trigger;
	gpio_init_callback(&irq.cb, onPinIrq, BIT(kPins[p].pin));
	gpio_add_callback(port(p), &irq.cb);
	gpio_pin_interrupt_configure(port(p), kPins[p].pin, trigger);
}

void attachInterrupt(pin_size_t p, voidFuncPtr fn, PinStatus mode)
{
	attachInterruptParam(p, callPlain, mode, reinterpret_cast<void *>(fn));
}

void detachInterrupt(pin_size_t p)
{
	if (valid(p)) {
		gpio_pin_interrupt_configure(port(p), kPins[p].pin, GPIO_INT_DISABLE);
		gpio_remove_callback(port(p), &irqs[p].cb);
		irqs[p].fn = nullptr;
	}
}

/* --- System.sleep() --- */

void atom_radios(bool on);

static K_SEM_DEFINE(wake_sem, 0, 1);
static struct gpio_callback wake_cbs[ARRAY_SIZE(kPorts)];
static atomic_t wake_pin;

static gpio_flags_t wakeTrigger(int mode)
{
	switch (mode) {
	case RISING:
		return GPIO_INT_EDGE_RISING;
	case FALLING:
		return GPIO_INT_EDGE_FALLING;
	case CHANGE:
		return GPIO_INT_EDGE_BOTH;
	case HIGH:
		return GPIO_INT_LEVEL_HIGH;
	case LOW:
		return GPIO_INT_LEVEL_LOW;
	default:
		return 0;
	}
}

/* A wake pin must be an input. One the sketch never set up gets a pull
 * toward its idle level, as Particle's sleep does. */
static bool prepareWakePins(const pin_size_t *pins, const int *modes, uint8_t count)
{
	for (uint8_t i = 0; i < count; i++) {
		const pin_size_t p = pins[i];
		if (!valid(p) || !wakeTrigger(modes[i]) ||
		    nrf_gpio_pin_dir_get(absolute(p)) == NRF_GPIO_PIN_DIR_OUTPUT) {
			return false;
		}
	}
	for (uint8_t i = 0; i < count; i++) {
		const pin_size_t p = pins[i];
		if (nrf_gpio_pin_input_get(absolute(p)) == NRF_GPIO_PIN_INPUT_DISCONNECT) {
			const int m = modes[i];
			const gpio_flags_t pull = m == RISING || m == HIGH    ? GPIO_PULL_DOWN
						  : m == FALLING || m == LOW ? GPIO_PULL_UP
									     : 0;
			gpio_pin_configure(port(p), kPins[p].pin, GPIO_INPUT | pull);
		}
	}
	return true;
}

static void onWake(const struct device *dev, struct gpio_callback *, uint32_t fired)
{
	for (pin_size_t p = 0; p < NUM_DIGITAL_PINS; p++) {
		if (port(p) == dev && (fired & BIT(kPins[p].pin))) {
			/* Level triggers fire until turned off. */
			gpio_pin_interrupt_configure(dev, kPins[p].pin, GPIO_INT_DISABLE);
			atomic_cas(&wake_pin, -1, p);
		}
	}
	k_sem_give(&wake_sem);
}

int atomSleep(uint32_t ms, const pin_size_t *pins, const int *modes, uint8_t count, int *wakePin)
{
	if (!prepareWakePins(pins, modes, count)) {
		return -EINVAL;
	}
	atomic_set(&wake_pin, -1);
	k_sem_reset(&wake_sem);
	for (size_t i = 0; i < ARRAY_SIZE(kPorts); i++) {
		gpio_port_pins_t mask = 0;
		for (uint8_t j = 0; j < count; j++) {
			if (kPins[pins[j]].port == i) {
				mask |= BIT(kPins[pins[j]].pin);
			}
		}
		gpio_init_callback(&wake_cbs[i], onWake, mask);
		if (mask) {
			gpio_add_callback(kPorts[i], &wake_cbs[i]);
		}
	}
	/* The sketch's own handler on a wake pin sits out the sleep. An edge
	 * needs a free GPIOTE channel; without one, the pin can't wake us. */
	int err = 0;
	for (uint8_t i = 0; i < count; i++) {
		const pin_size_t p = pins[i];
		if (irqs[p].fn) {
			gpio_remove_callback(port(p), &irqs[p].cb);
		}
		if (gpio_pin_interrupt_configure(port(p), kPins[p].pin, wakeTrigger(modes[i])) != 0) {
			err = -EINVAL;
		}
	}

	int timedOut = 0;
	if (!err) {
		atom_radios(false);
		timedOut = k_sem_take(&wake_sem, ms ? K_MSEC(ms) : K_FOREVER);
		atom_radios(true);
	}

	for (uint8_t i = 0; i < count; i++) {
		const pin_size_t p = pins[i];
		gpio_pin_interrupt_configure(port(p), kPins[p].pin, GPIO_INT_DISABLE);
	}
	for (size_t i = 0; i < ARRAY_SIZE(kPorts); i++) {
		if (wake_cbs[i].pin_mask) {
			gpio_remove_callback(kPorts[i], &wake_cbs[i]);
		}
	}
	for (uint8_t i = 0; i < count; i++) {
		const pin_size_t p = pins[i];
		if (irqs[p].fn) {
			gpio_add_callback(port(p), &irqs[p].cb);
			gpio_pin_interrupt_configure(port(p), kPins[p].pin, irqs[p].trigger);
		}
	}
	*wakePin = (int)atomic_get(&wake_pin);
	return err ? err : timedOut ? 0 : 1;
}

void atomHibernate(const pin_size_t *pins, const int *modes, uint8_t count)
{
	if (!prepareWakePins(pins, modes, count)) {
		return;
	}
	atom_radios(false);
	for (uint8_t i = 0; i < count; i++) {
		const pin_size_t p = pins[i];
		const int m = modes[i];
		const bool high = m == RISING || m == HIGH ||
				  (m == CHANGE && !nrf_gpio_pin_read(absolute(p)));
		gpio_pin_interrupt_configure(port(p), kPins[p].pin, GPIO_INT_DISABLE);
		nrf_gpio_cfg_sense_set(absolute(p),
				       high ? NRF_GPIO_PIN_SENSE_HIGH : NRF_GPIO_PIN_SENSE_LOW);
	}
	/* System OFF: only a wake pin or reset brings the board back, through
	 * the bootloader like a reset. */
	sys_poweroff();
}

unsigned long pulseIn(pin_size_t p, uint8_t state, unsigned long timeout)
{
	unsigned long start = micros();
	while (digitalRead(p) == state) {
		if (micros() - start > timeout) {
			return 0;
		}
	}
	while (digitalRead(p) != state) {
		if (micros() - start > timeout) {
			return 0;
		}
	}
	unsigned long rise = micros();
	while (digitalRead(p) == state) {
		if (micros() - start > timeout) {
			return 0;
		}
	}
	return micros() - rise;
}

unsigned long pulseInLong(pin_size_t p, uint8_t state, unsigned long timeout)
{
	return pulseIn(p, state, timeout);
}

void shiftOut(pin_size_t data, pin_size_t clock, BitOrder order, uint8_t val)
{
	for (int i = 0; i < 8; i++) {
		int bit = order == LSBFIRST ? i : 7 - i;
		digitalWrite(data, (val >> bit) & 1 ? HIGH : LOW);
		digitalWrite(clock, HIGH);
		digitalWrite(clock, LOW);
	}
}

uint8_t shiftIn(pin_size_t data, pin_size_t clock, BitOrder order)
{
	uint8_t val = 0;
	for (int i = 0; i < 8; i++) {
		digitalWrite(clock, HIGH);
		int bit = order == LSBFIRST ? i : 7 - i;
		val |= (digitalRead(data) == HIGH) << bit;
		digitalWrite(clock, LOW);
	}
	return val;
}

} // extern "C"

void tone(uint8_t p, unsigned int frequency, unsigned long duration)
{
	if (!valid(p) || frequency == 0) {
		noTone(p);
		return;
	}
	/* One tone at a time, as on Arduino: a new pin takes over. */
	const int slot = 0;
	if (tonePin[slot] >= 0 && tonePin[slot] != (int8_t)p) {
		noTone(tonePin[slot]);
	}
	tonePin[slot] = p;
	analogDetach(p);
	gpio_pin_configure(port(p), kPins[p].pin, GPIO_OUTPUT_LOW);
	/* 16 MHz / 8 = 2 MHz counter: 31 Hz to 20 kHz fit in 15 bits. */
	uint16_t top = (uint16_t)MIN(2000000u / frequency, 32767u);
	int8_t pins[4] = {(int8_t)p, -1, -1, -1};
	toneSeq[slot][0] = (top / 2) | 0x8000;
	pwmStart(kPwm[2 + slot], toneSeq[slot], pins, top, PWM_PRESCALER_PRESCALER_DIV_8,
		 PWM_DECODER_LOAD_Common);
	if (duration) {
		/* Arduino's tone(pin, f, ms) returns at once and stops later. */
		static struct k_work_delayable stop[1];
		static bool init[1];
		if (!init[slot]) {
			k_work_init_delayable(&stop[slot], [](struct k_work *) {
				if (tonePin[0] >= 0) {
					noTone(tonePin[0]);
				}
			});
			init[slot] = true;
		}
		k_work_reschedule(&stop[slot], K_MSEC(duration));
	}
}

void noTone(uint8_t p)
{
	for (int slot = 0; slot < 1; slot++) {
		if (tonePin[slot] == p) {
			kPwm[2 + slot]->TASKS_STOP = 1;
			kPwm[2 + slot]->ENABLE = 0;
			kPwm[2 + slot]->PSEL.OUT[0] = 0xFFFFFFFF;
			tonePin[slot] = -1;
			if (valid(p)) {
				gpio_pin_set_raw(port(p), kPins[p].pin, 0);
			}
		}
	}
}

long random(long max)
{
	return max <= 0 ? 0 : (long)(sys_rand32_get() % (uint32_t)max);
}

long random(long min, long max)
{
	return min >= max ? min : min + random(max - min);
}

void randomSeed(unsigned long) {}

extern "C" void atom_board_init(void);

/* Sketches define setup() and loop(); they run on Zephyr's main thread. */
int main(void)
{
	atom_board_init();
	setup();
	for (;;) {
		loop();
		k_yield();
	}
	return 0;
}
