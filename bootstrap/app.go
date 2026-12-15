package bootstrap

import (
	"log/slog"
	"slices"
	"time"

	laravel "go.laravel.com"
	"go.laravel.com/auth"
	"go.laravel.com/config"
	"go.laravel.com/db"
	"go.laravel.com/db/sqlite"
	"go.laravel.com/inertia"
	laravelmiddleware "go.laravel.com/middleware"
	"go.laravel.com/web"

	"app/actions"
	"app/commands"
	"app/database/migrations"
	"app/database/schema"
	"app/database/seeders"
	"app/jobs"
	"app/listeners"
	"app/middleware"
	"app/models"
	"app/resources"
	"app/routes"
	"app/services"
	"app/telemetry"
)

func Options() laravel.Options {
	return laravel.Options{
		Configure: configure,
		Routes: laravel.Routes{
			Web:      routes.Web,
			API:      routes.API,
			Channels: routes.Channels,
			Bare:     routes.Bare,
			Health:   "/up",
		},
		Middleware: func(m *laravel.Middleware, cfg *config.Config) {
			m.Proxies = []string{"*"}
			// Browser-based MCP clients, such as the MCP Inspector, call these from their own origin...
			m.Replace(laravelmiddleware.HandleCORS{
				Paths:          []string{"api/*", "mcp", ".well-known/*", "oauth/register", "oauth/token"},
				ExposedHeaders: []string{"WWW-Authenticate"},
			})
			m.Web.Append(auth.Session[models.User]{})
			m.API.Append(middleware.Authenticate{Session: slices.Clone(m.Web)})

			m.Web.Append(inertia.Middleware{
				Share:     share,
				ErrorPage: "Error",
			})
		},
		Views: resources.Views,

		Drivers:    []db.Driver{sqlite.Driver},
		Migrations: migrations.All,
		Schema:     schema.Dumps,
		Seeders:    seeders.All,

		Commands:  commands.All,
		Schedule:  commands.Schedule,
		Listeners: listeners.All,
		Jobs:      jobs.All,
		Ticks: []laravel.Tick{{
			Name:  "evaluate-rollouts",
			Every: 15 * time.Second,
			When:  func(host laravel.Host) bool { return host.IsServer() },
			Run:   actions.EvaluateRollouts,
		}, {
			Name:  "deliver-webhooks",
			Every: 2 * time.Second,
			When:  func(host laravel.Host) bool { return host.IsServer() },
			Run:   actions.DeliverWebhooks,
		}},

		Services: laravel.BuildServices(services.New),

		LogHandler: exportLogs,
	}
}

// exportLogs sends info and higher log lines to the OTLP collector next to
// the traces, when one is configured.
func exportLogs(next slog.Handler, env *config.Env) (slog.Handler, error) {
	cfg := config.FromEnv(env)
	exporter := telemetry.NewExporter(cfg.Tracing)
	if !exporter.Enabled(telemetry.Logs) {
		return next, nil
	}

	service := cfg.Tracing.ServiceName
	if service == "" {
		service = cfg.Tracing.ResourceAttributes["service.name"]
	}
	if service == "" {
		service = cfg.App.Name
	}

	return slog.NewMultiHandler(next, web.LogHandler(telemetry.NewLogHandler(exporter, service))), nil
}

func share(r *web.Request) (inertia.Props, error) {
	return inertia.Props{
		"name":      config.From(r).App.Name,
		"auth.user": models.CurrentUser(r),
	}, nil
}

// Production keeps the local disk on the Fly volume. The disk refuses paths that leave its root,
// so it has to live there directly rather than through a symlink from storage/app/private.
func configure(cfg *config.Config, env *config.Env) {
	cfg.Filesystems.Disks["local"] = config.LocalDisk{
		Root:  env.String("LOCAL_DISK_ROOT", "storage/app/private"),
		Mount: "/storage/private/local",
	}
}
