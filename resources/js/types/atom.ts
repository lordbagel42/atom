import type { DeviceScreen } from '@/lib/screen';

export type DeviceApproval = 'approved' | 'quarantined' | 'denied';

export type Device = {
    id: number;
    uid: string;
    name: string;
    fleet: string;
    platform: string;
    firmware_version: string;
    online: boolean;
    /** Keeps the firmware flashed to it instead of its fleet's released firmware. */
    development: boolean;
    /** Pins the device to one release, whatever its fleet runs. */
    locked_release_id: number | null;
    /** A device that provisioned itself waits in quarantine until approved, like Particle's product quarantine. */
    approval: DeviceApproval;
    hardware_id: string | null;
    last_seen_at: string | null;
    functions: string[];
    variables: Record<string, unknown>;
    variable_types: Record<string, VariableType>;
    components?: DeviceComponent[];
    metadata: Record<string, unknown>;
    info: Record<string, unknown>;
    info_updated_at: string | null;
    last_reset_reason: string;
    safe_mode: boolean;
    last_disconnect_reason: string;
    sleeping_until: string | null;
    /** The address the device last connected from. */
    last_ip: string;
    /** Until then a gateway adds the boards that ask to be claimed through it to its fleet. */
    adopting_until: string | null;
    tags: string[];
    created_at: string;
    updated_at: string;
};

export type VariableType = 'bool' | 'int' | 'double' | 'string';
export type DeviceComponent = {
    name: string;
    type: string;
    function?: string;
    states?: Record<string, string>;
    options?: string[];
    attrs?: Record<string, unknown>;
};

export type DeviceEvent = {
    id: number;
    name: string;
    data: string;
    content_type: string;
    source_device_id: number | null;
    source_name: string;
    fleet: string;
    ttl_seconds: number;
    private: boolean;
    published_at: string;
};

export type FirmwareRelease = {
    id: number;
    uid: string;
    version: string;
    platform: string;
    fleet: string;
    filename: string;
    sha256: string;
    size_bytes: number;
    notes: string;
    created_at: string;
    updated_at: string;
};

/** A group of devices that share a platform and released firmware, like a Particle product. */
export type Fleet = {
    id: number;
    name: string;
    description: string;
    platform: string;
    firmware_release_id: number | null;
    firmware_release?: FirmwareRelease;
    device_count: number;
    online_count: number;
    up_to_date_count: number;
    development_count: number;
    locked_count: number;
    quarantined_count: number;
    /** Lets devices that provision themselves in without quarantine. */
    auto_approve: boolean;
    created_at: string;
    updated_at: string;
};

export type FleetInput = {
    name: string;
    description: string;
    platform: string;
    auto_approve: boolean;
};

export type FleetsProps = {
    fleets: Fleet[];
};

export type FleetShowProps = {
    fleet: Fleet;
    devices: Device[];
    otherDevices: Pick<Device, 'id' | 'uid' | 'name' | 'fleet'>[];
    releases: FirmwareRelease[];
    deployments: OtaDeployment[];
    /** A rollout still offering a release to this fleet; it decides the fleet's firmware until it finishes. */
    rollout: Rollout | null;
};

export type OtaStatus =
    | 'pending'
    | 'deferred'
    | 'downloading'
    | 'staged'
    | 'flashing'
    | 'rebooting'
    | 'succeeded'
    | 'failed';

export type OtaDeployment = {
    id: number;
    uid: string;
    release_id: number;
    device_id: number;
    rollout_wave_id?: number | null;
    status: OtaStatus;
    progress: number;
    force?: boolean;
    error_message: string;
    started_at: string | null;
    completed_at: string | null;
    created_at: string;
    updated_at: string;
};

export type Stats = {
    total_devices: number;
    online_devices: number;
    total_events: number;
    fleets_count: number;
};

export type ConnectionState = 'connecting' | 'connected' | 'reconnecting' | 'disconnected';

export type PresenceFrame = {
    type: 'presence';
    device_id: number;
    uid: string;
    online: boolean;
};

export type EventFrame = {
    type: 'event';
    event: DeviceEvent;
};

export type OtaStatusFrame = {
    type: 'ota.status';
    deployment_id: number;
    device_id: number;
    release_id: number;
    status: OtaDeployment['status'];
    progress: number;
    error?: string;
};

export type DeviceInfoFrame = {
    type: 'device.info';
    device_id: number;
    info: Record<string, unknown>;
    updated_at: string;
};

export type DeviceUpdateFrame = {
    type: 'device.update';
    device_id: number;
    variables?: Record<string, unknown>;
    functions?: string[];
    components?: DeviceComponent[];
    screen?: DeviceScreen;
};

