// Package deviceadoptions opens and closes a board's adoption window, in
// which it claims the boards that ask through it or from its network and
// lets new Thread boards join.
package deviceadoptions

import (
	"go.laravel.com/web"

	"app/actions"
	"app/middleware"
	"app/models"
)

func Update(r *web.Request) *web.Response {
	device, err := middleware.Scoped[models.Device](r).FromRoute(r, "device")
	if err != nil {
		return web.Fail(err)
	}

	sent, err := actions.StartAdoption(r, &device)
	if err != nil {
		return web.Fail(err)
	}

	return web.JSON(map[string]any{"adopting_until": device.AdoptingUntil, "sent": sent})
}

func Destroy(r *web.Request) *web.Response {
	device, err := middleware.Scoped[models.Device](r).FromRoute(r, "device")
	if err != nil {
		return web.Fail(err)
	}

	if err := actions.StopAdoption(r, &device); err != nil {
		return web.Fail(err)
	}

	return web.NoContent()
}
