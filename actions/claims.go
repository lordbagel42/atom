package actions

import (
	"cmp"
	"context"
	"errors"
	"fmt"
	"strings"
	"time"

	"go.laravel.com/date"
	"go.laravel.com/db"
	"go.laravel.com/model"

	"app/models"
)

// A board keeps its code while it keeps polling, since each poll pushes the
// expiry out again.
const (
	claimLifetime      = 15 * time.Minute
	claimsPerAddress   = 20
	AdoptionLifetime   = 5 * time.Minute
	ClaimStatusClaimed = "claimed"
	ClaimStatusPending = "pending"
)

var (
	ErrClaimInvalid   = errors.New("claim code is invalid or has expired")
	ErrClaimOtherTeam = errors.New("this board reaches Atom through another team's gateway")
	ErrTooManyClaims  = errors.New("too many boards are waiting to be claimed from this address")
	ErrClaimKnown     = errors.New("this board is already one of the team's devices")
)

// ClaimRequest is what a board with no token says about itself each time it
// polls. Secret is empty on its first poll.
type ClaimRequest struct {
	Secret          string
	HardwareID      string
	Name            string
	Platform        string
	FirmwareVersion string
	RemoteIP        string
	// Gateway is the Thread gateway that relayed the request, if any.
	Gateway *models.Device
	// GatewayFleetID binds the board's token to the gateway token's fleet.
	GatewayFleetID *int64
}

// ClaimResult is the answer to a poll: the code to show while it is pending,
// or the device token once someone claimed the board.
type ClaimResult struct {
	Status    string     `json:"status"`
	Code      string     `json:"code,omitempty"`
	Secret    string     `json:"secret,omitempty"`
	ExpiresAt *time.Time `json:"expires_at,omitempty"`
	Token     string     `json:"token,omitempty"`
	DeviceID  int64      `json:"device_id,omitempty"`
}

// PollClaim starts a claim for a board, or tells the board holding its
// secret whether it has been claimed yet. A gateway that is adopting claims
// the boards it relays into its own fleet straight away.
func PollClaim(ctx context.Context, in ClaimRequest) (ClaimResult, error) {
	now := date.Now(ctx)

	claim, err := findClaimBySecret(ctx, in.Secret, in.HardwareID, now)
	if errors.Is(err, ErrClaimInvalid) {
		claim, in.Secret, err = startClaim(ctx, in, now)
	}
	if err != nil {
		return ClaimResult{}, err
	}

	if claim.DeviceID == nil {
		adopter, tokenFleetID, err := findAdopter(ctx, in, now)
		if err != nil {
			return ClaimResult{}, err
		}
		if adopter != nil {
			accepted, err := AcceptClaim(ctx, claim.Code, AcceptClaimInput{
				TeamID:       adopter.TeamID,
				Fleet:        adopter.Fleet,
				TokenFleetID: tokenFleetID,
				NewOnly:      true,
			})
			switch {
			case err == nil:
				claim = accepted
			case !isRefusedClaim(err):
				return ClaimResult{}, err
			}
		}
	}

	if claim.DeviceID != nil {
		return redeemClaim(ctx, claim)
	}

	expires := now.Add(claimLifetime)
	if err := model.Update(ctx, &claim, db.Values{"expires_at": expires}); err != nil {
		return ClaimResult{}, fmt.Errorf("extend claim: %w", err)
	}

	return ClaimResult{Status: ClaimStatusPending, Code: claim.Code, Secret: in.Secret, ExpiresAt: &expires}, nil
}

