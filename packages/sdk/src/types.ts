export type TokenScope = 'admin' | 'fleet' | 'device' | 'provision';

/** A device that provisioned itself waits in quarantine until approved, like Particle's product quarantine. */
export type DeviceApproval = 'approved' | 'quarantined' | 'denied';

export interface Device {
  id: number;
  uid: string;
  name: string;
  fleet: string;
  platform: string;
  firmware_version: string;
  online: boolean;
  last_seen_at: string | null;
  functions: string[];
  variables: Record<string, unknown>;
  variable_types?: Record<string, VariableType>;
  last_reset_reason?: string;
  safe_mode?: boolean;
  last_disconnect_reason?: string;
  sleeping_until?: string | null;
  /** What the firmware announced it is made of, for building controls. */
  components: DeviceComponent[];
  metadata: Record<string, unknown>;
  /** What the device last reported about itself: chip, network, memory, signal, uptime. */
  info: Record<string, unknown>;
  info_updated_at: string | null;
  tags: string[];
  /** Keeps the firmware flashed to it instead of its fleet's released firmware. */
  development?: boolean;
  /** Pins the device to one release, whatever its fleet runs. */
  locked_release_id?: number | null;
  approval?: DeviceApproval;
  hardware_id?: string | null;
  created_at: string;
  updated_at: string;
}

export type VariableType = 'bool' | 'int' | 'double' | 'string';

export type DeviceCommand =
  | 'reset'
  | 'safe_mode'
  | 'factory_reset'
  | 'setup'
  | 'vitals';

export interface DeviceCommandResult {
  device_id?: number;
  command: DeviceCommand;
  command_id?: string;
  status?: DeviceCommandStatus;
}

/** `sent` until the device answers with `device.command.result`. */
export type DeviceCommandStatus = 'sent' | 'deferred' | 'done' | 'failed' | 'unsupported';

/** A command as stored by the server (`GET /devices/{id}/commands`). */
export interface DeviceCommandRecord {
  id: number;
  device_id: number;
  command_id: string;
  command: DeviceCommand;
  status: DeviceCommandStatus;
  error: string;
  completed_at: string | null;
  created_at: string;
  updated_at: string;
}

/**
 * What a virtual device's `onCommand` handler answers. Returning nothing
 * answers `done`; return `deferred` and later call `commandResult` to finish.
 */
export type DeviceCommandOutcome =
  | Exclude<DeviceCommandStatus, 'sent'>
  | { status: Exclude<DeviceCommandStatus, 'sent'>; error?: string }
  | void;
/**
 * One part of a device, such as a light, a valve or a sensor. `states` maps each role, such as
 * `power` or `brightness`, to the variable that holds it; `function` takes the part's commands.
 */
export interface DeviceComponent {
  name: string;
  type: string;
  function?: string;
  states?: Record<string, string>;
  options?: string[];
  attrs?: Record<string, unknown>;
}

export interface CreateDeviceInput {
  name: string;
  fleet?: string;
  platform?: string;
  firmware_version?: string;
  tags?: string[];
  metadata?: Record<string, unknown>;
}

export interface ListDevicesFilter {
  fleet?: string;
  tag?: string;
  approval?: DeviceApproval;
}

export interface CreateDeviceResponse {
  device: Device;
  token: string;
}

export interface UpdateDeviceInput {
  name?: string;
  fleet?: string;
  platform?: string;
  firmware_version?: string;
  /** Replaces the device's tags. */
  tags?: string[];
  metadata?: Record<string, unknown>;
  /** A development device keeps whatever firmware is flashed to it. */
  development?: boolean;
}

export interface DeviceEvent {
  id: number;
  name: string;
  data: string;
  content_type?: string;
  source_device_id: number | null;
  source_name: string;
  fleet: string;
  ttl_seconds: number;
  private: boolean;
  published_at: string;
}

export interface ListEventsFilter {
  prefix?: string;
  fleet?: string;
  device_id?: number;
  limit?: number;
}

export interface PublishEventOptions {
  fleet?: string;
  /** Seconds; same as `ttl`. */
  ttl_seconds?: number;
  /** Seconds the event stays relevant. Takes precedence over `ttl_seconds`. */
  ttl?: number;
  /**
   * Defaults to `text/plain` on the server. Binary data (Uint8Array or
   * ArrayBuffer) is base64-encoded, as the protocol requires for
   * `application/octet-stream`, `image/jpeg` and `image/png`.
   */
  contentType?: string;
  private?: boolean;
}

