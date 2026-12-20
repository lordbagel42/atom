import { AtomError } from './errors.js';
import { startSSEStream } from './sse.js';
import type {
  AddFleetDevicesResult,
  ApiToken,
  CreateFleetInput,
  FirmwareLockResult,
  Fleet,
  FleetFirmwareResult,
  ProvisionInput,
  ProvisionResult,
  AcceptClaimInput,
  UpdateFleetInput,
  ApplyOtaResult,
  CallFunctionOptions,
  ClientWSFrame,
  ConnectionState,
  ConnectorResult,
  CreateDeviceInput,
  CreateDeviceResponse,
  CreateLedgerInput,
  CreateRolloutInput,
  CreateTokenInput,
  CreateTokenResponse,
  DeployToDeviceOptions,
  DeployToDeviceResult,
  DeployToFleetOptions,
  DeployToFleetResult,
  Device,
  DeviceCommand,
  DeviceCommandResult,
  DeviceCommandRecord,
  DeviceCommandStatus,
  DeviceEvent,
  AtomOptions,
  DeviceVitals,
  DeviceVitalsRecord,
  EventHandler,
  FirmwareRelease,
  FunctionCallResult,
  FunctionCallWSFrame,
  GetRolloutOptions,
  GoodbyeReason,
  InvokeOptions,
  Ledger,
  LedgerInstance,
  LedgerSync,
  LedgerSyncWSFrame,
  ListDevicesFilter,
  ListEventsFilter,
  ListOtaDeploymentsFilter,
  ListReleasesFilter,
  ListRolloutsFilter,
  ListVitalsOptions,
  OtaDeployment,
  OtaStatusHandler,
  DeviceUpdateHandler,
  PresenceHandler,
  PublishAck,
  PublishEventOptions,
  Rollout,
  ServerLimits,
  SetLedgerInstanceOptions,
  SSEOptions,
  SSEStreamHandle,
  ServerWSFrame,
  SubscribeOptions,
  UpdateDeviceInput,
  UpdateLedgerInput,
  UploadReleaseInput,
  VariableGetWSFrame,
  VariableReadResult,
  VariableResult,
  VariableType,
  VirtualDeviceHandle,
  VirtualDeviceLedger,
  VirtualDeviceOptions,
  VirtualDevicePublishOptions,
  WebSocketConstructor,
  WebSocketLike,
} from './types.js';

const WS_OPEN = 1;

interface SubscriptionEntry {
  id: number;
  prefix: string;
  fleet?: string;
  handler: EventHandler;
}

const WS_REQUEST_TIMEOUT_MS = 20_000;
// The server gives a provider up to 30 s, so a connector call waits longer than other replies.
const CONNECTOR_TIMEOUT_MS = 45_000;
const DEFAULT_KEEPALIVE_S = 25;

function serializeEventData(data: unknown): string {
  if (typeof data === 'string') {
    return data;
  }
  if (data === undefined) {
    return '';
  }
  if (data instanceof ArrayBuffer || ArrayBuffer.isView(data)) {
    const bytes =
      data instanceof ArrayBuffer
        ? new Uint8Array(data)
        : new Uint8Array(data.buffer, data.byteOffset, data.byteLength);
    let binary = '';
    for (const byte of bytes) {
      binary += String.fromCharCode(byte);
    }
    return btoa(binary);
  }
  return JSON.stringify(data);
}

function inferVariableType(value: unknown): VariableType | undefined {
  switch (typeof value) {
    case 'boolean':
      return 'bool';
    case 'number':
      return Number.isInteger(value) ? 'int' : 'double';
    case 'string':
      return 'string';
    default:
      return undefined;
  }
}

function unwrap<T>(res: unknown, key: string): T {
  return (isRecord(res) && key in res && isRecord(res[key])
    ? res[key]
    : res) as T;
}

function toConnectorResult(res: {
  ok: boolean;
  status: number;
  data: unknown;
  truncated: boolean;
  error?: string;
}): ConnectorResult {
  return {
    ok: res.ok,
    status: res.status,
    data: res.data,
    truncated: res.truncated,
    error: res.error ?? '',
  };
}

function devicePath(id: number | string): string {
  return `/api/v1/devices/${encodeURIComponent(String(id))}`;
}

function ledgerPath(name: string): string {
  return `/api/v1/ledgers/${encodeURIComponent(name)}`;
}

function matchesSubscription(
  event: DeviceEvent,
  prefix: string,
  fleet?: string,
): boolean {
  if (fleet && event.fleet !== fleet) {
    return false;
  }
  if (prefix === '' || prefix === '*') {
    return true;
  }
  return event.name.startsWith(prefix);
}

function toWebSocketBaseUrl(httpBaseUrl: string): string {
  if (httpBaseUrl.startsWith('https://')) {
    return `wss://${httpBaseUrl.slice('https://'.length)}`;
  }
  if (httpBaseUrl.startsWith('http://')) {
    return `ws://${httpBaseUrl.slice('http://'.length)}`;
  }
  if (httpBaseUrl.startsWith('ws://') || httpBaseUrl.startsWith('wss://')) {
    return httpBaseUrl;
  }
  return `ws://${httpBaseUrl}`;
}

async function decodeWSMessageData(data: unknown): Promise<string | null> {
  if (typeof data === 'string') {
    return data;
  }
  if (data instanceof ArrayBuffer) {
    return new TextDecoder().decode(new Uint8Array(data));
  }
  if (ArrayBuffer.isView(data)) {
    return new TextDecoder().decode(
      new Uint8Array(data.buffer, data.byteOffset, data.byteLength),
    );
  }
  if (typeof Blob !== 'undefined' && data instanceof Blob) {
    return await data.text();
  }
  return null;
}

function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === 'object' && value !== null;
}

export class Atom {
  private readonly baseUrl: string;
  private readonly token: string;
  private readonly fetchImpl: typeof fetch;
  private readonly WebSocketImpl?: WebSocketConstructor;
  private readonly reconnectEnabled: boolean;
  private readonly reconnectBaseDelayMs: number;
  private readonly reconnectMaxDelayMs: number;
  private readonly pingIntervalMs: number;
  private readonly pingIntervalExplicit: boolean;
  private readonly onConnectionStateChange?: (state: ConnectionState) => void;
  private readonly onError?: (error: Error) => void;

  // Shared WebSocket state for subscribe() / onPresence() / onOtaStatus()
  private ws: WebSocketLike | null = null;
  private state: ConnectionState = 'disconnected';
  private manuallyDisconnected = false;
  private reconnectAttempt = 0;
  private reconnectTimer: ReturnType<typeof setTimeout> | null = null;
  private pingTimer: ReturnType<typeof setInterval> | null = null;
  private nextSubId = 1;
  private readonly subscriptions = new Map<number, SubscriptionEntry>();
  private readonly presenceHandlers = new Set<PresenceHandler>();
  private readonly otaStatusHandlers = new Set<OtaStatusHandler>();
  private readonly deviceUpdateHandlers = new Set<DeviceUpdateHandler>();

  readonly devices: {
    list: (filters?: ListDevicesFilter) => Promise<Device[]>;
    create: (input: CreateDeviceInput) => Promise<CreateDeviceResponse>;
    get: (id: number | string) => Promise<Device>;
    update: (
      id: number | string,
      patch: UpdateDeviceInput,
    ) => Promise<Device>;
    delete: (id: number | string) => Promise<void>;
    /** Start (`true`) or stop the identify blink. Fails with 503 when the device is offline. */
    signal: (id: number | string, on: boolean) => Promise<void>;
    /** Send a `device.command`. Fails with 503 when the device is offline. */
    command: (
      id: number | string,
      command: DeviceCommand,
    ) => Promise<DeviceCommandResult>;
    /** Recent commands, newest first, with what the device answered. */
    commands: (id: number | string) => Promise<DeviceCommandRecord[]>;
    /** Pin a device to a release, like Particle's per-device firmware lock. */
    lock: (id: number | string, releaseId: number) => Promise<FirmwareLockResult>;
    /** Let a locked device follow its fleet's released firmware again. */
    unlock: (id: number | string) => Promise<FirmwareLockResult>;
    /** Let a quarantined or denied device connect. */
    approve: (id: number | string) => Promise<Device>;
    /** Keep a device from connecting or provisioning itself again. */
    deny: (id: number | string) => Promise<Device>;
    /** Register this device with a fleet's provisioning key; construct the client with that key as its token. */
    provision: (input: ProvisionInput) => Promise<ProvisionResult>;
    /** Add a board that is waiting with a claim code to this team. */
    acceptClaim: (input: AcceptClaimInput) => Promise<Device>;
  };

