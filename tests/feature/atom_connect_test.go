package feature_test

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"net/http"
	"strings"
	"testing"
	"time"

	"github.com/coder/websocket"
	"github.com/coder/websocket/wsjson"
	"go.laravel.com/db"
	"go.laravel.com/model"

	"app/actions"
	"app/models"
)

func createDeviceForTest(t *testing.T, ctx context.Context, baseURL, adminToken, name string) deviceCreateResp {
	t.Helper()
	body, _ := json.Marshal(map[string]any{"name": name, "fleet": "mesh"})
	req, _ := http.NewRequestWithContext(ctx, http.MethodPost, baseURL+"/api/v1/devices", bytes.NewReader(body))
	req.Header.Set("Authorization", "Bearer "+adminToken)
	req.Header.Set("Content-Type", "application/json")
	resp, err := http.DefaultClient.Do(req)
	if err != nil {
		t.Fatal(err)
	}
	defer resp.Body.Close()
	var created deviceCreateResp
	if err := json.NewDecoder(resp.Body).Decode(&created); err != nil {
		t.Fatal(err)
	}

	return created
}

// A gateway (an Argon) relays a Thread node (a Xenon) that has no internet
// of its own: the node appears as its own online device, publishes as
// itself, and receives its function calls wrapped in node.frame.
func TestAtomConnectGatewayRelaysNodes(t *testing.T) {
	t.Setenv("STREAM_RECHECK_INTERVAL", "50ms")
	app, srv := startLiveTestServer(t)
	appCtx := app.Context(context.Background())
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()

	team, _ := newTeam(t, appCtx)
	adminToken := newToken(t, appCtx, team, models.TokenScopeAdmin)
	argon := createDeviceForTest(t, ctx, srv.URL, adminToken, "argon")
	xenon := createDeviceForTest(t, ctx, srv.URL, adminToken, "xenon")
	wsURL := "ws" + strings.TrimPrefix(srv.URL, "http") + "/api/v1/ws?token="

	obs, _, err := websocket.Dial(ctx, wsURL+adminToken, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer obs.CloseNow()
	readFrameOfType(t, ctx, obs, "connected")
	_ = wsjson.Write(ctx, obs, map[string]any{"type": "subscribe", "prefix": "soil"})

	gw, _, err := websocket.Dial(ctx, wsURL+argon.Token, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer gw.CloseNow()
	readFrameOfType(t, ctx, gw, "connected")
	readFrameOfType(t, ctx, obs, "presence") // argon online

	// A token that is not a device token cannot attach a node.
	_ = wsjson.Write(ctx, gw, map[string]any{"type": "node.attach", "node": "bad", "token": adminToken})
	if f := readFrameOfType(t, ctx, gw, "error"); f["node"] != "bad" || f["message"] != "node token is not a valid device token" {
		t.Fatalf("expected node error for admin token, got %+v", f)
	}

	// Nor can a non-device token that happens to name the device.
	_, fleetToken, err := actions.CreateToken(appCtx, team.ID, "fleet", models.TokenScopeFleet, &xenon.Device.ID, nil)
	if err != nil {
		t.Fatal(err)
	}
	_ = wsjson.Write(ctx, gw, map[string]any{"type": "node.attach", "node": "fleet", "token": fleetToken})
	if f := readFrameOfType(t, ctx, gw, "error"); f["node"] != "fleet" || f["message"] != "node token is not a valid device token" {
		t.Fatalf("expected node error for fleet token, got %+v", f)
	}

	// Nor can a device from another team.
	otherTeam, _ := newTeam(t, appCtx)
	stranger := createDeviceForTest(t, ctx, srv.URL, newToken(t, appCtx, otherTeam, models.TokenScopeAdmin), "stranger")
	_ = wsjson.Write(ctx, gw, map[string]any{"type": "node.attach", "node": "stranger", "token": stranger.Token})
	if f := readFrameOfType(t, ctx, gw, "error"); f["node"] != "stranger" || f["message"] != "node belongs to another team" {
		t.Fatalf("expected node error for another team's device, got %+v", f)
	}

	// Only a device's socket relays nodes.
	_ = wsjson.Write(ctx, obs, map[string]any{"type": "node.attach", "node": "x", "token": xenon.Token})
	if f := readFrameOfType(t, ctx, obs, "error"); f["message"] != "only a device can relay nodes" {
		t.Fatalf("expected a non-device socket to be refused, got %+v", f)
	}

	_ = wsjson.Write(ctx, gw, map[string]any{"type": "node.attach", "node": "f4ce36001122", "token": xenon.Token})
	attached := readFrameOfType(t, ctx, gw, "node.attached")
	if int64(attached["device_id"].(float64)) != xenon.Device.ID {
		t.Fatalf("attached the wrong device: %+v", attached)
	}
	if p := readFrameOfType(t, ctx, obs, "presence"); p["uid"] != xenon.Device.UID || p["online"] != true {
		t.Fatalf("expected xenon online, got %+v", p)
	}

	// The node publishes through the gateway and is the event's source.
	_ = wsjson.Write(ctx, gw, map[string]any{
		"type": "node.frame", "node": "f4ce36001122",
		"frame": map[string]any{"type": "device.hello", "firmware_version": "0.1.0", "functions": []string{"water"}},
	})
	_ = wsjson.Write(ctx, gw, map[string]any{
		"type": "node.frame", "node": "f4ce36001122",
		"frame": map[string]any{"type": "publish", "name": "soil/moisture", "data": "41"},
	})
	ev := readFrameOfType(t, ctx, obs, "event")["event"].(map[string]any)
	if ev["name"] != "soil/moisture" || ev["source_device_id"] != float64(xenon.Device.ID) {
		t.Fatalf("expected event from the xenon, got %+v", ev)
	}
	got, err := model.Find[models.Device](appCtx, xenon.Device.ID)
	if err != nil || got.FirmwareVersion != "0.1.0" {
		t.Fatalf("hello did not update the xenon: %+v %v", got, err)
	}

	// A function call to the node arrives on the gateway, wrapped.
	done := make(chan struct{})
	go func() {
		defer close(done)
		var f wsFrame
		var inner map[string]any
		for inner["type"] != "function.call" {
			f = readFrameOfType(t, ctx, gw, "node.frame")
			inner = f["frame"].(map[string]any)
		}
		if f["node"] != "f4ce36001122" || inner["name"] != "water" {
			t.Errorf("unexpected relayed frame: %+v", f)
			return
		}
		_ = wsjson.Write(ctx, gw, map[string]any{
			"type": "node.frame", "node": "f4ce36001122",
			"frame": map[string]any{"type": "function.result", "call_id": inner["call_id"], "return_value": 7},
		})
	}()
	body, _ := json.Marshal(map[string]any{"arg": "5s", "timeout_ms": 2000})
	req, _ := http.NewRequestWithContext(ctx, http.MethodPost, fmt.Sprintf("%s/api/v1/devices/%d/functions/water", srv.URL, xenon.Device.ID), bytes.NewReader(body))
	req.Header.Set("Authorization", "Bearer "+adminToken)
	req.Header.Set("Content-Type", "application/json")
	resp, err := http.DefaultClient.Do(req)
	if err != nil {
		t.Fatal(err)
	}
	var result map[string]any
	_ = json.NewDecoder(resp.Body).Decode(&result)
	resp.Body.Close()
	<-done
	if resp.StatusCode != http.StatusOK || result["return_value"] != float64(7) {
		t.Fatalf("function call through gateway failed: %d %+v", resp.StatusCode, result)
	}

	// A node that reconnects to the gateway attaches again and keeps its
	// session; another node id cannot claim the same device.
	_ = wsjson.Write(ctx, gw, map[string]any{"type": "node.attach", "node": "f4ce36001122", "token": xenon.Token})
	if again := readFrameOfType(t, ctx, gw, "node.attached"); again["client_id"] != attached["client_id"] {
		t.Fatalf("reattach replaced the session: %+v then %+v", attached, again)
	}
	if x, _ := model.Find[models.Device](appCtx, xenon.Device.ID); !x.Online {
		t.Fatal("xenon went offline on reattach")
	}
	_ = wsjson.Write(ctx, gw, map[string]any{"type": "node.attach", "node": "imposter", "token": xenon.Token})
	if f := readFrameOfType(t, ctx, gw, "error"); f["node"] != "imposter" || f["message"] != "device is already attached as node f4ce36001122" {
		t.Fatalf("expected the second node id to be refused, got %+v", f)
	}

	// Revoking a node's token drops that node alone.
	sensor := createDeviceForTest(t, ctx, srv.URL, adminToken, "sensor")
	_ = wsjson.Write(ctx, gw, map[string]any{"type": "node.attach", "node": "sensor", "token": sensor.Token})
	readFrameOfType(t, ctx, gw, "node.attached")
	if _, err := db.Table("api_tokens").WhereEq("device_id", sensor.Device.ID).Delete(appCtx); err != nil {
		t.Fatal(err)
	}
	if f := readFrameOfType(t, ctx, gw, "node.detached"); f["node"] != "sensor" {
		t.Fatalf("expected the revoked node to be detached, got %+v", f)
	}
	if s, _ := model.Find[models.Device](appCtx, sensor.Device.ID); s.Online {
		t.Fatal("revoked node is still online")
	}
	_ = wsjson.Write(ctx, gw, map[string]any{"type": "ping"})
	readFrameOfType(t, ctx, gw, "pong")
	if x, _ := model.Find[models.Device](appCtx, xenon.Device.ID); !x.Online {
		t.Fatal("revoking another node's token took the xenon offline")
	}

	// Moving a device that is attached as one node onto another node's id
	// is refused, and the node that has the id stays attached.
	pump := createDeviceForTest(t, ctx, srv.URL, adminToken, "pump")
	_ = wsjson.Write(ctx, gw, map[string]any{"type": "node.attach", "node": "pump", "token": pump.Token})
	readFrameOfType(t, ctx, gw, "node.attached")
	_ = wsjson.Write(ctx, gw, map[string]any{"type": "node.attach", "node": "f4ce36001122", "token": pump.Token})
	if f := readFrameOfType(t, ctx, gw, "error"); f["message"] != "device is already attached as node pump" {
		t.Fatalf("expected the move to be refused, got %+v", f)
	}
	_ = wsjson.Write(ctx, gw, map[string]any{"type": "node.frame", "node": "f4ce36001122", "frame": map[string]any{"type": "ping"}})
	for {
		f := readFrameOfType(t, ctx, gw, "node.frame")
		if f["node"] == "f4ce36001122" && f["frame"].(map[string]any)["type"] == "pong" {
			break
		}
	}

	// When the gateway drops, its nodes go offline with it.
	gw.Close(websocket.StatusNormalClosure, "bye")
	deadline := time.Now().Add(3 * time.Second)
	for {
		x, _ := model.Find[models.Device](appCtx, xenon.Device.ID)
		if !x.Online {
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("xenon still online after its gateway disconnected")
		}
		time.Sleep(20 * time.Millisecond)
	}
}

// A Thread node with no token yet provisions through its gateway with its
// fleet's provisioning key, then waits in quarantine like any new device.
func TestAtomConnectGatewayProvisionsNodes(t *testing.T) {
	app, srv := startLiveTestServer(t)
	appCtx := app.Context(context.Background())
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()

	post := func(token, path string, payload map[string]any) map[string]any {
		t.Helper()
		body, _ := json.Marshal(payload)
		req, _ := http.NewRequestWithContext(ctx, http.MethodPost, srv.URL+path, bytes.NewReader(body))
		req.Header.Set("Authorization", "Bearer "+token)
		req.Header.Set("Content-Type", "application/json")
		resp, err := http.DefaultClient.Do(req)
		if err != nil {
			t.Fatal(err)
		}
		defer resp.Body.Close()
		var out map[string]any
		_ = json.NewDecoder(resp.Body).Decode(&out)
		if resp.StatusCode != http.StatusCreated {
			t.Fatalf("POST %s: %d %+v", path, resp.StatusCode, out)
		}
		return out
	}
	provisionKey := func(team models.Team) string {
		admin := newToken(t, appCtx, team, models.TokenScopeAdmin)
		fleet := post(admin, "/api/v1/fleets", map[string]any{"name": "nodes"})["fleet"].(map[string]any)
		return post(admin, "/api/v1/tokens", map[string]any{"name": "key", "scope": "provision", "fleet_id": fleet["id"]})["plaintext"].(string)
	}

	team, _ := newTeam(t, appCtx)
	otherTeam, _ := newTeam(t, appCtx)
	key := provisionKey(team)
	otherKey := provisionKey(otherTeam)
	argon := createDeviceForTest(t, ctx, srv.URL, newToken(t, appCtx, team, models.TokenScopeAdmin), "argon")

	gw, _, err := websocket.Dial(ctx, "ws"+strings.TrimPrefix(srv.URL, "http")+"/api/v1/ws?token="+argon.Token, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer gw.CloseNow()
	readFrameOfType(t, ctx, gw, "connected")

	provision := func(node, key string) map[string]any {
		t.Helper()
		_ = wsjson.Write(ctx, gw, map[string]any{"type": "node.provision", "node": node, "token": key, "name": "xenon", "platform": "xenon", "firmware_version": "0.3.0"})
		for {
			var f map[string]any
			if err := wsjson.Read(ctx, gw, &f); err != nil {
				t.Fatal(err)
			}
			if f["node"] == node {
				return f
			}
		}
	}

	if f := provision("4ebef8911f7c369e", argon.Token); f["message"] != "not a valid provisioning key" {
		t.Fatalf("a device token provisioned: %+v", f)
	}
	if f := provision("4ebef8911f7c369e", otherKey); f["message"] != "provisioning key belongs to another team" {
		t.Fatalf("another team's key provisioned: %+v", f)
	}
	f := provision("4ebef8911f7c369e", key)
	token, _ := f["token"].(string)
	if f["type"] != "node.provisioned" || token == "" || f["approval"] != models.ApprovalQuarantined {
		t.Fatalf("expected a quarantined node with a token, got %+v", f)
	}
	if f := provision("aabbccddeeff0011", key); f["message"] != "too many provisioning requests; try again shortly" {
		t.Fatalf("expected the second request to be throttled, got %+v", f)
	}
	device, err := model.Query[models.Device]().WhereEq("hardware_id", "4ebef8911f7c369e").First(appCtx)
	if err != nil || device.TeamID != team.ID || device.Fleet != "nodes" || device.Platform != "xenon" {
		t.Fatalf("provisioned device: %+v, %v", device, err)
	}

	// Its token works once the device is approved, not before.
	_ = wsjson.Write(ctx, gw, map[string]any{"type": "node.attach", "node": "4ebef8911f7c369e", "token": token})
	if f := readFrameOfType(t, ctx, gw, "error"); !strings.HasPrefix(f["message"].(string), "device is not approved") {
		t.Fatalf("a quarantined node attached: %+v", f)
	}
}
