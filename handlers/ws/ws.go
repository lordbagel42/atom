package ws

import (
	"context"
	"encoding/json"
	"errors"
	"log/slog"
	"maps"
	"net/http"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"github.com/coder/websocket"
	"github.com/coder/websocket/wsjson"
	"go.laravel.com/date"
	"go.laravel.com/db"
	"go.laravel.com/model"
	"go.laravel.com/tracing"
	"go.opentelemetry.io/otel/trace"

	"app/actions"
	"app/eventbus"
	"app/middleware"
	"app/models"
	"app/services"
	"app/telemetry"
)

type clientFrame struct {
	Type            string                   `json:"type"`
	Prefix          string                   `json:"prefix,omitempty"`
	Fleet           string                   `json:"fleet,omitempty"`
	Name            string                   `json:"name,omitempty"`
	Data            json.RawMessage          `json:"data,omitempty"`
	ContentType     string                   `json:"content_type,omitempty"`
	TTL             int                      `json:"ttl,omitempty"`
	AckID           string                   `json:"ack_id,omitempty"`
	Private         bool                     `json:"private,omitempty"`
	Variables       map[string]any           `json:"variables,omitempty"`
	VariableTypes   map[string]string        `json:"variable_types,omitempty"`
	Functions       []string                 `json:"functions,omitempty"`
	Components      []models.DeviceComponent `json:"components,omitempty"`
	FirmwareVersion string                   `json:"firmware_version,omitempty"`
	System          map[string]any           `json:"system,omitempty"`
	Info            map[string]any           `json:"info,omitempty"`
	ResetReason     string                   `json:"reset_reason,omitempty"`
	ResetReasonData json.RawMessage          `json:"reset_reason_data,omitempty"`
	SafeMode        bool                     `json:"safe_mode,omitempty"`
	Key             string                   `json:"key,omitempty"`
	Value           any                      `json:"value,omitempty"`
	CallID          string                   `json:"call_id,omitempty"`
	CommandID       string                   `json:"command_id,omitempty"`
	RequestID       string                   `json:"request_id,omitempty"`
	ReturnValue     any                      `json:"return_value,omitempty"`
	Error           string                   `json:"error,omitempty"`
	DeploymentID    int64                    `json:"deployment_id,omitempty"`
	Status          string                   `json:"status,omitempty"`
	Progress        int                      `json:"progress,omitempty"`
	Offset          int64                    `json:"offset,omitempty"`
	Length          int                      `json:"length,omitempty"`
	Vitals          map[string]any           `json:"vitals,omitempty"`
	Reason          string                   `json:"reason,omitempty"`
	SleepSeconds    int                      `json:"sleep_seconds,omitempty"`
	SetMode         string                   `json:"set_mode,omitempty"`
	Operation       string                   `json:"operation,omitempty"`
	Args            map[string]any           `json:"args,omitempty"`
	MaxBytes        int                      `json:"max_bytes,omitempty"`

	// telemetry frames
	Now     int64                    `json:"now,omitempty"`
	Spans   []telemetry.DeviceSpan   `json:"spans,omitempty"`
	Logs    []telemetry.DeviceLog    `json:"logs,omitempty"`
	Records []telemetry.DeviceRecord `json:"records,omitempty"`
	Dropped telemetry.Dropped        `json:"dropped"`

	// ui.* frames from a device's screens
	Display    json.RawMessage `json:"display,omitempty"`
	Spec       json.RawMessage `json:"spec,omitempty"`
	Revision   int             `json:"revision,omitempty"`
	Element    string          `json:"element,omitempty"`
	Event      string          `json:"event,omitempty"`
	Region     string          `json:"region,omitempty"`
	Path       string          `json:"path,omitempty"`
	Width      int             `json:"width,omitempty"`
	Height     int             `json:"height,omitempty"`
	Format     string          `json:"format,omitempty"`
	Fit        string          `json:"fit,omitempty"`
	Background string          `json:"background,omitempty"`

	// Atom Connect: a gateway relays devices that have no network of their own.
	Node     string          `json:"node,omitempty"`
	Token    string          `json:"token,omitempty"`
	Frame    json.RawMessage `json:"frame,omitempty"`
	Platform string          `json:"platform,omitempty"`
	Secret   string          `json:"secret,omitempty"`
}

// deviceKeepalive is how often devices should send a ping frame, told to each
// device in its connected frame. The server pings quiet sockets itself, so a
// device that pings less often (Particle.keepAlive) stays connected.
const deviceKeepalive = 25 * time.Second

// connection is one socket's state. Frames are handled one at a time on the
// read loop, so its fields need no locking.
type connection struct {
	bus    *eventbus.Hub
	sub    *eventbus.Subscriber
	caller middleware.Caller
	device *models.Device
	send   func(any)

	connectedAt time.Time
	published   int
	limiter     publishLimiter
	// invoking holds a slot for each connector call in flight.
	invoking chan struct{}
	// goodbye is the reason the device gave in device.goodbye, if it said one.
	goodbye atomic.Value
}

// maxInvocationsPerConnection bounds the connector calls one socket (or one
// relayed node) can have waiting on providers at once.
const maxInvocationsPerConnection = 4

func Handler() http.Handler {
	return http.HandlerFunc(serveWS)
}

