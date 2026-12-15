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
	"go.laravel.com/laraveltest"
	"go.laravel.com/model"

	"app/actions"
	"app/models"
	"app/tests"
)

// apiClient sends JSON with a bearer token to a live test server and returns the status.
func apiClient(ctx context.Context, baseURL, token string) func(method, path string, payload any) int {
	return func(method, path string, payload any) int {
		body, _ := json.Marshal(payload)
		req, _ := http.NewRequestWithContext(ctx, method, baseURL+path, bytes.NewReader(body))
		req.Header.Set("Authorization", "Bearer "+token)
		req.Header.Set("Content-Type", "application/json")
		req.Header.Set("Accept", "application/json")
		resp, err := http.DefaultClient.Do(req)
		if err != nil {
			return 0
		}
		resp.Body.Close()
		return resp.StatusCode
	}
}

type claimResp struct {
	Claim struct {
		Status   string `json:"status"`
		Code     string `json:"code"`
		Secret   string `json:"secret"`
		Token    string `json:"token"`
		DeviceID int64  `json:"device_id"`
	} `json:"claim"`
	ClaimURL string `json:"claim_url"`
}

// A board with no token shows a code; whoever enters it gets the board, and
// the board gets its token on its next poll, once.
func TestBoardsAreClaimedWithTheCodeTheyShow(t *testing.T) {
	client := tests.New(t)
	ctx := client.Context()
	team, _ := newTeam(t, ctx)
	otherTeam, _ := newTeam(t, ctx)
	admin := client.WithToken(newToken(t, ctx, team, models.TokenScopeAdmin))
	otherAdmin := client.WithToken(newToken(t, ctx, otherTeam, models.TokenScopeAdmin))
	board := client.WithIP("203.0.113.7")

	poll := func(secret, hardwareID string) claimResp {
		t.Helper()
		return board.PostJSON("/api/v1/claims", map[string]any{
			"secret": secret, "hardware_id": hardwareID, "name": "lamp", "platform": "esp32", "firmware_version": "1.2.0",
		}).AssertOK().JSON[claimResp]()
	}

	first := poll("", "aa:bb:cc")
	if first.Claim.Status != "pending" || len(first.Claim.Code) != 9 || first.Claim.Secret == "" ||
		!strings.HasSuffix(first.ClaimURL, "/devices/new?code="+first.Claim.Code) {
		t.Fatalf("expected a pending claim with a code and its page, got %+v", first)
	}
	if again := poll(first.Claim.Secret, "aa:bb:cc"); again.Claim.Code != first.Claim.Code {
		t.Fatalf("polling again changed the code from %s to %s", first.Claim.Code, again.Claim.Code)
	}
	// The secret only works for the board it was given to.
	if other := poll(first.Claim.Secret, "dd:ee:ff"); other.Claim.Code == first.Claim.Code {
		t.Fatal("another board polled with the secret and got its code")
	}

	admin.PostJSON("/api/v1/claim-acceptances", map[string]any{"code": "BCDF-GHJK"}).AssertNotFound()
	type accepted struct {
		Device models.Device `json:"device"`
	}
	device := admin.PostJSON("/api/v1/claim-acceptances", map[string]any{
		"code": strings.ToLower(first.Claim.Code), "name": "desk lamp", "fleet": "lab",
	}).AssertCreated().JSON[accepted]().Device
	if device.Name != "desk lamp" || device.Fleet != "lab" || device.Platform != "esp32" ||
		device.FirmwareVersion != "1.2.0" || device.Approval != models.ApprovalApproved || *device.HardwareID != "aa:bb:cc" {
		t.Fatalf("claimed device: %+v", device)
	}
	otherAdmin.PostJSON("/api/v1/claim-acceptances", map[string]any{"code": first.Claim.Code}).AssertNotFound()

	claimed := poll(first.Claim.Secret, "aa:bb:cc")
	if claimed.Claim.Status != "claimed" || claimed.Claim.Token == "" || claimed.Claim.DeviceID != device.ID || claimed.Claim.Code != "" {
		t.Fatalf("expected the board's token, got %+v", claimed)
	}
	client.WithToken(claimed.Claim.Token).Get("/api/v1/events").AssertOK()

	// The token is handed out once: the spent secret starts a new claim.
	if spent := poll(first.Claim.Secret, "aa:bb:cc"); spent.Claim.Status != "pending" || spent.Claim.Token != "" {
		t.Fatalf("a spent claim answered again: %+v", spent)
	}

	// Claiming a board the team has again keeps its record and replaces its token.
	reclaim := poll("", "aa:bb:cc")
	admin.PostJSON("/api/v1/claim-acceptances", map[string]any{"code": reclaim.Claim.Code}).AssertCreated()
	again := poll(reclaim.Claim.Secret, "aa:bb:cc")
	if again.Claim.DeviceID != device.ID {
		t.Fatalf("expected device %d again, got %d", device.ID, again.Claim.DeviceID)
	}
	client.WithToken(claimed.Claim.Token).Get("/api/v1/events").AssertUnauthorized()
	client.WithToken(again.Claim.Token).Get("/api/v1/events").AssertOK()

	// A token for another fleet can't take the board, and nobody can take a denied one.
	other, err := actions.EnsureFleet(ctx, team.ID, "other")
	if err != nil {
		t.Fatal(err)
	}
	_, fleetToken, err := actions.IssueToken(ctx, models.APIToken{TeamID: team.ID, Name: "other", Scope: models.TokenScopeFleet, FleetID: &other.ID})
	if err != nil {
		t.Fatal(err)
	}
	stolen := poll("", "aa:bb:cc")
	client.WithToken(fleetToken).PostJSON("/api/v1/claim-acceptances", map[string]any{"code": stolen.Claim.Code, "fleet": "other"}).
		AssertStatus(http.StatusConflict)
	if _, err := db.Table("devices").WhereEq("id", device.ID).Update(ctx, db.Values{"approval": models.ApprovalDenied}); err != nil {
		t.Fatal(err)
	}
	admin.PostJSON("/api/v1/claim-acceptances", map[string]any{"code": stolen.Claim.Code}).AssertForbidden()
	client.WithToken(again.Claim.Token).Get("/api/v1/events").AssertForbidden()
}