// findAdopter is the board that vouches for a claim: the gateway that relayed
// it, or an online board on the same network, while it is adopting. When
// boards of two teams adopt behind one address, nobody gets the claim
// automatically.
func findAdopter(ctx context.Context, in ClaimRequest, now time.Time) (*models.Device, *int64, error) {
	if in.Gateway != nil {
		if in.Gateway.AdoptingUntil != nil && in.Gateway.AdoptingUntil.After(now) {
			return in.Gateway, in.GatewayFleetID, nil
		}
		return nil, nil, nil
	}
	if in.RemoteIP == "" {
		return nil, nil, nil
	}

	adopters, err := model.Query[models.Device]().
		WhereEq("online", true).
		WhereEq("last_ip", in.RemoteIP).
		Where("adopting_until", ">", now).
		OrderByDesc("adopting_until").
		Get(ctx)
	if err != nil || len(adopters) == 0 {
		return nil, nil, err
	}
	adopter := adopters[0]
	for _, d := range adopters[1:] {
		if d.TeamID != adopter.TeamID {
			return nil, nil, nil
		}
	}

	// A board whose token is bound to a fleet adopts into that fleet only.
	token, err := model.Query[models.APIToken]().WhereEq("device_id", adopter.ID).First(ctx)
	if err != nil && !db.IsNotFound(err) {
		return nil, nil, err
	}

	return &adopter, token.FleetID, nil
}

// isRefusedClaim reports whether an adopter could not take a board, which then
// waits for a member instead.
func isRefusedClaim(err error) bool {
	for _, refused := range []error{ErrClaimInvalid, ErrClaimOtherTeam, ErrClaimKnown, ErrDeviceDenied, ErrDeviceOtherFleet} {
		if errors.Is(err, refused) {
			return true
		}
	}
	return false
}

func findClaimBySecret(ctx context.Context, secret, hardwareID string, now time.Time) (models.DeviceClaim, error) {
	if secret == "" {
		return models.DeviceClaim{}, ErrClaimInvalid
	}
	claim, err := model.Query[models.DeviceClaim]().
		WhereEq("secret_hash", HashToken(secret)).
		WhereEq("hardware_id", hardwareID).
		Where("expires_at", ">", now).
		First(ctx)
	if db.IsNotFound(err) {
		return models.DeviceClaim{}, ErrClaimInvalid
	}

	return claim, err
}

func startClaim(ctx context.Context, in ClaimRequest, now time.Time) (models.DeviceClaim, string, error) {
	if _, err := model.Query[models.DeviceClaim]().Where("expires_at", "<=", now).Delete(ctx); err != nil {
		return models.DeviceClaim{}, "", fmt.Errorf("prune claims: %w", err)
	}
	waiting, err := model.Query[models.DeviceClaim]().WhereEq("remote_ip", in.RemoteIP).Count(ctx)
	if err != nil {
		return models.DeviceClaim{}, "", err
	}
	if waiting >= claimsPerAddress {
		return models.DeviceClaim{}, "", ErrTooManyClaims
	}

	secret, hash, err := generateSecret("clm_")
	if err != nil {
		return models.DeviceClaim{}, "", err
	}
	code, err := readableCode()
	if err != nil {
		return models.DeviceClaim{}, "", err
	}

	claim := models.DeviceClaim{
		Code:            code,
		SecretHash:      hash,
		HardwareID:      in.HardwareID,
		Name:            in.Name,
		Platform:        in.Platform,
		FirmwareVersion: in.FirmwareVersion,
		RemoteIP:        in.RemoteIP,
		ExpiresAt:       now.Add(claimLifetime),
	}
	if in.Gateway != nil {
		claim.GatewayDeviceID = &in.Gateway.ID
	}
	if err := model.Create(ctx, &claim); err != nil {
		return models.DeviceClaim{}, "", fmt.Errorf("create claim: %w", err)
	}

	return claim, secret, nil
}

