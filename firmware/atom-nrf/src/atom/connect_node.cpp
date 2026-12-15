/*
 * Atom Connect node uplink, for boards whose only network is Thread (the
 * Xenon): find a gateway on the mesh and hand it our frames.
 */

#include <string>

#include <ArduinoJson.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/socket.h>

#include "AtomJson.h"
#include "link.h"
#include "connect.h"

LOG_MODULE_REGISTER(atom_node, LOG_LEVEL_INF);

namespace {

class NodeUplink : public atom::link::Uplink {
public:
	int fd = -1;
	struct k_mutex tx_lock;

	bool send(const std::string &frame) override
	{
		std::string line = frame + "\n";
		k_mutex_lock(&tx_lock, K_FOREVER);
		size_t off = 0;
		while (fd >= 0 && off < line.size()) {
			ssize_t n = zsock_send(fd, line.data() + off, line.size() - off, 0);
			if (n <= 0) {
				break;
			}
			off += n;
		}
		k_mutex_unlock(&tx_lock);
		return off == line.size();
	}

	const char *name() const override { return "Thread gateway"; }

	/* A session still being set up sees the flag once it stores its fd. */
	void restart() override
	{
		k_mutex_lock(&tx_lock, K_FOREVER);
		atomic_set(&restart_requested, 1);
		if (fd >= 0) {
			zsock_shutdown(fd, ZSOCK_SHUT_RDWR);
		}
		k_mutex_unlock(&tx_lock);
	}

