# Atom device protocol

Atom devices talk to the cloud over one JSON WebSocket, `GET /api/v1/ws?token=<device token>` (or `Authorization: Bearer`). Every frame is a JSON object with a `type`. This page is the contract the server (`handlers/ws`), the firmware SDK (`firmware/sdk`) and the TypeScript SDK (`packages/sdk`) implement. [particle-deviceos-spec.md](particle-deviceos-spec.md) maps each Particle Device OS feature to the frames below.

## Limits

The server sends these in the `connected` frame and enforces them. They match Particle's.

| Limit | Value | Enforced on |
| --- | --- | --- |
| `max_event_name` | 64 bytes | `publish`, `POST /v1/events` |
| `max_event_data` | 16384 bytes (after base64 for binary) | `publish`, `POST /v1/events` |
| `max_variable_name` | 64 bytes | `device.hello`, `variable.set` |
| `max_variable_value` | 1024 bytes of JSON | `variable.set`, `variable.value` |
| `max_function_name` | 64 bytes | `device.hello` (longer names are dropped), `POST .../functions/{name}` |
| `max_function_arg` | 1024 bytes | `POST .../functions/{name}` |
| `max_ledger_data` | 16384 bytes of JSON | `ledger.set`, `PUT /v1/ledgers/.../instances/...` |
| `publish_burst` / `publish_per_second` | 4 / 1 | `publish` from a device connection (token bucket) |

Event names starting with `atom/` are reserved for events the cloud synthesizes; clients cannot publish them.

## Server to device