export type ServerFrame =
    | { type: 'connected'; [key: string]: unknown }
    | EventFrame
    | PresenceFrame
    | OtaStatusFrame
    | DeviceInfoFrame
    | DeviceUpdateFrame
    | { type: 'pong' }
    | { type: 'error'; message?: string; error?: string };

export type UploadFirmwareReleaseInput = {
    file: File;
    version: string;
    platform: string;
    fleet: string;
    notes?: string;
};

export type TriggerDeviceOtaResponse = {
    deployment: OtaDeployment;
    dispatched: boolean;
};

export type RolloutFleetOtaInput = {
    release_id: number;
    online_only: boolean;
    force?: boolean;
};

export type RolloutFleetOtaResponse = {
    deployments: OtaDeployment[];
    dispatched_count: number;
};

export type CreateDeviceInput = {
    name: string;
    fleet: string;
    platform: string;
    firmware_version: string;
};

export type CreateDeviceResponse = {
    device: Device;
    token: string;
};

export type UpdateDeviceInput = {
    name?: string;
    fleet?: string;
    platform?: string;
    firmware_version?: string;
    tags?: string[];
    development?: boolean;
    metadata?: Record<string, unknown>;
};

export type PublishEventInput = {
    name: string;
    data: string;
    fleet?: string;
    ttl_seconds?: number;
    private?: boolean;
};

export type FunctionCallResponse = {
    call_id: string;
    device_id: number;
    name: string;
    return_value: number | string | boolean | Record<string, unknown> | null;
    error?: string;
};

export type VariableReadResponse = {
    key: string;
    value: unknown;
    cached: boolean;
};

export type DeviceCommand = 'reset' | 'safe_mode' | 'factory_reset' | 'setup' | 'vitals';

/** `sent` until the device answers; `deferred` while it waits, for example with resets disabled. */
export type DeviceCommandStatus = 'sent' | 'deferred' | 'done' | 'failed' | 'unsupported';

export type DeviceCommandRecord = {
    id: number;
    device_id: number;
    command_id: string;
    command: DeviceCommand;
    status: DeviceCommandStatus;
    error: string;
    completed_at: string | null;
    created_at: string;
    updated_at: string;
};

/** Particle's diagnostics layout; a device may leave out any key. */
export type DeviceVitals = {
    system?: {
        uptime?: number;
        memory?: { total?: number; used?: number; free?: number };
        reset_reason?: string;
        loop_max_ms?: number;
    };
    network?: {
        signal?: { at?: string; rssi?: number; strength?: number; quality?: number };
        connection?: { status?: string; attempts?: number; disconnects?: number };
        ip?: { address?: string; gateway?: string };
        ssid?: string;
    };
    cloud?: {
        connection?: { status?: string; attempts?: number; disconnects?: number };
        coap?: { round_trip?: number };
        publishes?: { sent?: number; rate_limited?: number };
    };
    power?: { source?: string; battery?: { charge?: number; state?: string } };
};

export type VitalsPayload = {
    device?: DeviceVitals;
    service?: { cloud?: { uptime?: number; publish?: { sent?: number } } };
};

export type DeviceVital = {
    id: number;
    device_id: number;
    payload: VitalsPayload;
    created_at: string;
};

export type LedgerScope = 'device' | 'fleet' | 'team';

export type LedgerDirection = 'cloud_to_device' | 'device_to_cloud';

export type Ledger = {
    id: number;
    name: string;
    description: string;
    scope: LedgerScope;
    direction: LedgerDirection;
    created_at: string;
    updated_at: string;
};

export type LedgerInstance = {
    id: number;
    ledger_id: number;
    scope: string;
    data: Record<string, unknown>;
    updated_by: string;
    created_at: string;
    updated_at: string;
};

export type CreateLedgerInput = {
    name: string;
    description: string;
    scope: LedgerScope;
    direction: LedgerDirection;
};

export type LedgerSetMode = 'replace' | 'merge';

export type LedgerDevice = Pick<Device, 'id' | 'uid' | 'name' | 'fleet'>;

export type LedgersProps = {
    ledgers: Ledger[];
    devices: LedgerDevice[];
    fleets: string[];
    canManage: boolean;
};

export type ConnectorAuthType = 'bearer' | 'header' | 'query' | 'basic' | 'none';

/** An outside service the team stores a credential for. The API never returns the secret, only its hint. */
export type Connector = {
    id: number;
    name: string;
    base_url: string;
    auth_type: ConnectorAuthType;
    auth_name: string;
    secret_hint: string;
    created_at: string;
    updated_at: string;
};

export type CreateConnectorInput = {
    name: string;
    base_url: string;
    auth_type: ConnectorAuthType;
    auth_name: string;
    secret: string;
};

