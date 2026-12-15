package models

import "time"

// DeviceClaim is a board with no token asking to join a team. The board
// holds the secret and polls with it, printing the code; a member enters the
// code, adds the board from the nearby list, or a gateway that is adopting
// accepts it. The board's token is issued on its next poll.
type DeviceClaim struct {
	ID              int64  `json:"id"`
	Code            string `json:"code"`
	SecretHash      string `json:"-"`
	HardwareID      string `json:"hardware_id"`
	Name            string `json:"name" db:",default"`
	Platform        string `json:"platform" db:",default"`
	FirmwareVersion string `json:"firmware_version" db:",default"`
	RemoteIP        string `json:"-" db:",default"`
	// GatewayDeviceID is the Thread gateway that relayed the claim; only its
	// team can accept it, since the board reaches Atom through that gateway.
	GatewayDeviceID *int64    `json:"gateway_device_id"`
	TeamID          *int64    `json:"-"`
	DeviceID        *int64    `json:"-"`
	TokenFleetID    *int64    `json:"-"`
	ExpiresAt       time.Time `json:"expires_at"`
	CreatedAt       time.Time `json:"created_at"`
	UpdatedAt       time.Time `json:"updated_at"`
}
