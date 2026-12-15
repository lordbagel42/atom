package routes

import (
	"net/http"

	"go.laravel.com/auth"
	"go.laravel.com/config"
	laravelmiddleware "go.laravel.com/middleware"
	"go.laravel.com/routing"
	"go.laravel.com/web"

	"app/handlers/cliauthorizations"
	"app/handlers/connectorpages"
	"app/handlers/currentteam"
	"app/handlers/dashboard"
	"app/handlers/dashboardpages"
	"app/handlers/fleetpages"
	"app/handlers/invitationacceptances"
	"app/handlers/ledgerpages"
	"app/handlers/oauthauthorizations"
	"app/handlers/publisheddashboardactions"
	"app/handlers/publisheddashboardhistory"
	"app/handlers/publisheddashboards"
	"app/handlers/publisheddashboardstate"
	"app/handlers/registrations"
	"app/handlers/rolloutpages"
	"app/handlers/sessions"
	"app/handlers/settings"
	"app/handlers/teaminvitations"
	"app/handlers/teammembers"
	"app/handlers/teams"
	"app/middleware"
)

func Web(route *routing.Router, cfg *config.Config) {
	// Public dashboards, for anyone with the link.
	route.Get("/d/{slug}", publisheddashboards.Show).Name("dashboards.published")
	route.Get("/d/{slug}/state", publisheddashboardstate.Index).
		Middleware(laravelmiddleware.ThrottlePerMinute(120).WithBucket("dashboard-state"))
	route.Get("/d/{slug}/devices/{device}/variables/{key}/history", publisheddashboardhistory.Index).
		Middleware(laravelmiddleware.ThrottlePerMinute(120).WithBucket("dashboard-history"))
	route.Post("/d/{slug}/actions", publisheddashboardactions.Store).
		Middleware(laravelmiddleware.ThrottlePerMinute(30).WithBucket("dashboard-actions"))

	route.Middleware(auth.RedirectIfAuthenticated{}).Group(func(guest *routing.Router) {
		guest.Get("/login", sessions.Create).Name("login")
		guest.Post("/login", sessions.Store)
		guest.Get("/register", registrations.Create).Name("register")
		guest.Post("/register", registrations.Store).
			Middleware(laravelmiddleware.ThrottlePerMinute(10).WithBucket("register"))
	})

	route.Middleware(auth.Authenticate{}).Group(func(user *routing.Router) {
		user.Post("/logout", sessions.Destroy).Name("logout")
		user.Post("/teams", teams.Store).Name("teams.store")
		user.Put("/current-team", currentteam.Update).Name("current-team.update")
		user.Get("/invitations/{token}", invitationacceptances.Create).Name("invitations.accept")
		user.Post("/invitations/{token}", invitationacceptances.Store)

		user.Middleware(middleware.ResolveTeam{}).Group(func(team *routing.Router) {
			team.Get("/", dashboard.Index).Name("dashboard")
			team.Get("/devices/new", dashboard.Create).Name("devices.create")
			team.Get("/devices/{device}", dashboard.Show).Name("devices.show")
			team.Get("/dashboards", dashboardpages.Index).Name("dashboards")
			team.Get("/dashboards/{dashboard}", dashboardpages.Show).Name("dashboards.show")
			team.Get("/fleets", fleetpages.Index).Name("fleets")
			team.Get("/fleets/{fleet}", fleetpages.Show).Name("fleets.show")
			team.Get("/ledgers", ledgerpages.Index).Name("ledgers")
			team.Get("/connectors", connectorpages.Index).Name("connectors")
			team.Get("/rollouts", rolloutpages.Index).Name("rollouts")
			team.Get("/rollouts/{rollout}", rolloutpages.Show).Name("rollouts.show")
			team.Get("/settings", settings.Show).Name("settings")
			team.Get("/cli/login", cliauthorizations.Create).Name("cli-login")
			team.Post("/cli/login", cliauthorizations.Store).
				Middleware(laravelmiddleware.ThrottlePerMinute(10).WithBucket("cli-login-approvals"))
			team.Delete("/settings/members/{member}", teammembers.Destroy)
			team.Get("/oauth/authorize", oauthauthorizations.Create).Name("oauth.authorize")
			team.Post("/oauth/authorize", oauthauthorizations.Store)

			manage := team.Middleware(middleware.Require{Ability: middleware.Manage})
			manage.Patch("/settings/team", teams.Update)
			manage.Patch("/settings/members/{member}", teammembers.Update)
			manage.Post("/settings/invitations", teaminvitations.Store)
			manage.Delete("/settings/invitations/{invitation}", teaminvitations.Destroy)
		})
	})

	route.Fallback(func(*web.Request) *web.Response {
		return web.Abort(http.StatusNotFound)
	})
}
