# Observe

Observe keeps Atom's traces, logs and metrics in SQLite and shows them on a page: the Go server's requests, queries, jobs and log lines, and every device's spans, logs and sensor channels. It runs in raygen's homelab toolbox (LXC 224, `lxcs/toolbox` in pulumi-homelab), at https://observe.raygen.dev, which Cloudflare Access opens only for raygen. The collector (`collector/`, https://otel.raygen.dev) checks the senders' token and passes everything here.

- `server/main.ts` serves the page (`dist/`, built from `src/` with Svelte and ui-sdk) and its JSON API on `PORT`, and takes OTLP/HTTP JSON from the collector on `127.0.0.1:14318`.
- `server/store.ts` holds the schema and the retention: 30 days of spans and logs and 14 of metrics.
- `server/errors.ts` groups errors. When the optional `ERROR_WEBHOOK_URL` secret is set, it also posts new groups there. When `NOTICE_WEBHOOK_URL` and `WEBHOOK_SECRET` are set, it also sends new and regressed groups there as signed `error_group.created` and `error_group.regressed` notices in Atom's webhook format, which is how b hears about them.
- `gateway/` is the Observe MCP server for agents such as b, a separate public app (https://observe-mcp.raygen.dev/mcp) that checks `OBSERVE_MCP_TOKEN` and calls this API.
- `q.ts` is the command line for threads.

ServerOS deploys `compose.yaml` as the app `atom-observe` on the machine `toolbox`, on every push to `main`. The three services share one network namespace, so they reach each other on `127.0.0.1`. The data, `telemetry.sqlite`, is in the volume `serveros-atom-observe_data`, which survives redeploys. The secrets in `compose.yaml` have the same names in Infisical (pulumi-homelab, `/toolbox`). Before using ui-sdk in `src/`, read `node_modules/@ui-sdk/svelte/docs/llms.txt`.

## Where the data comes from

- `atom-server` is the Go app. Laravel exports a span for every request, console command, job, query, cache call and outgoing request (see the framework's `docs/tracing.md`), and `telemetry.LogHandler` exports its log lines at info and above. Each WebSocket frame a device sends, other than pings and telemetry, is a trace of its own named `ws <frame type>`.
- `atom-device` is every device running the firmware SDK. The server receives their telemetry frames over the device WebSocket and converts them (`telemetry/device.go`). Every span, log and point carries `device.id`, `device.uid`, `device.name` and `device.fleet` attributes. Default spans are `wifi.connect`, `cloud.connect`, `function <name>` and `ota.update`; a device's `function` and `ota.update` spans are children of the server trace that started them (the server's span is `invoke function <name>`). Sensor records become gauges named `<channel>.<field>`, such as `bno055.heading`; the SDK's own `sys` channel reports `sys.heap_free`, `sys.heap_min`, `sys.rssi`, `sys.uptime_s` and `sys.loop_max_ms`. A device that calls `scope()` also reports `io.gpioN` (pad level, 0 or 1) and `io.gpioN_hz` (toggle rate) for every GPIO it uses; the Device page shows them in its Scope panel.

## Querying from a thread

The host is reachable on the LAN and over NetBird. Elsewhere, use the MCP server's `query_sql`.

```sh
q() { ssh -i ~/.ssh/proxmox-pulumi root@192.168.0.224 "docker exec serveros-atom-observe-observe-1 node q.ts $(printf '%q ' "$@")"; }
q help
q ops --since 6h                    # every operation: count, errors, p50/p95/p99/max, by total time
q op "POST /api/v1/devices/{device}/functions/{name}" --since 1d
q trace TRACE_ID                    # a waterfall of one trace with its logs and exceptions
q devices                           # every device: last report, spans, failures, latest sys stats
q device dev_3dfd21dd6d4e7f18       # one device: latest channel values, recent spans and logs
q errors                            # open error groups; also error, fixed, ignore, reopen
q sql "SELECT name, count(*) n, avg(duration) avg_ms FROM spans WHERE start > :since GROUP BY name ORDER BY n DESC LIMIT 20" --since 6h
q sql "SELECT time, severity, body, trace_id FROM logs WHERE severity_number >= 13 AND time > :since ORDER BY time DESC LIMIT 50" --since 1d
q sql "SELECT time, value FROM metrics WHERE name = 'sys.heap_free' AND attributes->>'$.\"device.uid\"' = 'dev_...' AND time > :since ORDER BY time"
```

`q sql` is read-only SQLite. `:since` (now minus `--since`, default 1h) and `:now` are bound when the query names them. Times are milliseconds since the epoch and durations milliseconds; columns named `start`, `time`, `at`, `first_seen` or `last_seen` print as ISO times. The page's Query tab runs the same SQL.

## Tables

- `spans(trace_id, span_id, parent_id, name, service, kind, start, duration, status, status_message, attributes, events, scope, version)`. `status` is `ok`, `error` or `unset`; `kind` is 1 internal, 2 server, 3 client. `attributes` and `events` are JSON: `attributes->>'$."device.uid"'`. Root spans have no `parent_id`. `version` is the service version, which for devices is the firmware version.
- `logs(id, time, severity_number, severity, body, trace_id, span_id, service, scope, attributes)`. `severity` is `debug`, `info`, `warn`, `error` or `fatal`; 13 and up is a warning, 17 and up an error.
- `metrics(time, name, unit, kind, service, attributes, value, count, min, max, series_id)`, a view over `series` and `points`. Device gauges have one series per device.
- `errors(fingerprint, service, kind, name, type, message, first_seen, last_seen, count, status, note, ...)` and `occurrences(fingerprint, at, trace_id, span_id, detail)`: the error groups and their latest 50 occurrences each.

## Error groups

An error is a span with status `error` or a log record at ERROR or worse. Errors are grouped by a fingerprint of the service, span or log, exception type, and the message with ids, numbers and quoted values taken out.

Mark a group fixed once its fix is deployed (`q fixed FINGERPRINT "fixed in <commit>"`), so a recurrence comes back as a regression. Mark it ignored when it is expected; an ignored group is counted and never reported again. The Errors tab on the page does the same.