export type ConnectorMethod = 'GET' | 'POST' | 'PUT' | 'PATCH' | 'DELETE';

export type ConnectorOperation = {
    id: number;
    connector_id: number;
    name: string;
    description: string;
    method: ConnectorMethod;
    path: string;
    query: Record<string, string>;
    body: string;
    result_path: string;
    max_bytes: number;
    created_at: string;
    updated_at: string;
};

export type CreateConnectorOperationInput = {
    connector: string;
    name: string;
    description: string;
    method: ConnectorMethod;
    path: string;
    query: Record<string, string>;
    body: string;
    result_path: string;
    max_bytes: number;
};

export type ConnectorGrant = {
    id: number;
    connector_id: number;
    operation_id: number | null;
    fleet: string | null;
    tag: string | null;
    device_id: number | null;
    api_token_id: number | null;
    allow_proxy: boolean;
    per_minute: number;
    per_month: number;
    created_at: string;
};

export type CreateConnectorGrantInput = {
    connector: string;
    operation?: string;
    fleet?: string;
    tag?: string;
    device?: number;
    api_token?: number;
    allow_proxy: boolean;
    per_minute: number;
    per_month: number;
};

export type ConnectorRequest = {
    id: number;
    connector_id: number;
    operation_id: number | null;
    grant_id: number | null;
    device_id: number | null;
    caller: string;
    method: string;
    path: string;
    status: number;
    error: string;
    duration_ms: number;
    bytes_in: number;
    bytes_out: number;
    created_at: string;
};

export type ConnectorGrantDevice = Pick<Device, 'id' | 'uid' | 'name'>;

export type ConnectorGrantToken = { id: number; name: string; scope: string };

export type ConnectorsProps = {
    connectors: Connector[];
    operations: ConnectorOperation[];
    grants: ConnectorGrant[];
    devices: ConnectorGrantDevice[];
    fleets: string[];
    tags: string[];
    apiTokens: ConnectorGrantToken[];
    canManage: boolean;
};

/** A board with no token waiting for someone to claim it with the code it shows. */
export type DeviceClaim = {
    id: number;
    code: string;
    hardware_id: string;
    name: string;
    platform: string;
    firmware_version: string;
    gateway_device_id: number | null;
    expires_at: string;
    created_at: string;
};

export type AddDeviceProps = {
    fleets: string[];
    /** The team's Argons, which relay Xenons. */
    gateways: Device[];
    /** The team's online devices, which can adopt the boards on their network. */
    adopters: Device[];
    /** A claim code from the link a board printed. */
    code: string;
};

export type DashboardProps = {
    devices: Device[];
    recentEvents: DeviceEvent[];
    stats: Stats;
    fleets: string[];
    releases?: FirmwareRelease[];
    deployments?: OtaDeployment[];
};

export type DeviceShowProps = {
    device: Device;
    variables: Record<string, unknown>;
    recentEvents: DeviceEvent[];
    releases?: FirmwareRelease[];
    deployments?: OtaDeployment[];
    /** The device's fleet with its released firmware; missing for a fleet that no longer exists. */
    fleet?: Fleet;
};

export type TelemetryChannel = {
    name: string;
    latest: { value: number; time: number } | null;
    points: { t: number; v: number }[];
};

export type DeviceSpan = {
    id: number;
    trace_id: string;
    span_id: string;
    parent_id: string;
    name: string;
    started_at: string;
    duration_ms: number;
    status: string;
    message: string;
    attrs: Record<string, unknown> | null;
};

export type DeviceLog = {
    id: number;
    logged_at: string;
    level: string;
    body: string;
    trace_id: string;
    span_id: string;
    attrs: Record<string, unknown> | null;
};

/** A device's charts over a window split into 60 buckets, and its newest spans and logs. Times are Unix ms. */
export type DeviceTelemetry = {
    from: number;
    step: number;
    channels: TelemetryChannel[];
    spans: DeviceSpan[] | null;
    logs: DeviceLog[] | null;
};

export type User = {
    id: number;
    name: string;
    email: string;
};

export type Team = {
    id: number;
    name: string;
    slug: string;
};

export type TeamRole = 'owner' | 'admin' | 'member';

export type Membership = {
    id: number;
    team_id: number;
    user_id: number;
    role: TeamRole;
    created_at: string;
    team?: Team;
    user?: User;
};

export type Auth = {
    user: User | null;
    team?: Team;
    role?: TeamRole;
    memberships?: Membership[];
};

export type TeamInvitation = {
    id: number;
    role: TeamRole;
    expires_at: string;
    created_at: string;
};

export type TokenScope = 'admin' | 'fleet' | 'device' | 'provision';