export interface VirtualDevicePublishOptions extends PublishEventOptions {
  /** Ask the server for a `publish.ack` and return a promise for it (Particle's WITH_ACK). */
  ack?: boolean;
}

export interface PublishAck {
  ack_id: string;
  ok: boolean;
  event_id?: number;
  error?: string;
}

export interface PresenceEvent {
  device_id: number;
  uid: string;
  online: boolean;
}

export interface VariableResult {
  key: string;
  value: unknown;
}

export interface VariableReadResult {
  key: string;
  value: unknown;
  /** True when the device did not answer and the stored value was returned. */
  cached: boolean;
}

/** Particle diagnostics layout; every key is optional. */
export interface DeviceVitals {
  system?: Record<string, unknown>;
  network?: Record<string, unknown>;
  cloud?: Record<string, unknown>;
  power?: Record<string, unknown>;
  [key: string]: unknown;
}

export interface DeviceVitalsRecord {
  id: number;
  device_id: number;
  /** `{ device: <vitals sent by the device>, service: { cloud: ... } }` */
  payload: {
    device?: DeviceVitals;
    service?: Record<string, unknown>;
  };
  created_at: string;
  updated_at?: string;
}

export interface ListVitalsOptions {
  limit?: number;
}

export type LedgerScope = 'device' | 'fleet' | 'team';
export type LedgerDirection = 'cloud_to_device' | 'device_to_cloud';
export type LedgerSetMode = 'replace' | 'merge';

export interface Ledger {
  id: number;
  team_id?: number;
  name: string;
  description: string;
  scope: LedgerScope;
  direction: LedgerDirection;
  created_at: string;
  updated_at: string;
}

export interface CreateLedgerInput {
  name: string;
  description?: string;
  scope: LedgerScope;
  direction: LedgerDirection;
}

export interface UpdateLedgerInput {
  description: string;
}

export interface LedgerInstance {
  id: number;
  team_id?: number;
  ledger_id: number;
  /** Device UID, fleet name, or `team`. */
  scope: string;
  data: Record<string, unknown>;
  updated_by?: string;
  created_at: string;
  updated_at: string;
}

export interface SetLedgerInstanceOptions {
  mode?: LedgerSetMode;
}

export interface CallFunctionOptions {
  timeout_ms?: number;
}

export interface FunctionCallResult {
  call_id: string;
  device_id: number;
  name: string;
  return_value: unknown;
  error?: string;
}

export interface InvokeOptions {
  /** Most bytes of `data` to send back: default 1024, at most 16384 and the operation's own limit. */
  maxBytes?: number;
}

/** What a connector operation answered, from `connector.result` or `POST /operations/{name}/invocations`. */
export interface ConnectorResult {
  ok: boolean;
  /** The provider's HTTP status, or 0 when the call never reached it. */
  status: number;
  /** JSON when it fits in `maxBytes`, otherwise text cut to fit with `truncated: true`. */
  data: unknown;
  truncated: boolean;
  /** Empty when `ok`. */
  error: string;
}

export interface ApiToken {
  id: number;
  name: string;
  scope: TokenScope;
  device_id: number | null;
  /** The fleet a fleet token or provisioning key is bound to. */
  fleet_id?: number | null;
  last_used_at?: string | null;
  created_at?: string;
  updated_at?: string;
}

export interface CreateTokenInput {
  name: string;
  scope: TokenScope;
  device_id?: number;
  /** Binds a fleet token to one fleet. Required for provisioning keys. */
  fleet_id?: number;
}

export interface CreateTokenResponse {
  token: ApiToken;
  plaintext: string;
}

export type OtaDeploymentStatus =
  | 'pending'
  | 'dispatched'
  | 'deferred'
  | 'downloading'
  /** Downloaded and verified; waiting for the device's update policy (reason in error_message). */
  | 'staged'
  | 'flashing'
  | 'rebooting'
  | 'succeeded'
  | 'failed'
  | (string & {});

export interface FirmwareRelease {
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
}

export interface ListReleasesFilter {
  fleet?: string;
  platform?: string;
}

export interface UploadReleaseInput {
  file: Blob | Uint8Array | ArrayBuffer;
  filename?: string;
  version: string;
  platform?: string;
  fleet?: string;
  notes?: string;
}

