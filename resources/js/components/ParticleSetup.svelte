<script lang="ts">
    import CheckIcon from '@lucide/svelte/icons/check';
    import EyeIcon from '@lucide/svelte/icons/eye';
    import EyeOffIcon from '@lucide/svelte/icons/eye-off';
    import UsbIcon from '@lucide/svelte/icons/usb';
    import XIcon from '@lucide/svelte/icons/x';
    import { Button } from '@ui-sdk/svelte/button';
    import { Field, FieldDescription, FieldLabel } from '@ui-sdk/svelte/field';
    import { Input } from '@ui-sdk/svelte/input';
    import { PasswordInput, PasswordInputControl, PasswordInputToggle } from '@ui-sdk/svelte/password-input';
    import { Progress, ProgressIndicator, ProgressLabel, ProgressTrack, ProgressValue } from '@ui-sdk/svelte/progress';
    import {
        SegmentedControl,
        SegmentedControlIndicator,
        SegmentedControlItem,
    } from '@ui-sdk/svelte/segmented-control';
    import { Select, SelectContent, SelectItem, SelectTrigger, SelectValue } from '@ui-sdk/svelte/select';
    import SuggestField from '@/components/SuggestField.svelte';
    import { acceptClaim, startAdoption, updateDevice } from '@/lib/api';
    import {
        atomSerialFilter,
        boardForDfu,
        checkImage,
        claimCodePattern,
        claimedPattern,
        deviceOsSerialFilter,
        dfuFilters,
        flashImage,
        particleBoards,
        rebootIntoDfu,
        SerialConsole,
        shellArg,
        type FlashProgress,
        type ParticleBoard,
    } from '@/lib/particle';
    import type { Device } from '@/types/atom';

    interface Props {
        fleets: string[];
        gateways: Device[];
    }

    let { fleets, gateways }: Props = $props();

    type Step = 'details' | 'dfu' | 'flash' | 'connect' | 'join' | 'done';
    const steps: { id: Step; title: string }[] = [
        { id: 'dfu', title: 'Put the board in DFU mode' },
        { id: 'flash', title: 'Install Atom' },
        { id: 'connect', title: 'Connect to Atom on the board' },
        { id: 'join', title: 'Join your team' },
    ];

    const supported = typeof navigator !== 'undefined' && 'usb' in navigator && 'serial' in navigator;

    let board = $state<ParticleBoard>('argon');
    let name = $state('');
    let fleet = $state('default');
    let ssid = $state('');
    let password = $state('');
    let gatewayId = $state<string | null>(null);

    let step = $state<Step>('details');
    let busy = $state(false);
    let error = $state<string | null>(null);
    let progress = $state<FlashProgress | null>(null);
    let log = $state<string[]>([]);
    let device = $state<Device | null>(null);
    let console: SerialConsole | null = null;

    const gatewayItems = $derived(
        gateways.map((g) => ({ value: String(g.id), label: g.online ? g.name : `${g.name} (offline)` })),
    );
    const gateway = $derived(gateways.find((g) => String(g.id) === gatewayId) ?? null);
    const stepIndex = $derived(steps.findIndex((s) => s.id === step));
    const ready = $derived(board === 'argon' ? ssid.trim() !== '' : gateway !== null);
    const percent = $derived(progress && progress.total > 0 ? Math.round((progress.done / progress.total) * 100) : 0);

    $effect(() => {
        if (gatewayId === null) {
            gatewayId = String(gateways.find((g) => g.online)?.id ?? gateways[0]?.id ?? '') || null;
        }
    });

    function addLine(line: string) {
        log = [...log.slice(-199), line];
    }

    async function run(work: () => Promise<void>) {
        busy = true;
        error = null;
        try {
            await work();
        } catch (err) {
            // Closing a browser picker without choosing is not a failure.
            if (!(err instanceof DOMException && err.name === 'NotFoundError')) {
                error = err instanceof Error ? err.message : String(err);
            }
        } finally {
            busy = false;
        }
    }

    function start(e: SubmitEvent) {
        e.preventDefault();
        log = [];
        device = null;
        step = 'dfu';
    }

    const enterDfu = () =>
        run(async () => {
            const port = await navigator.serial.requestPort({ filters: [deviceOsSerialFilter, atomSerialFilter] });
            await rebootIntoDfu(port);
            step = 'flash';
        });

    const install = () =>
        run(async () => {
            const usb = await navigator.usb.requestDevice({ filters: dfuFilters });
            const found = boardForDfu(usb);
            if (found !== board) {
                throw new Error(
                    `This board is ${found ? `a ${particleBoards[found].name}` : 'not an Argon or Xenon'}. Choose it above and start again.`,
                );
            }
            const response = await fetch(`/firmware/atom-${board}.bin`);
            if (!response.ok) {
                throw new Error(`Could not download the ${particleBoards[board].name} image (${response.status}).`);
            }
            const image = new Uint8Array(await response.arrayBuffer());
            checkImage(image, board);
            await flashImage(usb, image, (p) => (progress = p));
            progress = null;
            step = 'connect';
            // A board set up from this browser before is already allowed; reconnect without asking.
            await sleep(4000);
            const known = await findAtomPort();
            if (known) {
                await join(known);
            }
        });

    const connect = () =>
        run(async () => {
            await join(await navigator.serial.requestPort({ filters: [atomSerialFilter] }));
        });

    async function findAtomPort(): Promise<SerialPort | null> {
        const ports = await navigator.serial.getPorts();
        return (
            ports.find((p) => {
                const info = p.getInfo();
                return (
                    info.usbVendorId === atomSerialFilter.usbVendorId &&
                    info.usbProductId === atomSerialFilter.usbProductId
                );
            }) ?? null
        );
    }

    async function openConsole(port: SerialPort): Promise<SerialConsole> {
        await console?.close();
        console = new SerialConsole(port, addLine);
        await console.open();
        return console;
    }

    // After a restart the board comes back as a new port, which this page
    // may already use; waits for it.
    async function reopenConsole(): Promise<SerialConsole> {
        for (let tries = 0; tries < 40; tries++) {
            await sleep(500);
            const port = await findAtomPort();
            if (port) {
                try {
                    return await openConsole(port);
                } catch {
                    // Still enumerating.
                }
            }
        }
        throw new Error('The board did not come back after restarting. Reconnect it and try again.');
    }

    // Points the board at this server with no token, so it asks to be
    // claimed. An Argon shows a code once it is on Wi-Fi, which is accepted
    // here; a Xenon joins the gateway's Thread network while the gateway
    // adopts, and the gateway claims it.
    async function join(port: SerialPort) {
        step = 'join';
        let c = await openConsole(port);
        await c.send(`cloud set ${window.location.origin}`);
        if (board === 'argon') {
            await c.send(`wifi set ${shellArg(ssid.trim())} ${shellArg(password)}`);
        } else {
            // Forget any old Thread network so the Xenon joins the gateway's; it restarts.
            await c.send('atom mesh leave');
            await startAdoption(gateway!.id);
            c = await reopenConsole();
        }
        const id = await claimed(c);
        const response = await updateDevice(id, {
            ...(name.trim() ? { name: name.trim() } : {}),
            fleet: fleet.trim() || 'default',
        });
        device = response.device;
        step = 'done';
        await console?.close();
    }

    // Resolves with the device ID once the board says it was claimed,
    // accepting the code it shows on the way.
    function claimed(c: SerialConsole): Promise<number> {
        const wait = 5 * 60_000;
        return new Promise((resolve, reject) => {
            c.waitFor(claimedPattern, wait).then(
                ([, id]) => resolve(Number(id)),
                () =>
                    reject(
                        new Error(
                            board === 'argon'
                                ? 'The Argon did not reach Atom. Check the Wi-Fi network and password, then try again.'
                                : `The Xenon did not join ${gateway?.name ?? 'the gateway'}. Check that it is online and close by, then try again.`,
                        ),
                    ),
            );
            c.waitFor(claimCodePattern, wait).then(
                ([, code]) => acceptClaim({ code, name: name.trim() || undefined, fleet: fleet.trim() || 'default' }).catch(reject),
                () => {},
            );
        });
    }

    function sleep(ms: number) {
        return new Promise((resolve) => setTimeout(resolve, ms));
    }

    function stepState(id: Step): 'done' | 'active' | 'pending' {
        const index = steps.findIndex((s) => s.id === id);
        if (step === 'done' || index < stepIndex) {
            return 'done';
        }
        return index === stepIndex ? 'active' : 'pending';
    }

    function reset() {
        void console?.close();
        step = 'details';
        error = null;
        progress = null;
    }