// The nearby list shows boards waiting on the caller's network, or on the
// network one of the team's online devices connects from.
func TestNearbyClaimsAreTheBoardsOnTheCallersNetwork(t *testing.T) {
	client := tests.New(t)
	ctx := client.Context()
	team, _ := newTeam(t, ctx)
	otherTeam, _ := newTeam(t, ctx)
	home := "203.0.113.7"
	board := client.WithIP(home)
	waiting := board.PostJSON("/api/v1/claims", map[string]any{"hardware_id": "aa:bb:cc", "platform": "argon"}).
		AssertOK().JSON[claimResp]()

	type nearby struct {
		Claims []models.DeviceClaim `json:"claims"`
	}
	list := func(c *laraveltest.Client) []models.DeviceClaim {
		t.Helper()
		return c.Get("/api/v1/claims").AssertOK().JSON[nearby]().Claims
	}

	atHome := list(client.WithIP(home).WithToken(newToken(t, ctx, team, models.TokenScopeAdmin)))
	if len(atHome) != 1 || atHome[0].Code != waiting.Claim.Code || atHome[0].HardwareID != "aa:bb:cc" {
		t.Fatalf("expected the waiting board from the same network, got %+v", atHome)
	}

	away := client.WithIP("198.51.100.9").WithToken(newToken(t, ctx, otherTeam, models.TokenScopeAdmin))
	if got := list(away); len(got) != 0 {
		t.Fatalf("another network saw %d boards", len(got))
	}

	// Once one of the team's devices is online from that network, the team sees it from anywhere.
	device := models.Device{TeamID: otherTeam.ID, UID: "dev_near", Name: "argon", Online: true, LastIP: home}
	if err := model.Create(ctx, &device); err != nil {
		t.Fatal(err)
	}
	if got := list(away); len(got) != 1 {
		t.Fatalf("expected the board near the team's online device, got %d", len(got))
	}

	// While that device adopts, boards claiming from its network join its fleet
	// on their next poll, unless another team's board adopts there too.
	poll := func(secret, hardwareID string) claimResp {
		t.Helper()
		return board.PostJSON("/api/v1/claims", map[string]any{"secret": secret, "hardware_id": hardwareID}).
			AssertOK().JSON[claimResp]()
	}
	until := time.Now().Add(time.Minute)
	if err := model.Update(ctx, &device, db.Values{"adopting_until": until, "fleet": "porch"}); err != nil {
		t.Fatal(err)
	}
	stranger := models.Device{TeamID: team.ID, UID: "dev_stranger", Name: "esp", Online: true, LastIP: home, AdoptingUntil: &until}
	if err := model.Create(ctx, &stranger); err != nil {
		t.Fatal(err)
	}
	if contested := poll(waiting.Claim.Secret, "aa:bb:cc"); contested.Claim.Status != "pending" {
		t.Fatalf("two teams adopt on this network, yet one got the board: %+v", contested)
	}
	if err := model.Update(ctx, &stranger, db.Values{"adopting_until": nil}); err != nil {
		t.Fatal(err)
	}
	adopted := poll(waiting.Claim.Secret, "aa:bb:cc")
	if adopted.Claim.Status != "claimed" || adopted.Claim.Token == "" {
		t.Fatalf("expected the adopting device to claim the board, got %+v", adopted)
	}
	joined, err := model.Query[models.Device]().Find(ctx, adopted.Claim.DeviceID)
	if err != nil || joined.TeamID != otherTeam.ID || joined.Fleet != "porch" {
		t.Fatalf("expected the board in the adopter's team and fleet, got %+v (%v)", joined, err)
	}
	// An adopter never hands a board the team already has a new token.
	if known := poll("", "aa:bb:cc"); known.Claim.Status != "pending" {
		t.Fatalf("an adopter re-keyed a known board: %+v", known)
	}
	if elsewhere := client.WithIP("198.51.100.20").PostJSON("/api/v1/claims", map[string]any{"hardware_id": "11:22:33"}).
		AssertOK().JSON[claimResp](); elsewhere.Claim.Status != "pending" {
		t.Fatalf("a board on another network was adopted: %+v", elsewhere)
	}
}

