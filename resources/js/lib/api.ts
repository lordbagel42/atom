import type {
    CreateDeviceInput,
    Dashboard,
    DashboardInput,
    DashboardUpdate,
    CreateLedgerInput,
    DeviceCommand,
    DeviceCommandRecord,
    DeviceClaim,
    DeviceCommandStatus,
    DeviceVital,
    Ledger,
    LedgerInstance,
    LedgerSetMode,
    VariableReadResponse,
    CreateDeviceResponse,
    CreateRolloutInput,
    CreateTokenInput,
    CreateTokenResponse,
    Device,
    DeviceEvent,
    DeviceTelemetry,
    FirmwareRelease,
    Fleet,
    FleetInput,
    FunctionCallResponse,
    OtaDeployment,
    PublishEventInput,
    Rollout,
    RolloutFleetOtaInput,
    RolloutFleetOtaResponse,
    TriggerDeviceOtaResponse,
    UpdateDeviceInput,
    UploadFirmwareReleaseInput,
    CreateWebhookInput,
    Webhook,
    WebhookDelivery,
} from '@/types/atom';
import type { DeviceScreen } from '@/lib/screen';
import { currentTeamId, xsrfToken } from '@/lib/session';
import type { DashboardDevice, DashboardEvent, VariableHistory } from '@/dashboards/types';

export class ApiError extends Error {
    status: number;

    constructor(message: string, status: number) {
        super(message);
        this.name = 'ApiError';
        this.status = status;
    }
}

// The dashboard authenticates with its session cookie, so no request carries a token.
async function requestJson<T>(url: string, init: RequestInit = {}): Promise<T> {
    const headers = new Headers(init.headers);
    headers.set('Accept', 'application/json');
    headers.set('X-Requested-With', 'XMLHttpRequest');
    headers.set('X-XSRF-TOKEN', xsrfToken());
    const teamId = currentTeamId();
    if (teamId !== null) {
        headers.set('X-Team-ID', String(teamId));
    }
    if (init.body !== undefined && !(init.body instanceof FormData) && !headers.has('Content-Type')) {
        headers.set('Content-Type', 'application/json');
    }

    const response = await fetch(url, {
        ...init,
        headers,
    });

    if (response.status === 204) {
        return undefined as T;
    }

    const text = await response.text();
    let parsed: Record<string, unknown> | null = null;
    if (text) {
        try {
            parsed = JSON.parse(text) as Record<string, unknown>;
        } catch {
            parsed = null;
        }
    }

    if (!response.ok) {
        const errorMessage = extractErrorMessage(parsed, text, response.status, response.statusText);
        throw new ApiError(errorMessage, response.status);
    }

    return (parsed ?? {}) as T;
}

function extractErrorMessage(
    parsed: Record<string, unknown> | null,
    rawText: string,
    status: number,
    statusText: string,
): string {
    if (parsed) {
        if (typeof parsed.error === 'string' && parsed.error.trim()) {
            return parsed.error;
        }
        if (typeof parsed.message === 'string' && parsed.message.trim()) {
            return parsed.message;
        }
        if (parsed.errors && typeof parsed.errors === 'object') {
            const firstEntry = Object.values(parsed.errors as Record<string, unknown>)[0];
            if (Array.isArray(firstEntry) && typeof firstEntry[0] === 'string') {
                return firstEntry[0];
            }
            if (typeof firstEntry === 'string') {
                return firstEntry;
            }
        }
    }

    if (rawText.trim()) {
        return rawText.trim().slice(0, 200);
    }

    return `Request failed (${status} ${statusText})`;
}

export async function createDevice(input: CreateDeviceInput): Promise<CreateDeviceResponse> {
    return requestJson<CreateDeviceResponse>('/api/v1/devices', {
        method: 'POST',
        body: JSON.stringify(input),
    });
}

export async function updateDevice(deviceId: number, input: UpdateDeviceInput): Promise<{ device: Device }> {
    return requestJson<{ device: Device }>(`/api/v1/devices/${deviceId}`, {
        method: 'PATCH',
        body: JSON.stringify(input),
    });
}

