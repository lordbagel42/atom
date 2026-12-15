package routes

import (
	"net/http"
	"time"

	laravel "go.laravel.com"
	"go.laravel.com/config"
	laravelmiddleware "go.laravel.com/middleware"
	"go.laravel.com/routing"
	"go.laravel.com/web"

	"app/handlers/bugreports"
	"app/handlers/claimacceptances"
	"app/handlers/claims"
	"app/handlers/clilogins"
	"app/handlers/clilogintokens"
	"app/handlers/connectorgrants"
	"app/handlers/connectoroperations"
	"app/handlers/connectorproxies"
	"app/handlers/connectorrequests"
	"app/handlers/connectors"
	"app/handlers/dashboardcatalog"
	"app/handlers/dashboards"
	"app/handlers/deviceadoptions"
	"app/handlers/deviceapprovals"
	"app/handlers/devicecommands"
	"app/handlers/deviceevents"
	"app/handlers/devicefirmwarelocks"
	"app/handlers/devicefunctions"
	"app/handlers/deviceinfo"
	"app/handlers/deviceota"
	"app/handlers/devices"
	"app/handlers/devicescreens"
	"app/handlers/devicesignals"
	"app/handlers/devicetelemetry"
	"app/handlers/devicevariables"
	"app/handlers/devicevitals"
	"app/handlers/eventstream"
	"app/handlers/fleetdevices"
	"app/handlers/fleetfirmware"
	"app/handlers/fleetota"
	"app/handlers/fleets"
	"app/handlers/ledgerinstances"
	"app/handlers/ledgers"
	"app/handlers/operationinvocations"
	"app/handlers/otaapplications"
	"app/handlers/otadeployments"
	"app/handlers/provisions"
	"app/handlers/releasebinaries"
	"app/handlers/releases"
	"app/handlers/rolloutaborts"
	"app/handlers/rolloutcontinuations"
	"app/handlers/rollouts"
	"app/handlers/screenevents"
	"app/handlers/screenpreviews"
	"app/handlers/teaminvitations"
	"app/handlers/teammembers"
	"app/handlers/teams"
	"app/handlers/tokens"
	"app/handlers/uiassets"
	"app/handlers/uicatalog"
	"app/handlers/uipreviews"
	"app/handlers/uiviews"
	"app/handlers/variablehistory"
	"app/handlers/webhookdeliveries"
	"app/handlers/webhooks"
	"app/handlers/webhooktests"
	"app/handlers/ws"
	"app/middleware"
	"app/models"
)