func serveWS(w http.ResponseWriter, r *http.Request) {
	ctx := r.Context()
	caller := middleware.CallerFrom(ctx)

	// A browser sends its session cookie to any origin's socket, so only token callers skip the origin check...
	conn, err := websocket.Accept(w, r, &websocket.AcceptOptions{
		InsecureSkipVerify: caller.Token != nil,
	})
	if err != nil {
		return
	}
	defer conn.CloseNow()
	// Room for a full 16 KB event or ledger after JSON escaping.
	conn.SetReadLimit(64 << 10)

	var device *models.Device
	var deviceID *int64
	var deviceUID string
	if caller.Token != nil && caller.Token.DeviceID != nil {
		d, err := middleware.Scoped[models.Device](ctx).Find(ctx, *caller.Token.DeviceID)
		if err != nil {
			_ = wsjson.Write(ctx, conn, map[string]any{
				"type":    "error",
				"message": "device not found",
			})
			return
		}
		device = &d
		deviceID = &d.ID
		deviceUID = d.UID
	}

	bus := services.From(ctx).Bus
	sub := bus.Register(caller.Team.ID, caller.Fleet, deviceID, deviceUID)
	appCtx := context.WithoutCancel(ctx)

	if device != nil {
		markDeviceOnline(appCtx, bus, device, true, "", caller.IP)
	}

	writeCh := make(chan any, 32)
	c := &connection{
		bus:    bus,
		sub:    sub,
		caller: caller,
		device: device,
		send: func(frame any) {
			select {
			case writeCh <- frame:
			default:
			}
		},
		connectedAt: date.Now(ctx),
		limiter:     newPublishLimiter(date.Now(ctx)),
		invoking:    make(chan struct{}, maxInvocationsPerConnection),
	}
	defer func() {
		wentOffline := bus.Unregister(sub)
		if wentOffline && device != nil {
			markDeviceOnline(appCtx, bus, device, false, c.goodbyeReason(), "")
		}
	}()

	connected := map[string]any{
		"type":           "connected",
		"client_id":      sub.ID,
		"server_time_ms": date.Now(ctx).UnixMilli(),
		"keepalive_s":    int(deviceKeepalive / time.Second),
		"limits":         actions.Limits(),
	}
	if device != nil {
		connected["device_id"] = device.ID
	}
	c.send(connected)

	connCtx, cancel := context.WithCancel(ctx)
	defer cancel()

	write := func(payload any) bool {
		wCtx, wCancel := context.WithTimeout(connCtx, 10*time.Second)
		defer wCancel()

		return wsjson.Write(wCtx, conn, payload) == nil
	}
	go func() {
		writeLoop(connCtx, sub, caller, writeCh, write)
		cancel()
	}()

	gw := &gateway{caller: caller, nodes: map[string]*node{}, closeConn: cancel}
	defer gw.detachAll(appCtx, bus)

	var lastFrame atomic.Int64
	lastFrame.Store(time.Now().UnixNano())
	go keepAlive(connCtx, conn, device, &lastFrame, cancel)

	for {
		_, data, err := conn.Read(connCtx)
		if err != nil {
			return
		}
		lastFrame.Store(time.Now().UnixNano())
		// One frame the server cannot read is the device's bug, not a reason
		// to drop its connection and everything queued behind it.
		var frame clientFrame
		if err := json.Unmarshal(data, &frame); err != nil {
			slog.WarnContext(appCtx, "dropped a WebSocket frame that does not parse",
				"device.uid", deviceUID, "error", err, "frame.start", string(data[:min(len(data), 200)]))
			c.send(errorFrame("invalid frame: " + err.Error()))
			continue
		}

		switch frame.Type {
		case "node.attach", "node.detach", "node.frame", "node.provision", "node.claim":
			gw.handle(connCtx, appCtx, bus, frame, c.send, write)
		default:
			traceFrame(appCtx, sub, device, frame, func(ctx context.Context) {
				c.handle(ctx, frame)
			})
		}
	}
}

// writeLoop sends what the bus delivers to sub, and anything queued on
// writeCh, until ctx ends or the caller loses access (it returns false), or
// a write fails (it returns true).
func writeLoop(
	ctx context.Context,
	sub *eventbus.Subscriber,
	caller middleware.Caller,
	writeCh <-chan any,
	writeFrame func(any) bool,
) (writeFailed bool) {
	recheck := time.NewTicker(services.From(ctx).StreamRecheck)
	defer recheck.Stop()

	for {
		select {
		case <-ctx.Done():
			return false
		case <-recheck.C:
			if !caller.StillAuthorized(ctx) {
				return false
			}
		case <-sub.Disconnect:
			return false
		case frame := <-writeCh:
			if !writeFrame(frame) {
				return true
			}
		case ev := <-sub.Events:
			if !writeFrame(map[string]any{
				"type":  "event",
				"event": ev,
			}) {
				return true
			}
		case p := <-sub.Presence:
			if !writeFrame(map[string]any{
				"type":      "presence",
				"device_id": p.DeviceID,
				"uid":       p.UID,
				"online":    p.Online,
			}) {
				return true
			}
		case call := <-sub.Functions:
			if !writeFrame(map[string]any{
				"type":        "function.call",
				"call_id":     call.CallID,
				"name":        call.Name,
				"arg":         call.Arg,
				"traceparent": call.Traceparent,
			}) {
				return true
			}
		case upd := <-sub.OTAUpdates:
			if upd.Apply {
				if !writeFrame(map[string]any{"type": "ota.apply", "deployment_id": upd.DeploymentID}) {
					return
				}
				continue
			}
			if !writeFrame(map[string]any{
				"type":          "ota.update",
				"deployment_id": upd.DeploymentID,
				"version":       upd.Version,
				"url":           upd.URL,
				"sha256":        upd.SHA256,
				"size_bytes":    upd.SizeBytes,
				"force":         upd.Force,
				"traceparent":   upd.Traceparent,
			}) {
				return true
			}
		case <-sub.InfoRequests:
			if !writeFrame(map[string]any{"type": "device.info.request"}) {
				return true
			}
		case info := <-sub.Info:
			if !writeFrame(map[string]any{
				"type":       "device.info",
				"device_id":  info.DeviceID,
				"info":       info.Info,
				"updated_at": info.UpdatedAt,
			}) {
				return true
			}
		case frame := <-sub.Frames:
			if !writeFrame(frame) {
				return true
			}
		case update := <-sub.Updates:
			frame := map[string]any{"type": "device.update", "device_id": update.DeviceID}
			if update.Variables != nil {
				frame["variables"] = update.Variables
			}
			if update.Functions != nil {
				frame["functions"] = update.Functions
			}
			if update.Components != nil {
				frame["components"] = update.Components
			}
			if update.Screen != nil {
				frame["screen"] = update.Screen
			}
			if !writeFrame(frame) {
				return
			}
		case st := <-sub.OTAStatus:
			if !writeFrame(map[string]any{
				"type":          "ota.status",
				"deployment_id": st.DeploymentID,
				"device_id":     st.DeviceID,
				"release_id":    st.ReleaseID,
				"status":        st.Status,
				"progress":      st.Progress,
				"error":         st.Error,
			}) {
				return true
			}
		}
	}
}

