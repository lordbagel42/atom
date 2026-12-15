// Package claims lets a board with no token ask to join a team, and lets a
// team list the boards waiting near it.
package claims

import (
	"errors"
	"net/http"

	"go.laravel.com/urls"
	"go.laravel.com/validation"
	"go.laravel.com/validation/rule"
	"go.laravel.com/web"

	"app/actions"
	"app/middleware"
	"app/models"
)

type StoreClaim struct {
	Secret          string `json:"secret"`
	HardwareID      string `json:"hardware_id"`
	Name            string `json:"name"`
	Platform        string `json:"platform"`
	FirmwareVersion string `json:"firmware_version"`
}

func (f *StoreClaim) Rules() validation.Rules {
	return validation.For(f,
		rule.Field(&f.Secret, rule.Max(128)),
		rule.Field(&f.HardwareID, rule.Required, rule.Max(64)),
		rule.Field(&f.Name, rule.Max(120)),
		rule.Field(&f.Platform, rule.Max(80)),
		rule.Field(&f.FirmwareVersion, rule.Max(64)),
	)
}

// Store is a board's poll: the first one starts a claim and returns the code
// to show, later ones carry the secret and return the device token once the
// board is claimed. Anyone may poll; only a member makes the board theirs.
func Store(r *web.Request) *web.Response {
	form, err := r.Validate[StoreClaim]()
	if err != nil {
		return web.Fail(err)
	}

	result, err := actions.PollClaim(r, actions.ClaimRequest{
		Secret:          form.Secret,
		HardwareID:      form.HardwareID,
		Name:            form.Name,
		Platform:        form.Platform,
		FirmwareVersion: form.FirmwareVersion,
		RemoteIP:        r.IP(),
	})
	if errors.Is(err, actions.ErrTooManyClaims) {
		return web.Abortf(http.StatusTooManyRequests, "%s", err.Error())
	}
	if err != nil {
		return web.Fail(err)
	}

	body := map[string]any{"claim": result}
	if result.Code != "" {
		page, err := urls.Route(r, "devices.create", "code", result.Code)
		if err != nil {
			return web.Fail(err)
		}
		body["claim_url"] = page
	}

	return web.JSON(body)
}

// Index lists the boards waiting to be claimed near the caller: from the
// caller's own address, from where the team's online devices connect, or
// through the team's gateways.
func Index(r *web.Request) *web.Response {
	devices, err := middleware.Scoped[models.Device](r).WhereEq("online", true).Get(r)
	if err != nil {
		return web.Fail(err)
	}
	claims, err := actions.NearbyClaims(r, middleware.CallerFrom(r).IP, devices)
	if err != nil {
		return web.Fail(err)
	}

	return web.JSON(map[string]any{"claims": claims})
}
