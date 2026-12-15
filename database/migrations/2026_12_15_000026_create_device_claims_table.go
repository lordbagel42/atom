package migrations

import (
	"context"

	"go.laravel.com/schema"
)

func createDeviceClaimsTable(ctx context.Context) error {
	err := schema.Create(ctx, "device_claims", func(table *schema.Blueprint) {
		table.ID()
		table.String("code").Unique()
		table.String("secret_hash").Unique()
		table.String("hardware_id")
		table.String("name").Default("")
		table.String("platform").Default("")
		table.String("firmware_version").Default("")
		table.String("remote_ip").Default("")
		table.ForeignID("gateway_device_id").Nullable().References("devices").CascadeOnDelete()
		table.ForeignID("team_id").Nullable().Constrained().CascadeOnDelete()
		table.ForeignID("device_id").Nullable().Constrained().CascadeOnDelete()
		table.ForeignID("token_fleet_id").Nullable().References("fleets").NullOnDelete()
		table.Timestamp("expires_at")
		table.Timestamps()

		table.Index("remote_ip")
	})
	if err != nil {
		return err
	}

	return schema.Alter(ctx, "devices", func(table *schema.Blueprint) {
		table.String("last_ip").Default("")
		table.Timestamp("adopting_until").Nullable()
	})
}
