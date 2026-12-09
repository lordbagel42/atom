/*
 * Wi-Fi on the Particle Argon through its ESP32 network coprocessor.
 *
 * The ESP32 keeps Particle's factory NCP firmware (an ESP-AT build). Like
 * Device OS, we talk AT at 921600 baud with RTS/CTS, switch to a 27.010
 * multiplexer, and exchange raw 802.3 frames on mux channel 2. The ESP32
 * only does Wi-Fi; DHCP, IP, TCP, and TLS run in Zephyr's native stack on
 * the nRF52840. The result is an ordinary Ethernet-L2 Wi-Fi interface that
 * `wifi connect`, DHCP, and sockets use like any other.
 */

#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/ring_buffer.h>

#include "esp32_ncp.h"
#include "gsm0710.h"

LOG_MODULE_REGISTER(esp32_ncp, LOG_LEVEL_INF);

#define NCP_UART DT_PHANDLE(DT_PATH(zephyr_user), esp_uart)

#define DLCI_AT 1
#define DLCI_STA 2

#define AT_LINE_MAX 256
#define AT_RESP_MAX 1024

static const struct device *const uart = DEVICE_DT_GET(NCP_UART);
static const struct gpio_dt_spec esp_en = GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), esp_en_gpios);
static const struct gpio_dt_spec esp_boot = GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), esp_boot_gpios);

RING_BUF_DECLARE(rx_ring, 4096);
RING_BUF_DECLARE(tx_ring, 2048);
static K_SEM_DEFINE(rx_sem, 0, 1);
static K_SEM_DEFINE(tx_space, 0, 1);

typedef void (*at_line_fn)(const char *line, void *ctx);

static struct {
	struct net_if *iface;
	uint8_t mac[6];
	char version[24];
	int mver;

	struct gsm0710 mux;
	struct k_mutex mux_lock;
	bool muxed;
	struct k_event chan_events;

	/* AT engine: one command in flight, lines collected until a result. */
	struct k_mutex at_lock;
	struct k_sem at_done;
	char at_line[AT_LINE_MAX];
	size_t at_line_len;
	bool at_pending;
	int at_result;
	at_line_fn at_cb;
	void *at_cb_ctx;

	enum esp32_ncp_state state;
	atomic_t suspended; /* System.sleep() turned the ESP32 off */
	bool wifi_connected;
	char ssid[WIFI_SSID_MAX_LEN + 1];

	struct k_work_q *wq;
	struct k_work connect_work;
	struct k_work scan_work;
	struct k_work disconnect_work;
	struct wifi_connect_req_params connect_params;
	uint8_t connect_ssid[WIFI_SSID_MAX_LEN + 1];
	uint8_t connect_psk[WIFI_PSK_MAX_LEN + 1];
	scan_result_cb_t scan_cb;
	bool at_desync; /* a timed-out command may still answer late */

	uint8_t tx_frame[NET_ETH_MAX_FRAME_SIZE];
} ncp;

/* --- UART ------------------------------------------------------------ */

static void uart_isr(const struct device *dev, void *user_data)
{
	ARG_UNUSED(user_data);

	uart_irq_update(dev);
	if (uart_irq_rx_ready(dev)) {
		uint8_t *buf;
		uint32_t room = ring_buf_put_ptr(&rx_ring, &buf, 0);

		if (room == 0) {
			/* Ring full: stop reading so RTS holds the ESP32 off. */
			uart_irq_rx_disable(dev);
		} else {
			int n = uart_fifo_read(dev, buf, room);

			ring_buf_commit(&rx_ring, MAX(n, 0));
		}
		k_sem_give(&rx_sem);
	}
	if (uart_irq_tx_ready(dev)) {
		uint8_t *buf;
		uint32_t len = ring_buf_get_ptr(&tx_ring, &buf, 0);

		if (len == 0) {
			uart_irq_tx_disable(dev);
		} else {
			int n = uart_fifo_fill(dev, buf, len);

			ring_buf_consume(&tx_ring, MAX(n, 0));
			k_sem_give(&tx_space);
		}
	}
}

