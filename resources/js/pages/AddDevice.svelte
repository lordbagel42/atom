<script lang="ts">
    import { Button } from '@ui-sdk/svelte/button';
    import { Field, FieldDescription, FieldLabel } from '@ui-sdk/svelte/field';
    import { Input } from '@ui-sdk/svelte/input';
    import { toast } from '@ui-sdk/svelte/toast';
    import PageHeader from '@/components/PageHeader.svelte';
    import ParticleSetup from '@/components/ParticleSetup.svelte';
    import RegisterDeviceDialog from '@/components/RegisterDeviceDialog.svelte';
    import SuggestField from '@/components/SuggestField.svelte';
    import AppShell from '@/layouts/AppShell.svelte';
    import { acceptClaim, listNearbyClaims, startAdoption } from '@/lib/api';
    import { formatRelativeTime } from '@/lib/format';
    import type { AddDeviceProps, Device, DeviceClaim } from '@/types/atom';

    let { fleets = [], gateways = [], adopters = [], code = '' }: AddDeviceProps = $props();

    let claimCode = $state('');
    let claimName = $state('');
    let claimFleet = $state('default');
    let claiming = $state(false);
    let claimError = $state<string | null>(null);
    let nearby = $state<DeviceClaim[]>([]);
    let adding = $state<number | null>(null);
    let adoptingUntil = $state<Record<number, string>>({});
    let registerOpen = $state(false);
    let now = $state(Date.now());

    $effect(() => {
        claimCode = code;
    });

    // Boards that ask to be claimed poll every 10 s, so the list follows them closely.
    $effect(() => {
        let stopped = false;
        const refresh = async () => {
            try {
                const claims = await listNearbyClaims();
                if (!stopped) {
                    nearby = claims;
                }
            } catch {
                // The next poll tries again.
            }
            now = Date.now();
        };
        void refresh();
        const timer = setInterval(refresh, 3000);
        return () => {
            stopped = true;
            clearInterval(timer);
        };
    });

    function adopting(device: Device): boolean {
        const until = adoptingUntil[device.id] ?? device.adopting_until;
        return until !== null && until !== undefined && Date.parse(until) > now;
    }

    async function claim(e: SubmitEvent) {
        e.preventDefault();
        claiming = true;
        claimError = null;
        try {
            const device = await acceptClaim({
                code: claimCode.trim(),
                name: claimName.trim() || undefined,
                fleet: claimFleet.trim() || 'default',
            });
            toast.success(`Added ${device.name}. It connects within a few seconds.`);
            claimCode = '';
            claimName = '';
        } catch (err) {
            claimError = err instanceof Error ? err.message : 'The board could not be added.';
        } finally {
            claiming = false;
        }
    }

    async function addNearby(c: DeviceClaim) {
        adding = c.id;
        try {
            const device = await acceptClaim({ code: c.code });
            nearby = nearby.filter((n) => n.id !== c.id);
            toast.success(`Added ${device.name}. It connects within a few seconds.`);
        } catch (err) {
            toast.error(err instanceof Error ? err.message : 'The board could not be added.');
        } finally {
            adding = null;
        }
    }

    async function adopt(device: Device) {
        try {
            const result = await startAdoption(device.id);
            adoptingUntil = { ...adoptingUntil, [device.id]: result.adopting_until };
            now = Date.now();
            toast.success(`${device.name} adds new boards for 5 minutes.`);
        } catch (err) {
            toast.error(err instanceof Error ? err.message : 'Adoption could not start.');
        }
    }
</script>

<svelte:head>
    <title>Add a device · Atom</title>
</svelte:head>