export interface OtaDeployment {
  id: number;
  uid: string;
  release_id: number;
  device_id: number;
  status: OtaDeploymentStatus;
  progress: number;
  error_message: string;
  started_at: string | null;
  completed_at: string | null;
  created_at: string;
  updated_at: string;
}

export interface ListOtaDeploymentsFilter {
  device_id?: number;
  release_id?: number;
  limit?: number;
}

export interface DeployToDeviceResult {
  deployment: OtaDeployment;
  dispatched: boolean;
}

export interface DeployToDeviceOptions {
  /** Install even while the device has updates disabled. */
  force?: boolean;
}

export interface DeployToFleetOptions {
  online_only?: boolean;
  /** Install even while devices have updates disabled. */
  force?: boolean;
}

export interface DeployToFleetResult {
  deployments: OtaDeployment[];
  dispatched_count: number;
}

export interface ApplyOtaResult {
  sent: boolean;
}

export type RolloutStatus =
  | 'running'
  | 'waiting'
  | 'halted'
  | 'completed'
  | 'aborted'
  | (string & {});

export type RolloutWaveStatus =
  | 'pending'
  | 'installing'
  | 'soaking'
  | 'waiting'
  | 'passed'
  | 'failed'
  | (string & {});

/** One wave as a caller describes it when creating a rollout. Set exactly one of tag, devices, or rest. */
export interface WaveSpec {
  name?: string;
  tag?: string;
  /** Device names or UIDs. */
  devices?: string[];
  /** Every remaining device in the fleet; last wave only. */
  rest?: boolean;
  checks?: string[];
  /** Such as 30m, 2h, or 1d. */
  soak?: string;
  min_devices?: number;
  max_failures?: number;
  /** Such as 24h. */
  install_timeout?: string;
}

export interface CreateRolloutInput {
  release_id: number;
  fleet?: string;
  waves: WaveSpec[];
}

export interface ListRolloutsFilter {
  status?: RolloutStatus;
  release_id?: number;
  limit?: number;
}

export interface GetRolloutOptions {
  /** Seconds (server caps it at 25) to hold the request while the rollout is running. */
  wait?: number;
}

export interface RolloutCheckResult {
  check: string;
  status: 'pending' | 'passed' | 'failed' | (string & {});
  detail?: string;
  device?: string;
}

export interface RolloutWaveMember {
  device_id: number;
  name: string;
  online: boolean;
  firmware_version: string;
  deployment_id?: number;
  /** An OTA deployment status, already_installed, or not_offered. */
  status: string;
  error?: string;
  updated_at?: string;
}

export interface RolloutWave {
  id: number;
  rollout_id: number;
  position: number;
  name: string;
  tag: string;
  devices: string[];
  rest: boolean;
  checks: string[];
  soak_seconds: number;
  min_devices: number;
  max_failures: number;
  install_timeout_seconds: number;
  status: RolloutWaveStatus;
  member_ids: number[];
  results: RolloutCheckResult[];
  started_at: string | null;
  soak_started_at: string | null;
  finished_at: string | null;
  continued_by: string;
  note: string;
  members?: RolloutWaveMember[];
  created_at: string;
  updated_at: string;
}

export interface Rollout {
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
  waves?: RolloutWave[];
  created_at: string;
  updated_at: string;
}

export interface OtaStatusEvent {
  deployment_id: number;
  device_id: number;
  release_id: number;
  status: OtaDeploymentStatus;
  progress: number;
  error?: string;
}

export type ConnectionState =
  | 'disconnected'
  | 'connecting'
  | 'connected'
  | 'reconnecting';

export type EventHandler = (event: DeviceEvent) => void;
export type PresenceHandler = (presence: PresenceEvent) => void;
export type OtaStatusHandler = (status: OtaStatusEvent) => void;
export type DeviceUpdate = Omit<DeviceUpdateWSFrame, 'type'>;
export type DeviceUpdateHandler = (update: DeviceUpdate) => void;

export interface SubscribeOptions {
  fleet?: string;
  signal?: AbortSignal;
}

export interface SSEOptions {
  fleet?: string;
  signal?: AbortSignal;
  onOpen?: () => void;
  onError?: (error: Error) => void;
}

export interface SSEStreamHandle {
  readonly controller: AbortController;
  readonly done: Promise<void>;
  close(): void;
  abort(): void;
}