  /** Groups of devices that share released firmware, like Particle products. */
  readonly fleets: {
    list: () => Promise<Fleet[]>;
    get: (name: string) => Promise<Fleet>;
    create: (input: CreateFleetInput) => Promise<Fleet>;
    update: (name: string, patch: UpdateFleetInput) => Promise<Fleet>;
    /** Fails with 409 while the fleet has devices. */
    delete: (name: string) => Promise<void>;
    /** Make a release the firmware every device in the fleet runs. */
    release: (name: string, releaseId: number) => Promise<FleetFirmwareResult>;
    /** Stop keeping the fleet's devices on its released firmware. */
    unrelease: (name: string) => Promise<Fleet>;
    /** Move devices into the fleet; they start updating to its released firmware. */
    addDevices: (name: string, deviceIds: number[]) => Promise<AddFleetDevicesResult>;
  };

  readonly vitals: {
    /** Stored vitals, newest first. */
    list: (
      deviceId: number | string,
      opts?: ListVitalsOptions,
    ) => Promise<DeviceVitalsRecord[]>;
    /** Ask an online device to send fresh vitals. */
    refresh: (deviceId: number | string) => Promise<void>;
  };

  readonly ledgers: {
    list: () => Promise<Ledger[]>;
    get: (name: string) => Promise<Ledger>;
    create: (input: CreateLedgerInput) => Promise<Ledger>;
    update: (name: string, patch: UpdateLedgerInput) => Promise<Ledger>;
    delete: (name: string) => Promise<void>;
    instances: {
      list: (name: string) => Promise<LedgerInstance[]>;
      /** `scope` is a device UID, a fleet name, or `team`. */
      get: (name: string, scope: string) => Promise<LedgerInstance>;
      set: (
        name: string,
        scope: string,
        data: Record<string, unknown>,
        opts?: SetLedgerInstanceOptions,
      ) => Promise<LedgerInstance>;
      delete: (name: string, scope: string) => Promise<void>;
    };
  };

  readonly events: {
    list: (filters?: ListEventsFilter) => Promise<DeviceEvent[]>;
    publish: (
      name: string,
      data: unknown,
      opts?: PublishEventOptions,
    ) => Promise<DeviceEvent>;
  };

  readonly variables: {
    getAll: (deviceId: number | string) => Promise<Record<string, unknown>>;
    /** Read one variable live from the device, falling back to the stored value (`cached: true`). */
    get: (deviceId: number | string, key: string) => Promise<VariableReadResult>;
    set: (
      deviceId: number | string,
      key: string,
      value: unknown,
    ) => Promise<VariableResult>;
  };

  readonly functions: {
    call: (
      deviceId: number | string,
      name: string,
      arg?: string,
      opts?: CallFunctionOptions,
    ) => Promise<FunctionCallResult>;
  };

  /** Connector operations the team saved; the cloud calls the provider with the team's credential. */
  readonly operations: {
    /**
     * Run an operation by name. Resolves also when the provider failed (`ok: false`); throws
     * `AtomError` with 403 without a grant, 404 for an unknown operation, 422 for a missing
     * argument, and 429 over a grant's limits.
     */
    invoke: (
      name: string,
      args?: Record<string, unknown>,
      opts?: InvokeOptions,
    ) => Promise<ConnectorResult>;
  };

  readonly tokens: {
    create: (input: CreateTokenInput) => Promise<CreateTokenResponse>;
    list: () => Promise<ApiToken[]>;
    delete: (id: number | string) => Promise<void>;
  };

  readonly releases: {
    list: (filters?: ListReleasesFilter) => Promise<FirmwareRelease[]>;
    get: (id: number | string) => Promise<FirmwareRelease>;
    upload: (input: UploadReleaseInput) => Promise<FirmwareRelease>;
    delete: (id: number | string) => Promise<void>;
    binaryUrl: (id: number | string) => string;
  };

  readonly ota: {
    list: (filters?: ListOtaDeploymentsFilter) => Promise<OtaDeployment[]>;
    forDevice: (deviceId: number | string) => Promise<OtaDeployment[]>;
    deployToDevice: (
      deviceId: number | string,
      releaseId: number,
      opts?: DeployToDeviceOptions,
    ) => Promise<DeployToDeviceResult>;
    deployToFleet: (
      fleet: string,
      releaseId: number,
      opts?: DeployToFleetOptions,
    ) => Promise<DeployToFleetResult>;
    apply: (deploymentId: number | string) => Promise<ApplyOtaResult>;
  };

  readonly rollouts: {
    list: (filters?: ListRolloutsFilter) => Promise<Rollout[]>;
    get: (id: number | string, opts?: GetRolloutOptions) => Promise<Rollout>;
    create: (input: CreateRolloutInput) => Promise<Rollout>;
    continue: (id: number | string, note?: string) => Promise<Rollout>;
    abort: (id: number | string, note?: string) => Promise<Rollout>;
  };