| `type` | Fields | Meaning |
| --- | --- | --- |
| `connected` | `client_id`, `device_id`, `server_time_ms`, `keepalive_s`, `limits` | First frame. `keepalive_s` (25) is how often the device should send `ping`. The server sends a WebSocket ping to any socket quiet for 30 seconds and closes it when the ping goes unanswered. |
| `pong` | | Reply to `ping`. |
| `error` | `message` | A frame was rejected. |
| `event` | `event` | A subscribed event (see Events). |
| `presence` | `device_id`, `uid`, `online` | Presence of a device in the team (observers only). |
| `function.call` | `call_id`, `name`, `arg`, `traceparent` | Run a registered function; answer with `function.result`. |
| `variable.get` | `request_id`, `key` | Read a variable now; answer with `variable.value`. |
| `ota.update` | `deployment_id`, `version`, `url`, `sha256`, `size_bytes`, `force`, `traceparent` | Install firmware. When updates are disabled on the device and `force` is false, the device answers `ota.status` with `deferred` and installs once updates are enabled again. An ESP32, Argon or Xenon downloads and verifies the image, then holds it as `staged` until its update policy allows the install; `force` installs as soon as it is verified. An offer of the deployment the device has staged is not downloaded again; the device repeats its status (and installs it when `force` is set). An offer of a deployment the device already rolled back is answered `failed` with `rolled back: this deployment already rolled back on this device`. |
| `ota.apply` | `deployment_id` | Install the staged update with this deployment id now, overriding the device's update policy (`POST /ota/{deployment}/apply`). Ignored when the device has nothing matching staged. |
| `ota.data` | `deployment_id`, `offset`, `size`, `data`, `error` | Reply to `ota.chunk`: up to 4096 bytes of the image from `offset`, base64 in `data`, and the image's total `size`. `error` instead of `data` when the deployment is not this device's or `offset` is past the end. |
| `device.info.request` | | Send `device.info` now (`POST /devices/{device}/info`). |
| `device.signal` | `signal` (bool) | Start or stop the identify blink (Particle's "shout rainbows"). |
| `device.command` | `command`, `command_id` | `reset`, `safe_mode`, `factory_reset`, `setup` (open the Wi-Fi setup portal), or `vitals` (send `device.vitals` now). The device answers with `device.command.result`. A device with resets disabled defers `reset`, `safe_mode` and `factory_reset` until resets are enabled. |
| `time` | `unix_ms`, `request_id` | Reply to `time.sync`. |
| `ledger.sync` | `name`, `scope`, `data`, `updated_at` | Current contents of a ledger instance that applies to this device. Sent for every cloud-to-device ledger after `device.hello`, after each cloud-side change, and in reply to `ledger.get`. |
| `ledger.ack` | `request_id`, `name`, `ok`, `error` | Reply to `ledger.set` when it carried a `request_id`. |
| `publish.ack` | `ack_id`, `ok`, `error`, `event_id` | Reply to `publish` when it carried an `ack_id` (Particle's `WITH_ACK`). |
| `ui.render`, `ui.patch`, `ui.reset`, `ui.view`, `ui.asset` | `display`, … | Change what a screen shows, or answer its requests; see [ui.md](ui.md#frames). |
| `connector.result` | `request_id`, `ok`, `status`, `data`, `truncated`, `error` | Answer to `connector.invoke`. `status` is the provider's HTTP status, or 0 when the call never reached it. |

## Device to server

| `type` | Fields | Meaning |
| --- | --- | --- |
| `ping` | | Keepalive. |
| `keepalive` | `seconds` (5–3600) | Accepted for `Particle.keepAlive`, which only changes how often the device pings; the server's own pings keep the socket checked. |
| `device.hello` | `firmware_version`, `functions[]`, `variables{}`, `variable_types{}`, `info{}`, `system{}`, `reset_reason`, `reset_reason_data`, `safe_mode` | Sent after every connect. `variable_types` maps names to `bool`, `int`, `double` or `string`. `info` and `system` are free-form objects describing the device (platform, chip, SDK version, app hash, MAC, flash size, …); both merge into the device's `info`, with `info` winning on a shared key. `reset_reason` is sent only on the first hello after boot and produces an `atom/device/last_reset` event. `safe_mode: true` produces `atom/status/safe-mode`. |
| `device.info` | `info{}` | New facts about the device, merged into its `info`. Sent in answer to `device.info.request`. |
| `device.vitals` | `vitals{}` | Diagnostics snapshot, see Vitals. |
| `device.command.result` | `command_id`, `command`, `status`, `error` | Answer to `device.command`. `status` is `done`, `deferred` (waiting, for example because resets are disabled; send another result when it runs), `failed` or `unsupported`. A restarting command answers `done` just before the restart. Once a command is `done`, `failed` or `unsupported`, later results for it are ignored. |
| `device.goodbye` | `reason`, `sleep_seconds` | Sent just before a planned disconnect. `reason` is `sleep`, `reset`, `ota`, `user` or `safe_mode`. |
| `subscribe` / `unsubscribe` | `prefix`, `fleet` | Event subscriptions. |
| `publish` | `name`, `data`, `content_type`, `ttl`, `fleet`, `private`, `ack_id` | Publish an event. `content_type` defaults to `text/plain`; for `application/octet-stream`, `image/jpeg` and `image/png`, `data` is base64. `application/json` data may be a JSON value or a string. |
| `variable.set` | `key`, `value` | Push a variable value. |
| `variable.value` | `request_id`, `key`, `value`, `error` | Answer to `variable.get`. |
| `function.result` | `call_id`, `return_value` (int), `error` | Answer to `function.call`. |
| `ota.status` | `deployment_id`, `status`, `progress`, `error` | `deferred`, `downloading`, `flashing`, `staged`, `rebooting`, `succeeded` or `failed`. `staged` means downloaded and verified, waiting for the device's update policy, with the reason in `error`: `waiting for idle`, `waiting for acknowledgement`, `outside update window` or `outside update window (device time unknown)`; it is sent again when the reason changes and after each reconnect. A staged update on a device that then disables updates is reported `deferred`, and `staged` again once updates are enabled. When a new image never reaches the server, the device falls back to the previous one and, once connected on it, sends `failed` for that deployment with an error starting `rolled back: `, such as `rolled back: not confirmed after 3 boots`. |
| `ota.chunk` | `deployment_id`, `offset`, `length` | Read part of a deployment's image over this socket instead of from `url`; answered with `ota.data`. The Argon and Xenon download this way, so a Xenon needs no network of its own. |
| `time.sync` | `request_id` | Ask for cloud time. |
| `ledger.get` | `name` | Ask for a ledger's current contents. |
| `ledger.set` | `name`, `data{}`, `set_mode`, `request_id` | Write this device's instance of a device-to-cloud, device-scoped ledger. `set_mode` is `replace` (default) or `merge`. |
| `telemetry` | | Spans, logs and records; see `telemetry/`. |
| `ui.hello`, `ui.ack`, `ui.event`, `ui.state`, `ui.view.get`, `ui.asset.get` | `display`, … | A screen reports itself, answers Atom, reports taps in generative regions, and asks for views and images; see [ui.md](ui.md#frames). |
| `connector.invoke` | `request_id`, `operation`, `args{}`, `max_bytes` | Run a connector operation; see Connectors. Any token may send it; grants decide whether it runs. |

## Events

Every event has `id`, `name`, `data`, `content_type`, `source_device_id`, `source_name`, `fleet`, `ttl_seconds`, `private` and `published_at`.

The cloud publishes these itself. They replace Particle's `spark/*` events under the `atom/` prefix, so code ported from Particle must change the names it subscribes to:

| Atom name | Particle name | Data |
| --- | --- | --- |
| `atom/status` | `spark/status` | `online` or `offline` |
| `atom/status/safe-mode` | `spark/status/safe-mode` | JSON of the device's `info` |
| `atom/device/last_reset` | `spark/device/last_reset` | Reset reason, such as `power_on`, `software`, `panic`, `brownout`, `deep_sleep` |
| `atom/device/diagnostics/update` | `spark/device/diagnostics/update` | JSON vitals, see below |
| `atom/flash/status` | `spark/flash/status` | `started`, `success` or `failed` |
| `atom/device/command` | none | JSON of the command record, sent whenever a command's status changes |
| `atom/device/added`, `atom/device/updated`, `atom/device/removed` | none | JSON `{"id","uid","name","fleet","approval"}`. Sent to the device's fleet when a device is registered, provisioned, or moved in (`added`); renamed, retagged, approved, denied, or reports new `components` (`updated`); and moved out or deleted (`removed`, sent to the fleet it left). An app bound to a fleet keeps its device list in sync from these. Moving a device closes its connection, so it reconnects in its new fleet. |

Atom does not publish any `spark/*` event, and a subscription to `spark/` receives nothing from the cloud. Particle's other `spark/*` events have no Atom event: the data they carried is on the device record instead (`info`, `last_reset_reason`, `safe_mode`) or comes from the REST API.

## Vitals

A device sends `device.vitals` on connect, on the `vitals` command, and every `publishVitals` period. The `vitals` object follows Particle's diagnostics layout; every key is optional:

```json
{
  "system": { "uptime": 3642, "memory": { "total": 327680, "used": 44032, "free": 283648 }, "reset_reason": "power_on", "loop_max_ms": 12 },
  "network": {
    "signal": { "at": "Wi-Fi", "rssi": -62, "strength": 76, "quality": 80 },
    "connection": { "status": "connected", "attempts": 1, "disconnects": 0 },
    "ip": { "address": "192.168.0.40", "gateway": "192.168.0.1" },
    "ssid": "home"
  },
  "cloud": {
    "connection": { "status": "connected", "attempts": 1, "disconnects": 0 },
    "coap": { "round_trip": 115 },
    "publishes": { "sent": 12, "rate_limited": 0 }
  },
  "power": { "source": "usb_host", "battery": { "charge": 98.5, "state": "charged" } }
}
```

The server stores `{"device": vitals, "service": {"cloud": {"uptime": <seconds connected>, "publish": {"sent": <events this connection>}}}}` as a vitals row and publishes it as `atom/device/diagnostics/update`.

## Connectors

A connector holds a team's credential for an outside service, such as an AI gateway or Firecrawl. Devices never see it: they ask for an operation by name, and the cloud makes the call, adds the credential, and sends back the part of the answer the operation picks, cut to fit.

```json
{"type":"connector.invoke","request_id":"r1","operation":"web.scrape","args":{"url":"https://example.com"},"max_bytes":1024}
{"type":"connector.result","request_id":"r1","ok":true,"status":200,"data":"# Example Domain…","truncated":true,"error":""}
```

An operation's path, query values, and JSON body hold `{{argument}}` placeholders. A body string that is only a placeholder becomes the argument's JSON value, so `{"limit":"{{n}}"}` sends a number. `result_path` (such as `data.markdown` or `choices.0.message.content`) picks part of a JSON answer when the call succeeds; a failed call returns the provider's body as it came. `data` is JSON when it fits in `max_bytes` (default 1024, at most 16384 and the operation's own `max_bytes`), and otherwise text cut to that many bytes on a character boundary, with `truncated: true`. A socket runs at most 4 invocations at once.

A grant lets callers use a connector, or one of its operations: every device in the team (no subject), a `fleet`, a device `tag`, one `device`, or one `api_token`, such as an app's. It caps calls per minute (`per_minute`, default 60) and per calendar month (`per_month`, 0 for no cap). Team admins need no grant, except through an app token or a fleet-bound token. Calls go out only to public addresses, follow no redirects, and time out after 30 seconds. Each call is recorded before it goes out, so calls in flight count toward the limits, and kept for 35 days without the credential. An answer that echoes the credential has it replaced with `[redacted]`.

## REST

All under `/api/v1`, team-scoped. `{device}` is the numeric device ID.

| Route | Ability | Meaning |
| --- | --- | --- |
| `GET /devices/{device}/variables/{key}` | Operate | Read one variable live from an online device (5 s timeout), falling back to the stored value with `"cached": true`. |
| `PUT /devices/{device}/signal` | Operate | Body `{"signal": true}`; sends `device.signal`. 503 when offline. |
| `POST /devices/{device}/commands` | Operate | Body `{"command": "reset"}`; records the command and sends `device.command`. Returns 202 with `command_id` and `status: "sent"`, or 503 when offline. |
| `GET /devices/{device}/commands` | Operate | The 50 newest commands: `command_id`, `command`, `status` (`sent`, `deferred`, `done`, `failed`, `unsupported`), `error`, `completed_at`. When a device boots, its open `reset`, `safe_mode` and `factory_reset` commands close: the newest one whose restart matches the `reset_reason` (`user`, `safe_mode`, `factory_reset`) becomes `done`, the rest `failed`. |
| `GET /devices/{device}/vitals` | Operate | Stored vitals, newest first (`?limit=`, default 50, max 500). |
| `POST /devices/{device}/vitals` | Operate | Ask an online device for fresh vitals (`device.command` `vitals`). |
| `POST /devices/{device}/ota`, `POST /fleets/{fleet}/ota` | Operate | Accept `"force": true` to install even while the device has updates disabled. |
| `POST /ota/{deployment}/apply` | Operate | Sends `ota.apply` for a deployment whose status is `staged`; 409 otherwise. Returns `sent: false` when the device is offline. |
| `GET /ledgers`, `GET /ledgers/{name}` | Operate | Ledger definitions. |
| `POST /ledgers`, `PATCH /ledgers/{name}`, `DELETE /ledgers/{name}` | Manage | Create (`name`, `description`, `scope`: `device`, `fleet` or `team`, `direction`: `cloud_to_device` or `device_to_cloud`), edit the description, delete. |
| `GET /ledgers/{name}/instances` | Operate | Every instance of a ledger. |
| `GET /ledgers/{name}/instances/{scope}` | Operate | One instance. `{scope}` is a device UID, a fleet name, or `team`. |
| `PUT /ledgers/{name}/instances/{scope}` | Operate | Body `{"data": {...}, "set_mode": "replace"}`. Only cloud-to-device ledgers; pushes `ledger.sync` to the online devices in scope. |
| `DELETE /ledgers/{name}/instances/{scope}` | Operate | Remove an instance. |
| `GET /fleets`, `GET /fleets/{fleet}` | Operate | Fleets, like Particle products, with released firmware and device counts (`quarantined_count` counts devices waiting for approval and is not part of `device_count`). |
| `POST /fleets`, `PATCH /fleets/{fleet}`, `DELETE /fleets/{fleet}` | Operate | `name`, `description`, `platform`, `auto_approve`. Renaming moves devices, releases, rollouts and fleet ledgers. Delete fails with 409 while the fleet has devices. |
| `PUT /fleets/{fleet}/firmware`, `DELETE /fleets/{fleet}/firmware` | Operate | Release firmware to the fleet (`release_id`): every device except development and locked ones installs it now or when it reconnects. 422 while a rollout governs the fleet. |
| `POST /fleets/{fleet}/devices` | Operate | Body `{"device_ids": [...]}`; moves devices into the fleet and clears their firmware locks. |
| `PUT /devices/{device}/firmware-lock`, `DELETE /devices/{device}/firmware-lock` | Operate | Lock a device to a release (`release_id`) whatever its fleet releases or rolls out, or unlock it. Returns `device` and the `deployment` started, if any. `POST /devices/{device}/ota` returns 422 for a device locked to another release. |
| `PUT /devices/{device}/approval` | Operate | Body `{"approval": "approved"}` or `"denied"`. A quarantined or denied device's token is refused with 403. |
| `GET /connectors`, `POST /connectors`, `GET`/`PATCH`/`DELETE /connectors/{name}` | Manage | `name`, `base_url` (https), `auth_type` (`bearer`, `header`, `query`, `basic` with `user:password`, `none`), `auth_name` (the header or query parameter), `secret`. Responses carry `secret_hint`, never the secret. |
| `GET /operations`, `POST /operations`, `GET`/`PATCH`/`DELETE /operations/{name}` | Manage | `connector`, `name`, `description`, `method`, `path`, `query{}`, `body` (a JSON template), `result_path`, `max_bytes`. |
| `GET /connector-grants`, `POST /connector-grants`, `DELETE /connector-grants/{id}` | Manage | `connector`, `operation`, one of `fleet`, `tag`, `device`, `api_token`, plus `allow_proxy`, `per_minute`, `per_month`. |
| `GET /connector-requests` | Manage | Calls from the last 35 days, newest first (`?connector=`, `?limit=` up to 200). |
| `POST /operations/{name}/invocations` | Connect | Body `{"args": {...}, "max_bytes": 1024}`; answers like `connector.result`. 403 without a grant, 429 over a grant's limits, 422 for a missing argument. |
| `GET`/`POST`/`PUT`/`PATCH`/`DELETE /connectors/{name}/proxy/{path}` | Connect | Forwards the request (query and up to 1 MB of body) to the connector's base URL plus `path` with the credential added, and returns the provider's answer as it came. Needs a grant for the whole connector with `allow_proxy`, and a bearer token: the browser session can't use it. Path segments `.` and `..` are refused; answers come back sandboxed (`Content-Security-Policy: sandbox`) as attachments. |
| `POST /provisions` | provision key | Body `{"hardware_id": "…", "name", "platform", "firmware_version"}`. Creates the device in the key's fleet, or replaces the token of the device with that hardware ID, and returns `device`, `token` and `approval` (`quarantined`, or `approved` when the fleet sets `auto_approve`). 403 for a denied device, 409 when the hardware ID belongs to a device in another fleet. |
| `POST /claims` | none | A board with no token asks to be claimed. Body `{"secret", "hardware_id", "name", "platform", "firmware_version"}`, with `secret` empty on the first call. Answers `claim` `{"status": "pending", "code", "secret", "expires_at"}` and `claim_url`, the console page with the code filled in; the board shows the code and polls again with the secret every 10 s, which keeps the code alive (15 minutes after the last poll). Once someone accepts the code, the next poll answers `{"status": "claimed", "token", "device_id"}`, exactly once. 429 past 20 waiting boards per address. A Thread node sends the same request as the gateway frame `node.claim` (`node`, `secret`, …), answered with a `node.claim` frame of the same fields. |
| `GET /claims` | Operate | Boards waiting to be claimed from the caller's address, from the address one of the team's online devices connects from, or through one of its gateways. |
| `POST /claim-acceptances` | Operate | Body `{"code", "name", "fleet"}`. Adds the board, approved, and returns `device` (201). A board the team already has, by hardware ID, keeps its record and loses its old tokens. 404 for an unknown or expired code, 409 for a board behind another team's gateway. |
| `PUT /devices/{device}/adoption`, `DELETE /devices/{device}/adoption` | Operate | For 5 minutes the device accepts, into its own fleet, every claim relayed through it or made from the address it connects from, and gets the device command `adopt` (an Argon then lets Xenons join its Thread network). An adopter only adds boards the team doesn't have yet; a known board needs a member to accept its code. Nobody adopts a claim when devices of two teams adopt behind one address. Returns `adopting_until` and `sent`. `DELETE` stops the adopting, but an Argon keeps its Thread network open until its own window ends. |

## Apps

Apps such as Home Assistant sign in with OAuth 2.1 and PKCE: register at `POST /oauth/register`, send the member to `/oauth/authorize` with `scope`, and trade the code at `POST /oauth/token`. `scope` lists the permissions the app needs:

| Permission | Reaches |
| --- | --- |
| `devices:read` | Reading devices, variables, components, telemetry, commands, vitals, fleets, ledgers, firmware, rollouts, and events; `GET /ws` and `GET /events/stream` |
| `devices:control` | Setting variables, calling functions, sending commands, signal and info requests, writing ledger instances, publishing events |
| `devices:manage` | Registering, editing, moving, approving, and deleting devices; creating and editing fleets |
| `firmware:manage` | Releases, OTA updates, firmware locks, rollouts |
| `dashboards:manage` | Creating, editing, and deleting dashboards; publishing one also needs `devices:read`, and an interactive one `devices:control` |
| `connectors:invoke` | Operation invocations and the proxy, where a grant allows them |
| `team:manage` | Members, invitations, API tokens, ledgers, connectors, operations, and grants |

The token reaches only those routes, and never more than the member's role. The member can also confine it to one fleet on the consent page, which limits it to what a fleet token reaches whatever the member's role. Apps can't create API tokens. Without `scope`, the token reaches what the member's role does. Access tokens last an hour; `expires_in` says so, and `POST /oauth/token` with `grant_type=refresh_token` returns a new access and refresh token. Each refresh token works once and lasts 90 days. Refreshing keeps the token's ID, so connector grants made for it stay, and revoking it in settings (`DELETE /tokens/{id}`) ends its refresh token too.

A fleet token created with `fleet_id` (`POST /tokens`) reaches only that fleet: its devices, releases, deployments, rollouts, ledger instances and events, live streams included. It can't create, rename or delete fleets or move devices out. A `provision` token always has a `fleet_id` and reaches only `POST /provisions`.

## Webhooks

A team's admins add endpoints in Settings → Webhooks or with `POST /webhooks` (Manage, `team:manage`). Atom posts one JSON notice per request:

```json
{
  "id": "evt_…",
  "type": "device.offline",
  "source": "atom",
  "occurredAt": "2026-12-09T03:55:35.123Z",
  "team": { "id": "1", "slug": "rays-team" },
  "subject": { "kind": "device", "id": "42", "name": "porch" },
  "data": { "uid": "…", "fleet": "home", "reason": "lost" }
}
```

| Type | Sent when | `data` |
| --- | --- | --- |
| `device.online` | A device connects | `uid`, `fleet` |
| `device.offline` | A device disconnects and stays away for 30 seconds | `uid`, `fleet`, `reason`: `sleep`, `reset`, `ota`, `user`, `safe_mode` from `device.goodbye`, or `lost` |
| `device.event` | A device or app publishes an event whose name starts with one of the endpoint's `prefixes` | `uid`, `fleet`, `name`, `data` |
| `ota.completed`, `ota.failed` | A device finishes or fails an update | `uid`, `fleet`, `deployment_id`, `release_id`, `error` |
| `rollout.state_changed` | A rollout starts, pauses, resumes, advances, finishes, or aborts | the rollout, `change` (such as `started` or `paused`), `fleet` |
| `webhook.test` | `POST /webhooks/{id}/tests` | none |

A device that reconnects within 30 seconds, as it does after a network blip or a fleet move, sends neither notice. An endpoint gets every type unless `types` lists some, and only notices about `device_ids` or `fleets` when those are set. `device.event` needs a prefix, since every event would flood the endpoint.

Each request carries `Atom-Event-Id` (the notice's `id`, the same on every retry) and `Atom-Signature: t=<unix seconds>,v1=<hex>`, where `v1` is HMAC-SHA256 of `"<t>.<raw body>"` keyed with the endpoint's `secret`. Check the signature over the raw body, reject old `t`, and ignore an `Atom-Event-Id` you have seen. Atom stores the secret encrypted and never returns it.

Atom waits 10 seconds for a 2xx answer. Anything else retries after 1 minute, 5 minutes, 30 minutes, 2 hours, and 12 hours, then gives up. `GET /webhooks/{id}/deliveries` (`?limit=` up to 200) lists the last 7 days of attempts.
