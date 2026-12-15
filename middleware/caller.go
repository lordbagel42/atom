package middleware

import (
	"cmp"
	"context"
	"net/http"
	"slices"

	"go.laravel.com/date"
	"go.laravel.com/db"
	"go.laravel.com/model"
	"go.laravel.com/web"

	"app/actions"
	"app/models"
	"app/services"
)

type Ability int

const (
	// Provision covers only registering a new device into the token's fleet.
	Provision Ability = iota
	// Connect covers what a device needs: the socket, events, and firmware downloads.
	Connect
	// Operate covers managing devices, releases, and deployments.
	Operate
	// Manage covers API tokens, members, and invitations.
	Manage
)

// Caller is who a request acts as: a signed-in team member or an API token.
type Caller struct {
	Team      models.Team
	User      *models.User
	Role      string
	Token     *models.APIToken
	SessionID string
	// Fleet confines a fleet-bound token to one fleet's devices, releases,
	// rollouts, and events. Empty means the whole team.
	Fleet string
	// IP is the address the request came from.
	IP string
}

func (c Caller) Can(ability Ability) bool {
	return c.reach() >= ability
}

// Narrowed reports whether the caller is an app whose OAuth token carries
// permissions, so it reaches only the routes they name.
func (c Caller) Narrowed() bool {
	return c.Token != nil && len(c.Token.Permissions) > 0
}

// Allows reports whether the caller's token includes permission. Callers
// that aren't narrowed hold every permission their role reaches.
func (c Caller) Allows(permission string) bool {
	return !c.Narrowed() || slices.Contains(c.Token.Permissions, permission)
}

func (c Caller) reach() Ability {
	if c.Token != nil {
		switch c.Token.Scope {
		case models.TokenScopeAdmin:
			return Manage
		case models.TokenScopeFleet:
			return Operate
		case models.TokenScopeProvision:
			return Provision
		default:
			return Connect
		}
	}

	if c.Role == models.RoleOwner || c.Role == models.RoleAdmin {
		return Manage
	}

	return Operate
}

// InFleet resolves the fleet a caller acts in: a fleet-bound token's own, or
// name. It reports false when a fleet-bound token names another fleet.
func (c Caller) InFleet(name string) (string, bool) {
	if c.Fleet == "" {
		return name, true
	}

	return c.Fleet, name == "" || name == c.Fleet
}

func (c Caller) Name() string {
	if c.Token != nil {
		return c.Token.Name
	}

	return c.User.Name
}

// ConnectorCaller describes the caller to connector grants. device is the
// device a device token acts as, or nil.
func (c Caller) ConnectorCaller(device *models.Device) actions.ConnectorCaller {
	who := actions.ConnectorCaller{
		TeamID: c.Team.ID,
		Name:   c.Name(),
		Device: device,
		// Apps and fleet-bound tokens always go through a grant.
		Unrestricted: c.Can(Manage) && !c.Narrowed() && c.Fleet == "",
	}
	if c.Token != nil {
		who.TokenID = &c.Token.ID
	}
	if device != nil {
		who.Name = device.Name
	}

	return who
}

// Grantor is the member answerable for what the caller creates: the user, or
// whoever issued the token being used.
func (c Caller) Grantor() *int64 {
	if c.Token != nil {
		return c.Token.CreatedBy
	}

	return &c.User.ID
}

// StillAuthorized reports whether the caller's token, membership, and session
// still exist, so a long-lived stream can end when access is revoked.
func (c Caller) StillAuthorized(ctx context.Context) bool {
	if c.Token != nil {
		// A refreshed or expired OAuth token ends the streams it opened.
		exists, err := model.Query[models.APIToken]().WhereEq("id", c.Token.ID).WhereEq("token_hash", c.Token.TokenHash).Exists(ctx)
		if exists && err == nil && c.Token.Expired(date.Now(ctx)) {
			exists = false
		}
		if exists && err == nil && c.Token.FleetID != nil {
			// A renamed fleet ends the stream, so it reconnects under the new name.
			exists, err = model.Query[models.Fleet]().WhereEq("id", *c.Token.FleetID).WhereEq("name", c.Fleet).Exists(ctx)
		}
		if exists && err == nil && c.Token.DeviceID != nil {
			err = checkApproval(ctx, *c.Token.DeviceID)
		}

		return exists && err == nil
	}

	if services.From(ctx).SignedOut.Has(c.SessionID) {
		return false
	}

	exists, err := Scoped[models.TeamMember](ctx).WhereEq("user_id", c.User.ID).Exists(ctx)

	return exists && err == nil
}

type callerContextKey struct{}

func withCaller(r *web.Request, caller Caller) *web.Request {
	caller.IP = r.IP()
	return r.WithContext(context.WithValue(r.Context(), callerContextKey{}, caller))
}

func CallerFrom(ctx context.Context) Caller {
	caller, ok := ctx.Value(callerContextKey{}).(Caller)
	if !ok {
		panic("middleware: ctx has no caller: put the route behind middleware.Authenticate or middleware.ResolveTeam")
	}

	return caller
}

// Scoped starts a query that only sees the caller's team's rows, and for a
// fleet-bound token only its fleet's.
func Scoped[T any](ctx context.Context) *model.Builder[T] {
	caller := CallerFrom(ctx)
	q := model.Query[T]().WhereEq("team_id", caller.Team.ID)
	if caller.Fleet == "" {
		return q
	}

	switch any(*new(T)).(type) {
	case models.Device, models.FirmwareRelease, models.Rollout, models.DeviceEvent:
		return q.WhereEq("fleet", caller.Fleet)
	case models.Fleet:
		return q.WhereEq("name", caller.Fleet)
	case models.OTADeployment, models.DeviceCommand, models.DeviceVital, models.DeviceScreen:
		return q.WhereIn("device_id", db.Table("devices").Select("id").
			WhereEq("team_id", caller.Team.ID).
			WhereEq("fleet", caller.Fleet))
	case models.Ledger, models.LedgerInstance,
		models.Connector, models.ConnectorOperation, models.ConnectorGrant, models.ConnectorRequest:
		return q
	default:
		// Members, invitations, and tokens belong to the whole team.
		return q.WhereRaw("1 = 0")
	}
}

// Require rejects callers whose role or token scope doesn't reach Ability,
// and apps whose token lacks Permission. A route without a Permission is
// closed to apps with narrowed tokens.
type Require struct {
	Ability    Ability
	Permission string
}

func (m Require) Handle(r *web.Request, next web.Next) *web.Response {
	caller := CallerFrom(r)
	if !caller.Can(m.Ability) {
		return web.Abort(http.StatusForbidden)
	}
	if caller.Narrowed() && (m.Permission == "" || !caller.Allows(m.Permission)) {
		return web.Abortf(http.StatusForbidden, "This app's token does not have the %s permission.", cmp.Or(m.Permission, "needed"))
	}

	return next(r)
}