</script>

{#if !supported}
    <p class="text-fg-muted">
        Setting up a board over USB needs Chrome or Edge on a computer, which can reach USB devices from a web page. Use
        a claim code instead, or open this page in one of those browsers.
    </p>
{:else if step === 'details'}
    <form onsubmit={start} class="flex flex-col gap-4">
        <Field>
            <FieldLabel>Board</FieldLabel>
            <SegmentedControl value={board} onValueChange={(v) => (board = v as ParticleBoard)}>
                <SegmentedControlIndicator />
                <SegmentedControlItem value="argon">Argon</SegmentedControlItem>
                <SegmentedControlItem value="xenon">Xenon</SegmentedControlItem>
            </SegmentedControl>
            <FieldDescription>
                {board === 'argon'
                    ? 'The Argon reaches Atom over Wi-Fi and relays Xenons on its Thread network.'
                    : 'The Xenon has no Wi-Fi: it reaches Atom through an Argon nearby.'}
            </FieldDescription>
        </Field>

        <div class="grid gap-4 sm:grid-cols-2">
            <Field>
                <FieldLabel>Name</FieldLabel>
                <Input bind:value={name} placeholder={`${board}-kitchen`} autocomplete="off" />
            </Field>
            <SuggestField bind:value={fleet} label="Fleet" suggestions={['default', ...fleets]} placeholder="default" />
        </div>

        {#if board === 'argon'}
            <div class="grid gap-4 sm:grid-cols-2">
                <Field>
                    <FieldLabel>Wi-Fi network</FieldLabel>
                    <Input bind:value={ssid} required autocomplete="off" />
                </Field>
                <Field>
                    <FieldLabel>Wi-Fi password</FieldLabel>
                    <PasswordInput bind:value={password} autoComplete="off">
                        <PasswordInputControl />
                        <PasswordInputToggle aria-label="Show password">
                            {#snippet children(state)}
                                {#if state.visible}
                                    <EyeOffIcon aria-hidden="true" />
                                {:else}
                                    <EyeIcon aria-hidden="true" />
                                {/if}
                            {/snippet}
                        </PasswordInputToggle>
                    </PasswordInput>
                    <FieldDescription>Sent to the board over USB, never to Atom.</FieldDescription>
                </Field>
            </div>
        {:else if gateways.length === 0}
            <p class="rounded-md border border-line px-3 py-2 text-fg-muted">
                Set up an Argon first. Xenons reach Atom through one.
            </p>
        {:else}
            <Field>
                <FieldLabel>Argon to join</FieldLabel>
                <Select bind:value={gatewayId} items={gatewayItems}>
                    <SelectTrigger>
                        <SelectValue />
                    </SelectTrigger>
                    <SelectContent>
                        {#each gatewayItems as item (item.value)}
                            <SelectItem value={item.value}>{item.label}</SelectItem>
                        {/each}
                    </SelectContent>
                </Select>
                <FieldDescription>The Argon lets the Xenon onto its Thread network and adds it to Atom.</FieldDescription>
            </Field>
        {/if}

        <div class="flex justify-end">
            <Button type="submit" data-variant="solid" disabled={!ready} focusableWhenDisabled>
                <UsbIcon aria-hidden="true" />
                Set up over USB
            </Button>
        </div>
    </form>
{:else}
    <ol class="flex flex-col gap-4">
        {#each steps as s, i (s.id)}
            {@const state = stepState(s.id)}
            <li class="flex gap-3">
                <span
                    class={[
                        'mt-0.5 flex size-6 shrink-0 items-center justify-center rounded-full border font-mono text-xs',
                        state === 'done' && 'border-fg bg-fg text-canvas',
                        state === 'active' && 'border-fg',
                        state === 'pending' && 'border-line text-fg-muted',
                    ]}
                >
                    {#if state === 'done'}
                        <CheckIcon size={14} aria-hidden="true" />
                    {:else}
                        {i + 1}
                    {/if}
                </span>
                <div class="flex min-w-0 flex-1 flex-col gap-2">
                    <p class={state === 'pending' ? 'text-fg-muted' : 'font-medium'}>{s.title}</p>
                    {#if state === 'active'}
                        {#if s.id === 'dfu'}
                            <p class="text-fg-muted">
                                Plug the {particleBoards[board].name} in with USB and choose it. It restarts and blinks
                                yellow.
                            </p>
                            <div class="flex flex-wrap gap-2">
                                <Button data-variant="solid" disabled={busy} onclick={enterDfu}>Choose board</Button>
                                <Button data-variant="ghost" disabled={busy} onclick={() => (step = 'flash')}>
                                    It already blinks yellow
                                </Button>
                            </div>
                            <p class="text-xs text-fg-muted">
                                Not showing up? Hold MODE, tap RESET, and let go of MODE when the light blinks yellow.
                            </p>
                        {:else if s.id === 'flash'}
                            {#if progress}
                                <Progress value={percent}>
                                    <div class="flex justify-between text-xs text-fg-muted">
                                        <ProgressLabel>
                                            {progress.phase === 'erasing'
                                                ? 'Erasing'
                                                : progress.phase === 'writing'
                                                  ? 'Writing'
                                                  : 'Restarting'}
                                        </ProgressLabel>
                                        <ProgressValue class="font-mono" />
                                    </div>
                                    <ProgressTrack class="mt-1 h-1.5 overflow-hidden rounded-full bg-line">
                                        <ProgressIndicator class="h-full bg-fg transition-[width]" />
                                    </ProgressTrack>
                                </Progress>
                            {:else}
                                <p class="text-fg-muted">Choose the board blinking yellow. Keep it plugged in.</p>
                                <div>
                                    <Button data-variant="solid" disabled={busy} onclick={install}>Choose board</Button>
                                </div>
                            {/if}
                        {:else if s.id === 'connect'}
                            <p class="text-fg-muted">The board restarted into Atom. Choose it once more.</p>
                            <div>
                                <Button data-variant="solid" disabled={busy} onclick={connect}>Choose board</Button>
                            </div>
                        {:else if s.id === 'join'}
                            <p class="text-fg-muted">
                                {board === 'argon'
                                    ? `Joining ${ssid.trim()} and asking Atom to add the board.`
                                    : `Joining ${gateway?.name}'s Thread network. This takes up to a minute.`}
                            </p>
                        {/if}
                    {/if}
                </div>
            </li>
        {/each}
    </ol>

    {#if error}
        <div role="alert" class="mt-4 flex items-start gap-2 rounded-md border border-danger/40 px-3 py-2 text-danger">
            <XIcon size={16} class="mt-0.5 shrink-0" aria-hidden="true" />
            <p>{error}</p>
        </div>
    {/if}

    {#if step === 'done' && device}
        <div class="mt-4 flex flex-wrap items-center justify-between gap-3 rounded-md border border-line px-3 py-3">
            <p><span class="font-medium">{device.name}</span> is in your team.</p>
            <div class="flex gap-2">
                <Button data-variant="ghost" onclick={reset}>Set up another</Button>
                <Button data-variant="solid">
                    {#snippet render({ props })}<a {...props} href={`/devices/${device!.id}`}>Open device</a>{/snippet}
                </Button>
            </div>
        </div>
    {:else}
        <div class="mt-4 flex justify-end">
            <Button data-variant="ghost" onclick={reset}>Start over</Button>
        </div>
    {/if}

    {#if log.length > 0}
        <details class="mt-4">
            <summary class="cursor-pointer text-xs text-fg-muted">Board output</summary>
            <pre
                class="scroll-thin mt-2 max-h-56 overflow-auto rounded-md border border-line bg-raised p-3 font-mono text-xs">{log.join(
                    '\n',
                )}</pre>
        </details>
    {/if}
{/if}