static int uart_write_all(const uint8_t *data, size_t len)
{
	while (len) {
		uint32_t n = ring_buf_put(&tx_ring, data, len);

		data += n;
		len -= n;
		uart_irq_tx_enable(uart);
		if (len && k_sem_take(&tx_space, K_MSEC(2000)) != 0) {
			/* A partial write leaves the mux or AT stream mid-frame;
			 * only a restart brings the two sides back in step. */
			ncp.state = ESP32_NCP_FAILED;
			return -ETIMEDOUT;
		}
	}
	return 0;
}

/* --- mux --------------------------------------------------------------- */

static int mux_write_cb(void *ctx, const uint8_t *data, size_t len)
{
	ARG_UNUSED(ctx);
	return uart_write_all(data, len);
}

static void at_feed(const uint8_t *data, size_t len);

static void mux_data_cb(void *ctx, uint8_t dlci, const uint8_t *data, size_t len)
{
	ARG_UNUSED(ctx);

	if (dlci == DLCI_AT) {
		at_feed(data, len);
		return;
	}
	if (dlci != DLCI_STA || !ncp.iface) {
		return;
	}

	struct net_pkt *pkt = net_pkt_rx_alloc_with_buffer(ncp.iface, len, NET_AF_UNSPEC, 0,
							   K_NO_WAIT);
	if (!pkt) {
		LOG_DBG("rx drop, no net_pkt");
		return;
	}
	if (net_pkt_write(pkt, data, len) < 0 || net_recv_data(ncp.iface, pkt) < 0) {
		net_pkt_unref(pkt);
	}
}

static void mux_state_cb(void *ctx, uint8_t dlci, enum gsm0710_state state)
{
	ARG_UNUSED(ctx);
	LOG_INF("mux channel %u %s", dlci,
		state == GSM0710_OPEN ? "open" : state == GSM0710_OPENING ? "opening" : "closed");
	if (state == GSM0710_OPEN) {
		k_event_post(&ncp.chan_events, BIT(dlci));
	} else {
		k_event_clear(&ncp.chan_events, BIT(dlci));
	}
}

static int mux_open(uint8_t dlci)
{
	int err;

	k_mutex_lock(&ncp.mux_lock, K_FOREVER);
	err = gsm0710_open(&ncp.mux, dlci, k_uptime_get_32());
	k_mutex_unlock(&ncp.mux_lock);
	if (err) {
		return err;
	}
	return k_event_wait(&ncp.chan_events, BIT(dlci), false, K_SECONDS(3)) ? 0 : -ETIMEDOUT;
}

static void io_thread(void *, void *, void *)
{
	uint8_t buf[256];

	for (;;) {
		k_sem_take(&rx_sem, K_MSEC(100));

		for (;;) {
			uint32_t n = ring_buf_get(&rx_ring, buf, sizeof(buf));

			if (n == 0) {
				break;
			}
			if (ncp.muxed) {
				k_mutex_lock(&ncp.mux_lock, K_FOREVER);
				gsm0710_feed(&ncp.mux, buf, n, k_uptime_get_32());
				k_mutex_unlock(&ncp.mux_lock);
			} else {
				at_feed(buf, n);
			}
		}
		uart_irq_rx_enable(uart);

		if (ncp.muxed) {
			bool alive;

			k_mutex_lock(&ncp.mux_lock, K_FOREVER);
			alive = gsm0710_poll(&ncp.mux, k_uptime_get_32());
			k_mutex_unlock(&ncp.mux_lock);
			if (!alive && ncp.state == ESP32_NCP_READY) {
				LOG_ERR("ESP32 stopped answering mux keepalives");
				ncp.state = ESP32_NCP_FAILED;
			}
		}
	}
}

K_THREAD_DEFINE(esp32_ncp_io, 1536, io_thread, NULL, NULL, NULL, K_PRIO_COOP(7), 0, 0);