  constructor(options: AtomOptions) {
    if (!options.baseUrl) {
      throw new Error('Atom requires a non-empty baseUrl');
    }
    if (!options.token) {
      throw new Error('Atom requires a non-empty token');
    }

    this.baseUrl = options.baseUrl.replace(/\/+$/, '');
    this.token = options.token;
    this.fetchImpl =
      options.fetchImpl ??
      ((input, init) => {
        if (typeof globalThis.fetch !== 'function') {
          throw new Error(
            'Global fetch is not available. Pass fetchImpl in AtomOptions.',
          );
        }
        return globalThis.fetch(input, init);
      });
    this.WebSocketImpl =
      options.WebSocketImpl ??
      (typeof globalThis.WebSocket === 'function'
        ? (globalThis.WebSocket as unknown as WebSocketConstructor)
        : undefined);
    this.reconnectEnabled = options.reconnect ?? true;
    this.reconnectBaseDelayMs = options.reconnectBaseDelayMs ?? 250;
    this.reconnectMaxDelayMs = options.reconnectMaxDelayMs ?? 15_000;
    this.pingIntervalMs = options.pingIntervalMs ?? 30_000;
    this.pingIntervalExplicit = options.pingIntervalMs !== undefined;
    this.onConnectionStateChange = options.onConnectionStateChange;
    this.onError = options.onError;

    this.devices = {
      list: async (filters?: ListDevicesFilter): Promise<Device[]> => {
        const params = new URLSearchParams();
        if (filters?.fleet !== undefined && filters.fleet !== '') {
          params.set('fleet', filters.fleet);
        }
        if (filters?.tag !== undefined && filters.tag !== '') {
          params.set('tag', filters.tag);
        }
        if (filters?.approval !== undefined) {
          params.set('approval', filters.approval);
        }
        const qs = params.toString();
        const res = await this.request<{ devices: Device[] }>(
          'GET',
          qs ? `/api/v1/devices?${qs}` : '/api/v1/devices',
        );
        return res.devices;
      },
      create: async (
        input: CreateDeviceInput,
      ): Promise<CreateDeviceResponse> => {
        return await this.request<CreateDeviceResponse>(
          'POST',
          '/api/v1/devices',
          input,
        );
      },
      get: async (id: number | string): Promise<Device> => {
        const res = await this.request<{ device: Device } | Device>(
          'GET',
          `/api/v1/devices/${encodeURIComponent(String(id))}`,
        );
        return isRecord(res) && 'device' in res && isRecord(res.device)
          ? (res.device as unknown as Device)
          : (res as Device);
      },
      update: async (
        id: number | string,
        patch: UpdateDeviceInput,
      ): Promise<Device> => {
        const res = await this.request<{ device: Device } | Device>(
          'PATCH',
          `/api/v1/devices/${encodeURIComponent(String(id))}`,
          patch,
        );
        return isRecord(res) && 'device' in res && isRecord(res.device)
          ? (res.device as unknown as Device)
          : (res as Device);
      },
      delete: async (id: number | string): Promise<void> => {
        await this.request<void>(
          'DELETE',
          `/api/v1/devices/${encodeURIComponent(String(id))}`,
        );
      },
      signal: async (id: number | string, on: boolean): Promise<void> => {
        await this.request<unknown>('PUT', `${devicePath(id)}/signal`, {
          signal: on,
        });
      },
      command: async (
        id: number | string,
        command: DeviceCommand,
      ): Promise<DeviceCommandResult> => {
        const res = await this.request<DeviceCommandResult | undefined>(
          'POST',
          `${devicePath(id)}/commands`,
          { command },
        );
        return res ?? { command };
      },
      commands: async (id: number | string): Promise<DeviceCommandRecord[]> => {
        const res = await this.request<{ commands: DeviceCommandRecord[] }>(
          'GET',
          `${devicePath(id)}/commands`,
        );
        return res.commands;
      },
      lock: async (id: number | string, releaseId: number): Promise<FirmwareLockResult> => {
        return await this.request<FirmwareLockResult>('PUT', `${devicePath(id)}/firmware-lock`, {
          release_id: releaseId,
        });
      },
      unlock: async (id: number | string): Promise<FirmwareLockResult> => {
        return await this.request<FirmwareLockResult>('DELETE', `${devicePath(id)}/firmware-lock`);
      },
      approve: async (id: number | string): Promise<Device> => {
        const res = await this.request<{ device: Device }>('PUT', `${devicePath(id)}/approval`, {
          approval: 'approved',
        });
        return res.device;
      },
      deny: async (id: number | string): Promise<Device> => {
        const res = await this.request<{ device: Device }>('PUT', `${devicePath(id)}/approval`, {
          approval: 'denied',
        });
        return res.device;
      },
      provision: async (input: ProvisionInput): Promise<ProvisionResult> => {
        return await this.request<ProvisionResult>('POST', '/api/v1/provisions', input);
      },
      acceptClaim: async (input: AcceptClaimInput): Promise<Device> => {
        const res = await this.request<{ device: Device }>('POST', '/api/v1/claim-acceptances', input);
        return res.device;
      },
    };

    this.vitals = {
      list: async (
        deviceId: number | string,
        opts?: ListVitalsOptions,
      ): Promise<DeviceVitalsRecord[]> => {
        const qs =
          opts?.limit !== undefined
            ? `?${new URLSearchParams({ limit: String(opts.limit) })}`
            : '';
        const res = await this.request<{ vitals: DeviceVitalsRecord[] }>(
          'GET',
          `${devicePath(deviceId)}/vitals${qs}`,
        );
        return res.vitals;
      },
      refresh: async (deviceId: number | string): Promise<void> => {
        await this.request<unknown>('POST', `${devicePath(deviceId)}/vitals`);
      },
    };

    this.ledgers = {
      list: async (): Promise<Ledger[]> => {
        const res = await this.request<{ ledgers: Ledger[] }>(
          'GET',
          '/api/v1/ledgers',
        );
        return res.ledgers;
      },
      get: async (name: string): Promise<Ledger> => {
        return unwrap<Ledger>(
          await this.request<unknown>('GET', ledgerPath(name)),
          'ledger',
        );
      },
      create: async (input: CreateLedgerInput): Promise<Ledger> => {
        return unwrap<Ledger>(
          await this.request<unknown>('POST', '/api/v1/ledgers', input),
          'ledger',
        );
      },
      update: async (
        name: string,
        patch: UpdateLedgerInput,
      ): Promise<Ledger> => {
        return unwrap<Ledger>(
          await this.request<unknown>('PATCH', ledgerPath(name), patch),
          'ledger',
        );
      },
      delete: async (name: string): Promise<void> => {
        await this.request<void>('DELETE', ledgerPath(name));
      },
      instances: {
        list: async (name: string): Promise<LedgerInstance[]> => {
          const res = await this.request<{ instances: LedgerInstance[] }>(
            'GET',
            `${ledgerPath(name)}/instances`,
          );
          return res.instances;
        },
        get: async (name: string, scope: string): Promise<LedgerInstance> => {
          return unwrap<LedgerInstance>(
            await this.request<unknown>(
              'GET',
              `${ledgerPath(name)}/instances/${encodeURIComponent(scope)}`,
            ),
            'instance',
          );
        },
        set: async (
          name: string,
          scope: string,
          data: Record<string, unknown>,
          opts?: SetLedgerInstanceOptions,
        ): Promise<LedgerInstance> => {
          return unwrap<LedgerInstance>(
            await this.request<unknown>(
              'PUT',
              `${ledgerPath(name)}/instances/${encodeURIComponent(scope)}`,
              { data, set_mode: opts?.mode ?? 'replace' },
            ),
            'instance',
          );
        },
        delete: async (name: string, scope: string): Promise<void> => {
          await this.request<void>(
            'DELETE',
            `${ledgerPath(name)}/instances/${encodeURIComponent(scope)}`,
          );
        },
      },
    };

    this.events = {
      list: async (filters?: ListEventsFilter): Promise<DeviceEvent[]> => {
        const params = new URLSearchParams();
        if (filters?.prefix !== undefined && filters.prefix !== '') {
          params.set('prefix', filters.prefix);
        }
        if (filters?.fleet !== undefined && filters.fleet !== '') {
          params.set('fleet', filters.fleet);
        }
        if (filters?.device_id !== undefined) {
          params.set('device_id', String(filters.device_id));
        }
        if (filters?.limit !== undefined) {
          params.set('limit', String(filters.limit));
        }
        const qs = params.toString();
        const path = qs ? `/api/v1/events?${qs}` : '/api/v1/events';
        const res = await this.request<{ events: DeviceEvent[] }>('GET', path);
        return res.events;
      },
      publish: (name, data, opts) => this.publish(name, data, opts),
    };

    this.variables = {
      getAll: async (
        deviceId: number | string,
      ): Promise<Record<string, unknown>> => {
        const res = await this.request<{ variables: Record<string, unknown> }>(
          'GET',
          `/api/v1/devices/${encodeURIComponent(String(deviceId))}/variables`,
        );
        return res.variables;
      },
      get: async (
        deviceId: number | string,
        key: string,
      ): Promise<VariableReadResult> => {
        const res = await this.request<{
          key?: string;
          value: unknown;
          cached?: boolean;
        }>(
          'GET',
          `${devicePath(deviceId)}/variables/${encodeURIComponent(key)}`,
        );
        return { key: res.key ?? key, value: res.value, cached: res.cached ?? false };
      },
      set: async (
        deviceId: number | string,
        key: string,
        value: unknown,
      ): Promise<VariableResult> => {
        return await this.request<VariableResult>(
          'PUT',
          `/api/v1/devices/${encodeURIComponent(String(deviceId))}/variables/${encodeURIComponent(key)}`,
          { value },
        );
      },
    };

    this.functions = {
      call: async (
        deviceId: number | string,
        name: string,
        arg = '',
        opts?: CallFunctionOptions,
      ): Promise<FunctionCallResult> => {
        const body: { arg: string; timeout_ms?: number } = { arg };
        if (opts?.timeout_ms !== undefined) {
          body.timeout_ms = opts.timeout_ms;
        }
        return await this.request<FunctionCallResult>(
          'POST',
          `/api/v1/devices/${encodeURIComponent(String(deviceId))}/functions/${encodeURIComponent(name)}`,
          body,
        );
      },
    };

    this.operations = {
      invoke: async (
        name: string,
        args: Record<string, unknown> = {},
        opts?: InvokeOptions,
      ): Promise<ConnectorResult> => {
        const res = await this.request<ConnectorResult>(
          'POST',
          `/api/v1/operations/${encodeURIComponent(name)}/invocations`,
          {
            args,
            ...(opts?.maxBytes !== undefined ? { max_bytes: opts.maxBytes } : {}),
          },
        );
        return toConnectorResult(res);
      },
    };

    this.tokens = {
      create: async (input: CreateTokenInput): Promise<CreateTokenResponse> => {
        return await this.request<CreateTokenResponse>(
          'POST',
          '/api/v1/tokens',
          input,
        );
      },
      list: async (): Promise<ApiToken[]> => {
        const res = await this.request<{ tokens: ApiToken[] }>(
          'GET',
          '/api/v1/tokens',
        );
        return res.tokens;
      },
      delete: async (id: number | string): Promise<void> => {
        await this.request<void>(
          'DELETE',
          `/api/v1/tokens/${encodeURIComponent(String(id))}`,
        );
      },
    };

    this.releases = {
      list: async (filters?: ListReleasesFilter): Promise<FirmwareRelease[]> => {
        const params = new URLSearchParams();
        if (filters?.fleet !== undefined && filters.fleet !== '') {
          params.set('fleet', filters.fleet);
        }
        if (filters?.platform !== undefined && filters.platform !== '') {
          params.set('platform', filters.platform);
        }
        const qs = params.toString();
        const path = qs ? `/api/v1/releases?${qs}` : '/api/v1/releases';
        const res = await this.request<{ releases: FirmwareRelease[] }>(
          'GET',
          path,
        );
        return res.releases;
      },
      get: async (id: number | string): Promise<FirmwareRelease> => {
        const res = await this.request<{ release: FirmwareRelease } | FirmwareRelease>(
          'GET',
          `/api/v1/releases/${encodeURIComponent(String(id))}`,
        );
        return isRecord(res) && 'release' in res && isRecord(res.release)
          ? (res.release as unknown as FirmwareRelease)
          : (res as FirmwareRelease);
      },
      upload: async (input: UploadReleaseInput): Promise<FirmwareRelease> => {
        const form = new FormData();
        const blob =
          input.file instanceof Blob
            ? input.file
            : new Blob(
                [
                  input.file instanceof Uint8Array
                    ? new Uint8Array(input.file)
                    : input.file,
                ],
                { type: 'application/octet-stream' },
              );
        form.append('file', blob, input.filename ?? 'firmware.bin');
        form.append('version', input.version);
        if (input.platform !== undefined && input.platform !== '') {
          form.append('platform', input.platform);
        }
        if (input.fleet !== undefined && input.fleet !== '') {
          form.append('fleet', input.fleet);
        }
        if (input.notes !== undefined && input.notes !== '') {
          form.append('notes', input.notes);
        }
        const res = await this.request<{ release: FirmwareRelease } | FirmwareRelease>(
          'POST',
          '/api/v1/releases',
          form,
        );
        return isRecord(res) && 'release' in res && isRecord(res.release)
          ? (res.release as unknown as FirmwareRelease)
          : (res as FirmwareRelease);
      },
      delete: async (id: number | string): Promise<void> => {
        await this.request<void>(
          'DELETE',
          `/api/v1/releases/${encodeURIComponent(String(id))}`,
        );
      },
      binaryUrl: (id: number | string): string => {
        return `${this.baseUrl}/api/v1/releases/${encodeURIComponent(String(id))}/binary`;
      },
    };

    this.ota = {
      list: async (
        filters?: ListOtaDeploymentsFilter,
      ): Promise<OtaDeployment[]> => {
        const params = new URLSearchParams();
        if (filters?.device_id !== undefined) {
          params.set('device_id', String(filters.device_id));
        }
        if (filters?.release_id !== undefined) {
          params.set('release_id', String(filters.release_id));
        }
        if (filters?.limit !== undefined) {
          params.set('limit', String(filters.limit));
        }
        const qs = params.toString();
        const path = qs ? `/api/v1/ota?${qs}` : '/api/v1/ota';
        const res = await this.request<{ deployments: OtaDeployment[] }>(
          'GET',
          path,
        );
        return res.deployments;
      },
      forDevice: async (
        deviceId: number | string,
      ): Promise<OtaDeployment[]> => {
        const res = await this.request<{ deployments: OtaDeployment[] }>(
          'GET',
          `/api/v1/devices/${encodeURIComponent(String(deviceId))}/ota`,
        );
        return res.deployments;
      },
      deployToDevice: async (
        deviceId: number | string,
        releaseId: number,
        opts?: DeployToDeviceOptions,
      ): Promise<DeployToDeviceResult> => {
        return await this.request<DeployToDeviceResult>(
          'POST',
          `/api/v1/devices/${encodeURIComponent(String(deviceId))}/ota`,
          {
            release_id: releaseId,
            ...(opts?.force !== undefined ? { force: opts.force } : {}),
          },
        );
      },
      deployToFleet: async (
        fleet: string,
        releaseId: number,
        opts?: DeployToFleetOptions,
      ): Promise<DeployToFleetResult> => {
        const payload: {
          release_id: number;
          online_only?: boolean;
          force?: boolean;
        } = {
          release_id: releaseId,
        };
        if (opts?.online_only !== undefined) {
          payload.online_only = opts.online_only;
        }
        if (opts?.force !== undefined) {
          payload.force = opts.force;
        }
        return await this.request<DeployToFleetResult>(
          'POST',
          `/api/v1/fleets/${encodeURIComponent(fleet)}/ota`,
          payload,
        );
      },
      apply: async (deploymentId: number | string): Promise<ApplyOtaResult> => {
        return await this.request<ApplyOtaResult>(
          'POST',
          `/api/v1/ota/${encodeURIComponent(String(deploymentId))}/apply`,
        );
      },
    };

    const rolloutPath = (id: number | string): string =>
      `/api/v1/rollouts/${encodeURIComponent(String(id))}`;
    this.rollouts = {
      list: async (filters?: ListRolloutsFilter): Promise<Rollout[]> => {
        const params = new URLSearchParams();
        if (filters?.status !== undefined && filters.status !== '') {
          params.set('status', filters.status);
        }
        if (filters?.release_id !== undefined) {
          params.set('release_id', String(filters.release_id));
        }
        if (filters?.limit !== undefined) {
          params.set('limit', String(filters.limit));
        }
        const qs = params.toString();
        const res = await this.request<{ rollouts: Rollout[] }>(
          'GET',
          qs ? `/api/v1/rollouts?${qs}` : '/api/v1/rollouts',
        );
        return res.rollouts;
      },
      get: async (
        id: number | string,
        opts?: GetRolloutOptions,
      ): Promise<Rollout> => {
        const qs =
          opts?.wait !== undefined && opts.wait > 0 ? `?wait=${opts.wait}` : '';
        const res = await this.request<{ rollout: Rollout }>(
          'GET',
          `${rolloutPath(id)}${qs}`,
        );
        return res.rollout;
      },
      create: async (input: CreateRolloutInput): Promise<Rollout> => {
        const res = await this.request<{ rollout: Rollout }>(
          'POST',
          '/api/v1/rollouts',
          input,
        );
        return res.rollout;
      },
      continue: async (id: number | string, note?: string): Promise<Rollout> => {
        const res = await this.request<{ rollout: Rollout }>(
          'POST',
          `${rolloutPath(id)}/continue`,
          note ? { note } : {},
        );
        return res.rollout;
      },
      abort: async (id: number | string, note?: string): Promise<Rollout> => {
        const res = await this.request<{ rollout: Rollout }>(
          'POST',
          `${rolloutPath(id)}/abort`,
          note ? { note } : {},
        );
        return res.rollout;
      },
    };

    const fleetPath = (name: string): string =>
      `/api/v1/fleets/${encodeURIComponent(name)}`;
    this.fleets = {
      list: async (): Promise<Fleet[]> => {
        const res = await this.request<{ fleets: Fleet[] }>('GET', '/api/v1/fleets');
        return res.fleets;
      },
      get: async (name: string): Promise<Fleet> => {
        const res = await this.request<{ fleet: Fleet }>('GET', fleetPath(name));
        return res.fleet;
      },
      create: async (input: CreateFleetInput): Promise<Fleet> => {
        const res = await this.request<{ fleet: Fleet }>('POST', '/api/v1/fleets', input);
        return res.fleet;
      },
      update: async (name: string, patch: UpdateFleetInput): Promise<Fleet> => {
        const res = await this.request<{ fleet: Fleet }>('PATCH', fleetPath(name), patch);
        return res.fleet;
      },
      delete: async (name: string): Promise<void> => {
        await this.request<void>('DELETE', fleetPath(name));
      },
      release: async (name: string, releaseId: number): Promise<FleetFirmwareResult> => {
        return await this.request<FleetFirmwareResult>('PUT', `${fleetPath(name)}/firmware`, {
          release_id: releaseId,
        });
      },
      unrelease: async (name: string): Promise<Fleet> => {
        const res = await this.request<{ fleet: Fleet }>('DELETE', `${fleetPath(name)}/firmware`);
        return res.fleet;
      },
      addDevices: async (name: string, deviceIds: number[]): Promise<AddFleetDevicesResult> => {
        return await this.request<AddFleetDevicesResult>('POST', `${fleetPath(name)}/devices`, {
          device_ids: deviceIds,
        });
      },
    };
  }