// redeemClaim hands a claimed board its device token once: the claim is
// spent in the same write, so a second poll can't mint another.
func redeemClaim(ctx context.Context, claim models.DeviceClaim) (ClaimResult, error) {
	return db.TransactionValue(ctx, func(ctx context.Context) (ClaimResult, error) {
		spent, err := model.Query[models.DeviceClaim]().WhereEq("id", claim.ID).Delete(ctx)
		if err != nil {
			return ClaimResult{}, fmt.Errorf("spend claim: %w", err)
		}
		if spent == 0 {
			return ClaimResult{}, ErrClaimInvalid
		}

		device, err := model.Query[models.Device]().WhereEq("team_id", *claim.TeamID).Find(ctx, *claim.DeviceID)
		if err != nil {
			return ClaimResult{}, err
		}
		// Revoked only now, so a claim nobody redeems leaves the board as it was.
		if _, err := model.Query[models.APIToken]().WhereEq("device_id", device.ID).Delete(ctx); err != nil {
			return ClaimResult{}, fmt.Errorf("revoke old device tokens: %w", err)
		}
		_, plaintext, err := IssueToken(ctx, models.APIToken{
			TeamID:   device.TeamID,
			Name:     device.Name + " device token",
			Scope:    models.TokenScopeDevice,
			DeviceID: &device.ID,
			FleetID:  claim.TokenFleetID,
		})
		if err != nil {
			return ClaimResult{}, err
		}

		return ClaimResult{Status: ClaimStatusClaimed, Token: plaintext, DeviceID: device.ID}, nil
	})
}

// AcceptClaimInput is where a claimed board goes.
type AcceptClaimInput struct {
	TeamID int64
	Fleet  string
	// Name replaces the name the board reported.
	Name string
	// TokenFleetID confines the board's token to one fleet, as for a device a
	// fleet-bound token registers. Such a caller can't take a board from
	// another fleet or a gateway in one.
	TokenFleetID *int64
	// NewOnly refuses boards the team already has, for adopters: only a member
	// may hand a known board a new token.
	NewOnly bool
}

// AcceptClaim adds the board waiting with code to a team, approved, since a
// member (or a device they told to adopt) vouched for it. A board the team
// already has keeps its record, and loses its old tokens when it picks up its
// new one on its next poll.
func AcceptClaim(ctx context.Context, code string, in AcceptClaimInput) (models.DeviceClaim, error) {
	var claim models.DeviceClaim
	var device models.Device
	change := DeviceUpdated
	err := db.Transaction(ctx, func(ctx context.Context) error {
		var err error
		claim, err = model.Query[models.DeviceClaim]().
			WhereEq("code", strings.ToUpper(strings.TrimSpace(code))).
			WhereNull("device_id").
			Where("expires_at", ">", date.Now(ctx)).
			First(ctx)
		if db.IsNotFound(err) {
			return ErrClaimInvalid
		}
		if err != nil {
			return err
		}
		fleetName := cmp.Or(in.Fleet, "default")
		if claim.GatewayDeviceID != nil {
			gateway := model.Query[models.Device]().
				WhereEq("id", *claim.GatewayDeviceID).
				WhereEq("team_id", in.TeamID)
			if in.TokenFleetID != nil {
				gateway = gateway.WhereEq("fleet", fleetName)
			}
			ours, err := gateway.Exists(ctx)
			if err != nil {
				return err
			}
			if !ours {
				return ErrClaimOtherTeam
			}
		}

		fleet, err := EnsureFleet(ctx, in.TeamID, fleetName)
		if err != nil {
			return err
		}

		device, err = model.Query[models.Device]().
			WhereEq("team_id", in.TeamID).
			WhereEq("hardware_id", claim.HardwareID).
			First(ctx)
		switch {
		case err == nil:
			switch {
			case in.NewOnly:
				return ErrClaimKnown
			case device.Approval == models.ApprovalDenied:
				return ErrDeviceDenied
			case in.TokenFleetID != nil && device.Fleet != fleet.Name:
				return ErrDeviceOtherFleet
			}
			values := db.Values{"approval": models.ApprovalApproved, "fleet": fleet.Name}
			if in.Name != "" {
				values["name"] = in.Name
			}
			if err := model.Update(ctx, &device, values); err != nil {
				return fmt.Errorf("update claimed device: %w", err)
			}
		case db.IsNotFound(err):
			uid, err := GenerateDeviceUID()
			if err != nil {
				return err
			}
			device = models.Device{
				TeamID:          in.TeamID,
				UID:             uid,
				Name:            cmp.Or(in.Name, claim.Name, claim.HardwareID),
				Fleet:           fleet.Name,
				Platform:        cmp.Or(claim.Platform, fleet.Platform, "generic"),
				FirmwareVersion: cmp.Or(claim.FirmwareVersion, "0.0.0"),
				Approval:        models.ApprovalApproved,
				HardwareID:      &claim.HardwareID,
				FunctionsJSON:   "[]",
				MetadataJSON:    "{}",
				TagsJSON:        "[]",
			}
			if err := model.Create(ctx, &device); err != nil {
				return fmt.Errorf("create claimed device: %w", err)
			}
			change = DeviceAdded
		default:
			return fmt.Errorf("find claimed device: %w", err)
		}

		// Conditional, so two people entering the same code can't both get it.
		won, err := model.Query[models.DeviceClaim]().
			WhereEq("id", claim.ID).
			WhereNull("device_id").
			Update(ctx, db.Values{"team_id": in.TeamID, "device_id": device.ID, "token_fleet_id": in.TokenFleetID})
		if err != nil {
			return fmt.Errorf("accept claim: %w", err)
		}
		if won == 0 {
			return ErrClaimInvalid
		}
		claim.TeamID, claim.DeviceID, claim.TokenFleetID = &in.TeamID, &device.ID, in.TokenFleetID

		return nil
	})
	if err != nil {
		return models.DeviceClaim{}, err
	}

	PublishSystemEvent(ctx, device, "device/claimed", "")
	PublishDeviceChange(ctx, device, change, "")

	return claim, nil
}