/* --- AT ---------------------------------------------------------------- */

static void on_urc(const char *line)
{
	/* The NCP rejoins a dropped network on its own and says so. */
	if (strcmp(line, "WIFI CONNECTED") == 0 && !ncp.wifi_connected && ncp.ssid[0] &&
	    !k_work_is_pending(&ncp.connect_work)) {
		LOG_INF("Wi-Fi rejoined \"%s\"", ncp.ssid);
		ncp.wifi_connected = true;
		net_if_dormant_off(ncp.iface);
		wifi_mgmt_raise_connect_result_event(ncp.iface, WIFI_STATUS_CONN_SUCCESS);
		return;
	}
	if (strcmp(line, "WIFI DISCONNECT") == 0 && ncp.wifi_connected) {
		LOG_INF("Wi-Fi disconnected");
		ncp.wifi_connected = false;
		if (ncp.iface) {
			net_if_dormant_on(ncp.iface);
			wifi_mgmt_raise_disconnect_result_event(ncp.iface, 0);
		}
	}
}

static void at_on_line(const char *line)
{
	if (line[0] == '\0') {
		return;
	}
	if (!ncp.at_pending) {
		on_urc(line);
		return;
	}
	if (strcmp(line, "OK") == 0) {
		ncp.at_result = 0;
	} else if (strcmp(line, "ERROR") == 0 || strcmp(line, "FAIL") == 0) {
		ncp.at_result = -EIO;
	} else {
		if (strncmp(line, "WIFI ", 5) == 0) {
			on_urc(line);
		} else if (ncp.at_cb) {
			ncp.at_cb(line, ncp.at_cb_ctx);
		}
		return;
	}
	ncp.at_pending = false;
	k_sem_give(&ncp.at_done);
}

static void at_feed(const uint8_t *data, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		char c = data[i];

		if (c == '\r') {
			continue;
		}
		if (c == '\n') {
			ncp.at_line[ncp.at_line_len] = '\0';
			at_on_line(ncp.at_line);
			ncp.at_line_len = 0;
		} else if (ncp.at_line_len < sizeof(ncp.at_line) - 1) {
			ncp.at_line[ncp.at_line_len++] = c;
		}
	}
}

/* Caller holds at_lock. */
static int at_send(const char *cmd, int len, k_timeout_t timeout, at_line_fn cb, void *cb_ctx)
{
	int err;

	k_sem_reset(&ncp.at_done);
	ncp.at_cb = cb;
	ncp.at_cb_ctx = cb_ctx;
	ncp.at_result = -ETIMEDOUT;
	ncp.at_pending = true;

	if (ncp.muxed) {
		k_mutex_lock(&ncp.mux_lock, K_FOREVER);
		err = gsm0710_write(&ncp.mux, DLCI_AT, (const uint8_t *)cmd, len);
		k_mutex_unlock(&ncp.mux_lock);
	} else {
		err = uart_write_all((const uint8_t *)cmd, len);
	}

	if (err == 0) {
		k_sem_take(&ncp.at_done, timeout);
		err = ncp.at_result;
	}
	ncp.at_pending = false;
	ncp.at_cb = NULL;
	if (err == -ETIMEDOUT) {
		ncp.at_desync = true;
	}
	return err;
}

/* Sends one AT command and waits for OK/ERROR. Intermediate lines go to cb. */
static int at_cmd(k_timeout_t timeout, at_line_fn cb, void *cb_ctx, const char *fmt, ...)
{
	char cmd[200];
	va_list ap;
	int len;
	int err;

	va_start(ap, fmt);
	len = vsnprintk(cmd, sizeof(cmd) - 2, fmt, ap);
	va_end(ap);
	if (len < 0 || len >= (int)sizeof(cmd) - 2) {
		return -EINVAL;
	}
	cmd[len++] = '\r';
	cmd[len++] = '\n';

	k_mutex_lock(&ncp.at_lock, K_FOREVER);
	/* Let a late answer to the timed-out command land on a plain AT
	 * instead of being read as this command's result. */
	if (ncp.at_desync && at_send("AT\r\n", 4, K_SECONDS(1), NULL, NULL) == 0) {
		ncp.at_desync = false;
	}
	err = at_send(cmd, len, timeout, cb, cb_ctx);
	k_mutex_unlock(&ncp.at_lock);
	return err;
}