  get connectionState(): ConnectionState {
    return this.state;
  }

  async publish(
    name: string,
    data: unknown,
    opts?: PublishEventOptions,
  ): Promise<DeviceEvent> {
    const payload: Record<string, unknown> = {
      name,
      data: serializeEventData(data),
    };
    if (opts?.fleet !== undefined) {
      payload.fleet = opts.fleet;
    }
    const ttl = opts?.ttl ?? opts?.ttl_seconds;
    if (ttl !== undefined) {
      payload.ttl_seconds = ttl;
    }
    if (opts?.contentType !== undefined) {
      payload.content_type = opts.contentType;
    }
    if (opts?.private !== undefined) {
      payload.private = opts.private;
    }

    const res = await this.request<{ event: DeviceEvent } | DeviceEvent>(
      'POST',
      '/api/v1/events',
      payload,
    );
    return isRecord(res) && 'event' in res && isRecord(res.event)
      ? (res.event as unknown as DeviceEvent)
      : (res as DeviceEvent);
  }

  subscribe(
    prefix: string,
    handler: EventHandler,
    opts?: SubscribeOptions,
  ): () => void {
    const id = this.nextSubId++;
    const fleet = opts?.fleet;
    const hadMatchingKey = this.hasSubscriptionKey(prefix, fleet);

    this.subscriptions.set(id, { id, prefix, fleet, handler });
    this.manuallyDisconnected = false;

    if (this.ws && this.ws.readyState === WS_OPEN) {
      if (!hadMatchingKey) {
        this.sendWSFrame(this.ws, {
          type: 'subscribe',
          prefix,
          ...(fleet ? { fleet } : {}),
        });
      }
    } else {
      this.ensureConnected();
    }

    let unsubscribed = false;
    const unsubscribe = (): void => {
      if (unsubscribed) {
        return;
      }
      unsubscribed = true;
      opts?.signal?.removeEventListener('abort', unsubscribe);

      const entry = this.subscriptions.get(id);
      if (!entry) {
        return;
      }
      this.subscriptions.delete(id);

      if (
        this.ws &&
        this.ws.readyState === WS_OPEN &&
        !this.hasPrefix(entry.prefix)
      ) {
        this.sendWSFrame(this.ws, {
          type: 'unsubscribe',
          prefix: entry.prefix,
        });
      }
    };

    if (opts?.signal) {
      if (opts.signal.aborted) {
        unsubscribe();
      } else {
        opts.signal.addEventListener('abort', unsubscribe, { once: true });
      }
    }

    return unsubscribe;
  }

