package feature_test

import (
	"encoding/base64"
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"slices"
	"testing"

	"go.laravel.com/laraveltest"

	"app/models"
	"app/tests"
)

type mcpResponse struct {
	ID     any `json:"id"`
	Result struct {
		ProtocolVersion   string         `json:"protocolVersion"`
		Tools             []mcpTool      `json:"tools"`
		IsError           bool           `json:"isError"`
		StructuredContent map[string]any `json:"structuredContent"`
		Content           []struct {
			Text string `json:"text"`
		} `json:"content"`
	} `json:"result"`
	Error *struct {
		Code int `json:"code"`
	} `json:"error"`
}

type mcpTool struct {
	Name string `json:"name"`
}

func mcpCall(t *testing.T, client *laraveltest.Client, token, name string, args map[string]any) mcpResponse {
	t.Helper()

	return client.WithToken(token).PostJSON("/mcp", map[string]any{
		"jsonrpc": "2.0",
		"id":      7,
		"method":  "tools/call",
		"params":  map[string]any{"name": name, "arguments": args},
	}).AssertOK().JSON[mcpResponse]()
}

func TestMCPClientsConnectWithABearerToken(t *testing.T) {
	client := tests.New(t)
	team, _ := newTeam(t, client.Context())
	token := newToken(t, client.Context(), team, models.TokenScopeFleet)

	initialize := map[string]any{"jsonrpc": "2.0", "id": "init", "method": "initialize", "params": map[string]any{"protocolVersion": "2025-06-18"}}

	res := client.PostJSON("/mcp", initialize).AssertStatus(http.StatusUnauthorized)
	if res.Header.Get("WWW-Authenticate") == "" {
		t.Fatal("expected a WWW-Authenticate challenge")
	}
	client.WithToken("dos_nope").PostJSON("/mcp", initialize).AssertStatus(http.StatusUnauthorized)

	reply := client.WithToken(token).PostJSON("/mcp", initialize).AssertOK().JSON[mcpResponse]()
	if reply.ID != "init" || reply.Result.ProtocolVersion != "2025-06-18" {
		t.Fatalf("expected the requested protocol echoed for id init, got %+v", reply)
	}

	client.WithToken(token).PostJSON("/mcp", map[string]any{"jsonrpc": "2.0", "method": "notifications/initialized"}).
		AssertStatus(http.StatusAccepted)

	unknown := client.WithToken(token).PostJSON("/mcp", map[string]any{"jsonrpc": "2.0", "id": 1, "method": "resources/list"}).
		AssertOK().JSON[mcpResponse]()
	if unknown.Error == nil || unknown.Error.Code != -32601 {
		t.Fatalf("expected method not found, got %+v", unknown)
	}
}

func TestMCPListsOnlyTheToolsATokenCanUse(t *testing.T) {
	client := tests.New(t)
	team, _ := newTeam(t, client.Context())

	names := func(scope string) []string {
		reply := client.WithToken(newToken(t, client.Context(), team, scope)).
			PostJSON("/mcp", map[string]any{"jsonrpc": "2.0", "id": 1, "method": "tools/list"}).
			AssertOK().JSON[mcpResponse]()
		var names []string
		for _, tool := range reply.Result.Tools {
			names = append(names, tool.Name)
		}
		return names
	}

	admin, fleet, device := names(models.TokenScopeAdmin), names(models.TokenScopeFleet), names(models.TokenScopeDevice)
	if !slices.Contains(admin, "create_api_token") || slices.Contains(fleet, "create_api_token") {
		t.Fatalf("only admin tokens should see create_api_token: admin %v, fleet %v", admin, fleet)
	}
	if !slices.Contains(fleet, "call_device_function") || slices.Contains(device, "list_devices") {
		t.Fatalf("device tokens should not see device management: fleet %v, device %v", fleet, device)
	}
	if !slices.Contains(device, "publish_event") {
		t.Fatalf("device tokens should still publish events, got %v", device)
	}

	fleetToken := newToken(t, client.Context(), team, models.TokenScopeFleet)
	denied := mcpCall(t, client, fleetToken, "list_api_tokens", nil)
	if !denied.Result.IsError {
		t.Fatalf("a fleet token must not list API tokens, got %+v", denied.Result)
	}
}