// A gateway that is adopting claims the Thread boards it relays into its own
// fleet without anyone entering a code; another team can't take them.
func TestGatewaysAdoptTheBoardsTheyRelay(t *testing.T) {
	app, srv := startLiveTestServer(t)
	appCtx := app.Context(context.Background())
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()

	team, _ := newTeam(t, appCtx)
	otherTeam, _ := newTeam(t, appCtx)
	adminToken := newToken(t, appCtx, team, models.TokenScopeAdmin)
	argon := createDeviceForTest(t, ctx, srv.URL, adminToken, "argon")

	gw, _, err := websocket.Dial(ctx, "ws"+strings.TrimPrefix(srv.URL, "http")+"/api/v1/ws?token="+argon.Token, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer gw.CloseNow()
	readFrameOfType(t, ctx, gw, "connected")

	claim := func(secret string) map[string]any {
		t.Helper()
		_ = wsjson.Write(ctx, gw, map[string]any{"type": "node.claim", "node": "4ebef8911f7c369e", "secret": secret, "name": "xenon", "platform": "xenon"})
		for {
			var f map[string]any
			if err := wsjson.Read(ctx, gw, &f); err != nil {
				t.Fatal(err)
			}
			if f["node"] == "4ebef8911f7c369e" {
				return f
			}
		}
	}

	pending := claim("")
	code, _ := pending["code"].(string)
	secret, _ := pending["secret"].(string)
	if pending["status"] != "pending" || code == "" || secret == "" {
		t.Fatalf("expected a pending claim, got %+v", pending)
	}
	otherClient := apiClient(ctx, srv.URL, newToken(t, appCtx, otherTeam, models.TokenScopeAdmin))
	if status := otherClient(http.MethodPost, "/api/v1/claim-acceptances", map[string]any{"code": code}); status != http.StatusConflict {
		t.Fatalf("another team accepted a board on this team's gateway: %d", status)
	}

	admin := apiClient(ctx, srv.URL, adminToken)
	if status := admin(http.MethodPut, fmt.Sprintf("/api/v1/devices/%d/adoption", argon.Device.ID), nil); status != http.StatusOK {
		t.Fatalf("start adoption: %d", status)
	}
	if f := readFrameOfType(t, ctx, gw, "device.command"); f["command"] != "adopt" {
		t.Fatalf("expected the gateway to be told to adopt, got %+v", f)
	}

	time.Sleep(time.Second) // the gateway relays one claim a second
	adopted := claim(secret)
	token, _ := adopted["token"].(string)
	if adopted["status"] != "claimed" || token == "" {
		t.Fatalf("expected the adopting gateway to claim the node, got %+v", adopted)
	}
	device, err := model.Query[models.Device]().WhereEq("hardware_id", "4ebef8911f7c369e").First(appCtx)
	if err != nil || device.TeamID != team.ID || device.Fleet != argon.Device.Fleet || device.Platform != "xenon" {
		t.Fatalf("adopted device: %+v, %v", device, err)
	}

	_ = wsjson.Write(ctx, gw, map[string]any{"type": "node.attach", "node": "4ebef8911f7c369e", "token": token})
	readFrameOfType(t, ctx, gw, "node.attached")

	// Past its window the gateway stops adopting.
	if _, err := db.Table("devices").WhereEq("id", argon.Device.ID).Update(appCtx, db.Values{"adopting_until": time.Now().Add(-time.Minute)}); err != nil {
		t.Fatal(err)
	}
	time.Sleep(time.Second)
	_ = wsjson.Write(ctx, gw, map[string]any{"type": "node.claim", "node": "aabbccddeeff0011"})
	if f := readFrameOfType(t, ctx, gw, "node.claim"); f["status"] != "pending" {
		t.Fatalf("expected a pending claim after the window, got %+v", f)
	}
}
