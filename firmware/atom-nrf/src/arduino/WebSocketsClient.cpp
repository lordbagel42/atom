#include "WebSocketsClient.h"

#include <algorithm>
#include <deque>
#include <string>

#include <zephyr/drivers/hwinfo.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "AtomJson.h"
#include "link.h"

LOG_MODULE_REGISTER(atom_link, LOG_LEVEL_INF);

namespace atom::link {
namespace {

struct Event {
	WStype_t type;
	std::string text;
};

/* Frames wait here for the sketch's loop(). A loop that stalls for long
 * loses its oldest frames rather than all of RAM; connection changes are
 * always kept. */
constexpr size_t kMaxQueued = 32;

K_MUTEX_DEFINE(lock);
Target current;
Uplink *active;
std::deque<Event> events;

class Locked {
public:
	Locked() { k_mutex_lock(&lock, K_FOREVER); }
	~Locked() { k_mutex_unlock(&lock); }
};

void queue(WStype_t type, std::string text = {})
{
	if (type == WStype_TEXT && events.size() >= kMaxQueued) {
		auto oldest = std::find_if(events.begin(), events.end(),
					   [](const Event &e) { return e.type == WStype_TEXT; });
		if (oldest != events.end()) {
			LOG_WRN("sketch is not calling loop(); dropping a frame");
			events.erase(oldest);
		}
	}
	events.push_back({type, std::move(text)});
}

std::string token_from(const std::string &path)
{
	size_t at = path.find("token=");
	if (at == std::string::npos) {
		return {};
	}
	std::string out;
	for (size_t i = at + 6; i < path.size() && path[i] != '&'; i++) {
		if (path[i] == '%' && i + 2 < path.size()) {
			out += (char)strtol(path.substr(i + 1, 2).c_str(), nullptr, 16);
			i += 2;
		} else {
			out += path[i];
		}
	}
	return out;
}

} // namespace

Target target()
{
	Locked l;
	return current;
}

void set_target(const ParsedServerURL &url)
{
	Uplink *restart = nullptr;
	{
		Locked l;
		current.url = url;
		current.token = url.valid ? token_from(url.wsPath) : std::string();
		current.generation++;
		/* Nothing from the old session reaches the new one. */
		events.clear();
		restart = active;
	}
	if (restart) {
		restart->restart();
	}
}

/* Uplinks live for the whole program, so the send itself, which can block
 * on the network, runs without the link lock. */
bool send(const std::string &frame)
{
	Uplink *uplink;
	{
		Locked l;
		uplink = active;
	}
	return uplink && uplink->send(frame);
}

bool connected()
{
	Locked l;
	return active != nullptr;
}

std::deque<Event> take_events()
{
	Locked l;
	std::deque<Event> out;
	out.swap(events);
	return out;
}

void uplink_up(Uplink *uplink)
{
	{
		Locked l;
		active = uplink;
		queue(WStype_CONNECTED);
	}
	LOG_INF("cloud connected over %s", uplink->name());
	gateway_uplink_changed(true);
}

void uplink_down(Uplink *uplink)
{
	{
		Locked l;
		if (active != uplink) {
			return;
		}
		active = nullptr;
		queue(WStype_DISCONNECTED);
	}
	LOG_WRN("cloud disconnected (%s)", uplink->name());
	gateway_uplink_changed(false);
}

void uplink_frame(const std::string &text)
{
	/* Frames for Atom Connect nodes carry a top-level "node". */
	if (IS_ENABLED(CONFIG_ATOM_CONNECT_GATEWAY) && text.find("\"node\"") != std::string::npos) {
		JsonDocument head;
		if (deserializeJson(head, text) == DeserializationError::Ok &&
		    head["node"].is<const char *>()) {
			gateway_frame(text);
			return;
		}
	}
	/* Image chunks go straight to the download, not through the sketch. */
	if (text.find("\"type\":\"ota.data\"") != std::string::npos) {
		ota_data(text);
		return;
	}
	Locked l;
	queue(WStype_TEXT, text);
}

std::string hardware_id()
{
	uint8_t id[8] = {0};
	const ssize_t len = hwinfo_get_device_id(id, sizeof(id));
	char hex[17] = {0};
	for (int i = 0; i < len && i < 8; i++) {
		snprintk(hex + 2 * i, 3, "%02x", id[i]);
	}
	return hex;
}

bool gateway_send(const std::string &frame)
{
	return send(frame);
}

__attribute__((weak)) void gateway_frame(const std::string &) {}
__attribute__((weak)) void gateway_uplink_changed(bool) {}

} // namespace atom::link

namespace atom {

std::string platformHardwareId()
{
	return link::hardware_id();
}

} // namespace atom

using namespace atom::link;

void WebSocketsClient::start(const char *host, uint16_t port, const char *url, bool tls)
{
	atom::ParsedServerURL target;
	target.valid = true;
	target.host = host;
	target.port = port;
	target.ssl = tls;
	target.wsPath = url;
	set_target(target);
}

void WebSocketsClient::begin(const char *host, uint16_t port, const char *url, const char *)
{
	start(host, port, url, false);
}

void WebSocketsClient::beginSSL(const char *host, uint16_t port, const char *url, const char *,
				const char *)
{
	start(host, port, url, true);
}

void WebSocketsClient::disconnect()
{
	set_target(atom::ParsedServerURL());
}

void WebSocketsClient::loop()
{
	for (auto &ev : take_events()) {
		if (handler_) {
			handler_(ev.type, reinterpret_cast<uint8_t *>(ev.text.data()), ev.text.size());
		}
	}
}

bool WebSocketsClient::sendTXT(const char *payload, size_t length)
{
	return send(std::string(payload, length ? length : strlen(payload)));
}

bool WebSocketsClient::isConnected()
{
	return connected();
}