static void print_line(const char *line, void *ctx)
{
	const struct shell *sh = ctx;

	shell_print(sh, "%s", line);
}

static void copy_first(const char *line, void *ctx)
{
	char *out = ctx;

	if (out[0] == '\0') {
		strncpy(out, line, 63);
	}
}

/* --- bring-up ------------------------------------------------------------ */

static int parse_mac(const char *s, uint8_t mac[6])
{
	unsigned int b[6];

	if (sscanf(s, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
		return -EINVAL;
	}
	for (int i = 0; i < 6; i++) {
		mac[i] = b[i];
	}
	return 0;
}

static int bring_up(void)
{
	char line[64];
	int err = -ETIMEDOUT;

	ncp.muxed = false;
	ncp.at_desync = false;
	ncp.state = ESP32_NCP_STARTING;

	/* Same reset as Device OS: boot strap high, then pulse EN. */
	gpio_pin_set_raw(esp_boot.port, esp_boot.pin, 1);
	gpio_pin_set_raw(esp_en.port, esp_en.pin, 0);
	k_msleep(100);
	gpio_pin_set_raw(esp_en.port, esp_en.pin, 1);
	k_msleep(500);

	for (int i = 0; i < 10 && err; i++) {
		err = at_cmd(K_MSEC(1000), NULL, NULL, "AT");
	}
	if (err) {
		LOG_ERR("ESP32 does not answer AT (%d)", err);
		return err;
	}
	k_msleep(100);
	at_cmd(K_MSEC(500), NULL, NULL, "ATE0");

	line[0] = '\0';
	if (at_cmd(K_MSEC(1000), copy_first, line, "AT+CGMR") == 0) {
		strncpy(ncp.version, line, sizeof(ncp.version) - 1);
	}
	line[0] = '\0';
	if (at_cmd(K_MSEC(1000), copy_first, line, "AT+MVER") == 0) {
		ncp.mver = atoi(line);
	}
	line[0] = '\0';
	err = at_cmd(K_MSEC(1000), copy_first, line, "AT+GETMAC=0");
	if (err || strncmp(line, "+GETMAC: \"", 10) != 0 || parse_mac(line + 10, ncp.mac)) {
		LOG_ERR("could not read the ESP32 MAC (%d) '%s'", err, line);
		return err ? err : -EIO;
	}
	LOG_INF("ESP32 NCP %s (module %d), MAC %02x:%02x:%02x:%02x:%02x:%02x", ncp.version,
		ncp.mver, ncp.mac[0], ncp.mac[1], ncp.mac[2], ncp.mac[3], ncp.mac[4], ncp.mac[5]);
	if (ncp.mver < 4) {
		LOG_ERR("NCP firmware is too old for the multiplexer; update it with Device OS");
		return -ENOTSUP;
	}

	err = at_cmd(K_MSEC(1000), NULL, NULL, "AT+CMUX=0");
	if (err) {
		LOG_ERR("AT+CMUX failed (%d)", err);
		return err;
	}
	k_mutex_lock(&ncp.mux_lock, K_FOREVER);
	gsm0710_init(&ncp.mux, mux_write_cb, mux_data_cb, mux_state_cb, NULL);
	ncp.muxed = true;
	k_mutex_unlock(&ncp.mux_lock);

	err = mux_open(0);
	if (!err) {
		err = mux_open(DLCI_AT);
	}
	if (err) {
		LOG_ERR("could not open the mux (%d)", err);
		return err;
	}
	k_msleep(50);

	/* IP runs on the nRF; keep the ESP32's own DHCP client off the link. */
	err = at_cmd(K_MSEC(2000), NULL, NULL, "AT+CWDHCP=0,3");
	if (err) {
		LOG_ERR("AT+CWDHCP failed (%d)", err);
		return err;
	}

	ncp.state = ESP32_NCP_READY;
	LOG_INF("ESP32 NCP ready");

	/* The stack tried to bring the interface up at boot, before there
	 * was a MAC or a link, and left it down. */
	net_if_set_link_addr(ncp.iface, ncp.mac, sizeof(ncp.mac), NET_LINK_ETHERNET);
	if (!net_if_is_admin_up(ncp.iface)) {
		net_if_up(ncp.iface);
	}
#if defined(CONFIG_WIFI_CREDENTIALS_CONNECT_STORED)
	net_mgmt(NET_REQUEST_WIFI_CONNECT_STORED, ncp.iface, NULL, 0);
#endif
	return 0;
}

static void power_off(void)
{
	ncp.muxed = false;
	gpio_pin_set_raw(esp_en.port, esp_en.pin, 0);
}

static void drop_wifi(void)
{
	if (ncp.wifi_connected && ncp.iface) {
		ncp.wifi_connected = false;
		net_if_dormant_on(ncp.iface);
		wifi_mgmt_raise_disconnect_result_event(ncp.iface, 0);
	}
}

static void supervisor(void *, void *, void *)
{
	k_mutex_init(&ncp.mux_lock);
	k_mutex_init(&ncp.at_lock);
	k_sem_init(&ncp.at_done, 0, 1);
	k_event_init(&ncp.chan_events);

	if (!device_is_ready(uart) || !gpio_is_ready_dt(&esp_en) || !gpio_is_ready_dt(&esp_boot)) {
		LOG_ERR("ESP32 UART or GPIOs not ready");
		return;
	}
	gpio_pin_configure_dt(&esp_boot, GPIO_OUTPUT_HIGH);
	gpio_pin_configure_dt(&esp_en, GPIO_OUTPUT_LOW);
	uart_irq_callback_user_data_set(uart, uart_isr, NULL);
	uart_irq_rx_enable(uart);

	for (int attempt = 1;; attempt++) {
		if (atomic_get(&ncp.suspended)) {
			if (ncp.state != ESP32_NCP_OFF) {
				drop_wifi();
				power_off();
				ncp.state = ESP32_NCP_OFF;
			}
			k_sleep(K_MSEC(100));
			continue;
		}
		if (ncp.state != ESP32_NCP_READY) {
			if (bring_up() != 0) {
				ncp.state = ESP32_NCP_FAILED;
				power_off();
				k_sleep(K_SECONDS(MIN(attempt * 5, 60)));
				continue;
			}
			attempt = 0;
		}
		k_sleep(K_SECONDS(1));
		if (ncp.state == ESP32_NCP_FAILED) {
			LOG_WRN("restarting ESP32");
			drop_wifi();
			power_off();
			k_msleep(500);
		}
	}
}

K_THREAD_DEFINE(esp32_ncp_supervisor, 2048, supervisor, NULL, NULL, NULL, K_PRIO_PREEMPT(8), 0, 0);

enum esp32_ncp_state esp32_ncp_state(void)
{
	return ncp.state;
}

void esp32_ncp_power(bool on)
{
	atomic_set(&ncp.suspended, !on);
	if (on) {
		k_wakeup(esp32_ncp_supervisor);
	} else {
		/* Off now, so it is off before System OFF; the supervisor
		 * catches up with the Wi-Fi state. FAILED makes it start the
		 * ESP32 again even if the board wakes before it notices. */
		power_off();
		ncp.state = ESP32_NCP_FAILED;
	}
}

/* --- Wi-Fi management ---------------------------------------------------- */

static int at_escape(char *out, size_t size, const uint8_t *in, size_t len)
{
	size_t o = 0;

	for (size_t i = 0; i < len; i++) {
		if (in[i] == ',' || in[i] == '"' || in[i] == '\\') {
			if (o + 1 >= size) {
				return -EINVAL;
			}
			out[o++] = '\\';
		}
		if (o + 1 >= size) {
			return -EINVAL;
		}
		out[o++] = in[i];
	}
	out[o] = '\0';
	return 0;
}

static void connect_work(struct k_work *work)
{
	struct wifi_connect_req_params *p = &ncp.connect_params;
	char ssid[2 * WIFI_SSID_MAX_LEN + 1];
	char psk[2 * WIFI_PSK_MAX_LEN + 1];
	int err;

	ARG_UNUSED(work);

	if (ncp.state != ESP32_NCP_READY) {
		wifi_mgmt_raise_connect_result_event(ncp.iface, WIFI_STATUS_CONN_FAIL);
		return;
	}
	if (at_escape(ssid, sizeof(ssid), p->ssid, p->ssid_length) ||
	    at_escape(psk, sizeof(psk), p->psk ? p->psk : (const uint8_t *)"", p->psk_length)) {
		wifi_mgmt_raise_connect_result_event(ncp.iface, WIFI_STATUS_CONN_FAIL);
		return;
	}

	err = mux_open(DLCI_STA);
	if (!err) {
		LOG_INF("connecting to \"%s\"", ssid);
		err = at_cmd(K_SECONDS(25), NULL, NULL, "AT+CWJAP=\"%s\",\"%s\"", ssid, psk);
	}
	memset(psk, 0, sizeof(psk));
	memset(ncp.connect_psk, 0, sizeof(ncp.connect_psk));

	if (err) {
		LOG_WRN("Wi-Fi connect failed (%d)", err);
		wifi_mgmt_raise_connect_result_event(ncp.iface, WIFI_STATUS_CONN_FAIL);
		return;
	}
	memcpy(ncp.ssid, p->ssid, p->ssid_length);
	ncp.ssid[p->ssid_length] = '\0';
	ncp.wifi_connected = true;
	net_if_dormant_off(ncp.iface);
	wifi_mgmt_raise_connect_result_event(ncp.iface, WIFI_STATUS_CONN_SUCCESS);
}

static void disconnect_work(struct k_work *work)
{
	ARG_UNUSED(work);
	at_cmd(K_SECONDS(5), NULL, NULL, "AT+CWQAP");
	if (ncp.wifi_connected) {
		ncp.wifi_connected = false;
		net_if_dormant_on(ncp.iface);
		wifi_mgmt_raise_disconnect_result_event(ncp.iface, 0);
	}
}

static void scan_line(const char *line, void *ctx)
{
	struct wifi_scan_result res = {0};
	char ssid[WIFI_SSID_MAX_LEN + 2] = {0};
	char bssid[18] = {0};
	int security, rssi, channel;

	ARG_UNUSED(ctx);
	/* Device OS parses the same way: the SSID is unescaped, so it runs
	 * up to the next comma and keeps its closing quote. */
	if (sscanf(line, "+CWLAP:(%d,\"%33[^,],%d,\"%17[^\"]\",%d)", &security, ssid, &rssi,
		   bssid, &channel) != 5 || strlen(ssid) == 0) {
		return;
	}
	ssid[strlen(ssid) - 1] = '\0';
	res.ssid_length = strlen(ssid);
	memcpy(res.ssid, ssid, res.ssid_length);
	res.rssi = rssi;
	res.channel = channel;
	res.band = WIFI_FREQ_BAND_2_4_GHZ;
	res.security = security == 0 ? WIFI_SECURITY_TYPE_NONE : WIFI_SECURITY_TYPE_PSK;
	res.mac_length = parse_mac(bssid, res.mac) == 0 ? WIFI_MAC_ADDR_LEN : 0;
	if (ncp.scan_cb) {
		ncp.scan_cb(ncp.iface, 0, &res);
	}
}

static void scan_work(struct k_work *work)
{
	int err;

	ARG_UNUSED(work);
	err = ncp.state == ESP32_NCP_READY ? at_cmd(K_SECONDS(15), scan_line, NULL, "AT+CWLAP")
					   : -EAGAIN;
	scan_result_cb_t cb = ncp.scan_cb;

	/* Cleared first so the callback can start the next scan. */
	ncp.scan_cb = NULL;
	if (cb) {
		cb(ncp.iface, err, NULL);
	}
}

K_THREAD_STACK_DEFINE(ncp_wq_stack, 2048);
static struct k_work_q ncp_wq;

static int ncp_scan(const struct device *dev, struct net_if *iface,
		    struct wifi_scan_params *params, scan_result_cb_t cb)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);
	ARG_UNUSED(params);
	if (ncp.scan_cb) {
		return -EINPROGRESS;
	}
	ncp.scan_cb = cb;
	k_work_submit_to_queue(&ncp_wq, &ncp.scan_work);
	return 0;
}

