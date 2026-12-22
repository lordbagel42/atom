# Collector

The OpenTelemetry Collector that Atom's server sends its traces and logs to over OTLP/HTTP, including the telemetry it converts from devices. It runs as `atom-otel` in raygen's homelab toolbox (`lxcs/toolbox` in pulumi-homelab), at https://otel.raygen.dev, and deploys with `node lxcs/toolbox/deploy.mjs atom-otel` from there. Pushing alone does not deploy it.

- `config.yaml` takes OTLP over HTTP (protobuf or JSON) on `PORT`, with the token in the `OTEL_TOKEN` secret (`Authorization: Bearer <token>`), and passes everything to observe (`observe/`) as JSON on `127.0.0.1:14318`. Read `observe/AGENTS.md` to query what it stores.
- The Go app sends here when its environment (`/etc/atom/atom.env` on the Nest host in production) sets `OTEL_EXPORTER_OTLP_ENDPOINT` to that URL and `OTEL_EXPORTER_OTLP_HEADERS` to `Authorization=Bearer%20<token>`.
- The collector keeps nothing. While observe is down it retries for a few minutes, then drops what it holds.