	atomic_t restart_requested = ATOMIC_INIT(0);
};

NodeUplink uplink;
std::string node_id;

/* Asks the mesh for a gateway; returns its address in gw. */
bool discover(struct net_sockaddr_in6 &gw)
{
	int fd = zsock_socket(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	if (fd < 0) {
		return false;
	}
	struct net_sockaddr_in6 all = {};
	all.sin6_family = NET_AF_INET6;
	all.sin6_port = net_htons(ATOM_CONNECT_PORT);
	zsock_inet_pton(NET_AF_INET6, "ff03::1", &all.sin6_addr);

	static const char probe[] = "{\"type\":\"discover\"}";
	bool found = false;
	for (int attempt = 0; attempt < 3 && !found; attempt++) {
		zsock_sendto(fd, probe, sizeof(probe) - 1, 0, (struct net_sockaddr *)&all, sizeof(all));
		struct zsock_pollfd pfd = {fd, ZSOCK_POLLIN, 0};
		if (zsock_poll(&pfd, 1, 2000) <= 0) {
			continue;
		}
		char buf[64];
		net_socklen_t len = sizeof(gw);
		ssize_t n = zsock_recvfrom(fd, buf, sizeof(buf) - 1, 0, (struct net_sockaddr *)&gw, &len);
		if (n > 0) {
			buf[n] = '\0';
			found = strstr(buf, "\"gateway\"") != nullptr;
		}
	}
	zsock_close(fd);
	return found;
}

/* Opens a session to a gateway on the mesh; -1 when none answers. */
int open_gateway()
{
	struct net_sockaddr_in6 gw;
	if (!discover(gw)) {
		LOG_INF("no gateway answered discovery");
		return -1;
	}
	char addr[NET_IPV6_ADDR_LEN];
	zsock_inet_ntop(NET_AF_INET6, &gw.sin6_addr, addr, sizeof(addr));
	int fd = zsock_socket(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	gw.sin6_port = net_htons(ATOM_CONNECT_PORT);
	if (fd < 0 || zsock_connect(fd, (struct net_sockaddr *)&gw, sizeof(gw)) < 0) {
		LOG_WRN("cannot reach gateway %s (%d)", addr, errno);
		if (fd >= 0) {
			zsock_close(fd);
		}
		return -1;
	}
	LOG_INF("connected to gateway %s", addr);
	return fd;
}

void run_once(const std::string &token)
{
	int fd = open_gateway();
	if (fd < 0) {
		return;
	}

	k_mutex_lock(&uplink.tx_lock, K_FOREVER);
	uplink.fd = fd;
	if (atomic_get(&uplink.restart_requested)) {
		zsock_shutdown(fd, ZSOCK_SHUT_RDWR);
	}
	k_mutex_unlock(&uplink.tx_lock);

	{
		JsonDocument hello;
		hello["type"] = "node.hello";
		hello["node"] = node_id;
		hello["token"] = token;
		uplink.send(atom::toJson(hello));
	}

	bool up = false;
	std::string rx;
	char buf[256];
	int64_t last_rx = k_uptime_get();
	for (;;) {
		/* Polled in 1 s slices: shutdown() from restart() does not wake a
		 * poll on another thread. */
		struct zsock_pollfd pfd = {fd, ZSOCK_POLLIN, 0};
		int rc = zsock_poll(&pfd, 1, 1000);
		if (atomic_get(&uplink.restart_requested)) {
			LOG_INF("reconnecting with the new settings");
			break;
		}
		if (rc == 0) {
			/* Pings every 25 s keep a live session busy. */
			if (k_uptime_get() - last_rx < (up ? 90000 : 15000)) {
				continue;
			}
			if (!up) {
				LOG_WRN("gateway did not attach us");
			}
			break;
		}
		if (rc < 0) {
			break;
		}
		last_rx = k_uptime_get();
		ssize_t n = zsock_recv(fd, buf, sizeof(buf), 0);
		if (n <= 0) {
			break;
		}
		rx.append(buf, n);
		size_t nl;
		while ((nl = rx.find('\n')) != std::string::npos) {
			std::string line = rx.substr(0, nl);
			rx.erase(0, nl + 1);
			bool connected = line.find("\"type\":\"connected\"") != std::string::npos;
			if (up && connected) {
				/* The gateway re-attached us on a new uplink: a new
				 * server session, which the SDK greets again. */
				atom::link::uplink_down(&uplink);
				atom::link::uplink_up(&uplink);
			} else if (!up) {
				if (!connected) {
					continue;
				}
				up = true;
				atom::link::uplink_up(&uplink);
			}
			atom::link::uplink_frame(line);
		}
		if (rx.size() > ATOM_CONNECT_MAX_LINE) {
			break;
		}
	}

	if (up) {
		atom::link::uplink_down(&uplink);
	}
	k_mutex_lock(&uplink.tx_lock, K_FOREVER);
	uplink.fd = -1;
	k_mutex_unlock(&uplink.tx_lock);
	zsock_close(fd);
	LOG_INF("left gateway");
}

void node_thread(void *, void *, void *)
{
	k_mutex_init(&uplink.tx_lock);

	node_id = atom::link::hardware_id();

	uint32_t backoff = 2;
	for (;;) {
		/* The URL is the gateway's business; a node only needs its token. */
		atomic_clear(&uplink.restart_requested);
		auto target = atom::link::target();
		if (target.token.empty()) {
			k_msleep(250);
			continue;
		}
		int64_t started = k_uptime_get();
		run_once(target.token);
		if (atomic_get(&uplink.restart_requested)) {
			backoff = 2; /* a new target, not a refusal */
			continue;
		}
		if (k_uptime_get() - started > 60000) {
			backoff = 2;
		}
		k_sleep(K_SECONDS(backoff));
		backoff = MIN(backoff * 2, 30U);
	}
}

K_THREAD_DEFINE(atom_node_thread, 4096, node_thread, nullptr, nullptr, nullptr,
		K_PRIO_PREEMPT(10), 0, 3000);

} // namespace

namespace atom {

/* A node has no route to the server: the gateway relays node.provision and
 * node.claim over its own connection, and the answer comes back on this
 * session. Returns the answer's line, or "" when none came. */
static std::string ask_gateway(JsonDocument &req)
{
	int fd = open_gateway();
	if (fd < 0) {
		return "";
	}
	req["node"] = link::hardware_id();
	const std::string line = toJson(req) + "\n";
	std::string answer;
	if (zsock_send(fd, line.data(), line.size(), 0) == (ssize_t)line.size()) {
		std::string rx;
		char buf[256];
		const int64_t deadline = k_uptime_get() + 15000;
		while (answer.empty() && k_uptime_get() < deadline) {
			struct zsock_pollfd pfd = {fd, ZSOCK_POLLIN, 0};
			if (zsock_poll(&pfd, 1, 1000) <= 0) {
				continue;
			}
			ssize_t n = zsock_recv(fd, buf, sizeof(buf), 0);
			if (n <= 0) {
				break;
			}
			rx.append(buf, n);
			const size_t nl = rx.find('\n');
			if (nl != std::string::npos) {
				answer = rx.substr(0, nl);
			}
		}
	}
	zsock_close(fd);
	return answer;
}

int platformProvision(const std::string &, const std::string &key, const std::string &name,
		      const std::string &platform, const std::string &firmwareVersion,
		      std::string &token)
{
	JsonDocument req;
	req["type"] = "node.provision";
	req["token"] = key;
	req["name"] = name;
	req["platform"] = platform;
	req["firmware_version"] = firmwareVersion;
	const std::string answer = ask_gateway(req);
	if (answer.empty()) {
		return -1;
	}
	JsonDocument doc;
	if (parseJson(doc, answer.c_str()) != DeserializationError::Ok) {
		return -1;
	}
	if (strcmp(doc["type"] | "", "node.provisioned") != 0) {
		LOG_WRN("provisioning refused: %s", (const char *)(doc["message"] | ""));
		return 403;
	}
	token = doc["token"] | "";
	return 201;
}

int platformClaim(const std::string &, const std::string &body, std::string &response)
{
	JsonDocument req;
	if (parseJson(req, body.c_str()) != DeserializationError::Ok) {
		return -1;
	}
	req["type"] = "node.claim";
	response = ask_gateway(req);
	if (response.empty()) {
		return -1;
	}
	if (response.find("\"type\":\"node.claim\"") == std::string::npos) {
		JsonDocument doc;
		parseJson(doc, response.c_str());
		LOG_WRN("claim refused: %s", (const char *)(doc["message"] | ""));
		return 403;
	}
	return 200;
}

} // namespace atom
