package models

import (
	"encoding/json"
	"time"
)

const (
	ApprovalApproved    = "approved"
	ApprovalQuarantined = "quarantined"
	ApprovalDenied      = "denied"
)

type Device struct {
	ID              int64  `json:"id"`
	TeamID          int64  `json:"team_id"`
	UID             string `json:"uid"`
	Name            string `json:"name"`
	Fleet           string `json:"fleet" db:",default"`
	Platform        string `json:"platform" db:",default"`
	FirmwareVersion string `json:"firmware_version" db:",default"`
	Online          bool   `json:"online" db:",default"`
	// A development device keeps the firmware flashed to it instead of its fleet's release.
	Development bool `json:"development" db:",default"`
	// Approval is approved, or quarantined or denied for a device that
	// provisioned itself, like Particle's product quarantine.
	Approval   string  `json:"approval" db:",default"`
	HardwareID *string `json:"hardware_id"`
	// LockedReleaseID pins the device to one release, whatever its fleet runs.
	LockedReleaseID *int64     `json:"locked_release_id"`
	LastSeenAt      *time.Time `json:"last_seen_at"`
	FunctionsJSON   string     `json:"-" db:"functions_json,default"`
	ComponentsJSON  string     `json:"-" db:"components_json,default"`
	MetadataJSON    string     `json:"-" db:"metadata_json,default"`
	InfoJSON        string     `json:"-" db:"info_json,default"`
	TagsJSON        string     `json:"-" db:"tags_json,default"`
	InfoUpdatedAt   *time.Time `json:"info_updated_at"`
	// Reported by the device in device.hello and device.goodbye.
	VariableTypesJSON    string     `json:"-" db:"variable_types_json,default"`
	LastResetReason      string     `json:"last_reset_reason" db:",default"`
	SafeMode             bool       `json:"safe_mode" db:",default"`
	LastDisconnectReason string     `json:"last_disconnect_reason" db:",default"`
	SleepingUntil        *time.Time `json:"sleeping_until"`
	// LastIP is the address the device last connected from, which places
	// boards waiting to be claimed near it.
	LastIP string `json:"last_ip" db:",default"`
	// AdoptingUntil is when a gateway stops adding the boards that ask to be
	// claimed through it to its own fleet.
	AdoptingUntil *time.Time `json:"adopting_until"`
	CreatedAt     time.Time  `json:"created_at"`
	UpdatedAt     time.Time  `json:"updated_at"`

	Functions     []string          `json:"functions" db:"-"`
	Components    []DeviceComponent `json:"components" db:"-"`
	Variables     map[string]any    `json:"variables" db:"-"`
	VariableTypes map[string]string `json:"variable_types" db:"-"`
	Metadata      map[string]any    `json:"metadata" db:"-"`
	Info          map[string]any    `json:"info" db:"-"`
	Tags          []string          `json:"tags" db:"-"`
}

// Approved reports whether the device may connect: it was registered, or
// someone approved it out of quarantine.
func (d *Device) Approved() bool {
	return d.Approval == "" || d.Approval == ApprovalApproved
}

func (d *Device) DecodeTags() []string {
	tags := make([]string, 0)
	if d.TagsJSON != "" {
		_ = json.Unmarshal([]byte(d.TagsJSON), &tags)
	}
	return tags
}

// DeviceComponent is one part of a device as its firmware describes it in
// device.hello: a light, a sensor, a writable setting. States maps each role
// (power, brightness, value) to the variable that holds it, and Function is
// the remote function that controls it. Attrs holds the rest, such as unit,
// min, max, step, kind and class.
type DeviceComponent struct {
	Name     string            `json:"name"`
	Type     string            `json:"type"`
	Function string            `json:"function,omitempty"`
	States   map[string]string `json:"states"`
	Options  []string          `json:"options,omitempty"`
	Attrs    map[string]any    `json:"attrs,omitempty"`
}

// UnmarshalJSON reads the firmware's flat form, where attributes sit beside
// name and type, as well as the stored form with an attrs object.
func (c *DeviceComponent) UnmarshalJSON(data []byte) error {
	var raw map[string]any
	if err := json.Unmarshal(data, &raw); err != nil {
		return err
	}
	*c = DeviceComponent{States: map[string]string{}}
	for key, value := range raw {
		switch key {
		case "name":
			c.Name, _ = value.(string)
		case "type":
			c.Type, _ = value.(string)
		case "function":
			c.Function, _ = value.(string)
		case "states":
			states, _ := value.(map[string]any)
			for role, variable := range states {
				if name, ok := variable.(string); ok {
					c.States[role] = name
				}
			}
		case "options":
			options, _ := value.([]any)
			for _, option := range options {
				if text, ok := option.(string); ok {
					c.Options = append(c.Options, text)
				}
			}
		case "attrs":
			attrs, _ := value.(map[string]any)
			for k, v := range attrs {
				c.setAttr(k, v)
			}
		default:
			c.setAttr(key, value)
		}
	}
	return nil
}

func (c *DeviceComponent) setAttr(key string, value any) {
	if c.Attrs == nil {
		c.Attrs = map[string]any{}
	}
	c.Attrs[key] = value
}

// DecodeInfo returns what the device last reported about itself: chip and
// network facts from its hello frame, and its latest "sys" telemetry sample.
func (d *Device) DecodeInfo() map[string]any {
	return decodeObject[any](d.InfoJSON)
}

func (d *Device) Hydrate(variables map[string]any) {
	fns := make([]string, 0)
	if d.FunctionsJSON != "" {
		_ = json.Unmarshal([]byte(d.FunctionsJSON), &fns)
	}
	d.Functions = fns

	components := make([]DeviceComponent, 0)
	if d.ComponentsJSON != "" {
		_ = json.Unmarshal([]byte(d.ComponentsJSON), &components)
	}
	d.Components = components

	d.Metadata = decodeObject[any](d.MetadataJSON)
	d.Info = d.DecodeInfo()
	d.VariableTypes = decodeObject[string](d.VariableTypesJSON)
	d.Tags = d.DecodeTags()

	if variables != nil {
		d.Variables = variables
	} else {
		d.Variables = make(map[string]any)
	}
}

func decodeObject[V any](raw string) map[string]V {
	out := make(map[string]V)
	if raw != "" {
		_ = json.Unmarshal([]byte(raw), &out)
	}

	return out
}