// gateway tracks the devices one socket relays (Atom Connect). Each node
// attaches with its own device token, from the gateway's team, and acts as
// that device: it is online as itself and its frames go through the same
// handling as a device's own socket, wrapped as
// {"type":"node.frame","node":id,"frame":{...}}.
type gateway struct {
	caller    middleware.Caller
	closeConn context.CancelFunc

	mu            sync.Mutex
	nodes         map[string]*node
	lastProvision time.Time
	lastClaim     time.Time
}

type node struct {
	caller middleware.Caller
	device *models.Device
	sub    *eventbus.Subscriber
	send   func(any)
	conn   *connection
	cancel context.CancelFunc

	// mu keeps a frame from marking the device online after detach has
	// marked it offline: a revocation detaches from another goroutine.
	mu   sync.Mutex
	gone bool
}

// maxNodesPerGateway bounds what one socket can attach; a Thread network
// this large would already be split across several gateways.
const maxNodesPerGateway = 64

func (g *gateway) handle(connCtx, appCtx context.Context, bus *eventbus.Hub, frame clientFrame, send func(any), write func(any) bool) {
	if g.caller.Token == nil || g.caller.Token.DeviceID == nil {
		send(errorFrame("only a device can relay nodes"))
		return
	}
	if frame.Node == "" {
		send(errorFrame("node is required"))
		return
	}

	switch frame.Type {
	case "node.attach":
		g.attach(connCtx, appCtx, bus, frame, send, write)

	case "node.detach":
		g.detach(appCtx, bus, frame.Node, nil)

	case "node.provision":
		g.provision(connCtx, frame, send)

	case "node.claim":
		g.claim(connCtx, frame, send)

	case "node.frame":
		g.mu.Lock()
		n, ok := g.nodes[frame.Node]
		g.mu.Unlock()
		if !ok {
			send(nodeError(frame.Node, "node is not attached"))
			return
		}
		var inner clientFrame
		if err := json.Unmarshal(frame.Frame, &inner); err != nil || inner.Type == "" {
			n.send(errorFrame("invalid frame"))
			return
		}
		if strings.HasPrefix(inner.Type, "node.") {
			n.send(errorFrame("nodes cannot attach nodes"))
			return
		}
		n.mu.Lock()
		defer n.mu.Unlock()
		if n.gone {
			send(nodeError(frame.Node, "node is not attached"))
			return
		}
		traceFrame(appCtx, n.sub, n.device, inner, func(ctx context.Context) {
			n.conn.handle(ctx, inner)
		})
	}
}

// provision registers a node that has no token yet with its fleet's
// provisioning key, as POST /api/v1/provisions does for a device with its own
// network. The node's id is its hardware id.
func (g *gateway) provision(ctx context.Context, frame clientFrame, send func(any)) {
	id := frame.Node
	caller, err := middleware.TokenCaller(ctx, frame.Token)
	if err != nil || caller.Token.Scope != models.TokenScopeProvision || caller.Token.FleetID == nil {
		send(nodeError(id, "not a valid provisioning key"))
		return
	}
	// The node attaches through this gateway, which only relays its own team's devices.
	if caller.Team.ID != g.caller.Team.ID {
		send(nodeError(id, "provisioning key belongs to another team"))
		return
	}
	g.mu.Lock()
	tooSoon := time.Since(g.lastProvision) < 2*time.Second
	if !tooSoon {
		g.lastProvision = time.Now()
	}
	g.mu.Unlock()
	if tooSoon {
		send(nodeError(id, "too many provisioning requests; try again shortly"))
		return
	}
	if len(id) > 64 || len(frame.Name) > 120 || len(frame.Platform) > 80 || len(frame.FirmwareVersion) > 64 {
		send(nodeError(id, "provisioning fields are too long"))
		return
	}
	fleet, err := model.Query[models.Fleet]().WhereEq("team_id", caller.Team.ID).Find(ctx, *caller.Token.FleetID)
	if err != nil {
		send(nodeError(id, "fleet not found"))
		return
	}
	device, token, err := actions.ProvisionDevice(ctx, fleet, actions.ProvisionInput{
		HardwareID:      id,
		Name:            frame.Name,
		Platform:        frame.Platform,
		FirmwareVersion: frame.FirmwareVersion,
	})
	if errors.Is(err, actions.ErrDeviceDenied) || errors.Is(err, actions.ErrDeviceOtherFleet) {
		send(nodeError(id, err.Error()))
		return
	}
	if err != nil {
		send(nodeError(id, "provisioning failed"))
		return
	}
	send(map[string]any{
		"type":      "node.provisioned",
		"node":      id,
		"token":     token,
		"device_id": device.ID,
		"approval":  device.Approval,
	})
}