static int ncp_connect(const struct device *dev, struct net_if *iface,
		       struct wifi_connect_req_params *params)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);
	if (params->ssid_length > WIFI_SSID_MAX_LEN || params->psk_length > WIFI_PSK_MAX_LEN) {
		return -EINVAL;
	}
	if (k_work_is_pending(&ncp.connect_work)) {
		return -EALREADY;
	}
	ncp.connect_params = *params;
	memcpy(ncp.connect_ssid, params->ssid, params->ssid_length);
	ncp.connect_params.ssid = ncp.connect_ssid;
	if (params->psk) {
		memcpy(ncp.connect_psk, params->psk, params->psk_length);
		ncp.connect_params.psk = ncp.connect_psk;
	}
	k_work_submit_to_queue(&ncp_wq, &ncp.connect_work);
	return 0;
}

static int ncp_disconnect(const struct device *dev, struct net_if *iface)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);
	k_work_submit_to_queue(&ncp_wq, &ncp.disconnect_work);
	return 0;
}

static int ncp_status(const struct device *dev, struct net_if *iface,
		      struct wifi_iface_status *status)
{
	char line[64] = {0};
	char ssid[WIFI_SSID_MAX_LEN + 1] = {0};
	char bssid[18] = {0};
	int channel = 0, rssi = 0;