// NearbyClaims lists the boards waiting to be claimed from addr or from where
// one of the given online devices connects, and those relayed through one of
// them. Boards behind another team's gateway only show through the gateway.
func NearbyClaims(ctx context.Context, addr string, devices []models.Device) ([]models.DeviceClaim, error) {
	addrs := []string{addr}
	gateways := []int64{}
	for _, d := range devices {
		if d.LastIP != "" {
			addrs = append(addrs, d.LastIP)
		}
		gateways = append(gateways, d.ID)
	}

	return model.Query[models.DeviceClaim]().
		WhereNull("device_id").
		Where("expires_at", ">", date.Now(ctx)).
		WhereGroup(func(q *model.Builder[models.DeviceClaim]) *model.Builder[models.DeviceClaim] {
			return q.WhereGroup(func(q *model.Builder[models.DeviceClaim]) *model.Builder[models.DeviceClaim] {
				return q.WhereIn("remote_ip", addrs).WhereNull("gateway_device_id")
			}).OrWhereGroup(func(q *model.Builder[models.DeviceClaim]) *model.Builder[models.DeviceClaim] {
				return q.WhereIn("gateway_device_id", gateways)
			})
		}).
		OrderByDesc("id").
		Limit(50).
		Get(ctx)
}

// StartAdoption has a board claim, for the next few minutes, every board that
// asks through it or from its network, and tells it to let new Thread boards
// join, which only gateways act on.
func StartAdoption(ctx context.Context, device *models.Device) (bool, error) {
	until := date.Now(ctx).Add(AdoptionLifetime)
	if err := model.Update(ctx, device, db.Values{"adopting_until": &until}); err != nil {
		return false, fmt.Errorf("start adoption: %w", err)
	}
	_, sent, err := SendDeviceCommand(ctx, *device, "adopt")
	PublishDeviceChange(ctx, *device, DeviceUpdated, "")

	return sent, err
}

// StopAdoption ends a gateway's adoption window early.
func StopAdoption(ctx context.Context, device *models.Device) error {
	if err := model.Update(ctx, device, db.Values{"adopting_until": nil}); err != nil {
		return fmt.Errorf("stop adoption: %w", err)
	}
	PublishDeviceChange(ctx, *device, DeviceUpdated, "")

	return nil
}