// claim relays the poll of a node that has no token and no provisioning
// key, as POST /api/v1/claims does for a board with its own network. While
// the gateway is adopting, the node joins the gateway's fleet straight away.
func (g *gateway) claim(ctx context.Context, frame clientFrame, send func(any)) {
	id := frame.Node
	g.mu.Lock()
	tooSoon := time.Since(g.lastClaim) < time.Second
	if !tooSoon {
		g.lastClaim = time.Now()
	}
	g.mu.Unlock()
	if tooSoon {
		send(nodeError(id, "too many claim requests; try again shortly"))
		return
	}
	if len(id) > 64 || len(frame.Secret) > 128 || len(frame.Name) > 120 || len(frame.Platform) > 80 || len(frame.FirmwareVersion) > 64 {
		send(nodeError(id, "claim fields are too long"))
		return
	}
	// Read fresh: someone may have started adoption since the gateway connected.
	gateway, err := model.Query[models.Device]().
		WhereEq("team_id", g.caller.Team.ID).
		Find(ctx, *g.caller.Token.DeviceID)
	if err != nil {
		send(nodeError(id, "gateway not found"))
		return
	}
	result, err := actions.PollClaim(ctx, actions.ClaimRequest{
		Secret:          frame.Secret,
		HardwareID:      id,
		Name:            frame.Name,
		Platform:        frame.Platform,
		FirmwareVersion: frame.FirmwareVersion,
		RemoteIP:        g.caller.IP,
		Gateway:         &gateway,
		GatewayFleetID:  g.caller.Token.FleetID,
	})
	if err != nil {
		send(nodeError(id, "claim failed: "+err.Error()))
		return
	}
	reply := map[string]any{"type": "node.claim", "node": id, "status": result.Status}
	if result.Status == actions.ClaimStatusClaimed {
		reply["token"] = result.Token
		reply["device_id"] = result.DeviceID
	} else {
		reply["code"] = result.Code
		reply["secret"] = result.Secret
	}
	send(reply)
}

func (g *gateway) attach(connCtx, appCtx context.Context, bus *eventbus.Hub, frame clientFrame, send func(any), write func(any) bool) {
	id := frame.Node
	caller, err := middleware.TokenCaller(connCtx, frame.Token)
	if errors.Is(err, middleware.ErrNotApproved) {
		send(nodeError(id, err.Error()))
		return
	}
	if err != nil || caller.Token.Scope != models.TokenScopeDevice || caller.Token.DeviceID == nil {
		send(nodeError(id, "node token is not a valid device token"))
		return
	}
	if caller.Team.ID != g.caller.Team.ID {
		send(nodeError(id, "node belongs to another team"))
		return
	}
	device, err := model.Query[models.Device]().
		WhereEq("team_id", caller.Team.ID).
		WhereEq("id", *caller.Token.DeviceID).
		First(connCtx)
	if err != nil {
		send(nodeError(id, "device not found"))
		return
	}

	g.mu.Lock()
	existing, ok := g.nodes[id]
	var claimedBy string
	for other, n := range g.nodes {
		if other != id && n.device.ID == device.ID {
			claimedBy = other
		}
	}
	full := len(g.nodes) >= maxNodesPerGateway && !ok
	g.mu.Unlock()

	if ok && existing.device.ID == device.ID {
		// A node that reconnects to the gateway (after a reset, say)
		// attaches again; keep its session so it never flaps offline.
		if !write(attachedFrame(id, existing)) {
			g.closeConn()
		}
		return
	}
	if claimedBy != "" {
		send(nodeError(id, "device is already attached as node "+claimedBy))
		return
	}
	if full {
		send(nodeError(id, "too many nodes on this gateway"))
		return
	}
	if ok {
		g.detach(appCtx, bus, id, nil)
	}

	wrap := func(inner any) map[string]any {
		return map[string]any{"type": "node.frame", "node": id, "frame": inner}
	}
	nodeCtx, cancel := context.WithCancel(connCtx)
	n := &node{
		caller: caller,
		device: &device,
		sub:    bus.Register(caller.Team.ID, caller.Fleet, &device.ID, device.UID),
		send:   func(inner any) { send(wrap(inner)) },
		cancel: cancel,
	}
	n.conn = &connection{
		bus:         bus,
		sub:         n.sub,
		caller:      caller,
		device:      n.device,
		send:        n.send,
		connectedAt: date.Now(connCtx),
		limiter:     newPublishLimiter(date.Now(connCtx)),
		invoking:    make(chan struct{}, maxInvocationsPerConnection),
	}
	markDeviceOnline(appCtx, bus, n.device, true, "", g.caller.IP)
	g.mu.Lock()
	g.nodes[id] = n
	g.mu.Unlock()

	// Written before the pump starts so the gateway hears node.attached
	// before any presence or call for the node.
	if !write(attachedFrame(id, n)) {
		g.closeConn()
		return
	}

	go func() {
		writeFailed := writeLoop(nodeCtx, n.sub, n.caller, nil, func(inner any) bool { return write(wrap(inner)) })
		switch {
		case writeFailed:
			// The socket is broken, not just this node.
			g.closeConn()
		case nodeCtx.Err() == nil:
			// The node's token was revoked: drop only this node.
			if g.detach(appCtx, bus, id, n) && !write(map[string]any{"type": "node.detached", "node": id}) {
				g.closeConn()
			}
		}
	}()
}