	ARG_UNUSED(dev);
	ARG_UNUSED(iface);
	status->iface_mode = WIFI_MODE_INFRA;
	status->band = WIFI_FREQ_BAND_2_4_GHZ;
	if (!ncp.wifi_connected) {
		status->state = ncp.state == ESP32_NCP_READY ? WIFI_STATE_DISCONNECTED
							     : WIFI_STATE_INTERFACE_DISABLED;
		return 0;
	}
	status->state = WIFI_STATE_COMPLETED;
	if (at_cmd(K_SECONDS(2), copy_first, line, "AT+CWJAP?") == 0 &&
	    sscanf(line, "+CWJAP: \"%32[^\"]\",\"%17[^\"]\",%d,%d", ssid, bssid, &channel, &rssi) ==
		    4) {
		status->ssid_len = strlen(ssid);
		memcpy(status->ssid, ssid, status->ssid_len);
		parse_mac(bssid, status->bssid);
		status->channel = channel;
		status->rssi = rssi;
	} else {
		status->ssid_len = strlen(ncp.ssid);
		memcpy(status->ssid, ncp.ssid, status->ssid_len);
	}
	status->security = WIFI_SECURITY_TYPE_PSK;
	return 0;
}

static const struct wifi_mgmt_ops ncp_wifi_mgmt = {
	.scan = ncp_scan,
	.connect = ncp_connect,
	.disconnect = ncp_disconnect,
	.iface_status = ncp_status,
};

