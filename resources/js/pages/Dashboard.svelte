<script lang="ts">
    import { inertia, router } from '@inertiajs/svelte';
    import EllipsisIcon from '@lucide/svelte/icons/ellipsis';
    import PlusIcon from '@lucide/svelte/icons/plus';
    import SearchIcon from '@lucide/svelte/icons/search';
    import UploadIcon from '@lucide/svelte/icons/upload';
    import {
        AlertDialog,
        AlertDialogBackdrop,
        AlertDialogClose,
        AlertDialogContent,
        AlertDialogDescription,
        AlertDialogTitle,
        createConfirm,
    } from '@ui-sdk/svelte/alert-dialog';
    import { Button } from '@ui-sdk/svelte/button';
    import { Checkbox, CheckboxIndicator } from '@ui-sdk/svelte/checkbox';
    import type { DialogContentState } from '@ui-sdk/svelte/dialog';
    import { Input, InputClear, InputGroup } from '@ui-sdk/svelte/input';
    import { Menu, MenuContent, MenuItem, MenuTrigger } from '@ui-sdk/svelte/menu';
    import { Progress, ProgressIndicator, ProgressTrack } from '@ui-sdk/svelte/progress';
    import { Select, SelectContent, SelectItem, SelectTrigger, SelectValue } from '@ui-sdk/svelte/select';
    import { Switch, SwitchThumb } from '@ui-sdk/svelte/switch';
    import { toast } from '@ui-sdk/svelte/toast';
    import ConfirmDialog, { type ConfirmRequest } from '@/components/ConfirmDialog.svelte';
    import EventStream from '@/components/EventStream.svelte';
    import PageHeader from '@/components/PageHeader.svelte';
    import Status, { otaTone } from '@/components/Status.svelte';
    import UploadReleaseDialog from '@/components/UploadReleaseDialog.svelte';
    import AppShell, { type Section } from '@/layouts/AppShell.svelte';
    import { deleteFirmwareRelease, rolloutFleetOta } from '@/lib/api';
    import { fleetHref } from '@/lib/fleets';
    import { copyToClipboard, formatBytes, formatRelativeTime, shortSha } from '@/lib/format';
    import { applyOtaFrame, isOtaActive, otaLabel } from '@/lib/ota';
    import { TelemetrySocket } from '@/lib/ws';
    import type {
        ConnectionState,
        DashboardProps,
        Device,
        DeviceEvent,
        FirmwareRelease,
        OtaDeployment,
    } from '@/types/atom';

    let {
        devices = [],
        recentEvents = [],
        stats,
        fleets = [],
        releases = [],
        deployments = [],
    }: DashboardProps = $props();

    const ALL_FLEETS = '__all__';
    const sectionTitles: Record<Section, string> = { devices: 'Devices', events: 'Events', firmware: 'Firmware' };

    let section = $state<Section>('devices');
    let liveDevices = $state<Device[]>([]);
    let liveEvents = $state<DeviceEvent[]>([]);
    let liveReleases = $state<FirmwareRelease[]>([]);
    let liveDeployments = $state<OtaDeployment[]>([]);
    let liveEventDelta = $state(0);
    let connectionState = $state<ConnectionState>('disconnected');
    let selectedFleet = $state('');
    let searchQuery = $state('');
    let onlineOnly = $state(false);
    let prefixFilter = $state('');
    let streamPaused = $state(false);
    let uploadOpen = $state(false);
    let rolloutOnlineOnly = $state(true);
    let rolloutForce = $state(false);
    let rollingOutReleaseId = $state<number | null>(null);
    let socket: TelemetrySocket | null = null;

    const confirm = createConfirm<ConfirmRequest>();
    const confirmRollout = createConfirm<{ release: FirmwareRelease; fleet: string }>();

    function sectionFromHash(): Section {
        const id = window.location.hash.slice(1);
        return id === 'events' || id === 'firmware' ? id : 'devices';
    }

    $effect(() => {
        section = sectionFromHash();
        const onHashChange = () => (section = sectionFromHash());
        window.addEventListener('hashchange', onHashChange);
        return () => window.removeEventListener('hashchange', onHashChange);
    });

    $effect(() => {
        liveDevices = devices.map((d) => ({ ...d }));
    });

    $effect(() => {
        liveEvents = recentEvents.slice(0, 200);
        liveEventDelta = 0;
    });

    $effect(() => {
        liveReleases = releases.map((r) => ({ ...r }));
    });

    $effect(() => {
        liveDeployments = deployments.map((d) => ({ ...d }));
    });

    $effect(() => {
        const ws = new TelemetrySocket({
            prefix: prefixFilter,
            fleet: selectedFleet,
            onStateChange: (state) => {
                connectionState = state;
            },
            onPresence: (frame) => {
                liveDevices = liveDevices.map((d) =>
                    d.id === frame.device_id || d.uid === frame.uid
                        ? { ...d, online: frame.online, last_seen_at: new Date().toISOString() }
                        : d,
                );
            },
            onEvent: (event) => {
                liveEventDelta += 1;
                if (streamPaused) {
                    return;
                }
                if (selectedFleet && event.fleet && event.fleet !== selectedFleet) {
                    return;
                }
                prependEvent(event);
            },
            onOtaStatus: (frame) => {
                liveDeployments = applyOtaFrame(liveDeployments, frame, 50);
                if (frame.status === 'succeeded') {
                    const release = liveReleases.find((r) => r.id === frame.release_id);
                    if (release) {
                        liveDevices = liveDevices.map((d) =>
                            d.id === frame.device_id ? { ...d, firmware_version: release.version } : d,
                        );
                    }
                }
            },
        });

        socket = ws;
        ws.connect();

        return () => {
            ws.close();
            if (socket === ws) {
                socket = null;
            }
        };
    });

    $effect(() => {
        socket?.updateSubscription(prefixFilter, selectedFleet);
    });

    function prependEvent(event: DeviceEvent) {
        if (liveEvents.some((e) => e.id === event.id && e.published_at === event.published_at)) {
            return;
        }
        liveEvents = [event, ...liveEvents].slice(0, 200);
    }

    const deviceById = $derived(new Map(liveDevices.map((d) => [d.id, d])));
    const releaseById = $derived(new Map(liveReleases.map((r) => [r.id, r])));

    const latestDeploymentByDevice = $derived.by(() => {
        const map = new Map<number, OtaDeployment>();
        for (const dep of liveDeployments) {
            if (!map.has(dep.device_id)) {
                map.set(dep.device_id, dep);
            }
        }
        return map;
    });

    const availableFleets = $derived(
        Array.from(new Set([...fleets, ...liveDevices.map((d) => d.fleet).filter(Boolean)])).sort((a, b) =>
            a.localeCompare(b),
        ),
    );

    const fleetItems = $derived([
        { value: ALL_FLEETS, label: 'All fleets' },
        ...availableFleets.map((fleet) => ({ value: fleet, label: fleet })),
    ]);

    const fleetDevices = $derived(
        selectedFleet ? liveDevices.filter((d) => d.fleet === selectedFleet) : liveDevices,
    );

    const filteredDevices = $derived.by(() => {
        const q = searchQuery.trim().toLowerCase();
        return fleetDevices.filter((d) => {
            if (onlineOnly && !d.online) {
                return false;
            }
            return (
                !q ||
                [d.name, d.uid, d.fleet, d.platform, d.firmware_version, ...(d.tags ?? [])].some((field) =>
                    field.toLowerCase().includes(q),
                )
            );
        });
    });

    const filteredReleases = $derived(
        selectedFleet ? liveReleases.filter((r) => !r.fleet || r.fleet === selectedFleet) : liveReleases,
    );

    const onlineCount = $derived(fleetDevices.filter((d) => d.online).length);
    const updatingDeviceCount = $derived(
        new Set(liveDeployments.filter((d) => isOtaActive(d.status)).map((d) => d.device_id)).size,
    );
    const recentDeployments = $derived(liveDeployments.slice(0, 12));
    const totalEventsCount = $derived((stats?.total_events ?? liveEvents.length) + liveEventDelta);

    function plural(count: number, noun: string): string {
        return `${count.toLocaleString()} ${noun}${count === 1 ? '' : 's'}`;
    }

    function handleReleaseUploaded(release: FirmwareRelease) {
        if (!liveReleases.some((r) => r.id === release.id)) {
            liveReleases = [release, ...liveReleases];
        }
        toast.success(`Uploaded v${release.version}`, {
            description: `${release.platform} · fleet ${release.fleet || 'default'}`,
        });
        router.reload({ only: ['releases', 'fleets'] });
    }

    async function rollOut(release: FirmwareRelease) {
        const fleet = release.fleet || selectedFleet || 'default';
        if (!(await confirmRollout({ release, fleet }))) {
            return;
        }

        rollingOutReleaseId = release.id;
        try {
            const res = await rolloutFleetOta(fleet, {
                release_id: release.id,
                online_only: rolloutOnlineOnly,
                force: rolloutForce,
            });
            const incoming = res.deployments ?? [];
            if (incoming.length) {
                const ids = new Set(incoming.map((d) => d.id));
                liveDeployments = [...incoming, ...liveDeployments.filter((d) => !ids.has(d.id))].slice(0, 50);
                toast.success(`Rolling out v${release.version} to ${fleet}`, {
                    description: `${res.dispatched_count} of ${plural(incoming.length, 'device')} received it now.`,
                });
            } else {
                toast.warning(`No devices to update in ${fleet}`, {
                    description: rolloutOnlineOnly
                        ? 'None of its devices are online. Turn off the online-only option to queue the update.'
                        : 'The fleet has no devices.',
                });
            }
        } catch (err) {
            toast.error('Rollout did not start', {
                description: err instanceof Error ? err.message : 'The server did not accept the rollout.',
            });
        } finally {
            rollingOutReleaseId = null;
        }
    }

    async function deleteRelease(release: FirmwareRelease) {
        const agreed = await confirm({
            title: `Delete v${release.version}?`,
            description: `${release.filename} is removed from the server. Devices already running it are not affected.`,
            action: 'Delete release',
            destructive: true,
        });
        if (!agreed) {
            return;
        }

        try {
            await deleteFirmwareRelease(release.id);
            liveReleases = liveReleases.filter((r) => r.id !== release.id);
            toast.success(`Deleted v${release.version}`);
        } catch (err) {
            toast.error('Release was not deleted', {
                description: err instanceof Error ? err.message : 'The server refused the request.',
            });
        }
    }

    async function copyText(text: string, what: string) {
        if (await copyToClipboard(text)) {
            toast.success(`Copied ${what}`);
        }
    }
