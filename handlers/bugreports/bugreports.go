// Package bugreports forwards bug reports and feature requests to the Amp
// thread that triages them, through BUG_REPORT_WEBHOOK_URL.
package bugreports

import (
	"bytes"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"time"

	"go.laravel.com/str"
	"go.laravel.com/validation"
	"go.laravel.com/validation/rule"
	"go.laravel.com/web"

	"app/middleware"
	"app/services"
)

type StoreBugReport struct {
	Kind    string `json:"kind"`
	Title   string `json:"title"`
	Details string `json:"details"`
}

func (f *StoreBugReport) Rules() validation.Rules {
	return validation.For(f,
		rule.Field(&f.Kind, rule.In("bug", "feature")),
		rule.Field(&f.Title, rule.Required, rule.Max(200)),
		rule.Field(&f.Details, rule.Required, rule.Max(20000)),
	)
}

func Store(r *web.Request) *web.Response {
	form, err := r.Validate[StoreBugReport]()
	if err != nil {
		return web.Fail(err)
	}
	target := services.From(r).BugReportURL
	if target == "" {
		return web.JSON(map[string]any{"error": "bug reports are not set up on this server"}).WithStatus(http.StatusServiceUnavailable)
	}
	if form.Kind == "" {
		form.Kind = "bug"
	}

	caller := middleware.CallerFrom(r)
	reporter := map[string]any{"team": caller.Team.Name}
	if caller.User != nil {
		reporter["user"] = caller.User.Name
		reporter["email"] = caller.User.Email
	}
	if caller.Token != nil {
		reporter["token"] = caller.Token.Name
	}
	id := "bug_" + str.Random(20)
	body, _ := json.Marshal(map[string]any{
		"id": id, "kind": form.Kind, "title": form.Title, "details": form.Details, "reporter": reporter,
	})

	req, err := http.NewRequestWithContext(r, http.MethodPost, target, bytes.NewReader(body))
	if err != nil {
		return web.Fail(err)
	}
	req.Header.Set("Content-Type", "application/json")
	req.Header.Set("Idempotency-Key", id)
	client := http.Client{Timeout: 15 * time.Second}
	res, err := client.Do(req)
	if err != nil {
		return web.Fail(fmt.Errorf("sending the report: %w", err))
	}
	defer res.Body.Close()
	_, _ = io.Copy(io.Discard, io.LimitReader(res.Body, 64<<10))
	if res.StatusCode < 200 || res.StatusCode > 299 {
		return web.JSON(map[string]any{"error": fmt.Sprintf("the report inbox answered %d; try again later", res.StatusCode)}).WithStatus(http.StatusBadGateway)
	}

	return web.Created(map[string]any{"report": map[string]any{"id": id, "kind": form.Kind, "title": form.Title}})
}