func attachedFrame(id string, n *node) map[string]any {
	return map[string]any{
		"type":      "node.attached",
		"node":      id,
		"device_id": n.device.ID,
		"client_id": n.sub.ID,
	}
}

// detach drops node id, and reports whether it did; when only is set, it
// drops id only if id still belongs to that node.
func (g *gateway) detach(ctx context.Context, bus *eventbus.Hub, id string, only *node) bool {
	g.mu.Lock()
	n, ok := g.nodes[id]
	if !ok || (only != nil && n != only) {
		g.mu.Unlock()
		return false
	}
	delete(g.nodes, id)
	g.mu.Unlock()

	n.cancel()
	n.mu.Lock()
	defer n.mu.Unlock()
	n.gone = true
	if bus.Unregister(n.sub) {
		markDeviceOnline(ctx, bus, n.device, false, n.conn.goodbyeReason(), "")
	}
	return true
}

func (g *gateway) detachAll(ctx context.Context, bus *eventbus.Hub) {
	g.mu.Lock()
	ids := make([]string, 0, len(g.nodes))
	for id := range g.nodes {
		ids = append(ids, id)
	}
	g.mu.Unlock()
	for _, id := range ids {
		g.detach(ctx, bus, id, nil)
	}
}

func nodeError(id, message string) map[string]any {
	return map[string]any{
		"type":    "error",
		"node":    id,
		"message": message,
	}
}

// keepAlive pings a socket that has gone quiet and closes it when the ping goes unanswered.
// A device that loses power never closes its TCP connection, so without this the server
// would read from it forever and keep showing the device online.
func keepAlive(ctx context.Context, conn *websocket.Conn, device *models.Device, lastFrame *atomic.Int64, cancel context.CancelFunc) {
	idle := services.From(ctx).SocketIdle
	tick := time.NewTicker(idle / 3)
	defer tick.Stop()

	for {
		select {
		case <-ctx.Done():
			return
		case <-tick.C:
		}
		if time.Since(time.Unix(0, lastFrame.Load())) < idle {
			continue
		}

		pingCtx, pingCancel := context.WithTimeout(ctx, idle)
		err := conn.Ping(pingCtx)
		pingCancel()
		if err != nil {
			if ctx.Err() == nil && device != nil {
				slog.InfoContext(ctx, "device stopped answering pings", "device.id", device.ID, "device.name", device.Name)
			}
			cancel()
			return
		}
		lastFrame.Store(time.Now().UnixNano())
	}
}

// traceFrame gives each frame a trace of its own. The frames arrive inside
// one HTTP request that lasts as long as the connection, and without this
// every query they run would pile up under that hours-long span. Pings and
// telemetry come every few seconds and only add noise, so they stay out.
func traceFrame(ctx context.Context, sub *eventbus.Subscriber, device *models.Device, frame clientFrame, handle func(context.Context)) {
	if frame.Type == "ping" || frame.Type == "telemetry" {
		handle(ctx)
		return
	}

	attrs := []any{"ws.client_id", sub.ID}
	if device != nil {
		attrs = append(attrs, "device.id", device.ID, "device.name", device.Name)
	}
	ctx, span := tracing.Start(trace.ContextWithSpanContext(ctx, trace.SpanContext{}), "ws "+frame.Type, attrs...)
	defer span.End()
	handle(ctx)
}

// deviceOnly lists frames that only a device-scoped token may send.
var deviceOnly = map[string]bool{
	"device.hello":          true,
	"device.info":           true,
	"device.vitals":         true,
	"device.goodbye":        true,
	"device.command.result": true,
	"ota.status":            true,
	"ota.chunk":             true,
	"variable.set":          true,
	"variable.value":        true,
	"telemetry":             true,
	"keepalive":             true,
	"ledger.get":            true,
	"ledger.set":            true,
	"ui.hello":              true,
	"ui.ack":                true,
	"ui.event":              true,
	"ui.state":              true,
	"ui.view.get":           true,
	"ui.asset.get":          true,
}