  onPresence(handler: PresenceHandler): () => void {
    this.presenceHandlers.add(handler);
    this.manuallyDisconnected = false;
    this.ensureConnected();

    return () => {
      this.presenceHandlers.delete(handler);
    };
  }

  onOtaStatus(handler: OtaStatusHandler): () => void {
    this.otaStatusHandlers.add(handler);
    this.manuallyDisconnected = false;
    this.ensureConnected();

    return () => {
      this.otaStatusHandlers.delete(handler);
    };
  }

  /**
   * Called when a device's variables, functions or components change. After a hello the update
   * carries all three, and a missing `components` or `functions` key means the list is now empty.
   * After a variable write it carries only `variables`.
   */
  onDeviceUpdate(handler: DeviceUpdateHandler): () => void {
    this.deviceUpdateHandlers.add(handler);
    this.manuallyDisconnected = false;
    this.ensureConnected();

    return () => {
      this.deviceUpdateHandlers.delete(handler);
    };
  }

  disconnect(): void {
    this.manuallyDisconnected = true;
    this.clearTimers();
    if (this.ws) {
      const socket = this.ws;
      this.ws = null;
      try {
        socket.close(1000, 'Client disconnect');
      } catch {
        // Ignore close errors
      }
    }
    this.setState('disconnected');
  }

  streamSSE(
    prefix: string,
    handler: EventHandler,
    opts?: SSEOptions,
  ): SSEStreamHandle {
    const params = new URLSearchParams();
    if (prefix !== '') {
      params.set('prefix', prefix);
    }
    if (opts?.fleet) {
      params.set('fleet', opts.fleet);
    }
    const qs = params.toString();
    const url = qs
      ? `${this.baseUrl}/api/v1/events/stream?${qs}`
      : `${this.baseUrl}/api/v1/events/stream`;

    return startSSEStream(
      url,
      this.token,
      this.fetchImpl,
      handler,
      opts,
      this.onError,
    );
  }