</script>

<svelte:head>
    <title>{sectionTitles[section]} · Atom</title>
</svelte:head>

<AppShell active={section} crumbs={[{ label: sectionTitles[section] }]} {connectionState} samePage>
    {#snippet scope()}
        <Select
            items={fleetItems}
            value={selectedFleet || ALL_FLEETS}
            onValueChange={(value) => (selectedFleet = !value || value === ALL_FLEETS ? '' : String(value))}
        >
            <SelectTrigger aria-label="Fleet" class="h-8 w-28 min-w-0 shrink-0 justify-between sm:w-48">
                <SelectValue class="truncate" />
            </SelectTrigger>
            <SelectContent>
                {#each fleetItems as item (item.value)}
                    <SelectItem value={item.value}>{item.label}</SelectItem>
                {/each}
            </SelectContent>
        </Select>
    {/snippet}

    {#if section === 'devices'}
        <PageHeader title="Devices">
            {#snippet meta()}
                {plural(fleetDevices.length, 'device')} · {onlineCount} online
                {#if selectedFleet}
                    · fleet {selectedFleet}
                {:else}
                    · {plural(availableFleets.length, 'fleet')}
                {/if}
            {/snippet}
            {#snippet actions()}
                <Button data-variant="solid">
                    {#snippet render({ props })}
                        <a {...props} href="/devices/new"><PlusIcon aria-hidden="true" />Add device</a>
                    {/snippet}
                </Button>
            {/snippet}
        </PageHeader>

        {#if liveDevices.length === 0}
            <div class="panel flex flex-col items-center px-6 py-20 text-center">
                <p class="text-base font-medium">No devices yet</p>
                <p class="mt-1 max-w-md text-fg-muted">
                    Set up a Particle Argon or Xenon from the browser, or enter the code a board running Atom shows. It
                    shows up here with its variables, functions and events.
                </p>
                <Button data-variant="solid" class="mt-5">
                    {#snippet render({ props })}
                        <a {...props} href="/devices/new"><PlusIcon aria-hidden="true" />Add device</a>
                    {/snippet}
                </Button>
            </div>
        {:else}
            <div class="mb-3 flex flex-wrap items-center gap-x-4 gap-y-2">
                <InputGroup class="w-full items-center gap-2 ps-2.5 sm:w-80">
                    <SearchIcon size={14} aria-hidden="true" />
                    <Input
                        type="search"
                        aria-label="Search devices"
                        placeholder="Search by name, ID, tag or firmware"
                        bind:value={searchQuery}
                    />
                    <InputClear aria-label="Clear search" />
                </InputGroup>
                <label>
                    <Checkbox bind:checked={onlineOnly}><CheckboxIndicator /></Checkbox>
                    Online only
                </label>
            </div>

            <div class="scroll-thin overflow-x-auto">
                <table class="data-table">
                    <thead>
                        <tr>
                            <th>Device</th>
                            <th>ID</th>
                            <th>Fleet</th>
                            <th>Tags</th>
                            <th>Platform</th>
                            <th>Firmware</th>
                            <th class="hidden xl:table-cell">Exposes</th>
                            <th>Last seen</th>
                            <th class="w-10"><span class="sr-only">Actions</span></th>
                        </tr>
                    </thead>
                    <tbody>
                        {#each filteredDevices as device (device.id)}
                            {@const ota = latestDeploymentByDevice.get(device.id)}
                            {@const fnCount = (device.functions ?? []).length}
                            {@const varCount = Object.keys(device.variables ?? {}).length}
                            <tr>
                                <td>
                                    <Status tone={device.online ? 'live' : 'idle'}>
                                        <a
                                            href={`/devices/${device.id}`}
                                            use:inertia
                                            class="font-medium text-fg underline-offset-4 hover:underline"
                                        >
                                            {device.name}
                                        </a>
                                        <span class="sr-only">{device.online ? 'online' : 'offline'}</span>
                                    </Status>
                                </td>
                                <td class="font-mono text-xs text-fg-muted">{device.uid}</td>
                                <td>
                                    <a
                                        href={fleetHref(device.fleet || 'default')}
                                        use:inertia
                                        class="underline-offset-4 hover:underline"
                                    >
                                        {device.fleet || 'default'}
                                    </a>
                                </td>
                                <td>
                                    <span class="flex gap-1">
                                        {#each device.tags ?? [] as tag (tag)}
                                            <span class="rounded-sm border border-line-strong px-1.5 font-mono text-xs leading-5">
                                                {tag}
                                            </span>
                                        {:else}
                                            <span class="text-fg-subtle">—</span>
                                        {/each}
                                    </span>
                                </td>
                                <td class="text-fg-muted">{device.platform || 'unknown'}</td>
                                <td>
                                    <span class="font-mono text-xs">v{device.firmware_version || '0.0.0'}</span>
                                    {#if ota && isOtaActive(ota.status)}
                                        <span class="ms-2 text-xs text-fg-muted">
                                            {ota.status === 'pending'
                                                ? 'Update pending'
                                                : `${otaLabel(ota.status)} ${Math.round(ota.progress)}%`}
                                        </span>
                                    {:else if ota?.status === 'deferred'}
                                        <span class="ms-2 text-xs text-warn">Update deferred</span>
                                    {:else if ota?.status === 'staged'}
                                        <span class="ms-2 text-xs text-warn">Update staged</span>
                                    {:else if ota?.status === 'failed'}
                                        <span class="ms-2 text-xs text-danger">Update failed</span>
                                    {/if}
                                </td>
                                <td class="hidden text-fg-muted xl:table-cell">
                                    {#if fnCount + varCount === 0}
                                        <span class="text-fg-subtle">—</span>
                                    {:else}
                                        {plural(fnCount, 'function')}, {plural(varCount, 'variable')}
                                    {/if}
                                </td>
                                <td class="text-fg-muted">
                                    {device.online ? 'Connected' : formatRelativeTime(device.last_seen_at)}
                                </td>
                                <td class="text-end">
                                    <Menu>
                                        <MenuTrigger
                                            aria-label={`Actions for ${device.name}`}
                                            data-variant="ghost"
                                            data-size="sm"
                                        >
                                            <EllipsisIcon aria-hidden="true" />
                                        </MenuTrigger>
                                        <MenuContent align="end">
                                            <MenuItem onSelect={() => router.visit(`/devices/${device.id}`)}>
                                                Open device
                                            </MenuItem>
                                            <MenuItem onSelect={() => copyText(device.uid, 'device ID')}>
                                                Copy device ID
                                            </MenuItem>
                                        </MenuContent>
                                    </Menu>
                                </td>
                            </tr>
                        {:else}
                            <tr>
                                <td colspan="9" class="!h-32 text-center text-fg-muted">
                                    No devices match these filters.
                                    <button
                                        type="button"
                                        class="ms-1 cursor-pointer text-fg underline underline-offset-4"
                                        onclick={() => {
                                            searchQuery = '';
                                            onlineOnly = false;
                                            selectedFleet = '';
                                        }}
                                    >
                                        Clear filters
                                    </button>
                                </td>
                            </tr>
                        {/each}
                    </tbody>
                </table>
            </div>
        {/if}
    {:else if section === 'events'}
        <PageHeader title="Events">
            {#snippet meta()}
                {plural(totalEventsCount, 'event')} recorded
                {#if liveEventDelta > 0}
                    · {liveEventDelta.toLocaleString()} since you opened this page
                {/if}
            {/snippet}
        </PageHeader>

        <EventStream
            events={liveEvents}
            prefix={prefixFilter}
            paused={streamPaused}
            defaultFleet={selectedFleet || 'default'}
            onPrefixChange={(value) => (prefixFilter = value)}
            onTogglePause={() => (streamPaused = !streamPaused)}
            onClear={() => (liveEvents = [])}
            onPublished={prependEvent}
        />
    {:else}
        <PageHeader title="Firmware">
            {#snippet meta()}
                {plural(filteredReleases.length, 'release')}
                {#if updatingDeviceCount > 0}
                    · {plural(updatingDeviceCount, 'device')} updating now
                {/if}
            {/snippet}
            {#snippet actions()}
                <Button data-variant="solid" onclick={() => (uploadOpen = true)}>
                    <UploadIcon aria-hidden="true" />
                    Upload firmware
                </Button>
            {/snippet}
        </PageHeader>

        {#if filteredReleases.length === 0}
            <div class="panel flex flex-col items-center px-6 py-20 text-center">
                <p class="text-base font-medium">No firmware releases</p>
                <p class="mt-1 max-w-md text-fg-muted">
                    Upload a compiled <code>.bin</code> image. You can then flash it to a single device or roll it
                    out to every device in a fleet.
                </p>
                <Button data-variant="solid" class="mt-5" onclick={() => (uploadOpen = true)}>
                    <UploadIcon aria-hidden="true" />
                    Upload firmware
                </Button>
            </div>
        {:else}
            <div class="scroll-thin overflow-x-auto">
                <table class="data-table">
                    <thead>
                        <tr>
                            <th>Version</th>
                            <th>File</th>
                            <th>Platform</th>
                            <th>Fleet</th>
                            <th>Size</th>
                            <th>SHA-256</th>
                            <th>Uploaded</th>
                            <th class="w-10"><span class="sr-only">Actions</span></th>
                        </tr>
                    </thead>
                    <tbody>
                        {#each filteredReleases as release (release.id)}
                            <tr>
                                <td class="font-mono font-medium">v{release.version}</td>
                                <td class="max-w-72">
                                    <span class="block truncate font-mono text-xs" title={release.filename}>
                                        {release.filename}
                                    </span>
                                    {#if release.notes}
                                        <span class="block truncate text-xs text-fg-muted" title={release.notes}>
                                            {release.notes}
                                        </span>
                                    {/if}
                                </td>
                                <td class="text-fg-muted">{release.platform}</td>
                                <td>{release.fleet || 'default'}</td>
                                <td class="text-fg-muted">{formatBytes(release.size_bytes)}</td>
                                <td class="font-mono text-xs text-fg-muted" title={release.sha256}>
                                    {shortSha(release.sha256)}
                                </td>
                                <td class="text-fg-muted">{formatRelativeTime(release.created_at)}</td>
                                <td>
                                    <div class="flex items-center justify-end gap-1">
                                        <Button
                                            data-size="sm"
                                            disabled={rollingOutReleaseId === release.id}
                                            focusableWhenDisabled
                                            onclick={() => void rollOut(release)}
                                        >
                                            {rollingOutReleaseId === release.id ? 'Starting…' : 'Roll out'}
                                        </Button>
                                        <Menu>
                                            <MenuTrigger
                                                aria-label={`Actions for v${release.version}`}
                                                data-variant="ghost"
                                                data-size="sm"
                                            >
                                                <EllipsisIcon aria-hidden="true" />
                                            </MenuTrigger>
                                            <MenuContent align="end">
                                                <MenuItem onSelect={() => copyText(release.sha256, 'SHA-256')}>
                                                    Copy SHA-256
                                                </MenuItem>
                                                <MenuItem class="text-danger" onSelect={() => void deleteRelease(release)}>
                                                    Delete release
                                                </MenuItem>
                                            </MenuContent>
                                        </Menu>
                                    </div>
                                </td>
                            </tr>
                        {/each}
                    </tbody>
                </table>
            </div>
        {/if}

        {#if recentDeployments.length > 0}
            <h2 class="mt-10 mb-3 text-base font-medium">Deployments</h2>
            <div class="scroll-thin overflow-x-auto">
                <table class="data-table">
                    <thead>
                        <tr>
                            <th>Device</th>
                            <th>Release</th>
                            <th>Status</th>
                            <th class="w-56">Progress</th>
                            <th>Updated</th>
                        </tr>
                    </thead>
                    <tbody>
                        {#each recentDeployments as dep (dep.id)}
                            {@const device = deviceById.get(dep.device_id)}
                            {@const release = releaseById.get(dep.release_id)}
                            {@const active = isOtaActive(dep.status)}
                            <tr>
                                <td>
                                    <a
                                        href={`/devices/${dep.device_id}`}
                                        use:inertia
                                        class="font-medium underline-offset-4 hover:underline"
                                    >
                                        {device ? device.name : `Device ${dep.device_id}`}
                                    </a>
                                </td>
                                <td>
                                    {#if release}
                                        <span class="font-mono text-xs">v{release.version}</span>
                                        <span class="ms-2 text-fg-muted">{release.platform}</span>
                                    {:else}
                                        <span class="text-fg-muted">Deleted release</span>
                                    {/if}
                                </td>
                                <td>
                                    <Status tone={otaTone(dep.status)}>{otaLabel(dep.status)}</Status>
                                </td>
                                <td>
                                    {#if dep.status === 'pending'}
                                        <span class="text-fg-muted">Waiting for the device</span>
                                    {:else if dep.status === 'deferred'}
                                        <span class="text-fg-muted">Waiting for the device to enable updates</span>
                                    {:else if dep.status === 'staged'}
                                        <span class="block max-w-56 truncate text-xs text-fg-muted" title={dep.error_message}>
                                            {dep.error_message || 'Staged on the device'}
                                        </span>
                                    {:else if active}
                                        <div class="flex items-center gap-3">
                                            <Progress
                                                value={dep.progress}
                                                aria-label={`Update progress for ${device?.name ?? 'device'}`}
                                                class="flex-1"
                                            >
                                                <ProgressTrack><ProgressIndicator /></ProgressTrack>
                                            </Progress>
                                            <span class="w-9 text-end text-xs text-fg-muted">
                                                {Math.round(dep.progress)}%
                                            </span>
                                        </div>
                                    {:else if dep.status === 'failed' && dep.error_message}
                                        <span class="block max-w-56 truncate text-xs text-danger" title={dep.error_message}>
                                            {dep.error_message}
                                        </span>
                                    {:else}
                                        <span class="text-fg-subtle">—</span>
                                    {/if}
                                </td>
                                <td class="text-fg-muted">
                                    {formatRelativeTime(dep.completed_at ?? dep.updated_at)}
                                </td>
                            </tr>
                        {/each}
                    </tbody>
                </table>
            </div>
        {/if}
    {/if}
</AppShell>


<UploadReleaseDialog
    bind:open={uploadOpen}
    fleets={availableFleets}
    defaultFleet={selectedFleet || 'default'}
    onUploaded={handleReleaseUploaded}
/>

<ConfirmDialog {confirm} />

<AlertDialog controller={confirmRollout.controller}>
    <AlertDialogBackdrop />
    <AlertDialogContent class="w-[min(26rem,calc(100vw-2rem))]">
        {#snippet children(state: DialogContentState<{ release: FirmwareRelease; fleet: string }>)}
            <div>
                <AlertDialogTitle>
                    Roll out v{state.payload?.release.version} to {state.payload?.fleet}?
                </AlertDialogTitle>
                <AlertDialogDescription>
                    Every device in the fleet is told to download and flash this build, then reboot. The rollout
                    is not filtered by platform, and this release is built for {state.payload?.release.platform}.
                </AlertDialogDescription>
            </div>
            <label>
                <Switch bind:checked={rolloutOnlineOnly}><SwitchThumb /></Switch>
                Only devices that are online now
            </label>
            <label class="items-start">
                <Switch bind:checked={rolloutForce} class="mt-0.5"><SwitchThumb /></Switch>
                <span>
                    Force
                    <span class="block text-xs text-fg-muted">Install even if the device has updates disabled</span>
                </span>
            </label>
            <div class="flex justify-end gap-2">
                <AlertDialogClose>Cancel</AlertDialogClose>
                <AlertDialogClose value="confirm" data-variant="solid">Roll out</AlertDialogClose>
            </div>
        {/snippet}
    </AlertDialogContent>
</AlertDialog>