func (c *connection) handle(ctx context.Context, frame clientFrame) {
	if deviceOnly[frame.Type] && c.device == nil {
		c.send(errorFrame(frame.Type + " requires a device-scoped token"))
		return
	}
	device := c.device

	switch frame.Type {
	case "ping":
		c.send(map[string]any{"type": "pong"})

	case "keepalive":
		// Particle.keepAlive only changes how often the device pings; the server's own pings cover the rest.

	case "time.sync":
		c.send(map[string]any{
			"type":       "time",
			"unix_ms":    date.Now(ctx).UnixMilli(),
			"request_id": frame.RequestID,
		})

	case "subscribe":
		c.bus.Subscribe(c.sub, frame.Prefix, frame.Fleet)

	case "unsubscribe":
		c.bus.Unsubscribe(c.sub, frame.Prefix)

	case "publish":
		if !c.caller.Allows(models.PermissionDevicesControl) {
			c.send(errorFrame("publish requires the devices:control permission"))
			return
		}
		c.publish(ctx, frame)

	case "connector.invoke":
		if !c.caller.Allows(models.PermissionConnectorsInvoke) {
			c.send(map[string]any{"type": "connector.result", "request_id": frame.RequestID, "ok": false, "error": "connector.invoke requires the connectors:invoke permission"})
			return
		}
		c.invoke(ctx, frame)

	case "device.hello":
		// The Particle-style system object and the console's device info are one
		// record, saved first so the safe-mode event can carry it.
		info := maps.Clone(frame.System)
		if info == nil {
			info = frame.Info
		} else {
			maps.Copy(info, frame.Info)
		}
		_ = actions.RecordDeviceInfo(ctx, c.bus, device, info)

		err := actions.ApplyDeviceHello(ctx, device, actions.DeviceHello{
			FirmwareVersion: frame.FirmwareVersion,
			Functions:       frame.Functions,
			Variables:       frame.Variables,
			VariableTypes:   frame.VariableTypes,
			Components:      frame.Components,
			ResetReason:     frame.ResetReason,
			ResetReasonData: decodeEventData(frame.ResetReasonData),
			SafeMode:        frame.SafeMode,
		})
		if err != nil {
			c.send(errorFrame("failed to update device state"))
			return
		}

		functions := frame.Functions
		if functions == nil {
			functions = []string{}
		}
		c.bus.BroadcastDeviceUpdate(eventbus.DeviceUpdate{
			Fleet:      device.Fleet,
			TeamID:     device.TeamID,
			DeviceID:   device.ID,
			Variables:  frame.Variables,
			Functions:  functions,
			Components: actions.HelloComponents(frame.Components),
		})

		c.bus.BroadcastPresence(eventbus.PresenceEvent{
			Fleet:    device.Fleet,
			TeamID:   device.TeamID,
			DeviceID: device.ID,
			UID:      device.UID,
			Online:   true,
		})

		actions.HandleDeviceHelloOTA(ctx, device, frame.FirmwareVersion)
		_, _ = actions.SyncDeviceFirmware(ctx, *device)
		actions.SendLedgersToDevice(ctx, *device)

	case "device.info":
		if err := actions.RecordDeviceInfo(ctx, c.bus, device, frame.Info); err != nil {
			c.send(errorFrame("failed to save device info"))
		}

	case "device.vitals":
		service := map[string]any{
			"cloud": map[string]any{
				"uptime":  int(date.Now(ctx).Sub(c.connectedAt) / time.Second),
				"publish": map[string]any{"sent": c.published},
			},
		}
		if _, err := actions.RecordVitals(ctx, *device, frame.Vitals, service); err != nil {
			c.send(errorFrame("failed to store vitals"))
		}

	case "device.goodbye":
		c.goodbye.Store(frame.Reason)
		if err := actions.RecordDeviceGoodbye(ctx, device, frame.Reason, frame.SleepSeconds); err != nil {
			c.send(errorFrame("failed to record goodbye"))
		}

	case "device.command.result":
		if err := actions.RecordCommandResult(ctx, *device, frame.CommandID, frame.Status, frame.Error); err != nil {
			c.send(errorFrame("failed to record command result"))
		}

	case "ota.status":
		if frame.DeploymentID <= 0 {
			c.send(errorFrame("deployment_id is required"))
			return
		}
		if _, err := actions.UpdateOTADeploymentStatus(ctx, c.caller.Team.ID, frame.DeploymentID, device, frame.Status, frame.Progress, frame.Error); err != nil {
			c.send(errorFrame("failed to update ota status"))
		}

	case "ota.chunk":
		reply := map[string]any{"type": "ota.data", "deployment_id": frame.DeploymentID, "offset": frame.Offset}
		data, size, err := actions.ReadOTAChunk(ctx, c.caller.Team.ID, *device, frame.DeploymentID, frame.Offset, frame.Length)
		if err != nil {
			reply["error"] = "cannot read the firmware image"
			if errors.Is(err, actions.ErrDeploymentDeviceDiff) {
				reply["error"] = err.Error()
			}
		} else {
			reply["data"] = data
		}
		reply["size"] = size
		c.send(reply)

	case "variable.set":
		if _, err := actions.UpsertVariable(ctx, device.ID, frame.Key, frame.Value); err != nil {
			c.send(errorFrame(variableError(err)))
			return
		}
		c.bus.BroadcastDeviceUpdate(eventbus.DeviceUpdate{
			Fleet:     device.Fleet,
			TeamID:    device.TeamID,
			DeviceID:  device.ID,
			Variables: map[string]any{frame.Key: frame.Value},
		})

	case "variable.value":
		if frame.Error == "" {
			if _, err := actions.UpsertVariable(ctx, device.ID, frame.Key, frame.Value); err != nil {
				frame.Error = variableError(err)
			}
		}
		c.bus.ResolveRequest(c.sub, frame.RequestID, eventbus.Reply{Value: frame.Value, Error: frame.Error})

	case "ledger.get":
		c.ledgerGet(ctx, frame)

	case "ledger.set":
		c.ledgerSet(ctx, frame)

	case "telemetry":
		batch := telemetry.DeviceBatch{
			Now:     frame.Now,
			Spans:   frame.Spans,
			Logs:    frame.Logs,
			Records: frame.Records,
			Dropped: frame.Dropped,
		}
		receivedAt := time.Now()
		services.From(ctx).Telemetry.ExportDevice(*device, batch, receivedAt)
		if err := actions.RecordDeviceTelemetry(ctx, *device, batch, receivedAt); err != nil {
			slog.ErrorContext(ctx, "storing device telemetry failed", "device.id", device.ID, "error", err)
		}
		_ = actions.RecordDeviceInfo(ctx, c.bus, device, latestSys(frame.Records))

	case "ui.hello", "ui.ack", "ui.event", "ui.state", "ui.view.get", "ui.asset.get":
		c.screenFrame(ctx, frame)

	case "function.result":
		if frame.CallID == "" {
			c.send(errorFrame("call_id is required"))
			return
		}
		c.bus.ResolveFunctionCall(c.sub, eventbus.FunctionResult{
			CallID:      frame.CallID,
			ReturnValue: frame.ReturnValue,
			Error:       frame.Error,
		})

	default:
		c.send(errorFrame("unknown frame type"))
	}
}