export async function listNearbyClaims(): Promise<DeviceClaim[]> {
    const response = await requestJson<{ claims: DeviceClaim[] }>('/api/v1/claims');
    return response.claims;
}

export async function acceptClaim(input: { code: string; name?: string; fleet?: string }): Promise<Device> {
    const response = await requestJson<{ device: Device }>('/api/v1/claim-acceptances', {
        method: 'POST',
        body: JSON.stringify(input),
    });
    return response.device;
}

export async function startAdoption(deviceId: number): Promise<{ adopting_until: string; sent: boolean }> {
    return requestJson(`/api/v1/devices/${deviceId}/adoption`, { method: 'PUT' });
}

export async function deleteDevice(deviceId: number): Promise<void> {
    await requestJson<void>(`/api/v1/devices/${deviceId}`, {
        method: 'DELETE',
    });
}

export async function getDeviceTelemetry(deviceId: number, minutes: 15 | 60): Promise<DeviceTelemetry> {
    return requestJson<DeviceTelemetry>(`/api/v1/devices/${deviceId}/telemetry?minutes=${minutes}`);
}

export async function listDeviceEvents(query: {
    device_id?: number;
    name?: string;
    limit?: number;
}): Promise<{ events: DeviceEvent[] }> {
    const params = new URLSearchParams(
        Object.entries(query)
            .filter(([, v]) => v !== undefined)
            .map(([k, v]) => [k, String(v)]),
    );
    return requestJson<{ events: DeviceEvent[] }>(`/api/v1/events?${params}`);
}

export async function publishEvent(input: PublishEventInput): Promise<{ event: DeviceEvent }> {
    return requestJson<{ event: DeviceEvent }>('/api/v1/events', {
        method: 'POST',
        body: JSON.stringify(input),
    });
}

export async function setDeviceVariable(
    deviceId: number,
    key: string,
    value: unknown,
): Promise<{ key: string; value: unknown }> {
    return requestJson<{ key: string; value: unknown }>(
        `/api/v1/devices/${deviceId}/variables/${encodeURIComponent(key)}`,
        {
            method: 'PUT',
            body: JSON.stringify({ value }),
        },
    );
}

export async function invokeDeviceFunction(
    deviceId: number,
    name: string,
    arg: string,
    timeoutMs?: number,
): Promise<FunctionCallResponse> {
    const payload: { arg: string; timeout_ms?: number } = { arg };
    if (timeoutMs !== undefined && timeoutMs > 0) {
        payload.timeout_ms = timeoutMs;
    }

    return requestJson<FunctionCallResponse>(`/api/v1/devices/${deviceId}/functions/${encodeURIComponent(name)}`, {
        method: 'POST',
        body: JSON.stringify(payload),
    });
}

export async function requestDeviceInfo(deviceId: number): Promise<{ requested: boolean }> {
    return requestJson<{ requested: boolean }>(`/api/v1/devices/${deviceId}/info`, { method: 'POST' });
}

export async function uploadFirmwareRelease(input: UploadFirmwareReleaseInput): Promise<{ release: FirmwareRelease }> {
    const formData = new FormData();
    formData.append('file', input.file);
    formData.append('version', input.version);
    formData.append('platform', input.platform);
    formData.append('fleet', input.fleet);
    formData.append('notes', input.notes ?? '');

    return requestJson<{ release: FirmwareRelease }>('/api/v1/releases', {
        method: 'POST',
        body: formData,
    });
}

export async function deleteFirmwareRelease(releaseId: number): Promise<void> {
    await requestJson<void>(`/api/v1/releases/${releaseId}`, {
        method: 'DELETE',
    });
}

export async function triggerDeviceOta(
    deviceId: number,
    releaseId: number,
    force = false,
): Promise<TriggerDeviceOtaResponse> {
    return requestJson<TriggerDeviceOtaResponse>(`/api/v1/devices/${deviceId}/ota`, {
        method: 'POST',
        body: JSON.stringify({ release_id: releaseId, force }),
    });
}

