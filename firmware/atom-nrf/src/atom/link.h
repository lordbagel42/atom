#ifndef ATOM_LINK_H
#define ATOM_LINK_H

#include <string>

#include "AtomProtocol.h"

/*
 * How frames reach the Atom server on these boards. The SDK's AtomClient
 * talks to a WebSocketsClient (src/arduino), which hands its target here;
 * an uplink carries the frames: a WebSocket over Wi-Fi on the Argon, or a
 * TCP session over Thread to a gateway on the Xenon.
 */
namespace atom::link {

/* Where the SDK asked to connect. valid is false until it does. */
struct Target {
	ParsedServerURL url;
	std::string token;
	unsigned generation = 0; /* changes whenever the SDK reconnects */
};
Target target();

class Uplink {
public:
	virtual ~Uplink() = default;
	virtual bool send(const std::string &frame) = 0;
	virtual const char *name() const = 0;
	/* Drop the connection; the uplink reconnects to the current target. */
	virtual void restart() = 0;
};

/* This board's hardware id, 16 hex digits: its node id and its hardware_id
 * when it provisions. */
std::string hardware_id();

/* Sends a frame to the server; false when no uplink is up. */
bool send(const std::string &frame);

/* Called by uplinks, from their own threads. */
void uplink_up(Uplink *uplink);
void uplink_down(Uplink *uplink);
void uplink_frame(const std::string &frame);

/* Frames for Atom Connect nodes (top-level "node") go to the gateway, if
 * built; the gateway sends its node.* frames up with gateway_send(). */
void gateway_frame(const std::string &frame);
bool gateway_send(const std::string &frame);
void gateway_uplink_changed(bool up);

/* ota.data frames, the image chunks for a download in progress (src/ota). */
void ota_data(const std::string &frame);

} // namespace atom::link

#endif
