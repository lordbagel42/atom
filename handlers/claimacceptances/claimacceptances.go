// Package claimacceptances adds a board waiting with a claim code to the
// caller's team.
package claimacceptances

import (
	"errors"
	"net/http"

	"go.laravel.com/validation"
	"go.laravel.com/validation/rule"
	"go.laravel.com/web"

	"app/actions"
	"app/middleware"
	"app/models"
)

type StoreAcceptance struct {
	Code  string `json:"code"`
	Name  string `json:"name"`
	Fleet string `json:"fleet"`
}

func (f *StoreAcceptance) Rules() validation.Rules {
	return validation.For(f,
		rule.Field(&f.Code, rule.Required, rule.Max(16)),
		rule.Field(&f.Name, rule.Max(120)),
		rule.Field(&f.Fleet, rule.Max(80), rule.Regex(models.FleetNamePattern)),
	)
}

func Store(r *web.Request) *web.Response {
	form, err := r.Validate[StoreAcceptance]()
	if err != nil {
		return web.Fail(err)
	}

	caller := middleware.CallerFrom(r)
	fleet, ok := caller.InFleet(form.Fleet)
	if !ok {
		return web.Abortf(http.StatusForbidden, "This token can only add devices to fleet %s.", caller.Fleet)
	}
	in := actions.AcceptClaimInput{TeamID: caller.Team.ID, Fleet: fleet, Name: form.Name}
	if caller.Fleet != "" {
		in.TokenFleetID = caller.Token.FleetID
	}

	claim, err := actions.AcceptClaim(r, form.Code, in)
	if errors.Is(err, actions.ErrClaimInvalid) {
		return web.Abortf(http.StatusNotFound, "%s", err.Error())
	}
	if errors.Is(err, actions.ErrDeviceDenied) {
		return web.Abortf(http.StatusForbidden, "%s", err.Error())
	}
	if errors.Is(err, actions.ErrClaimOtherTeam) || errors.Is(err, actions.ErrDeviceOtherFleet) {
		return web.Abortf(http.StatusConflict, "%s", err.Error())
	}
	if err != nil {
		return web.Fail(err)
	}

	device, err := middleware.Scoped[models.Device](r).Find(r, *claim.DeviceID)
	if err != nil {
		return web.Fail(err)
	}
	if err := actions.HydrateDevice(r, &device); err != nil {
		return web.Fail(err)
	}

	return web.Created(map[string]any{"device": device})
}