export async function rolloutFleetOta(fleet: string, input: RolloutFleetOtaInput): Promise<RolloutFleetOtaResponse> {
    return requestJson<RolloutFleetOtaResponse>(`/api/v1/fleets/${encodeURIComponent(fleet)}/ota`, {
        method: 'POST',
        body: JSON.stringify(input),
    });
}

function fleetUrl(name: string, rest = ''): string {
    return `/api/v1/fleets/${encodeURIComponent(name)}${rest}`;
}

export async function createFleet(input: FleetInput): Promise<Fleet> {
    const res = await requestJson<{ fleet: Fleet }>('/api/v1/fleets', { method: 'POST', body: JSON.stringify(input) });
    return res.fleet;
}

export async function updateFleet(name: string, input: Partial<FleetInput>): Promise<Fleet> {
    const res = await requestJson<{ fleet: Fleet }>(fleetUrl(name), { method: 'PATCH', body: JSON.stringify(input) });
    return res.fleet;
}

export async function deleteFleet(name: string): Promise<void> {
    await requestJson<void>(fleetUrl(name), { method: 'DELETE' });
}

export async function releaseFleetFirmware(
    name: string,
    releaseId: number,
): Promise<{ fleet: Fleet; deployments: OtaDeployment[] }> {
    return requestJson(fleetUrl(name, '/firmware'), { method: 'PUT', body: JSON.stringify({ release_id: releaseId }) });
}

export async function unreleaseFleetFirmware(name: string): Promise<Fleet> {
    const res = await requestJson<{ fleet: Fleet }>(fleetUrl(name, '/firmware'), { method: 'DELETE' });
    return res.fleet;
}

export async function addDevicesToFleet(
    name: string,
    deviceIds: number[],
): Promise<{ devices: Device[]; deployments: OtaDeployment[] }> {
    return requestJson(fleetUrl(name, '/devices'), { method: 'POST', body: JSON.stringify({ device_ids: deviceIds }) });
}

export async function setDeviceApproval(
    deviceId: number,
    approval: 'approved' | 'denied',
): Promise<{ device: Device }> {
    return requestJson(`/api/v1/devices/${deviceId}/approval`, {
        method: 'PUT',
        body: JSON.stringify({ approval }),
    });
}

export async function lockDeviceFirmware(
    deviceId: number,
    releaseId: number,
): Promise<{ device: Device; deployment: OtaDeployment | null }> {
    return requestJson(`/api/v1/devices/${deviceId}/firmware-lock`, {
        method: 'PUT',
        body: JSON.stringify({ release_id: releaseId }),
    });
}

export async function unlockDeviceFirmware(
    deviceId: number,
): Promise<{ device: Device; deployment: OtaDeployment | null }> {
    return requestJson(`/api/v1/devices/${deviceId}/firmware-lock`, { method: 'DELETE' });
}

export async function createToken(input: CreateTokenInput): Promise<CreateTokenResponse> {
    return requestJson<CreateTokenResponse>('/api/v1/tokens', {
        method: 'POST',
        body: JSON.stringify(input),
    });
}

export async function deleteToken(tokenId: number): Promise<void> {
    await requestJson<void>(`/api/v1/tokens/${tokenId}`, {
        method: 'DELETE',
    });
}

export async function createWebhook(input: CreateWebhookInput): Promise<Webhook> {
    const res = await requestJson<{ webhook: Webhook }>('/api/v1/webhooks', {
        method: 'POST',
        body: JSON.stringify(input),
    });
    return res.webhook;
}

export async function deleteWebhook(webhookId: number): Promise<void> {
    await requestJson<void>(`/api/v1/webhooks/${webhookId}`, { method: 'DELETE' });
}