  connectDevice(opts: VirtualDeviceOptions = {}): VirtualDeviceHandle {
    const WS = this.requireWebSocket();
    const wsUrl = this.buildWebSocketUrl();
    const reportError = (error: Error): void => {
      (opts.onError ?? this.onError)?.(error);
    };

    const reconnectEnabled = opts.reconnect ?? this.reconnectEnabled;
    const baseDelay = opts.reconnectBaseDelayMs ?? this.reconnectBaseDelayMs;
    const maxDelay = opts.reconnectMaxDelayMs ?? this.reconnectMaxDelayMs;
    const explicitPingMs =
      opts.pingIntervalMs ??
      (this.pingIntervalExplicit ? this.pingIntervalMs : undefined);

    const variables: Record<string, unknown> = { ...(opts.variables ?? {}) };
    const functions = opts.functions ?? {};
    const functionNames = Object.keys(functions);

    let socket: WebSocketLike | null = null;
    let isConnected = false;
    let disconnected = false;
    let attempt = 0;
    let helloCount = 0;
    let reconnectTimer: ReturnType<typeof setTimeout> | null = null;
    let pingTimer: ReturnType<typeof setInterval> | null = null;
    let limits: ServerLimits | undefined;
    let serverKeepaliveS: number | undefined;
    let requestedKeepaliveS: number | undefined;

    let subIdCounter = 1;
    const localSubs = new Map<number, SubscriptionEntry>();
    const localPresence = new Set<PresenceHandler>();

    let nextRequestId = 1;
    const pending = new Map<
      string,
      {
        resolve: (value: unknown) => void;
        reject: (error: Error) => void;
        ledger?: string;
      }
    >();
    const ledgerData = new Map<string, Record<string, unknown>>();
    const ledgerHandlers = new Map<string, Set<(sync: LedgerSync) => void>>();

    let resolveReady!: () => void;
    let readyResolved = false;
    const readyPromise = new Promise<void>((resolve) => {
      resolveReady = () => {
        if (!readyResolved) {
          readyResolved = true;
          resolve();
        }
      };
    });

    const clearDeviceTimers = (): void => {
      if (reconnectTimer !== null) {
        clearTimeout(reconnectTimer);
        reconnectTimer = null;
      }
      if (pingTimer !== null) {
        clearInterval(pingTimer);
        pingTimer = null;
      }
    };

    const restartPing = (): void => {
      if (pingTimer !== null) {
        clearInterval(pingTimer);
        pingTimer = null;
      }
      if (!isConnected) {
        return;
      }
      const intervalMs =
        explicitPingMs ??
        (requestedKeepaliveS ?? serverKeepaliveS ?? DEFAULT_KEEPALIVE_S) * 1000;
      if (intervalMs > 0) {
        pingTimer = setInterval(() => {
          sendFrame({ type: 'ping' });
        }, intervalMs);
      }
    };

    const sendFrame = (frame: ClientWSFrame): void => {
      if (socket && socket.readyState === WS_OPEN) {
        socket.send(JSON.stringify(frame));
      }
    };

    const request = <T>(
      id: string,
      frame: ClientWSFrame,
      ledger?: string,
      timeoutMs = WS_REQUEST_TIMEOUT_MS,
    ): Promise<T> => {
      if (!socket || socket.readyState !== WS_OPEN) {
        return Promise.reject(new Error('Virtual device is not connected'));
      }
      return new Promise<T>((resolve, reject) => {
        const timer = setTimeout(() => {
          pending.delete(id);
          reject(new Error(`Timed out waiting for a reply to ${frame.type}`));
        }, timeoutMs);
        pending.set(id, {
          resolve: (value) => {
            clearTimeout(timer);
            resolve(value as T);
          },
          reject: (error) => {
            clearTimeout(timer);
            reject(error);
          },
          ...(ledger !== undefined ? { ledger } : {}),
        });
        sendFrame(frame);
      });
    };

    const settle = (id: string, value: unknown, error?: Error): void => {
      const entry = pending.get(id);
      if (!entry) {
        return;
      }
      pending.delete(id);
      if (error) {
        entry.reject(error);
      } else {
        entry.resolve(value);
      }
    };

    const rejectPending = (): void => {
      for (const [id, entry] of pending) {
        pending.delete(id);
        entry.reject(new Error('Virtual device disconnected'));
      }
    };

    const resolveVariable = async (value: unknown): Promise<unknown> =>
      typeof value === 'function' ? await (value as () => unknown)() : value;

    const handleVariableGet = async (
      frame: VariableGetWSFrame,
    ): Promise<void> => {
      const { request_id, key } = frame;
      if (!(key in variables)) {
        sendFrame({
          type: 'variable.value',
          request_id,
          key,
          value: null,
          error: `Unknown variable: ${key}`,
        });
        return;
      }
      try {
        const value = await resolveVariable(variables[key]);
        sendFrame({ type: 'variable.value', request_id, key, value });
      } catch (err) {
        sendFrame({
          type: 'variable.value',
          request_id,
          key,
          value: null,
          error: err instanceof Error ? err.message : String(err),
        });
      }
    };

    const handleFunctionCall = async (
      frame: FunctionCallWSFrame,
    ): Promise<void> => {
      const fn = functions[frame.name];
      if (!fn) {
        sendFrame({
          type: 'function.result',
          call_id: frame.call_id,
          return_value: null,
          error: `Unknown function: ${frame.name}`,
        });
        return;
      }

      try {
        const result = await fn(frame.arg);
        sendFrame({
          type: 'function.result',
          call_id: frame.call_id,
          return_value: result ?? null,
        });
      } catch (err) {
        sendFrame({
          type: 'function.result',
          call_id: frame.call_id,
          return_value: null,
          error: err instanceof Error ? err.message : String(err),
        });
      }
    };

    const handleLedgerSync = (frame: LedgerSyncWSFrame): void => {
      const sync: LedgerSync = {
        name: frame.name,
        scope: frame.scope,
        data: frame.data ?? {},
        ...(frame.updated_at !== undefined
          ? { updated_at: frame.updated_at }
          : {}),
      };
      ledgerData.set(sync.name, sync.data);
      for (const [id, entry] of pending) {
        if (entry.ledger === sync.name) {
          settle(id, sync.data);
        }
      }
      for (const handler of ledgerHandlers.get(sync.name) ?? []) {
        handler(sync);
      }
    };

    const sendCommandResult = (
      commandId: string,
      command: DeviceCommand,
      status: Exclude<DeviceCommandStatus, 'sent'>,
      error?: string,
    ): void => {
      sendFrame({
        type: 'device.command.result',
        command_id: commandId,
        command,
        status,
        ...(error ? { error } : {}),
      });
    };

    const handleCommand = async (
      command: DeviceCommand,
      commandId: string,
    ): Promise<void> => {
      if (!opts.onCommand) {
        sendCommandResult(commandId, command, 'unsupported', 'no command handler');
        return;
      }
      try {
        const outcome = await opts.onCommand(command, commandId);
        if (outcome === undefined) {
          sendCommandResult(commandId, command, 'done');
        } else if (typeof outcome === 'string') {
          sendCommandResult(commandId, command, outcome);
        } else {
          sendCommandResult(commandId, command, outcome.status, outcome.error);
        }
      } catch (err) {
        sendCommandResult(
          commandId,
          command,
          'failed',
          err instanceof Error ? err.message : String(err),
        );
      }
    };

    const sendHello = async (ws: WebSocketLike): Promise<void> => {
      const snapshot: Record<string, unknown> = {};
      const variableTypes: Record<string, VariableType> = {};
      for (const [key, raw] of Object.entries(variables)) {
        try {
          snapshot[key] = await resolveVariable(raw);
        } catch (err) {
          reportError(err instanceof Error ? err : new Error(String(err)));
          continue;
        }
        const inferred = inferVariableType(snapshot[key]);
        if (inferred) {
          variableTypes[key] = inferred;
        }
      }
      Object.assign(variableTypes, opts.variableTypes);
      if (socket !== ws || disconnected) {
        return;
      }

      sendFrame({
        type: 'device.hello',
        variables: snapshot,
        functions: functionNames,
        ...(Object.keys(variableTypes).length > 0
          ? { variable_types: variableTypes }
          : {}),
        ...(opts.firmwareVersion
          ? { firmware_version: opts.firmwareVersion }
          : {}),
        ...(opts.system ? { system: opts.system } : {}),
        ...(helloCount === 0 && opts.resetReason
          ? { reset_reason: opts.resetReason }
          : {}),
        ...(opts.safeMode !== undefined ? { safe_mode: opts.safeMode } : {}),
        ...(opts.components ? { components: opts.components } : {}),
      });
      helloCount += 1;

      if (requestedKeepaliveS !== undefined) {
        sendFrame({ type: 'keepalive', seconds: requestedKeepaliveS });
      }

      // Re-subscribe any active local subscriptions
      const sent = new Set<string>();
      for (const sub of localSubs.values()) {
        const key = `${sub.prefix}\0${sub.fleet ?? ''}`;
        if (!sent.has(key)) {
          sent.add(key);
          sendFrame({
            type: 'subscribe',
            prefix: sub.prefix,
            ...(sub.fleet ? { fleet: sub.fleet } : {}),
          });
        }
      }

      restartPing();
      resolveReady();
    };

    const openSocket = (): void => {
      if (disconnected) {
        return;
      }

      const ws = new WS(wsUrl);
      socket = ws;

      ws.addEventListener('open', () => {
        if (socket !== ws || disconnected) {
          return;
        }
        isConnected = true;
        attempt = 0;
        void sendHello(ws);
      });

      ws.addEventListener('message', (ev) => {
        if (socket !== ws) {
          return;
        }
        void (async () => {
          const raw = await decodeWSMessageData(ev.data);
          if (!raw) {
            return;
          }
          let frame: ServerWSFrame;
          try {
            frame = JSON.parse(raw) as ServerWSFrame;
          } catch {
            return;
          }

          switch (frame.type) {
            case 'connected':
              limits = frame.limits;
              serverKeepaliveS = frame.keepalive_s;
              restartPing();
              opts.onConnected?.({
                clientId: frame.client_id ?? '',
                deviceId: frame.device_id,
                ...(frame.server_time_ms !== undefined
                  ? { serverTimeMs: frame.server_time_ms }
                  : {}),
                ...(frame.keepalive_s !== undefined
                  ? { keepaliveSeconds: frame.keepalive_s }
                  : {}),
                ...(frame.limits !== undefined ? { limits: frame.limits } : {}),
              });
              break;
            case 'function.call':
              void handleFunctionCall(frame);
              break;
            case 'variable.get':
              void handleVariableGet(frame);
              break;
            case 'device.signal':
              opts.onSignal?.(frame.signal);
              break;
            case 'device.command':
              void handleCommand(frame.command, frame.command_id);
              break;
            case 'time':
              settle(frame.request_id, frame.unix_ms);
              break;
            case 'ledger.sync':
              handleLedgerSync(frame);
              break;
            case 'ledger.ack':
              settle(
                frame.request_id,
                undefined,
                frame.ok
                  ? undefined
                  : new Error(frame.error || `ledger.set ${frame.name} was rejected`),
              );
              break;
            case 'publish.ack': {
              const ack: PublishAck = {
                ack_id: frame.ack_id,
                ok: frame.ok,
                ...(frame.event_id !== undefined
                  ? { event_id: frame.event_id }
                  : {}),
                ...(frame.error ? { error: frame.error } : {}),
              };
              settle(
                frame.ack_id,
                ack,
                frame.ok
                  ? undefined
                  : new Error(frame.error || 'Publish was rejected'),
              );
              break;
            }
            case 'connector.result':
              settle(frame.request_id, toConnectorResult(frame));
              break;
            case 'event':
              for (const sub of localSubs.values()) {
                if (matchesSubscription(frame.event, sub.prefix, sub.fleet)) {
                  sub.handler(frame.event);
                }
              }
              break;
            case 'presence':
              for (const handler of localPresence) {
                handler({
                  device_id: frame.device_id,
                  uid: frame.uid,
                  online: frame.online,
                });
              }
              break;
            case 'error':
              reportError(new Error(frame.message));
              break;
            case 'pong':
            case 'ota.status':
              break;
          }
        })();
      });

      ws.addEventListener('error', () => {
        if (socket !== ws) {
          return;
        }
        reportError(new Error('Virtual device WebSocket error'));
      });

      ws.addEventListener('close', () => {
        if (socket !== ws) {
          return;
        }
        const wasConnected = isConnected;
        isConnected = false;
        socket = null;
        clearDeviceTimers();
        rejectPending();
        if (wasConnected) {
          opts.onDisconnected?.();
        }

        if (!disconnected && reconnectEnabled) {
          const delay = Math.min(baseDelay * 2 ** attempt, maxDelay);
          attempt += 1;
          reconnectTimer = setTimeout(() => {
            reconnectTimer = null;
            openSocket();
          }, delay);
        }
      });
    };

    const disconnect = (): void => {
      disconnected = true;
      isConnected = false;
      clearDeviceTimers();
      rejectPending();
      if (socket) {
        const s = socket;
        socket = null;
        try {
          s.close(1000, 'Device disconnect');
        } catch {
          // Ignore close errors
        }
      }
      resolveReady();
    };

    const publish = ((
      name: string,
      data: unknown,
      pubOpts?: VirtualDevicePublishOptions,
    ): Promise<PublishAck> | void => {
      const ttl = pubOpts?.ttl ?? pubOpts?.ttl_seconds;
      const frame: ClientWSFrame = {
        type: 'publish',
        name,
        data: serializeEventData(data),
        ...(pubOpts?.contentType !== undefined
          ? { content_type: pubOpts.contentType }
          : {}),
        ...(ttl !== undefined ? { ttl } : {}),
        ...(pubOpts?.fleet !== undefined ? { fleet: pubOpts.fleet } : {}),
        ...(pubOpts?.private !== undefined
          ? { private: pubOpts.private }
          : {}),
      };
      if (!pubOpts?.ack) {
        sendFrame(frame);
        return;
      }
      const ackId = `p${nextRequestId++}`;
      return request<PublishAck>(ackId, { ...frame, ack_id: ackId });
    }) as VirtualDeviceHandle['publish'];

    const ledger = (name: string): VirtualDeviceLedger => ({
      name,
      get data(): Record<string, unknown> | undefined {
        return ledgerData.get(name);
      },
      get: (): Promise<Record<string, unknown>> =>
        request<Record<string, unknown>>(
          `g${nextRequestId++}`,
          { type: 'ledger.get', name },
          name,
        ),
      set: async (
        data: Record<string, unknown>,
        setOpts?: SetLedgerInstanceOptions,
      ): Promise<void> => {
        const mode = setOpts?.mode ?? 'replace';
        const id = `l${nextRequestId++}`;
        await request<void>(id, {
          type: 'ledger.set',
          name,
          data,
          set_mode: mode,
          request_id: id,
        });
        ledgerData.set(
          name,
          mode === 'merge' ? { ...ledgerData.get(name), ...data } : { ...data },
        );
      },
      onSync: (handler: (sync: LedgerSync) => void): (() => void) => {
        let handlers = ledgerHandlers.get(name);
        if (!handlers) {
          handlers = new Set();
          ledgerHandlers.set(name, handlers);
        }
        handlers.add(handler);
        return () => {
          ledgerHandlers.get(name)?.delete(handler);
        };
      },
    });

    openSocket();

    return {
      get connected(): boolean {
        return isConnected;
      },
      get limits(): ServerLimits | undefined {
        return limits;
      },
      get keepaliveSeconds(): number | undefined {
        return serverKeepaliveS;
      },
      ready(): Promise<void> {
        return readyPromise;
      },
      setVariable(key: string, value: unknown): void {
        variables[key] = value;
        if (typeof value !== 'function') {
          sendFrame({ type: 'variable.set', key, value });
          return;
        }
        resolveVariable(value).then(
          (resolved) => sendFrame({ type: 'variable.set', key, value: resolved }),
          (err: unknown) =>
            reportError(err instanceof Error ? err : new Error(String(err))),
        );
      },
      publish,
      subscribe(
        prefix: string,
        handler: EventHandler,
        subOpts?: SubscribeOptions,
      ): () => void {
        const id = subIdCounter++;
        const fleet = subOpts?.fleet;
        const alreadySubscribed = Array.from(localSubs.values()).some(
          (s) => s.prefix === prefix && s.fleet === fleet,
        );
        localSubs.set(id, { id, prefix, fleet, handler });

        if (!alreadySubscribed) {
          sendFrame({
            type: 'subscribe',
            prefix,
            ...(fleet ? { fleet } : {}),
          });
        }

        let removed = false;
        const unsub = (): void => {
          if (removed) {
            return;
          }
          removed = true;
          subOpts?.signal?.removeEventListener('abort', unsub);
          const entry = localSubs.get(id);
          if (!entry) {
            return;
          }
          localSubs.delete(id);
          const stillHasPrefix = Array.from(localSubs.values()).some(
            (s) => s.prefix === entry.prefix,
          );
          if (!stillHasPrefix) {
            sendFrame({ type: 'unsubscribe', prefix: entry.prefix });
          }
        };

        if (subOpts?.signal) {
          if (subOpts.signal.aborted) {
            unsub();
          } else {
            subOpts.signal.addEventListener('abort', unsub, { once: true });
          }
        }

        return unsub;
      },
      onPresence(handler: PresenceHandler): () => void {
        localPresence.add(handler);
        return () => {
          localPresence.delete(handler);
        };
      },
      syncTime(): Promise<number> {
        const id = `t${nextRequestId++}`;
        return request<number>(id, { type: 'time.sync', request_id: id });
      },
      sendVitals(vitals: DeviceVitals): void {
        sendFrame({ type: 'device.vitals', vitals });
      },
      keepAlive(seconds: number): void {
        if (!Number.isInteger(seconds) || seconds < 5 || seconds > 3600) {
          throw new RangeError('keepAlive seconds must be an integer from 5 to 3600');
        }
        requestedKeepaliveS = seconds;
        sendFrame({ type: 'keepalive', seconds });
        restartPing();
      },
      commandResult: sendCommandResult,
      goodbye(reason: GoodbyeReason, sleepSeconds?: number): void {
        sendFrame({
          type: 'device.goodbye',
          reason,
          ...(sleepSeconds !== undefined ? { sleep_seconds: sleepSeconds } : {}),
        });
        disconnect();
      },
      ledger,
      invoke(
        operation: string,
        args: Record<string, unknown> = {},
        invokeOpts?: InvokeOptions,
      ): Promise<ConnectorResult> {
        const id = `c${nextRequestId++}`;
        return request<ConnectorResult>(
          id,
          {
            type: 'connector.invoke',
            request_id: id,
            operation,
            args,
            ...(invokeOpts?.maxBytes !== undefined
              ? { max_bytes: invokeOpts.maxBytes }
              : {}),
          },
          undefined,
          CONNECTOR_TIMEOUT_MS,
        );
      },
      disconnect,
    };
  }

