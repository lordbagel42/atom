package services

import (
	"context"
	"net/http"
	"time"

	laravel "go.laravel.com"
	"go.laravel.com/config"

	"app/eventbus"
	"app/telemetry"
)

type Services struct {
	// App serves requests in process, which is how the MCP endpoint runs its tools through the API.
	App http.Handler

	Bus       *eventbus.Hub
	Telemetry *telemetry.Exporter

	// StreamRecheck is how often an open socket or event stream confirms its caller still has access.
	StreamRecheck time.Duration

	// SocketIdle is how long a WebSocket may stay silent before the server pings it, and how long
	// the client then has to answer before it counts as gone. Devices send telemetry every few seconds
	// and a heartbeat every 25, so an unplugged device goes offline within two of these.
	SocketIdle time.Duration

	SignedOut *SignedOut

	// Egress makes connector calls. It refuses private addresses unless
	// CONNECTORS_ALLOW_PRIVATE_EGRESS is set, as tests and local development do.
	Egress *http.Client
	// EgressAllowsPrivate also lets connectors use plain http.
	EgressAllowsPrivate bool

	// BugReportURL is the Amp plugin webhook that drops reports into raygen's triage thread.
	BugReportURL string
}

func New(env *config.Env, app *laravel.App) Services {
	allowPrivate := env.Bool("CONNECTORS_ALLOW_PRIVATE_EGRESS", false)

	return Services{
		Egress:              newEgressClient(allowPrivate),
		EgressAllowsPrivate: allowPrivate,
		BugReportURL:        env.String("BUG_REPORT_WEBHOOK_URL", ""),
		App:                 app,
		Bus:                 eventbus.New(),
		Telemetry:           telemetry.NewExporter(config.FromEnv(env).Tracing),
		StreamRecheck:       env.Value("STREAM_RECHECK_INTERVAL", 30*time.Second, time.ParseDuration),
		SocketIdle:          env.Value("SOCKET_IDLE_TIMEOUT", 30*time.Second, time.ParseDuration),
		SignedOut:           &SignedOut{at: make(map[string]time.Time)},
	}
}

func From(ctx context.Context) *Services {
	return laravel.ServicesOf[*Services](ctx)
}