export async function testWebhook(webhookId: number): Promise<WebhookDelivery> {
    const res = await requestJson<{ delivery: WebhookDelivery }>(`/api/v1/webhooks/${webhookId}/tests`, {
        method: 'POST',
    });
    return res.delivery;
}

export async function readDeviceVariable(deviceId: number, key: string): Promise<VariableReadResponse> {
    return requestJson<VariableReadResponse>(`/api/v1/devices/${deviceId}/variables/${encodeURIComponent(key)}`);
}

export async function setDeviceSignal(deviceId: number, signal: boolean): Promise<void> {
    await requestJson<void>(`/api/v1/devices/${deviceId}/signal`, {
        method: 'PUT',
        body: JSON.stringify({ signal }),
    });
}

export async function sendDeviceCommand(
    deviceId: number,
    command: DeviceCommand,
): Promise<{ command_id: string; status: DeviceCommandStatus }> {
    return await requestJson<{ command_id: string; status: DeviceCommandStatus }>(
        `/api/v1/devices/${deviceId}/commands`,
        {
            method: 'POST',
            body: JSON.stringify({ command }),
        },
    );
}

export async function listDeviceCommands(deviceId: number): Promise<DeviceCommandRecord[]> {
    const res = await requestJson<{ commands: DeviceCommandRecord[] }>(`/api/v1/devices/${deviceId}/commands`);
    return res.commands ?? [];
}

export async function listDeviceVitals(deviceId: number, limit = 50): Promise<DeviceVital[]> {
    const res = await requestJson<{ vitals: DeviceVital[] }>(`/api/v1/devices/${deviceId}/vitals?limit=${limit}`);
    return res.vitals ?? [];
}

export async function requestDeviceVitals(deviceId: number): Promise<void> {
    await requestJson<void>(`/api/v1/devices/${deviceId}/vitals`, { method: 'POST' });
}

export async function listLedgers(): Promise<Ledger[]> {
    const res = await requestJson<{ ledgers: Ledger[] }>('/api/v1/ledgers');
    return res.ledgers ?? [];
}

export async function createLedger(input: CreateLedgerInput): Promise<Ledger> {
    const res = await requestJson<{ ledger: Ledger }>('/api/v1/ledgers', {
        method: 'POST',
        body: JSON.stringify(input),
    });
    return res.ledger;
}

export async function deleteLedger(name: string): Promise<void> {
    await requestJson<void>(`/api/v1/ledgers/${encodeURIComponent(name)}`, { method: 'DELETE' });
}

export async function listLedgerInstances(name: string): Promise<LedgerInstance[]> {
    const res = await requestJson<{ instances: LedgerInstance[] }>(
        `/api/v1/ledgers/${encodeURIComponent(name)}/instances`,
    );
    return res.instances ?? [];
}

export async function putLedgerInstance(
    name: string,
    scope: string,
    data: Record<string, unknown>,
    setMode: LedgerSetMode,
): Promise<LedgerInstance> {
    const res = await requestJson<{ instance: LedgerInstance }>(
        `/api/v1/ledgers/${encodeURIComponent(name)}/instances/${encodeURIComponent(scope)}`,
        {
            method: 'PUT',
            body: JSON.stringify({ data, set_mode: setMode }),
        },
    );
    return res.instance;
}

export async function deleteLedgerInstance(name: string, scope: string): Promise<void> {
    await requestJson<void>(`/api/v1/ledgers/${encodeURIComponent(name)}/instances/${encodeURIComponent(scope)}`, {
        method: 'DELETE',
    });
}

export async function listRollouts(): Promise<{ rollouts: Rollout[] }> {
    return requestJson<{ rollouts: Rollout[] }>('/api/v1/rollouts?limit=50');
}

export async function getRollout(rolloutId: number): Promise<{ rollout: Rollout }> {
    return requestJson<{ rollout: Rollout }>(`/api/v1/rollouts/${rolloutId}`);
}

export async function createRollout(input: CreateRolloutInput): Promise<{ rollout: Rollout }> {
    return requestJson<{ rollout: Rollout }>('/api/v1/rollouts', {
        method: 'POST',
        body: JSON.stringify(input),
    });
}