  private buildWebSocketUrl(): string {
    const wsBase = toWebSocketBaseUrl(this.baseUrl);
    return `${wsBase}/api/v1/ws?token=${encodeURIComponent(this.token)}`;
  }

  private requireWebSocket(): WebSocketConstructor {
    if (!this.WebSocketImpl) {
      throw new Error(
        'Global WebSocket is not available. Pass WebSocketImpl in AtomOptions.',
      );
    }
    return this.WebSocketImpl;
  }

  private hasSubscriptionKey(prefix: string, fleet?: string): boolean {
    for (const sub of this.subscriptions.values()) {
      if (sub.prefix === prefix && sub.fleet === fleet) {
        return true;
      }
    }
    return false;
  }

  private hasPrefix(prefix: string): boolean {
    for (const sub of this.subscriptions.values()) {
      if (sub.prefix === prefix) {
        return true;
      }
    }
    return false;
  }

  private setState(next: ConnectionState): void {
    if (this.state !== next) {
      this.state = next;
      this.onConnectionStateChange?.(next);
    }
  }

  private clearTimers(): void {
    if (this.reconnectTimer !== null) {
      clearTimeout(this.reconnectTimer);
      this.reconnectTimer = null;
    }
    if (this.pingTimer !== null) {
      clearInterval(this.pingTimer);
      this.pingTimer = null;
    }
  }

