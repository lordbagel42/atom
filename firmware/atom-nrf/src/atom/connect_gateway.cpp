/* Atom Connect gateway: relays Thread nodes over this board's uplink. */

#include <string>

#include <ArduinoJson.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/socket.h>
#include <zephyr/shell/shell.h>

#include "AtomJson.h"
#include "link.h"
#include "connect.h"

LOG_MODULE_REGISTER(atom_gateway, LOG_LEVEL_INF);

namespace {

constexpr int kMaxNodes = 6;

constexpr int64_t kHelloDeadlineMs = 5000;
/* Nodes ping every 25 s; silence means the node is gone without a FIN. */
constexpr int64_t kIdleTimeoutMs = 90000;
/* Frames waiting for a node's Thread link, which takes about one OTA chunk
 * at a time. A node further behind than this is dropped. */
constexpr size_t kMaxQueued = 4096;

/* Only the gateway thread closes sockets; other threads set `closing`. */
struct Session {
	int fd = -1;
	std::string id;     /* set by node.hello */
	std::string token;  /* lets the same node replace a stale session */
	bool attached = false;
	bool provisioning = false; /* a node.provision or node.claim session, closed once answered */
	bool closing = false;
	bool notify = true; /* tell the server when closing */
	int64_t opened_at = 0;
	int64_t last_rx = 0;
	std::string rx;
	std::string tx; /* written as the node's link takes it */