func TestMCPToolsActOnTheCallersTeamThroughTheAPI(t *testing.T) {
	client := tests.New(t)
	team, _ := newTeam(t, client.Context())
	other, _ := newTeam(t, client.Context())
	token := newToken(t, client.Context(), team, models.TokenScopeFleet)
	otherToken := newToken(t, client.Context(), other, models.TokenScopeFleet)

	registered := mcpCall(t, client, token, "register_device", map[string]any{"name": "greenhouse", "fleet": "garden"})
	if registered.Result.IsError {
		t.Fatalf("register_device failed: %+v", registered.Result.Content)
	}
	device := registered.Result.StructuredContent["device"].(map[string]any)
	id := device["id"]

	set := mcpCall(t, client, token, "set_device_variable", map[string]any{"device": id, "key": "target", "value": map[string]any{"c": 21.5}})
	if set.Result.IsError {
		t.Fatalf("set_device_variable failed: %+v", set.Result.Content)
	}

	got := mcpCall(t, client, token, "get_device", map[string]any{"device": id})
	variables := got.Result.StructuredContent["device"].(map[string]any)["variables"].(map[string]any)
	if fmt.Sprint(variables["target"]) != "map[c:21.5]" {
		t.Fatalf("expected the variable set through MCP, got %v", variables)
	}

	listed := mcpCall(t, client, token, "list_devices", map[string]any{"fleet": "garden"})
	if n := len(listed.Result.StructuredContent["devices"].([]any)); n != 1 {
		t.Fatalf("expected 1 device in the garden fleet, got %d", n)
	}
	if empty := mcpCall(t, client, token, "list_devices", map[string]any{"fleet": "kitchen"}); len(empty.Result.StructuredContent["devices"].([]any)) != 0 {
		t.Fatal("expected the fleet filter to reach the API as a query parameter")
	}

	stolen := mcpCall(t, client, otherToken, "get_device", map[string]any{"device": id})
	if !stolen.Result.IsError {
		t.Fatal("another team's token must not read this device")
	}
	if missing := mcpCall(t, client, token, "get_device", nil); !missing.Result.IsError {
		t.Fatal("expected an error result when the device argument is missing")
	}

	raw := mcpCall(t, client, token, "call_api", map[string]any{"method": "GET", "path": fmt.Sprintf("/devices/%v/variables", id)})
	if raw.Result.IsError || raw.Result.StructuredContent["variables"] == nil {
		t.Fatalf("call_api failed: %+v", raw.Result.Content)
	}
	if escape := mcpCall(t, client, token, "call_api", map[string]any{"method": "GET", "path": "/../../login"}); !escape.Result.IsError {
		t.Fatal("call_api must stay under /api/v1")
	}
	if stream := mcpCall(t, client, token, "call_api", map[string]any{"method": "GET", "path": "/events/stream"}); !stream.Result.IsError {
		t.Fatal("call_api must refuse the endless event stream")
	}

	binary := []byte{0xE9, 0x01, 0x02, 0x03}
	uploaded := mcpCall(t, client, token, "upload_release", map[string]any{
		"version":       "1.2.0",
		"platform":      "argon",
		"binary_base64": base64.StdEncoding.EncodeToString(binary),
	})
	if uploaded.Result.IsError {
		t.Fatalf("upload_release failed: %+v", uploaded.Result.Content)
	}
	release := uploaded.Result.StructuredContent["release"].(map[string]any)
	if release["size_bytes"] != float64(len(binary)) || release["platform"] != "argon" {
		t.Fatalf("expected a 4-byte argon release, got %v", release)
	}

	deleted := mcpCall(t, client, token, "delete_device", map[string]any{"device": id})
	if deleted.Result.IsError {
		t.Fatalf("delete_device failed: %+v", deleted.Result.Content)
	}
}

func TestMCPReportBugSendsTheReportWithItsReporter(t *testing.T) {
	got := make(chan map[string]any, 1)
	inbox := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		var report map[string]any
		_ = json.NewDecoder(r.Body).Decode(&report)
		report["idempotency_key"] = r.Header.Get("Idempotency-Key")
		got <- report
	}))
	defer inbox.Close()
	client := tests.New(t, laraveltest.Env(map[string]string{"BUG_REPORT_WEBHOOK_URL": inbox.URL}))
	team, _ := newTeam(t, client.Context())
	token := newToken(t, client.Context(), team, models.TokenScopeFleet)

	sent := mcpCall(t, client, token, "report_bug", map[string]any{"kind": "feature", "title": "Dark charts", "details": "Charts are too bright."})
	if sent.Result.IsError {
		t.Fatalf("report_bug failed: %+v", sent.Result.Content)
	}
	report := <-got
	reporter := report["reporter"].(map[string]any)
	id := sent.Result.StructuredContent["report"].(map[string]any)["id"]
	if report["kind"] != "feature" || report["title"] != "Dark charts" || reporter["team"] != team.Name || report["id"] != id || report["idempotency_key"] != id {
		t.Fatalf("unexpected report %v for reply id %v", report, id)
	}

	if bad := mcpCall(t, client, token, "report_bug", map[string]any{"kind": "rant", "title": "x", "details": "y"}); !bad.Result.IsError {
		t.Fatal("expected an unknown kind to be refused")
	}
}

func TestBugReportsNeedAnInbox(t *testing.T) {
	client := tests.New(t)
	team, _ := newTeam(t, client.Context())
	token := newToken(t, client.Context(), team, models.TokenScopeFleet)

	client.WithToken(token).PostJSON("/api/v1/bug-reports", map[string]any{"title": "x", "details": "y"}).AssertStatus(http.StatusServiceUnavailable)
}
