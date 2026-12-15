/*
 * Direct uplink: a WebSocket to the Atom server over whatever IP interface
 * routes there (Wi-Fi on the Argon). Reconnects with backoff.
 */

#include <algorithm>
#include <string>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/tls_credentials.h>
#include <zephyr/net/websocket.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/byteorder.h>

#include "AtomProtocol.h"
#include "link.h"
#include "ca_certs.h"

LOG_MODULE_REGISTER(atom_ws, LOG_LEVEL_INF);

namespace {

class WsUplink : public atom::link::Uplink {
public:
	int ws = -1;
	int sock = -1; /* the TCP or TLS socket under ws */
	struct k_mutex tx_lock;

	/* Frames are written here rather than with websocket_send_msg(): that
	 * sends header and payload as two buffers, and when TLS takes the
	 * header but not yet the payload, Zephyr's TLS sendmsg reports only
	 * EAGAIN and the retry writes the header again, which corrupts the
	 * stream. One buffer per fragment and a blocking send() count every
	 * byte. Fragments fit one 2 KB TLS record. */
	static constexpr size_t kFragment = 1536;
	uint8_t tx[kFragment + 8];

	bool send(const std::string &frame) override
	{
		k_mutex_lock(&tx_lock, K_FOREVER);
		bool ok = sock >= 0;
		for (size_t off = 0; ok && (off == 0 || off < frame.size()); off += kFragment) {
			const size_t n = std::min(kFragment, frame.size() - off);
			const bool final = off + n == frame.size();
			ok = send_fragment(off == 0 ? 0x1 : 0x0, final,
					   (const uint8_t *)frame.data() + off, n);
		}
		k_mutex_unlock(&tx_lock);
		return ok;
	}

	/* RFC 6455 client frame: FIN and opcode, masked length, key, payload. */
	bool send_fragment(uint8_t opcode, bool final, const uint8_t *payload, size_t n)
	{
		size_t len = 0;
		tx[len++] = (final ? 0x80 : 0) | opcode;
		if (n < 126) {
			tx[len++] = 0x80 | n;
		} else {
			tx[len++] = 0x80 | 126;
			tx[len++] = n >> 8;
			tx[len++] = n & 0xff;
		}
		const uint32_t key = sys_rand32_get();
		const uint8_t *k = tx + len;
		sys_put_be32(key, tx + len);
		len += 4;
		for (size_t i = 0; i < n; i++) {
			tx[len + i] = payload[i] ^ k[i % 4];
		}
		len += n;
		for (size_t off = 0; off < len;) {
			ssize_t sent = zsock_send(sock, tx + off, len - off, 0);
			if (sent <= 0) {
				/* Part of a frame may be out, or held by TLS: nothing
				 * after it would arrive intact. The receive loop ends
				 * the session. */
				LOG_WRN("WebSocket send failed (%d), reconnecting", errno);
				sock = -1;
				atomic_set(&tx_failed, 1);
				return false;
			}
			off += sent;
		}
		return true;
	}

	const char *name() const override { return "websocket"; }

	void restart() override { atomic_set(&restart_requested, 1); }

	atomic_t restart_requested = ATOMIC_INIT(0);
	atomic_t tx_failed = ATOMIC_INIT(0);
};

WsUplink uplink;
/* The library keeps tmp_buf as its raw receive buffer after the handshake,
 * so payloads must land somewhere else: sharing one buffer corrupts every
 * frame that arrives in the same TCP read as an earlier one. */
uint8_t ws_buf[2048];
uint8_t rx_buf[2048];

constexpr sec_tag_t kCaTag = 1;

/* TLS when the URL is https:// or wss://, checked against ca_certs.h and
 * the server's name. */
int open_tcp(const atom::ParsedServerURL &url)
{
	struct zsock_addrinfo hints = {};
	struct zsock_addrinfo *res = nullptr;
	char port[8];

	hints.ai_socktype = NET_SOCK_STREAM;
	snprintk(port, sizeof(port), "%u", url.port);
	int err = zsock_getaddrinfo(url.host.c_str(), port, &hints, &res);
	if (err) {
		LOG_WRN("cannot resolve %s (%d)", url.host.c_str(), err);
		return -EHOSTUNREACH;
	}

	int sock = -1;
	for (auto *ai = res; ai; ai = ai->ai_next) {
		sock = zsock_socket(ai->ai_family, ai->ai_socktype,
				    url.ssl ? NET_IPPROTO_TLS_1_2 : ai->ai_protocol);
		if (sock < 0) {
			LOG_WRN("cannot open a socket (%d)", errno);
			continue;
		}
		if (url.ssl) {
			sec_tag_t tags[] = {kCaTag};
			const char *step = nullptr;
			if (zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST, tags,
					     sizeof(tags)) < 0) {
				step = "trust anchor";
			} else if (zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_HOSTNAME,
						    url.host.c_str(), url.host.size()) < 0) {
				step = "server name";
			}
			if (step) {
				LOG_WRN("cannot set up TLS: %s (%d)", step, errno);
				zsock_close(sock);
				sock = -1;
				continue;
			}
		}
		if (zsock_connect(sock, ai->ai_addr, ai->ai_addrlen) == 0) {
			break;
		}
		LOG_WRN("cannot connect to %s (%d)", url.host.c_str(), errno);
		zsock_close(sock);
		sock = -1;
	}
	zsock_freeaddrinfo(res);
	return sock;
}