func (c *connection) publish(ctx context.Context, frame clientFrame) {
	fail := func(message string) {
		if frame.AckID == "" {
			c.send(errorFrame(message))
			return
		}
		c.send(map[string]any{"type": "publish.ack", "ack_id": frame.AckID, "ok": false, "error": message})
	}

	data := decodeEventData(frame.Data)
	if err := actions.ValidateClientEvent(frame.Name, data, frame.ContentType); err != nil {
		fail(err.Error())
		return
	}
	if c.device != nil && !c.limiter.allow(date.Now(ctx)) {
		fail("rate limited")
		return
	}

	fleet := frame.Fleet
	if c.caller.Fleet != "" {
		fleet = c.caller.Fleet
	}
	sourceName := c.caller.Name()
	var sourceDeviceID *int64
	if c.device != nil {
		sourceDeviceID = &c.device.ID
		sourceName = c.device.Name
		if fleet == "" {
			fleet = c.device.Fleet
		}
	}

	ev, err := actions.PublishEvent(ctx, actions.PublishEventInput{
		TeamID:         c.caller.Team.ID,
		Name:           frame.Name,
		Data:           data,
		ContentType:    frame.ContentType,
		SourceDeviceID: sourceDeviceID,
		SourceName:     sourceName,
		Fleet:          fleet,
		TTLSeconds:     frame.TTL,
		Private:        frame.Private,
	})
	if err != nil {
		fail("failed to publish event")
		return
	}

	c.published++
	if frame.AckID != "" {
		c.send(map[string]any{"type": "publish.ack", "ack_id": frame.AckID, "ok": true, "event_id": ev.ID})
	}
}

// screenFrame handles what a device's screens send. ui.hello carries the
// display as an object; the other frames name it by id.
func (c *connection) screenFrame(ctx context.Context, frame clientFrame) {
	device := *c.device
	display := "main"
	var info struct {
		ID string `json:"id"`
		models.ScreenInfo
	}
	if err := json.Unmarshal(frame.Display, &info); err == nil && info.ID != "" {
		display = info.ID
	} else if err := json.Unmarshal(frame.Display, &display); err != nil || display == "" {
		display = "main"
	}

	switch frame.Type {
	case "ui.hello":
		reply, err := actions.ScreenHello(ctx, device, display, info.ScreenInfo, frame.Spec, frame.Revision)
		if err != nil {
			c.send(errorFrame("failed to record the screen: " + err.Error()))
			return
		}
		if reply != nil {
			c.send(reply)
		}

	case "ui.ack":
		if frame.RequestID != "" {
			c.bus.ResolveRequest(c.sub, frame.RequestID, eventbus.Reply{Value: frame.Revision, Error: frame.Error})
		}

	case "ui.event":
		// Taps become events, so they share publish's rate limit.
		if !c.limiter.allow(date.Now(ctx)) {
			c.send(errorFrame("ui.event rate limit exceeded"))
			return
		}
		_ = actions.RecordUIEvent(ctx, device, actions.UIEvent{
			Display: display, Element: frame.Element, Event: frame.Event,
			Value: frame.Value, Region: frame.Region, Revision: frame.Revision,
		})

	case "ui.state":
		_ = actions.RecordScreenState(ctx, device, display, frame.Path, frame.Value)

	case "ui.view.get":
		c.send(actions.ViewFrame(ctx, device, display, frame.Name))

	case "ui.asset.get":
		for _, f := range actions.AssetFrames(ctx, device, actions.AssetRequest{
			Display: display, Name: frame.Name, Width: frame.Width, Height: frame.Height,
			Format: frame.Format, Fit: frame.Fit, Background: frame.Background,
		}) {
			c.send(f)
		}
	}
}