export interface WebSocketLike {
  readonly readyState: number;
  send(data: string): void;
  close(code?: number, reason?: string): void;
  addEventListener(type: 'open', listener: (ev: unknown) => void): void;
  addEventListener(
    type: 'message',
    listener: (ev: { data: unknown }) => void,
  ): void;
  addEventListener(
    type: 'close',
    listener: (ev: { code?: number; reason?: string }) => void,
  ): void;
  addEventListener(type: 'error', listener: (ev: unknown) => void): void;
}

export interface WebSocketConstructor {
  new (url: string): WebSocketLike;
  readonly OPEN?: number;
}

export interface AtomOptions {
  baseUrl: string;
  token: string;
  fetchImpl?: typeof fetch;
  WebSocketImpl?: WebSocketConstructor;
  reconnect?: boolean;
  reconnectBaseDelayMs?: number;
  reconnectMaxDelayMs?: number;
  pingIntervalMs?: number;
  onConnectionStateChange?: (state: ConnectionState) => void;
  onError?: (error: Error) => void;
}

export type VirtualDeviceFunctionHandler = (
  arg: string,
) => unknown | Promise<unknown>;

/**
 * A variable value, or a getter (sync or async) that computes it each time
 * the cloud reads the variable.
 */
export type VirtualDeviceVariable =
  | unknown
  | (() => unknown | Promise<unknown>);

export interface ServerLimits {
  max_event_name?: number;
  max_event_data?: number;
  max_variable_name?: number;
  max_variable_value?: number;
  max_function_name?: number;
  max_function_arg?: number;
  max_ledger_data?: number;
  publish_burst?: number;
  publish_per_second?: number;
  [key: string]: number | undefined;
}

export interface VirtualDeviceConnectedInfo {
  clientId: string;
  deviceId?: number;
  serverTimeMs?: number;
  keepaliveSeconds?: number;
  limits?: ServerLimits;
}

export type GoodbyeReason = 'sleep' | 'reset' | 'ota' | 'user' | 'safe_mode';

export interface LedgerSync {
  name: string;
  scope: string;
  data: Record<string, unknown>;
  updated_at?: string;
}

export interface VirtualDeviceLedger {
  readonly name: string;
  /** Last contents received from `ledger.sync` or written with `set`. */
  readonly data: Record<string, unknown> | undefined;
  /** Ask the cloud for the current contents; resolves on the next `ledger.sync` for this ledger. */
  get(): Promise<Record<string, unknown>>;
  /** Write this device's instance of a device-to-cloud ledger; resolves on `ledger.ack`. */
  set(data: Record<string, unknown>, opts?: SetLedgerInstanceOptions): Promise<void>;
  onSync(handler: (sync: LedgerSync) => void): () => void;
}

export interface VirtualDeviceOptions {
  firmwareVersion?: string;
  variables?: Record<string, VirtualDeviceVariable>;
  /** Overrides the types inferred from variable values. */
  variableTypes?: Record<string, VariableType>;
  functions?: Record<string, VirtualDeviceFunctionHandler>;
  /** Free-form description of the device (platform, chip, SDK version, …), merged into `device.info` (the hello's `info` wins). */
  system?: Record<string, unknown>;
  /** Sent on the first hello only, like a device just after boot. */
  resetReason?: string;
  safeMode?: boolean;
  /** Parts to announce so the console shows controls for them; `states` name variables above. */
  components?: DeviceComponent[];
  reconnect?: boolean;
  reconnectBaseDelayMs?: number;
  reconnectMaxDelayMs?: number;
  /** Defaults to the server's `keepalive_s`. */
  pingIntervalMs?: number;
  onConnected?: (info: VirtualDeviceConnectedInfo) => void;
  onDisconnected?: () => void;
  onError?: (error: Error) => void;
  onSignal?: (on: boolean) => void;
  onCommand?: (
    command: DeviceCommand,
    commandId: string,
  ) => DeviceCommandOutcome | Promise<DeviceCommandOutcome>;
}