/* --- network interface --------------------------------------------------- */

static int ncp_send(const struct device *dev, struct net_pkt *pkt)
{
	size_t len = net_pkt_get_len(pkt);
	int err;

	ARG_UNUSED(dev);
	if (!ncp.wifi_connected) {
		return -ENETDOWN;
	}
	if (len > sizeof(ncp.tx_frame)) {
		return -EMSGSIZE;
	}
	k_mutex_lock(&ncp.mux_lock, K_FOREVER);
	err = net_pkt_read(pkt, ncp.tx_frame, len);
	if (!err) {
		err = gsm0710_write(&ncp.mux, DLCI_STA, ncp.tx_frame, len);
	}
	k_mutex_unlock(&ncp.mux_lock);
	return err;
}

static void ncp_iface_init(struct net_if *iface)
{
	ncp.iface = iface;
	net_eth_set_if_type_wifi(iface);
	net_if_set_link_addr(iface, ncp.mac, sizeof(ncp.mac), NET_LINK_ETHERNET);
	ethernet_init(iface);
	net_if_dormant_on(iface);
}

static enum ethernet_hw_caps ncp_caps(const struct device *dev, struct net_if *iface)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);
	return 0;
}

static int ncp_dev_init(const struct device *dev)
{
	ARG_UNUSED(dev);
	k_work_queue_init(&ncp_wq);
	k_work_queue_start(&ncp_wq, ncp_wq_stack, K_THREAD_STACK_SIZEOF(ncp_wq_stack),
			   K_PRIO_PREEMPT(9), NULL);
	k_work_init(&ncp.connect_work, connect_work);
	k_work_init(&ncp.scan_work, scan_work);
	k_work_init(&ncp.disconnect_work, disconnect_work);
	return 0;
}

