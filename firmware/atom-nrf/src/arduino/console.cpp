/*
 * Serial for the Atom SDK. The Zephyr shell owns the USB console's input,
 * so the SDK's serial commands are shell commands that pass their line on
 * to Serial, where AtomWiFi reads it as on an ESP32. That keeps
 * `atom serial provision` (which types `wifi set ...` and `cloud set ...`)
 * working, next to the board's own `atom ...` and `ot ...` commands.
 */
#include <Arduino.h>

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/ring_buffer.h>

ConsoleSerial Serial;

RING_BUF_DECLARE(serial_rx, 512);
static struct k_spinlock rx_lock;

/* K_SPINLOCK releases the lock only when its block runs to the end, so
 * these never return from inside it. */
int ConsoleSerial::available()
{
	int n = 0;
	K_SPINLOCK(&rx_lock) {
		n = ring_buf_size_get(&serial_rx);
	}
	return n;
}

int ConsoleSerial::read()
{
	uint8_t c;
	int r = -1;
	K_SPINLOCK(&rx_lock) {
		if (ring_buf_get(&serial_rx, &c, 1)) {
			r = c;
		}
	}
	return r;
}

int ConsoleSerial::peek()
{
	uint8_t c;
	int r = -1;
	K_SPINLOCK(&rx_lock) {
		if (ring_buf_peek(&serial_rx, &c, 1)) {
			r = c;
		}
	}
	return r;
}

size_t ConsoleSerial::write(uint8_t c)
{
	printk("%c", c);
	return 1;
}

size_t ConsoleSerial::write(const uint8_t *buffer, size_t size)
{
	printk("%.*s", (int)size, (const char *)buffer);
	return size;
}

/* Rebuilds the command line, requoting arguments with spaces. The last one
 * stays bare: the SDK reads it to the end of the line (a Wi-Fi password). */
static int to_sketch(const struct shell *sh, size_t argc, char **argv)
{
	char line[384];
	size_t n = 0;

	for (size_t i = 0; i < argc; i++) {
		const bool quote = i + 1 < argc && (strpbrk(argv[i], " \t") || argv[i][0] == '\0');
		n += snprintk(line + n, sizeof(line) - n, quote ? "%s\"%s\"" : "%s%s", i ? " " : "",
			      argv[i]);
		if (n >= sizeof(line) - 1) {
			shell_error(sh, "command too long");
			return -ENOEXEC;
		}
	}
	line[n++] = '\n';

	bool queued = false;
	K_SPINLOCK(&rx_lock) {
		queued = ring_buf_space_get(&serial_rx) >= n;
		if (queued) {
			ring_buf_put(&serial_rx, reinterpret_cast<uint8_t *>(line), n);
		}
	}
	if (!queued) {
		shell_error(sh, "busy, try again");
		return -EBUSY;
	}
	return 0;
}

SHELL_CMD_ARG_REGISTER(status, NULL, "Show Wi-Fi and cloud status", to_sketch, 1, 0);
SHELL_CMD_ARG_REGISTER(wifi, NULL, "wifi scan | wifi set <ssid> <pass>", to_sketch, 2, 8);
SHELL_CMD_ARG_REGISTER(cloud, NULL, "cloud set <url> [token]", to_sketch, 2, 2);
SHELL_CMD_ARG_REGISTER(publish, NULL, "publish <name> <data>", to_sketch, 2, 8);
SHELL_CMD_ARG_REGISTER(reset, NULL, "Clear saved credentials", to_sketch, 1, 0);
SHELL_CMD_ARG_REGISTER(reboot, NULL, "Restart the device", to_sketch, 1, 0);