export interface VirtualDeviceHandle {
  readonly connected: boolean;
  /** From the server's `connected` frame. */
  readonly limits: ServerLimits | undefined;
  /** From the server's `connected` frame. */
  readonly keepaliveSeconds: number | undefined;
  ready(): Promise<void>;
  setVariable(key: string, value: VirtualDeviceVariable): void;
  publish(
    name: string,
    data: unknown,
    opts: VirtualDevicePublishOptions & { ack: true },
  ): Promise<PublishAck>;
  publish(name: string, data: unknown, opts?: VirtualDevicePublishOptions): void;
  subscribe(
    prefix: string,
    handler: EventHandler,
    opts?: SubscribeOptions,
  ): () => void;
  onPresence(handler: PresenceHandler): () => void;
  /** Resolves with the cloud's Unix time in milliseconds. */
  syncTime(): Promise<number>;
  sendVitals(vitals: DeviceVitals): void;
  /** Set this connection's keepalive (5–3600 s); the ping interval follows unless `pingIntervalMs` was set. */
  keepAlive(seconds: number): void;
  /** Report what happened to a command, e.g. `done` after one answered `deferred`. */
  commandResult(
    commandId: string,
    command: DeviceCommand,
    status: Exclude<DeviceCommandStatus, 'sent'>,
    error?: string,
  ): void;
  /** Send `device.goodbye`, then disconnect. */
  goodbye(reason: GoodbyeReason, sleepSeconds?: number): void;
  ledger(name: string): VirtualDeviceLedger;
  /**
   * Run a connector operation in the cloud; resolves on `connector.result`, also when `ok` is false,
   * and rejects after 45 s or on disconnect. The server runs at most 4 at once per connection.
   */
  invoke(
    operation: string,
    args?: Record<string, unknown>,
    opts?: InvokeOptions,
  ): Promise<ConnectorResult>;
  disconnect(): void;
}

// Client -> Server WebSocket frames
export interface SubscribeWSFrame {
  type: 'subscribe';
  prefix: string;
  fleet?: string;
}

export interface UnsubscribeWSFrame {
  type: 'unsubscribe';
  prefix: string;
}

export interface PublishWSFrame {
  type: 'publish';
  name: string;
  data: string;
  content_type?: string;
  ttl?: number;
  fleet?: string;
  private?: boolean;
  ack_id?: string;
}

export interface DeviceHelloWSFrame {
  type: 'device.hello';
  variables?: Record<string, unknown>;
  variable_types?: Record<string, VariableType>;
  functions?: string[];
  firmware_version?: string;
  info?: Record<string, unknown>;
  system?: Record<string, unknown>;
  reset_reason?: string;
  reset_reason_data?: unknown;
  safe_mode?: boolean;
  components?: DeviceComponent[];
}

export interface VariableSetWSFrame {
  type: 'variable.set';
  key: string;
  value: unknown;
}

export interface VariableValueWSFrame {
  type: 'variable.value';
  request_id: string;
  key: string;
  value: unknown;
  error?: string;
}

export interface FunctionResultWSFrame {
  type: 'function.result';
  call_id: string;
  return_value: unknown;
  error?: string;
}

export interface PingWSFrame {
  type: 'ping';
}

export interface KeepaliveWSFrame {
  type: 'keepalive';
  seconds: number;
}

export interface DeviceVitalsWSFrame {
  type: 'device.vitals';
  vitals: DeviceVitals;
}

export interface DeviceCommandResultWSFrame {
  type: 'device.command.result';
  command_id: string;
  command: DeviceCommand;
  status: Exclude<DeviceCommandStatus, 'sent'>;
  error?: string;
}

export interface DeviceGoodbyeWSFrame {
  type: 'device.goodbye';
  reason: GoodbyeReason;
  sleep_seconds?: number;
}

export interface TimeSyncWSFrame {
  type: 'time.sync';
  request_id: string;
}

export interface LedgerGetWSFrame {
  type: 'ledger.get';
  name: string;
}

export interface LedgerSetWSFrame {
  type: 'ledger.set';
  name: string;
  data: Record<string, unknown>;
  set_mode?: LedgerSetMode;
  request_id?: string;
}

export interface ConnectorInvokeWSFrame {
  type: 'connector.invoke';
  request_id: string;
  operation: string;
  args: Record<string, unknown>;
  max_bytes?: number;
}

export type ClientWSFrame =
  | SubscribeWSFrame
  | UnsubscribeWSFrame
  | PublishWSFrame
  | DeviceHelloWSFrame
  | VariableSetWSFrame
  | VariableValueWSFrame
  | FunctionResultWSFrame
  | PingWSFrame
  | KeepaliveWSFrame
  | DeviceVitalsWSFrame
  | DeviceGoodbyeWSFrame
  | DeviceCommandResultWSFrame
  | TimeSyncWSFrame
  | LedgerGetWSFrame
  | LedgerSetWSFrame
  | ConnectorInvokeWSFrame;

// Server -> Client WebSocket frames
export interface ConnectedWSFrame {
  type: 'connected';
  client_id?: string;
  device_id?: number;
  server_time_ms?: number;
  keepalive_s?: number;
  limits?: ServerLimits;
}