static const struct net_wifi_mgmt_offload ncp_api = {
	.wifi_iface.iface_api.init = ncp_iface_init,
	.wifi_iface.get_capabilities = ncp_caps,
	.wifi_iface.send = ncp_send,
	.wifi_mgmt_api = &ncp_wifi_mgmt,
};

NET_DEVICE_INIT(esp32_ncp, "esp32_ncp", ncp_dev_init, NULL, NULL, NULL,
		CONFIG_WIFI_INIT_PRIORITY, &ncp_api, ETHERNET_L2,
		NET_L2_GET_CTX_TYPE(ETHERNET_L2), NET_ETH_MTU);

/* --- shell --------------------------------------------------------------- */

static int cmd_esp_at(const struct shell *sh, size_t argc, char **argv)
{
	int err;

	if (ncp.state != ESP32_NCP_READY && !(ncp.state == ESP32_NCP_STARTING)) {
		shell_warn(sh, "ESP32 is not up");
	}
	err = at_cmd(K_SECONDS(10), print_line, (void *)sh, "%s", argv[1]);
	shell_print(sh, "%s", err == 0 ? "OK" : err == -EIO ? "ERROR" : "TIMEOUT");
	return err ? -EIO : 0;
}

static int cmd_esp_status(const struct shell *sh, size_t argc, char **argv)
{
	static const char *const names[] = {"off", "starting", "ready", "failed"};

	shell_print(sh, "state %s, firmware %s (module %d), wifi %s", names[ncp.state],
		    ncp.version, ncp.mver, ncp.wifi_connected ? ncp.ssid : "disconnected");
	return 0;
}

static int cmd_esp_restart(const struct shell *sh, size_t argc, char **argv)
{
	ncp.state = ESP32_NCP_FAILED;
	shell_print(sh, "restarting ESP32");
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(esp_cmds,
	SHELL_CMD_ARG(at, NULL, "Send an AT command to the ESP32: esp at \"AT+CGMR\"", cmd_esp_at,
		      2, 0),
	SHELL_CMD(status, NULL, "ESP32 NCP state", cmd_esp_status),
	SHELL_CMD(restart, NULL, "Power-cycle the ESP32", cmd_esp_restart),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(esp, &esp_cmds, "Argon ESP32 Wi-Fi coprocessor", NULL);