<AppShell active="devices" crumbs={[{ label: 'Devices', href: '/' }, { label: 'Add a device' }]}>
    <PageHeader title="Add a device">
        {#snippet meta()}Particle Argons and Xenons set up from this page. Any board running Atom joins with a code.{/snippet}
        {#snippet actions()}
            <Button data-variant="ghost" onclick={() => (registerOpen = true)}>Register with a token</Button>
        {/snippet}
    </PageHeader>

    <div class="grid gap-4 lg:grid-cols-[minmax(0,3fr)_minmax(0,2fr)]">
        <section aria-labelledby="usb-heading" class="panel flex flex-col gap-4 p-5">
            <div>
                <h2 id="usb-heading" class="text-base font-medium">Set up a Particle board over USB</h2>
                <p class="mt-1 text-fg-muted">
                    Installs Atom on an Argon or Xenon, puts it on your network and adds it here. Particle's bootloader
                    stays, so the board can go back to Device OS.
                </p>
            </div>
            <ParticleSetup {fleets} {gateways} />
        </section>

        <div class="flex flex-col gap-4">
            <section aria-labelledby="code-heading" class="panel flex flex-col gap-4 p-5">
                <div>
                    <h2 id="code-heading" class="text-base font-medium">Enter a claim code</h2>
                    <p class="mt-1 text-fg-muted">A board running Atom with no token prints a code on its serial console.</p>
                </div>
                <form onsubmit={claim} class="flex flex-col gap-4">
                    <Field>
                        <FieldLabel>Code</FieldLabel>
                        <Input
                            bind:value={claimCode}
                            placeholder="BCDF-GHJK"
                            required
                            autocomplete="off"
                            class="font-mono uppercase"
                        />
                    </Field>
                    <div class="grid gap-4 sm:grid-cols-2">
                        <Field>
                            <FieldLabel>Name</FieldLabel>
                            <Input bind:value={claimName} placeholder="Optional" autocomplete="off" />
                        </Field>
                        <SuggestField
                            bind:value={claimFleet}
                            label="Fleet"
                            suggestions={['default', ...fleets]}
                            placeholder="default"
                        />
                    </div>
                    {#if claimError}
                        <p role="alert" class="text-xs text-danger">{claimError}</p>
                    {/if}
                    <div class="flex justify-end">
                        <Button type="submit" data-variant="solid" disabled={claiming} focusableWhenDisabled>
                            {claiming ? 'Adding…' : 'Add board'}
                        </Button>
                    </div>
                </form>
            </section>

            <section aria-labelledby="nearby-heading" class="panel flex flex-col gap-3 p-5">
                <div>
                    <h2 id="nearby-heading" class="text-base font-medium">Waiting nearby</h2>
                    <p class="mt-1 text-fg-muted">
                        Boards asking to be claimed from your network or through your Argons.
                    </p>
                </div>
                {#if nearby.length === 0}
                    <p class="text-fg-subtle">No boards are waiting.</p>
                {:else}
                    <ul class="flex flex-col divide-y divide-line rounded-md border border-line">
                        {#each nearby as c (c.id)}
                            <li class="flex items-center justify-between gap-3 px-3 py-2">
                                <div class="min-w-0">
                                    <p class="truncate">
                                        {c.name || c.platform || 'Board'}
                                        <span class="font-mono text-xs text-fg-muted">{c.platform}</span>
                                    </p>
                                    <p class="truncate font-mono text-xs text-fg-subtle">
                                        {c.code} · {c.hardware_id} · {formatRelativeTime(c.created_at)}
                                    </p>
                                </div>
                                <Button
                                    data-size="sm"
                                    disabled={adding === c.id}
                                    focusableWhenDisabled
                                    onclick={() => addNearby(c)}
                                >
                                    Add
                                </Button>
                            </li>
                        {/each}
                    </ul>
                {/if}

                {#if adopters.length > 0}
                    <Field>
                        <FieldLabel>Let a board add its neighbors</FieldLabel>
                        <FieldDescription>
                            For 5 minutes, boards that ask to be claimed from its network join its fleet with no code.
                            An Argon also lets nearby Xenons join its Thread network.
                        </FieldDescription>
                    </Field>
                    <ul class="flex flex-col gap-2">
                        {#each adopters as d (d.id)}
                            <li class="flex items-center justify-between gap-3">
                                <div class="min-w-0">
                                    <span class="block truncate">{d.name}</span>
                                    <span class="font-mono text-xs text-fg-subtle">{d.platform} · {d.fleet}</span>
                                </div>
                                <Button
                                    data-size="sm"
                                    disabled={adopting(d)}
                                    focusableWhenDisabled
                                    onclick={() => adopt(d)}
                                >
                                    {adopting(d) ? 'Adding boards…' : 'Adopt'}
                                </Button>
                            </li>
                        {/each}
                    </ul>
                {/if}
            </section>
        </div>
    </div>
</AppShell>

<RegisterDeviceDialog bind:open={registerOpen} {fleets} onCreated={() => {}} />