/* One HTTP/1.1 request on its own connection, for provisioning or claiming before the
 * board has a token (so before the WebSocket, and its TLS session, exist).
 * Returns the status, or -1, and the body. */
int http_post(const atom::ParsedServerURL &url, const std::string &path, const std::string &auth,
	      const std::string &body, std::string &response)
{
	int sock = open_tcp(url);
	if (sock < 0) {
		return -1;
	}
	struct zsock_timeval timeout = {.tv_sec = 15};
	zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeout, sizeof(timeout));
	zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_SNDTIMEO, &timeout, sizeof(timeout));
	/* The server builds the claim link from Host, so keep a non-default port. */
	const bool default_port = url.port == (url.ssl ? 443 : 80);
	const std::string host = default_port ? url.host : url.host + ":" + std::to_string(url.port);
	const std::string request = "POST " + path + " HTTP/1.1\r\nHost: " + host +
				    (auth.empty() ? "" : "\r\nAuthorization: Bearer " + auth) +
				    "\r\nContent-Type: application/json\r\nAccept: application/json"
				    "\r\nContent-Length: " + std::to_string(body.size()) +
				    "\r\nConnection: close\r\n\r\n" + body;
	bool sent = true;
	for (size_t off = 0; sent && off < request.size();) {
		ssize_t n = zsock_send(sock, request.data() + off, request.size() - off, 0);
		sent = n > 0;
		off += sent ? n : 0;
	}
	std::string raw;
	char buf[256];
	while (sent && raw.size() < 8192) {
		ssize_t n = zsock_recv(sock, buf, sizeof(buf), 0);
		if (n <= 0) {
			break;
		}
		raw.append(buf, n);
	}
	zsock_close(sock);
	int status = -1;
	if (raw.rfind("HTTP/1.", 0) == 0 && raw.size() > 12) {
		status = atoi(raw.c_str() + 9);
	}
	const size_t start = raw.find("\r\n\r\n");
	response = start == std::string::npos ? std::string() : raw.substr(start + 4);
	return status;
}