export async function continueRollout(rolloutId: number, note: string): Promise<{ rollout: Rollout }> {
    return requestJson<{ rollout: Rollout }>(`/api/v1/rollouts/${rolloutId}/continue`, {
        method: 'POST',
        body: JSON.stringify({ note }),
    });
}

export async function abortRollout(rolloutId: number, note: string): Promise<{ rollout: Rollout }> {
    return requestJson<{ rollout: Rollout }>(`/api/v1/rollouts/${rolloutId}/abort`, {
        method: 'POST',
        body: JSON.stringify({ note }),
    });
}

export async function applyOtaDeployment(deploymentId: number): Promise<{ sent: boolean }> {
    return requestJson<{ sent: boolean }>(`/api/v1/ota/${deploymentId}/apply`, { method: 'POST' });
}

export async function listDashboards(): Promise<Dashboard[]> {
    const res = await requestJson<{ dashboards: Dashboard[] }>('/api/v1/dashboards');
    return res.dashboards;
}

export async function createDashboard(input: DashboardInput): Promise<Dashboard> {
    const res = await requestJson<{ dashboard: Dashboard }>('/api/v1/dashboards', {
        method: 'POST',
        body: JSON.stringify(input),
    });
    return res.dashboard;
}

export async function updateDashboard(id: number, input: DashboardUpdate): Promise<Dashboard> {
    const res = await requestJson<{ dashboard: Dashboard }>(`/api/v1/dashboards/${id}`, {
        method: 'PATCH',
        body: JSON.stringify(input),
    });
    return res.dashboard;
}

export async function deleteDashboard(id: number): Promise<void> {
    await requestJson<void>(`/api/v1/dashboards/${id}`, { method: 'DELETE' });
}

export async function getVariableHistory(deviceId: number, key: string, hours: number): Promise<VariableHistory> {
    return requestJson<VariableHistory>(
        `/api/v1/devices/${deviceId}/variables/${encodeURIComponent(key)}/history?hours=${hours}`,
    );
}

export async function getPublishedDashboardState(
    slug: string,
): Promise<{ devices: DashboardDevice[]; events: DashboardEvent[] }> {
    return requestJson<{ devices: DashboardDevice[]; events: DashboardEvent[] }>(
        `/d/${encodeURIComponent(slug)}/state`,
    );
}

export async function getPublishedVariableHistory(
    slug: string,
    deviceId: number,
    key: string,
    hours: number,
): Promise<VariableHistory> {
    return requestJson<VariableHistory>(
        `/d/${encodeURIComponent(slug)}/devices/${deviceId}/variables/${encodeURIComponent(key)}/history?hours=${hours}`,
    );
}

export async function runPublishedDashboardAction(
    slug: string,
    input: { action: string; device: number; function?: string; arg?: string; variable?: string; value?: unknown },
): Promise<{ return_value?: unknown; error?: string; value?: unknown }> {
    return requestJson(`/d/${encodeURIComponent(slug)}/actions`, { method: 'POST', body: JSON.stringify(input) });
}

export async function listDeviceScreens(deviceId: number): Promise<{ screens: DeviceScreen[]; online: boolean }> {
    return requestJson(`/api/v1/devices/${deviceId}/screens`);
}

export async function saveDeviceScreen(
    deviceId: number,
    display: string,
    input: { spec: unknown; pin: boolean },
): Promise<{ screen: DeviceScreen; warnings: string[] | null; delivered: boolean; device_error?: string }> {
    return requestJson(`/api/v1/devices/${deviceId}/screens/${encodeURIComponent(display)}`, {
        method: 'PUT',
        body: JSON.stringify(input),
    });
}

export async function resetDeviceScreen(deviceId: number, display: string): Promise<void> {
    await requestJson<void>(`/api/v1/devices/${deviceId}/screens/${encodeURIComponent(display)}`, { method: 'DELETE' });
}