	const char *name() const { return id.empty() ? "(new)" : id.c_str(); }
};

K_MUTEX_DEFINE(lock);
Session sessions[kMaxNodes];
bool uplink_ready;

class Locked {
public:
	Locked() { k_mutex_lock(&lock, K_FOREVER); }
	~Locked() { k_mutex_unlock(&lock); }
};

/* Writes what the node's link takes now; the gateway thread writes the
 * rest when the socket is writable. Never blocks, so a slow node cannot
 * stall the thread that reads the server. */
void flush(Session &s)
{
	if (s.closing || s.tx.empty()) {
		return;
	}
	ssize_t n = zsock_send(s.fd, s.tx.data(), s.tx.size(), ZSOCK_MSG_DONTWAIT);
	if (n > 0) {
		s.tx.erase(0, n);
	} else if (n < 0 && errno != EAGAIN) {
		s.closing = true;
	}
}

void send_line(Session &s, const std::string &frame)
{
	if (s.closing) {
		return;
	}
	if (s.tx.size() + frame.size() + 1 > kMaxQueued) {
		LOG_WRN("node %s is not keeping up, dropping it", s.name());
		s.closing = true;
		return;
	}
	s.tx += frame;
	s.tx += '\n';
	flush(s);
}

std::string wrap(const char *type, const std::string &id, const char *extra_key,
		 const std::string &extra)
{
	JsonDocument doc;
	doc["type"] = type;
	doc["node"] = id;
	if (extra_key) {
		doc[extra_key] = extra;
	}
	return atom::toJson(doc);
}

void close_session(Session &s, bool tell_server)
{
	if (s.fd >= 0) {
		zsock_close(s.fd);
	}
	/* Also when node.attached has not come back yet: the server attaches
	 * anyway, and ignores a detach for a node it does not know. */
	if (tell_server && s.notify && !s.id.empty() && uplink_ready) {
		atom::link::gateway_send(wrap("node.detach", s.id, nullptr, ""));
	}
	if (!s.id.empty()) {
		LOG_INF("node %s left", s.id.c_str());
	}
	s = Session{};
}

Session *find(const std::string &id)
{
	for (auto &s : sessions) {
		if (s.fd >= 0 && s.id == id) {
			return &s;
		}
	}
	return nullptr;
}

/* A complete line from a node. Called with the lock held. */
void on_node_line(Session &s, const std::string &line)
{
	JsonDocument doc;
	if (atom::parseJson(doc, line.c_str()) != DeserializationError::Ok || !doc.is<JsonObject>()) {
		if (s.id.empty()) {
			LOG_WRN("closing a session that did not start with node.hello");
			close_session(s, false);
		} else {
			LOG_WRN("dropping malformed frame from node %s", s.name());
		}
		return;
	}
	const char *type = doc["type"] | "";

	const bool claim = strcmp(type, "node.claim") == 0;
	if (s.id.empty() && (claim || strcmp(type, "node.provision") == 0)) {
		const char *id = doc["node"] | "";
		if (!*id || !uplink_ready || find(id)) {
			close_session(s, false);
			return;
		}
		/* The server answers with the node id, which routes the reply here. */
		s.id = id;
		s.provisioning = true;
		s.notify = false;
		LOG_INF("node %s is %s", id, claim ? "asking to be claimed" : "provisioning");
		JsonDocument out;
		out["type"] = type;
		out["node"] = id;
		if (claim) {
			out["secret"] = doc["secret"];
		} else {
			out["token"] = doc["token"];
		}
		out["name"] = doc["name"];
		out["platform"] = doc["platform"];
		out["firmware_version"] = doc["firmware_version"];
		atom::link::gateway_send(atom::toJson(out));
		return;
	}
	if (s.id.empty()) {
		const char *id = doc["node"] | "";
		const char *token = doc["token"] | "";
		if (strcmp(type, "node.hello") != 0 || !*id || !*token || !uplink_ready) {
			close_session(s, false);
			return;
		}
		if (Session *live = find(id); live && live != &s && !live->closing) {
			/* A rebooted node reconnects before its old session times
			 * out. With the same token it takes over (the server
			 * replaces the node on attach); otherwise first come keeps
			 * the id. */
			if (live->token != token) {
				LOG_WRN("refusing a second session for node %s", id);
				close_session(s, false);
				return;
			}
			LOG_INF("node %s reconnected, replacing its old session", id);
			close_session(*live, false);
		}
		s.id = id;
		s.token = token;
		LOG_INF("node %s joined, attaching", id);
		atom::link::gateway_send(wrap("node.attach", s.id, "token", token));
		return;
	}
	if (s.provisioning || !s.attached || strncmp(type, "node.", 5) == 0) {
		return;
	}
	/* Re-serialize rather than splice: deserializeJson() ignores anything
	 * after the first value, and one bad frame would close the gateway's
	 * own connection. */
	JsonDocument out;
	out["type"] = "node.frame";
	out["node"] = s.id;
	out["frame"] = doc.as<JsonObject>();
	const std::string text = atom::toJson(out);
	atom::link::gateway_send(text);
}

void on_readable(Session &s)
{
	char buf[256];
	ssize_t n = zsock_recv(s.fd, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT);
	if (n <= 0) {
		if (n == 0 || errno != EAGAIN) {
			close_session(s, true);
		}
		return;
	}
	s.last_rx = k_uptime_get();
	s.rx.append(buf, n);
	size_t nl;
	while (s.fd >= 0 && (nl = s.rx.find('\n')) != std::string::npos) {
		std::string line = s.rx.substr(0, nl);
		s.rx.erase(0, nl + 1);
		on_node_line(s, line);
	}
	if (s.fd >= 0 && s.rx.size() > ATOM_CONNECT_MAX_LINE) {
		LOG_WRN("node %s sent an oversized frame", s.name());
		close_session(s, true);
	}
}

int bind_socket(int type)
{
	int fd = zsock_socket(NET_AF_INET6, type, type == NET_SOCK_STREAM ? NET_IPPROTO_TCP
									     : NET_IPPROTO_UDP);
	struct net_sockaddr_in6 addr = {};
	addr.sin6_family = NET_AF_INET6;
	addr.sin6_port = net_htons(ATOM_CONNECT_PORT);
	if (fd < 0 || zsock_bind(fd, (struct net_sockaddr *)&addr, sizeof(addr)) < 0) {
		LOG_ERR("cannot bind port %d (%d)", ATOM_CONNECT_PORT, errno);
		return -1;
	}
	return fd;
}

void answer_discovery(int udp)
{
	char buf[64];
	struct net_sockaddr_in6 from;
	net_socklen_t len = sizeof(from);
	ssize_t n = zsock_recvfrom(udp, buf, sizeof(buf) - 1, 0, (struct net_sockaddr *)&from, &len);
	if (n <= 0) {
		return;
	}
	buf[n] = '\0';
	char addr[NET_IPV6_ADDR_LEN];
	zsock_inet_ntop(NET_AF_INET6, &from.sin6_addr, addr, sizeof(addr));
	LOG_INF("discovery from %s%s", addr, uplink_ready ? "" : " (uplink down, not answering)");
	if (strstr(buf, "\"discover\"") && uplink_ready) {
		static const char reply[] = "{\"type\":\"gateway\"}";
		zsock_sendto(udp, reply, sizeof(reply) - 1, 0, (struct net_sockaddr *)&from, len);
	}
}

void gateway_thread(void *, void *, void *)
{
	k_sleep(K_SECONDS(2));
	int udp = bind_socket(NET_SOCK_DGRAM);
	int tcp = bind_socket(NET_SOCK_STREAM);
	if (udp < 0 || tcp < 0 || zsock_listen(tcp, 2) < 0) {
		return;
	}
	LOG_INF("Atom Connect gateway listening on port %d", ATOM_CONNECT_PORT);

	for (;;) {
		struct zsock_pollfd fds[2 + kMaxNodes];
		Session *owners[2 + kMaxNodes] = {};
		int count = 0;

		fds[count++] = {udp, ZSOCK_POLLIN, 0};
		fds[count++] = {tcp, ZSOCK_POLLIN, 0};
		{
			Locked l;
			int64_t now = k_uptime_get();
			for (auto &s : sessions) {
				if (s.fd >= 0 && s.id.empty() && now - s.opened_at > kHelloDeadlineMs) {
					s.closing = true;
					s.notify = false;
				}
				if (s.fd >= 0 && now - s.last_rx > kIdleTimeoutMs) {
					LOG_WRN("node %s went silent", s.name());
					s.closing = true;
				}
				if (s.fd >= 0 && s.closing) {
					close_session(s, s.notify);
				}
				if (s.fd >= 0) {
					owners[count] = &s;
					fds[count++] = {s.fd,
							(short)(ZSOCK_POLLIN |
								(s.tx.empty() ? 0 : ZSOCK_POLLOUT)),
							0};
				}
			}
		}

		int ready = zsock_poll(fds, count, 500);
		if (ready < 0) {
			/* Never spin: this thread outranks the logger and shell. */
			LOG_ERR("poll over %d sockets failed (%d)", count, errno);
			k_sleep(K_MSEC(500));
			continue;
		}
		if (ready == 0) {
			continue;
		}
		if (fds[0].revents & ZSOCK_POLLIN) {
			answer_discovery(udp);
		}
		if (fds[1].revents & ZSOCK_POLLIN) {
			int fd = zsock_accept(tcp, nullptr, nullptr);
			if (fd < 0) {
				LOG_ERR("accept failed (%d)", errno);
			}
			Locked l;
			Session *free_slot = nullptr;
			for (auto &s : sessions) {
				if (s.fd < 0) {
					free_slot = &s;
					break;
				}
			}
			if (fd >= 0 && free_slot && uplink_ready) {
				free_slot->fd = fd;
				free_slot->opened_at = k_uptime_get();
				free_slot->last_rx = free_slot->opened_at;
			} else if (fd >= 0) {
				zsock_close(fd);
			}
		}
		Locked l;
		for (int i = 2; i < count; i++) {
			if (owners[i]->fd != fds[i].fd || owners[i]->closing) {
				continue;
			}
			if (fds[i].revents & (ZSOCK_POLLHUP | ZSOCK_POLLERR)) {
				close_session(*owners[i], true);
				continue;
			}
			if (fds[i].revents & ZSOCK_POLLOUT) {
				flush(*owners[i]);
			}
			if (fds[i].revents & ZSOCK_POLLIN) {
				on_readable(*owners[i]);
			}
		}
	}
}

K_THREAD_DEFINE(atom_gateway_thread, 4096, gateway_thread, nullptr, nullptr, nullptr,
		K_PRIO_PREEMPT(10), 0, 0);

} // namespace