/* One connection, start to finish. Returns when it drops. */
void run_once(const atom::ParsedServerURL &url)
{
	int sock = open_tcp(url);
	if (sock < 0) {
		return;
	}

	std::string host = url.host + ":" + std::to_string(url.port);
	struct websocket_request req = {};
	req.host = host.c_str();
	req.url = url.wsPath.c_str();
	req.tmp_buf = ws_buf;
	req.tmp_buf_len = sizeof(ws_buf);

	int ws = websocket_connect(sock, &req, 5000, nullptr);
	if (ws < 0) {
		LOG_WRN("WebSocket handshake with %s failed (%d)", host.c_str(), ws);
		zsock_close(sock);
		return;
	}

	/* A send that stalls this long gives up the connection rather than the
	 * sketch's loop. */
	struct zsock_timeval send_timeout = {.tv_sec = 5};
	if (zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_SNDTIMEO, &send_timeout,
			     sizeof(send_timeout)) < 0) {
		LOG_WRN("cannot set a send timeout (%d)", errno);
	}

	k_mutex_lock(&uplink.tx_lock, K_FOREVER);
	uplink.ws = ws;
	uplink.sock = sock;
	atomic_clear(&uplink.tx_failed);
	k_mutex_unlock(&uplink.tx_lock);
	atom::link::uplink_up(&uplink);

	std::string message;
	for (;;) {
		uint32_t type = 0;
		uint64_t remaining = 0;
		int n = websocket_recv_msg(ws, rx_buf, sizeof(rx_buf), &type, &remaining, 1000);
		if (atomic_get(&uplink.restart_requested)) {
			LOG_INF("reconnecting with the new settings");
			break;
		}
		if (atomic_get(&uplink.tx_failed)) {
			break;
		}
		if (n == -EAGAIN) {
			continue;
		}
		if (n < 0 || (type & WEBSOCKET_FLAG_CLOSE)) {
			LOG_WRN("WebSocket closed (%d)", n);
			break;
		}
		if (!(type & WEBSOCKET_FLAG_TEXT) && message.empty()) {
			continue; /* pings and binary frames */
		}
		message.append((const char *)rx_buf, n);
		if (remaining == 0 && (type & WEBSOCKET_FLAG_FINAL)) {
			atom::link::uplink_frame(message);
			message.clear();
		}
	}

	atom::link::uplink_down(&uplink);
	k_mutex_lock(&uplink.tx_lock, K_FOREVER);
	uplink.ws = -1;
	uplink.sock = -1;
	k_mutex_unlock(&uplink.tx_lock);
	/* websocket_disconnect() frees only the WebSocket; the TCP or TLS
	 * socket under it stays allocated until closed here. Closing it first
	 * also keeps the CLOSE frame from waiting on a dead connection. */
	zsock_close(sock);
	websocket_disconnect(ws);
}

void has_ipv4(struct net_if *iface, void *user_data)
{
	if (net_if_ipv4_get_global_addr(iface, NET_ADDR_PREFERRED)) {
		*static_cast<bool *>(user_data) = true;
	}
}

/* Backoff is for a server that refuses us, not for DHCP still running. */
void wait_for_ipv4()
{
	for (;;) {
		bool up = false;
		net_if_foreach(has_ipv4, &up);
		if (up) {
			return;
		}
		k_msleep(250);
	}
}

void ws_thread(void *, void *, void *)
{
	k_mutex_init(&uplink.tx_lock);
	int err = tls_credential_add(kCaTag, TLS_CREDENTIAL_CA_CERTIFICATE, isrg_root_x2_der,
				     sizeof(isrg_root_x2_der));
	if (err) {
		LOG_ERR("cannot load the TLS trust anchor (%d)", err);
	}
	uint32_t backoff = 2;

	for (;;) {
		/* Cleared before reading the target, so a change made while
		 * waiting for an address restarts the session. */
		atomic_clear(&uplink.restart_requested);
		auto target = atom::link::target();
		if (!target.url.valid) {
			k_msleep(250); /* until the sketch calls Atom.begin() */
			continue;
		}
		wait_for_ipv4();
		int64_t started = k_uptime_get();
		run_once(target.url);
		if (atomic_get(&uplink.restart_requested)) {
			backoff = 2; /* a new target, not a refusal */
			continue;
		}
		if (k_uptime_get() - started > 60000) {
			backoff = 2;
		}
		k_sleep(K_SECONDS(backoff));
		backoff = MIN(backoff * 2, 60U);
	}
}

/* The TLS handshake runs on this thread; it peaked at 3 KB. */
K_THREAD_DEFINE(atom_ws_thread, 5120, ws_thread, nullptr, nullptr, nullptr, K_PRIO_PREEMPT(10), 0,
		1000);

} // namespace

namespace atom {

int platformProvision(const std::string &serverUrl, const std::string &key, const std::string &name,
		      const std::string &platform, const std::string &firmwareVersion,
		      std::string &token)
{
	const ParsedServerURL url = parseServerUrl(serverUrl, "");
	if (!url.valid) {
		return -1;
	}
	std::string response;
	const int status = http_post(url, "/api/v1/provisions", key,
				     buildProvisionBody(link::hardware_id(), name, platform,
							firmwareVersion),
				     response);
	token = parseProvisionToken(response);
	return status;
}

int platformClaim(const std::string &serverUrl, const std::string &body, std::string &response)
{
	const ParsedServerURL url = parseServerUrl(serverUrl, "");
	if (!url.valid) {
		return -1;
	}
	return http_post(url, "/api/v1/claims", "", body, response);
}

} // namespace atom