export interface VariableGetWSFrame {
  type: 'variable.get';
  request_id: string;
  key: string;
}

export interface DeviceSignalWSFrame {
  type: 'device.signal';
  signal: boolean;
}

export interface DeviceCommandWSFrame {
  type: 'device.command';
  command: DeviceCommand;
  command_id: string;
}

export interface TimeWSFrame {
  type: 'time';
  unix_ms: number;
  request_id: string;
}

export interface LedgerSyncWSFrame {
  type: 'ledger.sync';
  name: string;
  scope: string;
  data: Record<string, unknown>;
  updated_at?: string;
}

export interface LedgerAckWSFrame {
  type: 'ledger.ack';
  request_id: string;
  name: string;
  ok: boolean;
  error?: string;
}

export interface PublishAckWSFrame {
  type: 'publish.ack';
  ack_id: string;
  ok: boolean;
  error?: string;
  event_id?: number;
}

export interface ConnectorResultWSFrame {
  type: 'connector.result';
  request_id: string;
  ok: boolean;
  status: number;
  data: unknown;
  truncated: boolean;
  error?: string;
}

export interface EventWSFrame {
  type: 'event';
  event: DeviceEvent;
}

export interface FunctionCallWSFrame {
  type: 'function.call';
  call_id: string;
  name: string;
  arg: string;
}

export interface PresenceWSFrame {
  type: 'presence';
  device_id: number;
  uid: string;
  online: boolean;
}

export interface OtaStatusWSFrame {
  type: 'ota.status';
  deployment_id: number;
  device_id: number;
  release_id: number;
  status: OtaDeploymentStatus;
  progress: number;
  error?: string;
}

/** A device's variables, functions or components changed. Sent to the team's observers. */
export interface DeviceUpdateWSFrame {
  type: 'device.update';
  device_id: number;
  variables?: Record<string, unknown>;
  functions?: string[];
  components?: DeviceComponent[];
}

export interface PongWSFrame {
  type: 'pong';
}

export interface ErrorWSFrame {
  type: 'error';
  message: string;
}

export type ServerWSFrame =
  | ConnectedWSFrame
  | EventWSFrame
  | FunctionCallWSFrame
  | PresenceWSFrame
  | OtaStatusWSFrame
  | DeviceUpdateWSFrame
  | PongWSFrame
  | ErrorWSFrame
  | VariableGetWSFrame
  | DeviceSignalWSFrame
  | DeviceCommandWSFrame
  | TimeWSFrame
  | LedgerSyncWSFrame
  | LedgerAckWSFrame
  | PublishAckWSFrame
  | ConnectorResultWSFrame;

/** A group of devices that share a platform and released firmware, like a Particle product. */
export interface Fleet {
  id: number;
  name: string;
  description: string;
  platform: string;
  /** The release every device in the fleet is kept on, except development and locked devices. */
  firmware_release_id: number | null;
  firmware_release?: FirmwareRelease;
  /** Devices that provision themselves skip quarantine. */
  auto_approve: boolean;
  device_count: number;
  online_count: number;
  up_to_date_count: number;
  development_count: number;
  locked_count: number;
  quarantined_count: number;
  created_at: string;
  updated_at: string;
}

export interface CreateFleetInput {
  name: string;
  description?: string;
  platform?: string;
  auto_approve?: boolean;
}

export type UpdateFleetInput = Partial<CreateFleetInput>;

export interface FleetFirmwareResult {
  fleet: Fleet;
  /** Updates started now; devices that are offline get theirs when they reconnect. */
  deployments: OtaDeployment[];
}

export interface AddFleetDevicesResult {
  devices: Device[];
  deployments: OtaDeployment[];
}

export interface FirmwareLockResult {
  device: Device;
  /** The update to the locked release, when the device doesn't run it yet. */
  deployment: OtaDeployment | null;
}

export interface ProvisionInput {
  /** A stable hardware identifier, such as the Wi-Fi MAC address. */
  hardware_id: string;
  name?: string;
  platform?: string;
  firmware_version?: string;
}

export interface AcceptClaimInput {
  /** The code a board without a token prints while it waits, such as `BCDF-GHJK`. */
  code: string;
  name?: string;
  fleet?: string;
}

export interface ProvisionResult {
  device: Device;
  /** The device token to connect with. */
  token: string;
  approval: DeviceApproval;
}