func API(route *routing.Router, cfg *config.Config) {
	route.Get("/version", version).Without(middleware.Authenticate{})

	route.Prefix("/v1").Group(func(v1 *routing.Router) {
		v1.Post("/cli-logins", clilogins.Store).
			Without(middleware.Authenticate{}).
			Middleware(laravelmiddleware.ThrottlePerMinute(10).WithBucket("cli-logins"))
		v1.Post("/cli-login-tokens", clilogintokens.Store).Without(middleware.Authenticate{})
		// Boards with no token poll here until someone claims them.
		v1.Post("/claims", claims.Store).
			Without(middleware.Authenticate{}).
			Middleware(laravelmiddleware.ThrottlePerMinute(120).WithBucket("claims"))

		// Each group pairs the role a caller needs with the permission an app's
		// narrowed OAuth token needs; see models.Permissions.
		group := func(ability middleware.Ability, permission string) *routing.Router {
			return v1.Middleware(middleware.Require{Ability: ability, Permission: permission})
		}

		team := group(middleware.Manage, models.PermissionTeamManage)
		team.Get("/tokens", tokens.Index)
		team.Post("/tokens", tokens.Store)
		team.Delete("/tokens/{token}", tokens.Destroy)
		team.Patch("/team", teams.Update)
		team.Patch("/members/{member}", teammembers.Update)
		team.Delete("/members/{member}", teammembers.Destroy)
		team.Get("/invitations", teaminvitations.Index)
		team.Post("/invitations", teaminvitations.Store)
		team.Delete("/invitations/{invitation}", teaminvitations.Destroy)
		team.Post("/ledgers", ledgers.Store)
		team.Patch("/ledgers/{ledger}", ledgers.Update)
		team.Delete("/ledgers/{ledger}", ledgers.Destroy)
		team.Get("/connectors", connectors.Index)
		team.Post("/connectors", connectors.Store)
		team.Get("/connectors/{connector}", connectors.Show)
		team.Patch("/connectors/{connector}", connectors.Update)
		team.Delete("/connectors/{connector}", connectors.Destroy)
		team.Get("/operations", connectoroperations.Index)
		team.Post("/operations", connectoroperations.Store)
		team.Get("/operations/{operation}", connectoroperations.Show)
		team.Patch("/operations/{operation}", connectoroperations.Update)
		team.Delete("/operations/{operation}", connectoroperations.Destroy)
		team.Get("/connector-grants", connectorgrants.Index)
		team.Post("/connector-grants", connectorgrants.Store)
		team.Delete("/connector-grants/{grant}", connectorgrants.Destroy)
		team.Get("/connector-requests", connectorrequests.Index)
		team.Get("/webhooks", webhooks.Index)
		team.Post("/webhooks", webhooks.Store)
		team.Get("/webhooks/{webhook}", webhooks.Show)
		team.Patch("/webhooks/{webhook}", webhooks.Update)
		team.Delete("/webhooks/{webhook}", webhooks.Destroy)
		team.Post("/webhooks/{webhook}/tests", webhooktests.Store).Timeout(time.Minute)
		team.Get("/webhooks/{webhook}/deliveries", webhookdeliveries.Index)
		group(middleware.Operate, models.PermissionTeamManage).Get("/members", teammembers.Index)

		read := group(middleware.Operate, models.PermissionDevicesRead)
		read.Get("/team", teams.Show)
		read.Get("/devices", devices.Index)
		read.Get("/devices/{device}", devices.Show)
		read.Get("/devices/{device}/variables", devicevariables.Index)
		read.Get("/devices/{device}/variables/{key}", devicevariables.Show)
		read.Get("/devices/{device}/variables/{key}/history", variablehistory.Index)
		read.Get("/devices/{device}/telemetry", devicetelemetry.Index)
		read.Get("/devices/{device}/commands", devicecommands.Index)
		read.Get("/devices/{device}/vitals", devicevitals.Index)
		read.Get("/devices/{device}/ota", deviceota.Index)
		read.Get("/devices/{device}/screens", devicescreens.Index)
		read.Get("/devices/{device}/screens/{screen}", devicescreens.Show)
		read.Get("/devices/{device}/screens/{screen}/preview", screenpreviews.Show)
		read.Get("/devices/{device}/screens/{screen}/events", screenevents.Index).Timeout(40 * time.Second)
		read.Get("/ui/catalog", uicatalog.Show)
		read.Post("/ui/previews", uipreviews.Store)
		read.Get("/ui/views", uiviews.Index)
		read.Get("/ui/views/{view}", uiviews.Show)
		read.Get("/ui/assets", uiassets.Index)
		read.Get("/ledgers", ledgers.Index)
		read.Get("/ledgers/{ledger}", ledgers.Show)
		read.Get("/ledgers/{ledger}/instances", ledgerinstances.Index)
		read.Get("/ledgers/{ledger}/instances/{scope}", ledgerinstances.Show)
		read.Get("/releases", releases.Index)
		read.Get("/releases/{release}", releases.Show)
		read.Get("/ota", otadeployments.Index)
		read.Get("/fleets", fleets.Index)
		read.Get("/fleets/{fleet}", fleets.Show)
		read.Get("/rollouts", rollouts.Index)
		read.Get("/rollouts/{rollout}", rollouts.Show)
		read.Get("/dashboard-catalog", dashboardcatalog.Show)
		read.Get("/dashboards", dashboards.Index)
		read.Get("/dashboards/{dashboard}", dashboards.Show)
		read.Post("/bug-reports", bugreports.Store).
			Middleware(laravelmiddleware.ThrottlePerMinute(10).WithBucket("bug-reports"))

		control := group(middleware.Operate, models.PermissionDevicesControl)
		control.Put("/devices/{device}/variables/{key}", devicevariables.Update)
		control.Post("/devices/{device}/functions/{name}", devicefunctions.Store)
		control.Post("/devices/{device}/info", deviceinfo.Store)
		control.Put("/devices/{device}/signal", devicesignals.Update)
		control.Post("/devices/{device}/commands", devicecommands.Store)
		control.Post("/devices/{device}/vitals", devicevitals.Store)
		control.Put("/devices/{device}/screens/{screen}", devicescreens.Update)
		control.Patch("/devices/{device}/screens/{screen}", devicescreens.Update)
		control.Delete("/devices/{device}/screens/{screen}", devicescreens.Destroy)
		control.Put("/ui/views/{view}", uiviews.Update)
		control.Delete("/ui/views/{view}", uiviews.Destroy)
		control.Post("/ui/assets", uiassets.Store).Limits(web.Limits{Uploads: 4 << 20})
		control.Delete("/ui/assets/{asset}", uiassets.Destroy)
		control.Put("/ledgers/{ledger}/instances/{scope}", ledgerinstances.Update)
		control.Delete("/ledgers/{ledger}/instances/{scope}", ledgerinstances.Destroy)

		fleet := group(middleware.Operate, models.PermissionDevicesManage)
		fleet.Post("/devices", devices.Store)
		fleet.Patch("/devices/{device}", devices.Update)
		fleet.Delete("/devices/{device}", devices.Destroy)
		fleet.Put("/devices/{device}/approval", deviceapprovals.Update)
		fleet.Post("/fleets", fleets.Store)
		fleet.Patch("/fleets/{fleet}", fleets.Update)
		fleet.Delete("/fleets/{fleet}", fleets.Destroy)
		fleet.Post("/fleets/{fleet}/devices", fleetdevices.Store)
		fleet.Get("/claims", claims.Index)
		fleet.Post("/claim-acceptances", claimacceptances.Store)
		fleet.Put("/devices/{device}/adoption", deviceadoptions.Update)
		fleet.Delete("/devices/{device}/adoption", deviceadoptions.Destroy)

		firmware := group(middleware.Operate, models.PermissionFirmwareManage)
		// The handler reads the upload as it arrives, so a slow uploader needs more than the default 30s.
		firmware.Post("/releases", releases.Store).Limits(web.Limits{Uploads: 64 << 20}).Timeout(10 * time.Minute)
		firmware.Delete("/releases/{release}", releases.Destroy)
		firmware.Post("/devices/{device}/ota", deviceota.Store)
		firmware.Put("/devices/{device}/firmware-lock", devicefirmwarelocks.Update)
		firmware.Delete("/devices/{device}/firmware-lock", devicefirmwarelocks.Destroy)
		firmware.Put("/fleets/{fleet}/firmware", fleetfirmware.Update)
		firmware.Delete("/fleets/{fleet}/firmware", fleetfirmware.Destroy)
		firmware.Post("/fleets/{fleet}/ota", fleetota.Store)
		firmware.Post("/ota/{deployment}/apply", otaapplications.Store)
		firmware.Post("/rollouts", rollouts.Store)
		firmware.Post("/rollouts/{rollout}/continue", rolloutcontinuations.Store)
		firmware.Post("/rollouts/{rollout}/abort", rolloutaborts.Store)

		boards := group(middleware.Operate, models.PermissionDashboardsManage)
		boards.Post("/dashboards", dashboards.Store)
		boards.Patch("/dashboards/{dashboard}", dashboards.Update)
		boards.Delete("/dashboards/{dashboard}", dashboards.Destroy)

		// Device tokens reach only the routes below...
		connect := group(middleware.Connect, models.PermissionDevicesRead)
		connect.Get("/releases/{release}/binary", releasebinaries.Show)
		connect.Get("/events", deviceevents.Index)
		connect.Get("/events/stream", eventstream.Show)
		connect.Handle("GET /ws", ws.Handler())
		group(middleware.Connect, models.PermissionDevicesControl).Post("/events", deviceevents.Store)
		// Connector grants decide who may call out; the secret never leaves.
		invoke := group(middleware.Connect, models.PermissionConnectorsInvoke)
		invoke.Post("/operations/{operation}/invocations", operationinvocations.Store).Timeout(time.Minute)
		invoke.Match(
			[]string{http.MethodGet, http.MethodPost, http.MethodPut, http.MethodPatch, http.MethodDelete},
			"/connectors/{connector}/proxy/{path...}", connectorproxies.Handle,
		).Timeout(time.Minute)

		// ...and provisioning keys only this one.
		v1.Post("/provisions", provisions.Store).
			Middleware(laravelmiddleware.ThrottlePerMinute(30).WithBucket("provisions"))
	})
}

func version(*web.Request) *web.Response {
	return web.JSON(map[string]string{"laravel": laravel.Version})
}