namespace atom::link {

/* Server -> node: node.attached, node.frame, and node-scoped errors. */
void gateway_frame(const std::string &text)
{
	JsonDocument doc;
	if (atom::parseJson(doc, text.c_str()) != DeserializationError::Ok) {
		return;
	}
	const char *type = doc["type"] | "";
	const char *id = doc["node"] | "";

	Locked l;
	Session *s = find(id);
	if (!s) {
		return;
	}
	if (s->provisioning) {
		/* node.provisioned, node.claim or the server's refusal: the node reads it and hangs up. */
		if (strcmp(type, "node.provisioned") == 0 || strcmp(type, "node.claim") == 0 ||
		    strcmp(type, "error") == 0) {
			send_line(*s, text);
		}
		return;
	}
	if (strcmp(type, "node.attached") == 0) {
		s->attached = true;
		JsonDocument connected;
		connected["type"] = "connected";
		connected["device_id"] = doc["device_id"];
		connected["client_id"] = doc["client_id"];
		const std::string out = atom::toJson(connected);
		send_line(*s, out);
		LOG_INF("node %s attached as device %d", id, (int)(doc["device_id"] | 0));
	} else if (strcmp(type, "node.frame") == 0) {
		const std::string inner = atom::toJson(doc["frame"]);
		send_line(*s, inner);
	} else if (strcmp(type, "node.detached") == 0) {
		/* The server dropped the node (its token was revoked). */
		LOG_WRN("server detached node %s", id);
		s->closing = true;
		s->notify = false;
	} else if (strcmp(type, "error") == 0) {
		LOG_WRN("server refused node %s: %s", id, (const char *)(doc["message"] | ""));
		if (!s->attached) {
			s->closing = true;
			s->notify = false;
		}
	}
}

void gateway_uplink_changed(bool up)
{
	Locked l;
	uplink_ready = up;
	/* Node sessions outlive an uplink reconnect: they are attached again
	 * on the new connection, so a node only drops when its own link does.
	 * Until then their frames are dropped, as before node.attached. */
	for (auto &s : sessions) {
		if (s.fd < 0 || s.closing || s.id.empty()) {
			continue;
		}
		if (s.provisioning) {
			/* Its answer went with the old uplink; the node asks again. */
			s.closing = true;
			continue;
		}
		s.attached = false;
		if (up) {
			LOG_INF("node %s re-attaching on the new uplink", s.id.c_str());
			atom::link::gateway_send(wrap("node.attach", s.id, "token", s.token));
		}
	}
}

} // namespace atom::link

static int cmd_nodes(const struct shell *sh, size_t argc, char **argv)
{
	Locked l;
	int n = 0;
	for (auto &s : sessions) {
		if (s.fd >= 0) {
			shell_print(sh, "%s %s", s.id.empty() ? "(hello pending)" : s.id.c_str(),
				    s.attached ? "attached" : "attaching");
			n++;
		}
	}
	shell_print(sh, "%d node(s), uplink %s", n, uplink_ready ? "up" : "down");
	return 0;
}

SHELL_SUBCMD_ADD((atom), nodes, NULL, "Thread nodes relayed by this gateway", cmd_nodes, 0, 0);
