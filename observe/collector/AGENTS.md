# Collector

The OpenTelemetry Collector that Atom's server sends its traces and logs to over OTLP/HTTP, including the telemetry it converts from devices. It runs as the public `atom-otel` deployment on the Amp Box `raygen/toolbox` (https://atom-otel--raygen.onamp.dev) and deploys with `amp boxes deploy collector` from a pushed branch. Pushing alone does not deploy it.

- `config.yaml` takes OTLP over HTTP (protobuf or JSON) on the deployment's `PORT`, with the token in the `OTEL_TOKEN` deployment secret (`Authorization: Bearer <token>`), and passes everything to observe (`observe/`) as JSON on `127.0.0.1:14318`. Read `observe/AGENTS.md` to query what it stores.
- The Go app sends here when its environment (`/etc/atom/atom.env` on the Nest host in production) sets `OTEL_EXPORTER_OTLP_ENDPOINT` to the deployment URL and `OTEL_EXPORTER_OTLP_HEADERS` to `Authorization=Bearer%20<token>`.
- The collector keeps nothing. While observe is down it retries for a few minutes, then drops what it holds.