  private sendWSFrame(ws: WebSocketLike, frame: ClientWSFrame): void {
    if (ws.readyState === WS_OPEN) {
      ws.send(JSON.stringify(frame));
    }
  }

  private ensureConnected(): void {
    if (this.ws || this.manuallyDisconnected) {
      return;
    }
    if (this.reconnectTimer !== null) {
      clearTimeout(this.reconnectTimer);
      this.reconnectTimer = null;
    }

    const WS = this.requireWebSocket();
    this.setState(this.reconnectAttempt > 0 ? 'reconnecting' : 'connecting');

    const ws = new WS(this.buildWebSocketUrl());
    this.ws = ws;

    ws.addEventListener('open', () => {
      if (this.ws !== ws || this.manuallyDisconnected) {
        return;
      }
      this.reconnectAttempt = 0;
      this.setState('connected');

      // Re-subscribe all active (prefix, fleet) pairs
      const sent = new Set<string>();
      for (const sub of this.subscriptions.values()) {
        const key = `${sub.prefix}\0${sub.fleet ?? ''}`;
        if (!sent.has(key)) {
          sent.add(key);
          this.sendWSFrame(ws, {
            type: 'subscribe',
            prefix: sub.prefix,
            ...(sub.fleet ? { fleet: sub.fleet } : {}),
          });
        }
      }

      if (this.pingIntervalMs > 0) {
        this.pingTimer = setInterval(() => {
          if (this.ws === ws) {
            this.sendWSFrame(ws, { type: 'ping' });
          }
        }, this.pingIntervalMs);
      }
    });

    ws.addEventListener('message', (ev) => {
      if (this.ws !== ws) {
        return;
      }
      void (async () => {
        const raw = await decodeWSMessageData(ev.data);
        if (!raw) {
          return;
        }
        let frame: ServerWSFrame;
        try {
          frame = JSON.parse(raw) as ServerWSFrame;
        } catch {
          return;
        }

        switch (frame.type) {
          case 'event':
            for (const sub of this.subscriptions.values()) {
              if (matchesSubscription(frame.event, sub.prefix, sub.fleet)) {
                sub.handler(frame.event);
              }
            }
            break;
          case 'presence':
            for (const handler of this.presenceHandlers) {
              handler({
                device_id: frame.device_id,
                uid: frame.uid,
                online: frame.online,
              });
            }
            break;
          case 'ota.status':
            for (const handler of this.otaStatusHandlers) {
              handler({
                deployment_id: frame.deployment_id,
                device_id: frame.device_id,
                release_id: frame.release_id,
                status: frame.status,
                progress: frame.progress,
                ...(frame.error !== undefined ? { error: frame.error } : {}),
              });
            }
            break;
          case 'device.update':
            for (const handler of this.deviceUpdateHandlers) {
              handler({
                device_id: frame.device_id,
                ...(frame.variables !== undefined ? { variables: frame.variables } : {}),
                ...(frame.functions !== undefined ? { functions: frame.functions } : {}),
                ...(frame.components !== undefined ? { components: frame.components } : {}),
              });
            }
            break;
          case 'error':
            this.onError?.(new Error(frame.message));
            break;
          case 'connected':
          case 'pong':
          case 'function.call':
            break;
        }
      })();
    });

    ws.addEventListener('error', () => {
      if (this.ws !== ws) {
        return;
      }
      this.onError?.(new Error('Atom WebSocket error'));
    });

    ws.addEventListener('close', () => {
      if (this.ws !== ws) {
        return;
      }
      this.ws = null;
      this.clearTimers();

      const hasListeners =
        this.subscriptions.size > 0 ||
        this.presenceHandlers.size > 0 ||
        this.otaStatusHandlers.size > 0 ||
        this.deviceUpdateHandlers.size > 0;
      if (!this.manuallyDisconnected && this.reconnectEnabled && hasListeners) {
        this.setState('reconnecting');
        const delay = Math.min(
          this.reconnectBaseDelayMs * 2 ** this.reconnectAttempt,
          this.reconnectMaxDelayMs,
        );
        this.reconnectAttempt += 1;
        this.reconnectTimer = setTimeout(() => {
          this.reconnectTimer = null;
          this.ensureConnected();
        }, delay);
      } else {
        this.setState('disconnected');
      }
    });
  }

  private async request<T>(
    method: string,
    path: string,
    body?: unknown,
  ): Promise<T> {
    const headers: Record<string, string> = {
      Accept: 'application/json',
      Authorization: `Bearer ${this.token}`,
    };

    let encodedBody: BodyInit | undefined;
    if (body !== undefined) {
      if (typeof FormData !== 'undefined' && body instanceof FormData) {
        encodedBody = body;
      } else {
        headers['Content-Type'] = 'application/json';
        encodedBody = JSON.stringify(body);
      }
    }

    const response = await this.fetchImpl(`${this.baseUrl}${path}`, {
      method,
      headers,
      body: encodedBody,
    });

    if (response.status === 204) {
      return undefined as T;
    }

    const text = await response.text();
    let parsed: unknown = undefined;
    if (text) {
      try {
        parsed = JSON.parse(text);
      } catch {
        parsed = text;
      }
    }

    if (!response.ok) {
      let message = `HTTP ${response.status} ${response.statusText || ''}`.trim();
      let code: string | undefined;
      if (isRecord(parsed)) {
        if (typeof parsed.error === 'string' && parsed.error) {
          message = parsed.error;
        } else if (typeof parsed.message === 'string' && parsed.message) {
          message = parsed.message;
        }
        if (typeof parsed.code === 'string') {
          code = parsed.code;
        }
      }
      throw new AtomError(message, response.status, parsed, code);
    }

    return parsed as T;
  }
}