// invoke runs a connector operation without holding up the read loop, and
// answers with connector.result once the provider replies.
func (c *connection) invoke(ctx context.Context, frame clientFrame) {
	reply := func(result actions.InvokeResult) {
		c.send(map[string]any{
			"type":       "connector.result",
			"request_id": frame.RequestID,
			"ok":         result.OK,
			"status":     result.Status,
			"data":       result.Data,
			"truncated":  result.Truncated,
			"error":      result.Error,
		})
	}
	if frame.Operation == "" {
		reply(actions.InvokeResult{Error: "operation is required"})
		return
	}

	select {
	case c.invoking <- struct{}{}:
	default:
		reply(actions.InvokeResult{Error: "too many connector calls in flight"})
		return
	}

	go func() {
		defer func() { <-c.invoking }()

		// Grants match the device's fleet and tags as they are now, not as they were at connect.
		var device *models.Device
		if c.device != nil {
			current, err := middleware.Scoped[models.Device](ctx).Find(ctx, c.device.ID)
			if err != nil {
				reply(actions.InvokeResult{Error: "device not found"})
				return
			}
			device = &current
		}

		result, err := actions.InvokeOperation(ctx, c.caller.ConnectorCaller(device), frame.Operation, frame.Args, frame.MaxBytes)
		if db.IsNotFound(err) {
			err = errors.New("no operation has this name")
		}
		if err != nil {
			result = actions.InvokeResult{Error: err.Error()}
		}
		reply(result)
	}()
}

func (c *connection) ledgerGet(ctx context.Context, frame clientFrame) {
	ledger, err := middleware.Scoped[models.Ledger](ctx).WhereEq("name", frame.Name).First(ctx)
	if err != nil {
		c.send(errorFrame("ledger not found"))
		return
	}

	inst, err := actions.FindLedgerInstance(ctx, ledger, actions.LedgerScopeValue(ledger, *c.device))
	if err != nil {
		inst = models.LedgerInstance{Data: json.RawMessage("{}")}
	}
	c.send(actions.LedgerSyncFrame(ledger, inst))
}

func (c *connection) ledgerSet(ctx context.Context, frame clientFrame) {
	reply := func(err error) {
		if frame.RequestID == "" {
			if err != nil {
				c.send(errorFrame(err.Error()))
			}
			return
		}
		ack := map[string]any{"type": "ledger.ack", "request_id": frame.RequestID, "name": frame.Name, "ok": err == nil}
		if err != nil {
			ack["error"] = err.Error()
		}
		c.send(ack)
	}

	ledger, err := middleware.Scoped[models.Ledger](ctx).WhereEq("name", frame.Name).First(ctx)
	if err != nil {
		reply(errors.New("ledger not found"))
		return
	}
	if ledger.Direction != models.LedgerDeviceToCloud || ledger.Scope != models.LedgerScopeDevice {
		reply(errors.New("devices can only write device-scoped, device-to-cloud ledgers"))
		return
	}

	var data map[string]any
	if err := json.Unmarshal(frame.Data, &data); err != nil {
		reply(errors.New("ledger data must be a JSON object"))
		return
	}

	_, err = actions.SetLedgerInstance(ctx, ledger, c.device.UID, data, frame.SetMode, "device:"+c.device.UID)
	reply(err)
}

func variableError(err error) string {
	if errors.Is(err, actions.ErrVariableName) || errors.Is(err, actions.ErrVariableValue) {
		return err.Error()
	}

	return "failed to save variable"
}

// publishLimiter is a token bucket matching Particle's publish limit: a burst
// of PublishBurst events, refilled at PublishPerSecond.
type publishLimiter struct {
	tokens float64
	last   time.Time
}

func newPublishLimiter(now time.Time) publishLimiter {
	return publishLimiter{tokens: actions.PublishBurst, last: now}
}

func (l *publishLimiter) allow(now time.Time) bool {
	l.tokens = min(float64(actions.PublishBurst), l.tokens+now.Sub(l.last).Seconds()*actions.PublishPerSecond)
	l.last = now
	if l.tokens < 1 {
		return false
	}
	l.tokens--

	return true
}

func (c *connection) goodbyeReason() string {
	reason, _ := c.goodbye.Load().(string)
	return reason
}

// markDeviceOnline records a device's presence and tells the team: watchers,
// the atom/status event, and webhooks. goodbye is why it left, if it said.
func markDeviceOnline(ctx context.Context, bus *eventbus.Hub, device *models.Device, online bool, goodbye, ip string) {
	now := date.Now(ctx)
	values := db.Values{
		"online":       online,
		"last_seen_at": &now,
	}
	if ip != "" {
		values["last_ip"] = ip
	}
	err := model.Update(ctx, device, values)
	var notFound *db.NotFoundError
	if err != nil && !errors.As(err, &notFound) {
		return
	}

	device.Online = online
	device.LastSeenAt = &now
	if err == nil {
		status := "offline"
		if online {
			status = "online"
		}
		actions.PublishSystemEvent(ctx, *device, "status", status)
		actions.NotifyPresence(ctx, *device, online, goodbye)
	}
	bus.BroadcastPresence(eventbus.PresenceEvent{
		Fleet:    device.Fleet,
		TeamID:   device.TeamID,
		DeviceID: device.ID,
		UID:      device.UID,
		Online:   online,
	})
}

// latestSys returns the newest "sys" sample in a telemetry frame, the one
// the console shows as the device's current memory, signal, and uptime.
func latestSys(records []telemetry.DeviceRecord) map[string]any {
	for i := len(records) - 1; i >= 0; i-- {
		if records[i].Channel != "sys" {
			continue
		}
		fields := make(map[string]any, len(records[i].Fields))
		for k, v := range records[i].Fields {
			if v != nil {
				fields[k] = *v
			}
		}
		return fields
	}
	return nil
}

func decodeEventData(raw json.RawMessage) string {
	if len(raw) == 0 {
		return ""
	}
	var s string
	if err := json.Unmarshal(raw, &s); err == nil {
		return s
	}

	return string(raw)
}

func errorFrame(message string) map[string]any {
	return map[string]any{
		"type":    "error",
		"message": message,
	}
}