export type ApiToken = {
    id: number;
    name: string;
    scope: TokenScope;
    device_id: number | null;
    fleet_id: number | null;
    last_used_at: string | null;
    created_at: string;
    /** Set on an app's OAuth token that asked for narrower access than its member's role. */
    permissions?: string[] | null;
    oauth_client_id?: number | null;
    device?: { id: number; name: string };
    fleet?: { id: number; name: string };
};

export type CreateTokenInput = {
    name: string;
    scope: TokenScope;
    fleet_id?: number;
};

export type CreateTokenResponse = {
    token: ApiToken;
    plaintext: string;
};

export type SettingsProps = {
    members: Membership[];
    canManage: boolean;
    invitations?: TeamInvitation[];
    tokens?: ApiToken[];
    fleets?: Fleet[];
    webhooks?: Webhook[];
};

export type WebhookType =
    | 'device.online'
    | 'device.offline'
    | 'device.event'
    | 'ota.failed'
    | 'ota.completed'
    | 'rollout.state_changed';

/** An endpoint Atom posts signed notices to. The signing secret is never returned, only its hint. */
export type Webhook = {
    id: number;
    name: string;
    url: string;
    secret_hint: string;
    types: WebhookType[];
    prefixes: string[];
    device_ids: number[];
    fleets: string[];
    enabled: boolean;
    created_at: string;
};

export type CreateWebhookInput = {
    name: string;
    url: string;
    secret: string;
    prefixes: string[];
};

export type WebhookDelivery = {
    id: number;
    event_id: string;
    type: string;
    attempts: number;
    last_status: number;
    last_error: string;
    delivered_at: string | null;
    failed_at: string | null;
    created_at: string;
};

export type RolloutStatus = 'running' | 'waiting' | 'halted' | 'completed' | 'aborted';

export type WaveStatus = 'pending' | 'installing' | 'soaking' | 'waiting' | 'passed' | 'failed';

export type CheckResult = {
    check: string;
    status: 'pending' | 'passed' | 'failed';
    detail?: string;
    device?: string;
};

/** Where one device in a wave stands: an OTA status, or already_installed / not_offered. */
export type WaveMember = {
    device_id: number;
    name: string;
    online: boolean;
    firmware_version: string;
    deployment_id?: number;
    status: OtaStatus | 'already_installed' | 'not_offered';
    error?: string;
    updated_at?: string;
};

export type RolloutWave = {
    id: number;
    position: number;
    name: string;
    tag: string;
    devices: string[];
    rest: boolean;
    checks: string[];
    soak_seconds: number;
    min_devices: number;
    max_failures: number;
    status: WaveStatus;
    results: CheckResult[];
    members?: WaveMember[];
    started_at: string | null;
    soak_started_at: string | null;
    finished_at: string | null;
    continued_by: string;
    note: string;
};

export type Rollout = {
    id: number;
    uid: string;
    release_id: number;
    release_version?: string;
    fleet: string;
    status: RolloutStatus;
    current_wave: number;
    halted_reason: string;
    created_by: string;
    finished_at: string | null;
    created_at: string;
    updated_at: string;
    waves?: RolloutWave[];
};

export type WaveSpec = {
    name?: string;
    tag?: string;
    devices?: string[];
    rest?: boolean;
    checks: string[];
    soak?: string;
};

export type CreateRolloutInput = {
    release_id: number;
    fleet: string;
    waves: WaveSpec[];
};

export type RolloutsProps = {
    rollouts: Rollout[];
    releases: FirmwareRelease[];
    devices: Device[];
    fleets: string[];
};

export type RolloutShowProps = {
    rollout: Rollout;
};

export type Dashboard = {
    id: number;
    team_id: number;
    name: string;
    spec: import('@json-render/core').Spec | Record<string, never>;
    version: number;
    slug: string | null;
    public: boolean;
    interactive: boolean;
    created_at: string;
    updated_at: string;
};

export type DashboardInput = {
    name: string;
    spec?: Dashboard['spec'];
    slug?: string | null;
    public?: boolean;
    interactive?: boolean;
};

export type DashboardPatchOp = {
    op: 'add' | 'remove' | 'replace' | 'move' | 'copy' | 'test';
    path: string;
    from?: string;
    value?: unknown;
};

export type DashboardUpdate = Partial<DashboardInput> & { version?: number; patch?: DashboardPatchOp[] };

export type DashboardsProps = {
    dashboards: Dashboard[];
    canManage: boolean;
};

export type DashboardShowProps = {
    dashboard: Dashboard;
    devices: Device[];
    canManage: boolean;
};

export type DashboardPublicProps = {
    dashboard: { name: string; slug: string; spec: Dashboard['spec']; interactive: boolean };
    devices: import('@/dashboards/types').DashboardDevice[];
    events: import('@/dashboards/types').DashboardEvent[];
};
