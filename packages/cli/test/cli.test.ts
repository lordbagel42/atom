import { afterAll, beforeAll, describe, expect, it } from 'bun:test';
import { mkdir, mkdtemp, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import type { Server, ServerWebSocket } from 'bun';
import { parseArgs } from '../src/args.js';
import { runCli } from '../src/app.js';
import { parseWaveSpec } from '../src/commands/rollout.js';
import { parseTypedValue } from '../src/resolve.js';
import type { SerialLink } from '../src/serialport.js';

// A board's serial console that answers each command line through reply.
function fakeBoard(reply: (line: string, print: (text: string) => void) => void) {
  const listeners = new Set<(line: string) => void>();
  const sent: string[] = [];
  const print = (text: string) => setTimeout(() => text.split('\n').forEach((l) => listeners.forEach((fn) => fn(l))), 5);
  const link: SerialLink = {
    onLine(fn) {
      listeners.add(fn);
      return () => listeners.delete(fn);
    },
    async send(line) {
      sent.push(line);
      reply(line, print);
    },
    close() {},
  };
  return { link, sent, print };
}

const statusBlock = (ssid: string) =>
  ['--- Atom Status ---', `Wi-Fi SSID:  ${ssid}`, 'Wi-Fi State: DISCONNECTED', 'Server URL:  (unset)', 'Token:       (unset)', 'Cloud WS:    DISCONNECTED', '-----------------------'].join('\n');

interface RecordedReq {
  method: string;
  pathname: string;
  search: string;
  auth: string | null;
  body: unknown;
}

const sampleDevice = {
  id: 1,
  uid: 'dev_aabbccddeeff0011',
  name: 'cyd-desk',
  fleet: 'lab',
  platform: 'esp32-cyd',
  firmware_version: '1.0.0',
  online: true,
  last_seen_at: '2026-01-01T00:00:00Z',
  functions: ['rgb', 'reboot'],
  variables: { temp: 22.5, armed: true },
  metadata: { room: 'office' },
  tags: ['desk'],
  created_at: '2026-01-01T00:00:00Z',
  updated_at: '2026-01-01T00:00:00Z',
};

const sampleRelease = {
  id: 7,
  uid: 'rel_1122334455667788',
  version: '1.2.0',
  platform: 'esp32-cyd',
  fleet: 'lab',
  filename: 'firmware.bin',
  sha256: 'e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855',
  size_bytes: 2048,
  notes: 'Initial CYD OTA',
  created_at: '2026-01-02T00:00:00Z',
  updated_at: '2026-01-02T00:00:00Z',
};

const sampleDeployment = {
  id: 42,
  uid: 'ota_1122334455667788',
  release_id: 7,
  device_id: 1,
  status: 'dispatched',
  progress: 0,
  error_message: '',
  started_at: '2026-01-02T00:01:00Z',
  completed_at: null,
  created_at: '2026-01-02T00:01:00Z',
  updated_at: '2026-01-02T00:01:00Z',
};

const sampleRollout = {
  id: 5,
  uid: 'rol_aabbccddeeff0011',
  release_id: 7,
  release_version: '1.2.0',
  fleet: 'lab',
  status: 'running',
  current_wave: 0,
  halted_reason: '',
  created_by: 'cli',
  finished_at: null,
  created_at: '2026-01-02T00:00:00Z',
  updated_at: '2026-01-02T00:00:00Z',
  waves: [
    {
      id: 11,
      rollout_id: 5,
      position: 0,
      name: 'cyd-desk',
      tag: '',
      devices: ['cyd-desk'],
      rest: false,
      checks: ['came_back', 'manual'],
      soak_seconds: 1800,
      min_devices: 1,
      max_failures: 0,
      install_timeout_seconds: 86400,
      status: 'installing',
      member_ids: [1],
      results: [
        { check: 'install', status: 'pending', detail: '0 of 1 installed, 1 needed' },
      ],
      members: [
        {
          device_id: 1,
          name: 'cyd-desk',
          online: true,
          firmware_version: '1.0.0',
          deployment_id: 42,
          status: 'staged',
          error: 'waiting for idle',
          updated_at: '2026-01-02T00:01:00Z',
        },
      ],
      started_at: '2026-01-02T00:00:00Z',
      soak_started_at: null,
      finished_at: null,
      continued_by: '',
      note: '',
      created_at: '2026-01-02T00:00:00Z',
      updated_at: '2026-01-02T00:00:00Z',
    },
  ],
};
const sampleFleet = {
  id: 3,
  name: 'lab',
  description: 'Bench boards',
  platform: 'esp32-cyd',
  firmware_release_id: 7,
  firmware_release: sampleRelease,
  auto_approve: false,
  device_count: 1,
  online_count: 1,
  up_to_date_count: 0,
  development_count: 0,
  locked_count: 0,
  quarantined_count: 2,
  created_at: '2026-01-01T00:00:00Z',
  updated_at: '2026-01-01T00:00:00Z',
};

// Statuses GET /api/v1/rollouts/5 returns in turn; the last one repeats.
let rolloutStatuses: string[] = ['running'];

let server: Server<unknown>;
let baseUrl: string;
let cliLoginPolls = 0;
let tmpDir: string;
let configPath: string;
const recorded: RecordedReq[] = [];
const wsSockets: ServerWebSocket<unknown>[] = [];
let onClaimAccepted: (() => void) | null = null;
let onWsOpenHook: ((ws: ServerWebSocket<unknown>) => void) | null = null;
let onWsMessageHook:
  | ((ws: ServerWebSocket<unknown>, msg: Record<string, unknown>) => void)
  | null = null;

async function execCli(
  argv: string[],
  extraOpts: Parameters<typeof runCli>[1] = {},
): Promise<{ code: number; stdout: string; stderr: string }> {
  let stdout = '';
  let stderr = '';
  const code = await runCli(argv, {
    env: {
      ATOM_CONFIG: configPath,
      NO_COLOR: '1',
      ...extraOpts.env,
    },
    isTTY: false,
    stdout: (t) => {
      stdout += t;
    },
    stderr: (t) => {
      stderr += t;
    },
    ...extraOpts,
  });
  return { code, stdout, stderr };
}

beforeAll(async () => {
  tmpDir = await mkdtemp(join(tmpdir(), 'atom-cli-test-'));
  configPath = join(tmpDir, 'config.json');

  server = Bun.serve({
    port: 0,
    hostname: '127.0.0.1',
    async fetch(req, srv) {
      const url = new URL(req.url);
      if (url.pathname === '/api/v1/ws') {
        if (srv.upgrade(req, { data: undefined })) {
          return undefined;
        }
        return new Response('Upgrade failed', { status: 400 });
      }

      let body: unknown = undefined;
      if (req.method !== 'GET' && req.method !== 'DELETE') {
        const ct = req.headers.get('content-type') ?? '';
        if (ct.includes('application/json')) {
          body = await req.json();
        } else if (ct.includes('multipart/form-data')) {
          const form = await req.formData();
          const entries: Record<string, unknown> = {};
          form.forEach((v, k) => {
            entries[k] =
              typeof v === 'string'
                ? v
                : `[file:${(v as File).name}:${(v as File).size}]`;
          });
          body = entries;
        } else {
          body = await req.text();
        }
      }

      recorded.push({
        method: req.method,
        pathname: url.pathname,
        search: url.search,
        auth: req.headers.get('authorization'),
        body,
      });

      if (req.method === 'POST' && url.pathname === '/api/v1/cli-logins') {
        cliLoginPolls = 0;
        return Response.json(
          {
            code: 'BCDF-GHJK',
            secret: 'cli_secret',
            verification_uri_complete: `${baseUrl}/cli/login?code=BCDF-GHJK`,
            expires_at: new Date(Date.now() + 60_000).toISOString(),
            interval: 0,
          },
          { status: 201 },
        );
      }
      if (req.method === 'POST' && url.pathname === '/api/v1/cli-login-tokens') {
        cliLoginPolls += 1;
        if (cliLoginPolls < 2) {
          return Response.json({ status: 'pending' }, { status: 202 });
        }
        return Response.json(
          { token: 'dos_from_browser_5678', team: { id: 3, name: 'Workshop' } },
          { status: 201 },
        );
      }
      if (req.method === 'POST' && url.pathname === '/api/v1/claim-acceptances') {
        queueMicrotask(() => onClaimAccepted?.());
        return Response.json({ device: sampleDevice }, { status: 201 });
      }
      if (req.method === 'GET' && url.pathname === '/api/version') {
        return Response.json({ laravel: '0.1.0-test' });
      }
      if (req.method === 'POST' && url.pathname === '/api/v1/tokens') {
        const b = (body ?? {}) as Record<string, unknown>;
        return Response.json(
          {
            token: {
              id: 9,
              name: String(b.name ?? 'cli'),
              scope: b.scope ?? 'admin',
              device_id: b.device_id ?? null,
            },
            plaintext: 'tok_bootstrap_secret_999',
          },
          { status: 201 },
        );
      }
      if (req.method === 'GET' && url.pathname === '/api/v1/tokens') {
        return Response.json({
          tokens: [{ id: 9, name: 'cli', scope: 'admin', device_id: null }],
        });
      }
      if (req.method === 'DELETE' && url.pathname === '/api/v1/tokens/9') {
        return new Response(null, { status: 204 });
      }
      if (
        url.pathname === '/api/v1/fleets' ||
        (url.pathname.startsWith('/api/v1/fleets/') && !url.pathname.endsWith('/ota'))
      ) {
        const b = (body ?? {}) as Record<string, unknown>;
        if (req.method === 'GET' && url.pathname === '/api/v1/fleets') {
          return Response.json({ fleets: [sampleFleet] });
        }
        if (url.pathname.endsWith('/firmware') && req.method === 'PUT') {
          return Response.json({ fleet: { ...sampleFleet, firmware_release_id: b.release_id }, deployments: [sampleDeployment] });
        }
        if (url.pathname.endsWith('/devices')) {
          return Response.json({ devices: [sampleDevice], deployments: [] });
        }
        return Response.json({ fleet: { ...sampleFleet, ...b } }, { status: req.method === 'POST' ? 201 : 200 });
      }
      if (url.pathname === '/api/v1/devices/1/firmware-lock') {
        const b = (body ?? {}) as Record<string, unknown>;
        return Response.json({ device: { ...sampleDevice, locked_release_id: b.release_id ?? null }, deployment: null });
      }
      if (req.method === 'PUT' && url.pathname === '/api/v1/devices/1/approval') {
        const b = (body ?? {}) as Record<string, unknown>;
        return Response.json({ device: { ...sampleDevice, approval: b.approval } });
      }
      if (req.method === 'GET' && url.pathname === '/api/v1/devices') {
        return Response.json({ devices: [sampleDevice] });
      }
      if (req.method === 'GET' && url.pathname === '/api/v1/devices/1') {
        return Response.json({ device: sampleDevice });
      }
      if (req.method === 'POST' && url.pathname === '/api/v1/devices') {
        const b = (body ?? {}) as Record<string, unknown>;
        return Response.json(
          {
            device: { ...sampleDevice, id: 2, name: String(b.name ?? 'new') },
            token: 'dev_tok_created_123',
          },
          { status: 201 },
        );
      }
      if (req.method === 'PATCH' && url.pathname === '/api/v1/devices/1') {
        const b = (body ?? {}) as Record<string, unknown>;
        return Response.json({ device: { ...sampleDevice, ...b } });
      }
      if (req.method === 'DELETE' && url.pathname === '/api/v1/devices/1') {
        return new Response(null, { status: 204 });
      }
      if (req.method === 'GET' && url.pathname === '/api/v1/devices/1/variables') {
        return Response.json({ variables: { temp: 22.5, armed: true } });
      }
      if (req.method === 'GET' && url.pathname === '/api/v1/devices/1/variables/temp') {
        return Response.json({ key: 'temp', value: 22.5, cached: false });
      }
      if (req.method === 'PUT' && url.pathname === '/api/v1/devices/1/signal') {
        return Response.json({ ok: true });
      }
      if (req.method === 'POST' && url.pathname === '/api/v1/devices/1/commands') {
        const b = (body ?? {}) as { command?: string };
        return Response.json({ command: b.command, command_id: 'cmd_9', status: 'sent' }, { status: 202 });
      }
      if (req.method === 'GET' && url.pathname === '/api/v1/devices/1/commands') {
        return Response.json({
          commands: [
            {
              id: 9,
              device_id: 1,
              command_id: 'cmd_9',
              command: 'reset',
              status: 'deferred',
              error: 'resets are disabled on the device',
              completed_at: null,
              created_at: '2026-12-08T08:00:00Z',
              updated_at: '2026-12-08T08:00:01Z',
            },
          ],
        });
      }
      if (url.pathname === '/api/v1/devices/1/vitals') {
        if (req.method === 'POST') {
          return new Response(null, { status: 202 });
        }
        return Response.json({
          vitals: [
            {
              id: 1,
              device_id: 1,
              payload: {
                device: {
                  system: { uptime: 3642, memory: { total: 327680, used: 44032 } },
                  network: { signal: { rssi: -62 } },
                },
              },
              created_at: '2026-01-02T00:00:00Z',
            },
          ],
        });
      }
      if (req.method === 'GET' && url.pathname === '/api/v1/ledgers') {
        return Response.json({
          ledgers: [
            { name: 'config', description: 'Desk config', scope: 'fleet', direction: 'cloud_to_device' },
          ],
        });
      }
      if (req.method === 'POST' && url.pathname === '/api/v1/ledgers') {
        return Response.json({ ledger: { description: '', ...(body as object) } }, { status: 201 });
      }
      if (url.pathname === '/api/v1/ledgers/config/instances/lab') {
        if (req.method === 'PUT') {
          const b = (body ?? {}) as { data?: Record<string, unknown> };
          return Response.json({
            ledger: { id: 1, name: 'config' },
            instance: { id: 2, ledger_id: 1, scope: 'lab', data: b.data },
          });
        }
        if (req.method === 'DELETE') {
          return new Response(null, { status: 204 });
        }
      }
      if (
        req.method === 'PUT' &&
        url.pathname.startsWith('/api/v1/devices/1/variables/')
      ) {
        const key = decodeURIComponent(
          url.pathname.slice('/api/v1/devices/1/variables/'.length),
        );
        const b = (body ?? {}) as { value: unknown };
        return Response.json({ key, value: b.value });
      }
      if (
        req.method === 'POST' &&
        url.pathname === '/api/v1/devices/1/functions/rgb'
      ) {
        const b = (body ?? {}) as { arg?: string };
        return Response.json({
          call_id: 'call_1',
          device_id: 1,
          name: 'rgb',
          return_value: `ok:${b.arg ?? ''}`,
        });
      }
      if (req.method === 'POST' && url.pathname === '/api/v1/events') {
        const b = (body ?? {}) as Record<string, unknown>;
        return Response.json(
          {
            event: {
              id: 55,
              name: String(b.name ?? ''),
              data: String(b.data ?? ''),
              source_device_id: null,
              source_name: 'server',
              fleet: String(b.fleet ?? 'default'),
              ttl_seconds: Number(b.ttl_seconds ?? 60),
              private: Boolean(b.private ?? false),
              published_at: '2026-01-02T00:00:00Z',
            },
          },
          { status: 201 },
        );
      }
      if (req.method === 'GET' && url.pathname === '/api/v1/events/stream') {
        const encoder = new TextEncoder();
        const stream = new ReadableStream({
          start(controller) {
            const ev = {
              id: 77,
              name: 'cyd/rgb',
              data: '{"r":255}',
              source_device_id: 1,
              source_name: 'cyd-desk',
              fleet: 'lab',
              ttl_seconds: 60,
              private: false,
              published_at: '2026-01-02T00:00:00Z',
            };
            controller.enqueue(
              encoder.encode(`event: device-event\ndata: ${JSON.stringify(ev)}\n\n`),
            );
            controller.close();
          },
        });
        return new Response(stream, {
          headers: { 'Content-Type': 'text/event-stream' },
        });
      }
      if (req.method === 'GET' && url.pathname === '/api/v1/releases') {
        return Response.json({ releases: [sampleRelease] });
      }
      if (req.method === 'POST' && url.pathname === '/api/v1/releases') {
        return Response.json({ release: sampleRelease }, { status: 201 });
      }
      if (req.method === 'DELETE' && url.pathname === '/api/v1/releases/7') {
        return new Response(null, { status: 204 });
      }
      if (
        req.method === 'GET' &&
        (url.pathname === '/api/v1/ota' ||
          url.pathname === '/api/v1/devices/1/ota')
      ) {
        return Response.json({ deployments: [sampleDeployment] });
      }
      if (req.method === 'POST' && url.pathname === '/api/v1/devices/1/ota') {
        return Response.json(
          { deployment: sampleDeployment, dispatched: true },
          { status: 201 },
        );
      }
      if (req.method === 'POST' && url.pathname === '/api/v1/fleets/lab/ota') {
        return Response.json(
          { deployments: [sampleDeployment], dispatched_count: 1 },
          { status: 201 },
        );
      }
      if (req.method === 'POST' && url.pathname === '/api/v1/ota/42/apply') {
        return Response.json({ sent: true });
      }
      if (req.method === 'POST' && url.pathname === '/api/v1/rollouts') {
        return Response.json({ rollout: sampleRollout }, { status: 201 });
      }
      if (req.method === 'GET' && url.pathname === '/api/v1/rollouts') {
        return Response.json({ rollouts: [sampleRollout] });
      }
      if (req.method === 'GET' && url.pathname === '/api/v1/rollouts/5') {
        const status =
          rolloutStatuses.length > 1 ? rolloutStatuses.shift()! : rolloutStatuses[0]!;
        return Response.json({
          rollout: {
            ...sampleRollout,
            status,
            halted_reason:
              status === 'halted' ? 'wave 1 (cyd-desk): came_back failed on cyd-desk' : '',
          },
        });
      }
      if (req.method === 'POST' && url.pathname === '/api/v1/rollouts/5/continue') {
        return Response.json({ rollout: { ...sampleRollout, current_wave: 1 } });
      }
      if (req.method === 'POST' && url.pathname === '/api/v1/rollouts/5/abort') {
        return Response.json(
          { message: 'This rollout already completed.' },
          { status: 409 },
        );
      }

      return Response.json({ error: 'Not found' }, { status: 404 });
    },
    websocket: {
      open(ws) {
        wsSockets.push(ws);
        onWsOpenHook?.(ws);
      },
      message(ws, message) {
        try {
          const parsed = JSON.parse(String(message)) as Record<string, unknown>;
          onWsMessageHook?.(ws, parsed);
        } catch {
          // ignore
        }
      },
    },
  });

  baseUrl = `http://127.0.0.1:${server.port}`;
});

afterAll(async () => {
  server.stop(true);
  await rm(tmpDir, { recursive: true, force: true });
});

describe('CLI arg parsing & value typing', () => {
  it('parses positionals, repeated flags, booleans, and typed values', () => {
    const parsed = parseArgs([
      'virtual-device',
      '--token',
      'abc',
      '--var',
      'a=1',
      '--var=b=true',
      '--json',
    ]);
    expect(parsed.positionals).toEqual(['virtual-device']);
    expect(parsed.flags.get('token')).toEqual(['abc']);
    expect(parsed.flags.get('var')).toEqual(['a=1', 'b=true']);
    expect(parsed.booleans.has('json')).toBe(true);

    expect(parseTypedValue('42.5')).toBe(42.5);
    expect(parseTypedValue('true')).toBe(true);
    expect(parseTypedValue('false')).toBe(false);
    expect(parseTypedValue('{"a":1}')).toEqual({ a: 1 });
    expect(parseTypedValue('hello')).toBe('hello');
  });
});

describe('rollout wave specs', () => {
  it('parses selectors, quoted checks with spaces and commas, and numbers', () => {
    expect(parseWaveSpec('devices=bench-1 checks=came_back,manual')).toEqual({
      devices: ['bench-1'],
      checks: ['came_back', 'manual'],
    });
    expect(
      parseWaveSpec(
        `tag=desk soak=30m checks=came_back,stayed_up,no_crash_reboots,"error_logs <= baseline",manual min_devices=2 max-failures=1 install_timeout=2h`,
      ),
    ).toEqual({
      tag: 'desk',
      soak: '30m',
      checks: [
        'came_back',
        'stayed_up',
        'no_crash_reboots',
        'error_logs <= baseline',
        'manual',
      ],
      min_devices: 2,
      max_failures: 1,
      install_timeout: '2h',
    });
    expect(parseWaveSpec('rest')).toEqual({ rest: true });
    expect(
      parseWaveSpec(`name='first, the bench' devices=a,b check="call:selftest == 0" check=failed_spans<2`),
    ).toEqual({
      name: 'first, the bench',
      devices: ['a', 'b'],
      checks: ['call:selftest == 0', 'failed_spans<2'],
    });

    expect(() => parseWaveSpec('tag=desk checks="manual')).toThrow('Unclosed');
    expect(() => parseWaveSpec('fleet=lab')).toThrow('Unknown wave key');
    expect(() => parseWaveSpec('tag')).toThrow('needs a value');
    expect(() => parseWaveSpec('tag=a min_devices=two')).toThrow('whole number');
  });
});

describe('CLI config, login, status, tokens', () => {
  it('prints grouped help and version', async () => {
    const help = await execCli(['--help']);
    expect(help.code).toBe(0);
    expect(help.stdout).toContain('OTA & FIRMWARE RELEASES');
    expect(help.stdout).toContain('HARDWARE & SIMULATOR');

    const ver = await execCli(['--version', '--json']);
    expect(ver.code).toBe(0);
    expect(JSON.parse(ver.stdout)).toEqual({ version: '0.1.0' });
  });

  it('signs in by approving a code in the browser', async () => {
    const opened: string[][] = [];
    const login = await execCli(['login', '--url', baseUrl, '--json'], {
      isTTY: true,
      spawnImpl: async (cmd) => {
        opened.push(cmd);
        return { exitCode: 0, stdout: '', stderr: '' };
      },
    });
    expect(login.code).toBe(0);
    expect(login.stderr).toContain('BCDF-GHJK');
    expect(opened[0]?.at(-1)).toBe(`${baseUrl}/cli/login?code=BCDF-GHJK`);
    expect(cliLoginPolls).toBe(2);
    expect(JSON.parse(login.stdout).team.name).toBe('Workshop');

    const status = await execCli(['status', '--json']);
    expect(status.code).toBe(0);
    expect(recorded.at(-1)?.auth).toBe('Bearer dos_from_browser_5678');
  });

  it('sets/shows config and saves a token via login', async () => {
    const login = await execCli([
      'login',
      '--url',
      baseUrl,
      '--token',
      'dos_settings_token_1234',
      '--json',
    ]);
    expect(login.code).toBe(0);
    const loginJson = JSON.parse(login.stdout);
    expect(loginJson.logged_in).toBe(true);
    expect(loginJson.plaintext).toBeUndefined();

    const show = await execCli(['config', 'show', '--json']);
    expect(show.code).toBe(0);
    const showJson = JSON.parse(show.stdout);
    expect(showJson.url).toBe(baseUrl);
    expect(showJson.token_configured).toBe(true);
    expect(showJson.source.url).toBe('config');

    const pathRes = await execCli(['config', 'path']);
    expect(pathRes.stdout.trim()).toBe(configPath);

    // Env var precedence: ATOM_URL / ATOM_TOKEN override config
    const atomEnv = await execCli(['config', 'show', '--json'], {
      env: {
        ATOM_CONFIG: configPath,
        ATOM_URL: 'http://atom.local:9000',
        ATOM_TOKEN: 'atom_env_tok_1234',
      },
    });
    expect(atomEnv.code).toBe(0);
    expect(JSON.parse(atomEnv.stdout).url).toBe('http://atom.local:9000');
    expect(JSON.parse(atomEnv.stdout).source.url).toBe('env');
  });

  it('reports server status and manages tokens', async () => {
    const st = await execCli(['status', '--json']);
    expect(st.code).toBe(0);
    const stJson = JSON.parse(st.stdout);
    expect(stJson.reachable).toBe(true);
    expect(stJson.devices.online).toBe(1);
    expect(stJson.recent_releases.length).toBe(1);

    const list = await execCli(['tokens', 'list', '--json']);
    expect(list.code).toBe(0);
    expect(JSON.parse(list.stdout).tokens.length).toBe(1);

    const created = await execCli([
      'tokens',
      'create',
      'ci',
      '--scope',
      'fleet',
      '--json',
    ]);
    expect(created.code).toBe(0);
    expect(JSON.parse(created.stdout).plaintext).toBe('tok_bootstrap_secret_999');

    const del = await execCli(['tokens', 'delete', '9', '--json']);
    expect(del.code).toBe(0);
    expect(JSON.parse(del.stdout).deleted).toBe(true);
  });
});

describe('CLI devices, vars, call, pub, sub', () => {
  it('supports device resolution by ID, uid, and exact name', async () => {
    const byName = await execCli(['devices', 'get', 'cyd-desk', '--json']);
    expect(byName.code).toBe(0);
    expect(JSON.parse(byName.stdout).device.id).toBe(1);

    const byUid = await execCli([
      'devices',
      'get',
      'dev_aabbccddeeff0011',
      '--json',
    ]);
    expect(byUid.code).toBe(0);
    expect(JSON.parse(byUid.stdout).device.name).toBe('cyd-desk');

    const list = await execCli(['devices', 'list']);
    expect(list.code).toBe(0);
    expect(list.stdout).toContain('cyd-desk');
    expect(list.stdout).toContain('online');

    const created = await execCli([
      'devices',
      'create',
      'sensor-2',
      '--fleet',
      'lab',
      '--json',
    ]);
    expect(created.code).toBe(0);
    expect(JSON.parse(created.stdout).token).toBe('dev_tok_created_123');

    const updated = await execCli([
      'devices',
      'update',
      'cyd-desk',
      '--fleet',
      'prod',
      '--json',
    ]);
    expect(updated.code).toBe(0);
    expect(JSON.parse(updated.stdout).device.fleet).toBe('prod');
  });

  it('gets/sets vars, calls remote functions, publishes and subscribes via SSE', async () => {
    const vAll = await execCli(['vars', 'get', 'cyd-desk', '--json']);
    expect(vAll.code).toBe(0);
    expect(JSON.parse(vAll.stdout).variables.temp).toBe(22.5);

    const vKey = await execCli(['vars', 'get', 'cyd-desk', 'temp']);
    expect(vKey.code).toBe(0);
    expect(vKey.stdout.trim()).toBe('22.5');

    const vSet = await execCli([
      'vars',
      'set',
      'cyd-desk',
      'brightness',
      '80',
      '--json',
    ]);
    expect(vSet.code).toBe(0);
    expect(JSON.parse(vSet.stdout).value).toBe(80);

    const callRes = await execCli(['call', 'cyd-desk', 'rgb', '255,0,0', '--json']);
    expect(callRes.code).toBe(0);
    const callJson = JSON.parse(callRes.stdout);
    expect(callJson.return_value).toBe('ok:255,0,0');
    expect(typeof callJson.latency_ms).toBe('number');

    const pubRes = await execCli([
      'pub',
      'cyd/rgb',
      '{"r":255}',
      '--fleet',
      'lab',
      '--private',
      '--json',
    ]);
    expect(pubRes.code).toBe(0);
    expect(JSON.parse(pubRes.stdout).event.name).toBe('cyd/rgb');

    const subRes = await execCli(['sub', 'cyd/', '--fleet', 'lab', '--sse', '--json']);
    expect(subRes.code).toBe(0);
    const ev = JSON.parse(subRes.stdout.trim());
    expect(ev.id).toBe(77);
    expect(ev.name).toBe('cyd/rgb');
  });
});

describe('CLI device control, vitals, ledgers, and new publish/OTA flags', () => {
  it('reads variables live and sends signal, reset, and commands', async () => {
    const live = await execCli(['get', 'cyd-desk', 'temp', '--json']);
    expect(live.code).toBe(0);
    expect(JSON.parse(live.stdout)).toEqual({ device_id: 1, key: 'temp', value: 22.5, cached: false });
    expect(recorded.at(-1)?.pathname).toBe('/api/v1/devices/1/variables/temp');

    const off = await execCli(['signal', 'cyd-desk', 'off']);
    expect(off.code).toBe(0);
    expect(recorded.at(-1)?.body).toEqual({ signal: false });

    const safe = await execCli(['reset', 'cyd-desk', '--safe-mode']);
    expect(safe.code).toBe(0);
    expect(recorded.at(-1)?.body).toEqual({ command: 'safe_mode' });
    expect(safe.stdout).toContain('cmd_9');

    const factory = await execCli(['reset', 'cyd-desk', '--factory', '--json']);
    expect(JSON.parse(factory.stdout).command).toBe('factory_reset');

    const setup = await execCli(['command', 'cyd-desk', 'setup']);
    expect(setup.code).toBe(0);
    expect(recorded.at(-1)?.body).toEqual({ command: 'setup' });

    const bad = await execCli(['command', 'cyd-desk', 'reboot']);
    expect(bad.code).toBe(1);

    const waited = await execCli(['reset', 'cyd-desk', '--wait']);
    expect(waited.code).toBe(0);
    expect(waited.stdout).toContain('deferred');
    expect(waited.stdout).toContain('resets are disabled on the device');

    const listed = await execCli(['command', 'cyd-desk', '--json']);
    expect(JSON.parse(listed.stdout).commands[0].status).toBe('deferred');
  });

  it('shows vitals, refreshes them, and manages ledgers', async () => {
    const vitals = await execCli(['vitals', 'cyd-desk', '--refresh', '--limit', '5']);
    expect(vitals.code).toBe(0);
    expect(recorded.some((r) => r.method === 'POST' && r.pathname === '/api/v1/devices/1/vitals')).toBe(true);
    expect(recorded.at(-1)?.search).toBe('?limit=5');
    expect(vitals.stdout).toContain('3642s');
    expect(vitals.stdout).toContain('-62 dBm');

    const list = await execCli(['ledger', 'list']);
    expect(list.code).toBe(0);
    expect(list.stdout).toContain('config');
    expect(list.stdout).toContain('cloud_to_device');

    const set = await execCli(['ledger', 'set', 'config', 'lab', 'interval=30', 'mode=eco', '--merge', '--json']);
    expect(set.code).toBe(0);
    expect(recorded.at(-1)?.body).toEqual({ data: { interval: 30, mode: 'eco' }, set_mode: 'merge' });

    const setJson = await execCli(['ledger', 'set', 'config', 'lab', '{"a":[1,2]}']);
    expect(setJson.code).toBe(0);
    expect(recorded.at(-1)?.body).toEqual({ data: { a: [1, 2] }, set_mode: 'replace' });

    const created = await execCli([
      'ledger', 'create', 'readings', '--scope', 'device', '--direction', 'device_to_cloud', '--json',
    ]);
    expect(created.code).toBe(0);
    expect(recorded.at(-1)?.body).toEqual({ name: 'readings', scope: 'device', direction: 'device_to_cloud' });

    const del = await execCli(['ledger', 'delete', 'config', 'lab']);
    expect(del.code).toBe(0);
    expect(recorded.at(-1)?.method).toBe('DELETE');
    expect(recorded.at(-1)?.pathname).toBe('/api/v1/ledgers/config/instances/lab');
  });

  it('passes --content-type/--ttl on publish and --force on OTA deploys', async () => {
    const pub = await execCli(['pub', 'cam/frame', 'AQID', '--content-type', 'application/octet-stream', '--ttl', '30']);
    expect(pub.code).toBe(0);
    expect(recorded.at(-1)?.body).toEqual({
      name: 'cam/frame',
      data: 'AQID',
      ttl_seconds: 30,
      content_type: 'application/octet-stream',
    });

    const flash = await execCli(['ota', 'flash', 'cyd-desk', '7', '--force']);
    expect(flash.code).toBe(0);
    expect(recorded.at(-1)?.body).toEqual({ release_id: 7, force: true });

    const rollout = await execCli(['ota', 'rollout', 'lab', '7', '--force']);
    expect(rollout.code).toBe(0);
    expect(recorded.at(-1)?.body).toEqual({ release_id: 7, force: true });
  });
});

describe('CLI OTA commands (upload, releases, status, flash --watch, rollout, build-and-flash)', () => {
  it('uploads, lists, deletes releases, and queries OTA status', async () => {
    const binPath = join(tmpDir, 'test-fw.bin');
    await writeFile(binPath, new Uint8Array([0xe9, 0x01, 0x02, 0x03]));

    const up = await execCli([
      'ota',
      'upload',
      binPath,
      '--version',
      '1.2.0',
      '--platform',
      'esp32-cyd',
      '--fleet',
      'lab',
      '--notes',
      'Test release',
      '--json',
    ]);
    expect(up.code).toBe(0);
    expect(JSON.parse(up.stdout).release.id).toBe(7);

    const rels = await execCli(['ota', 'releases', '--json']);
    expect(rels.code).toBe(0);
    expect(JSON.parse(rels.stdout).releases.length).toBe(1);

    const del = await execCli(['ota', 'releases', 'delete', '7', '--json']);
    expect(del.code).toBe(0);
    expect(JSON.parse(del.stdout).deleted).toBe(true);

    const status = await execCli(['ota', 'status', '--device', 'cyd-desk', '--json']);
    expect(status.code).toBe(0);
    expect(JSON.parse(status.stdout).deployments[0].id).toBe(42);
  });

  it('flashes with --watch and renders live WS ota.status progress until succeeded', async () => {
    onWsOpenHook = (ws) => {
      setTimeout(() => {
        ws.send(
          JSON.stringify({
            type: 'ota.status',
            deployment_id: 42,
            device_id: 1,
            release_id: 7,
            status: 'downloading',
            progress: 50,
          }),
        );
      }, 15);
      setTimeout(() => {
        ws.send(
          JSON.stringify({
            type: 'ota.status',
            deployment_id: 42,
            device_id: 1,
            release_id: 7,
            status: 'succeeded',
            progress: 100,
          }),
        );
      }, 30);
    };

    try {
      const res = await execCli(['ota', 'flash', 'cyd-desk', '7', '--watch']);
      expect(res.code).toBe(0);
      expect(res.stdout).toContain('50%');
      expect(res.stdout).toContain('100%');
      expect(res.stdout).toContain('succeeded');
    } finally {
      onWsOpenHook = null;
    }
  });

  it('rolls out to a fleet and runs build-and-flash end to end', async () => {
    const rollout = await execCli([
      'ota',
      'rollout',
      'lab',
      '7',
      '--online-only',
      '--json',
    ]);
    expect(rollout.code).toBe(0);
    expect(JSON.parse(rollout.stdout).dispatched_count).toBe(1);

    // Create fake PlatformIO project with .pio/build/esp32/firmware.bin
    const fakeProj = join(tmpDir, 'fake-pio');
    const buildDir = join(fakeProj, '.pio', 'build', 'esp32');
    await mkdir(buildDir, { recursive: true });
    await writeFile(join(buildDir, 'firmware.bin'), new Uint8Array([1, 2, 3, 4]));

    onWsOpenHook = (ws) => {
      setTimeout(() => {
        ws.send(
          JSON.stringify({
            type: 'ota.status',
            deployment_id: 42,
            device_id: 1,
            release_id: 7,
            status: 'succeeded',
            progress: 100,
          }),
        );
      }, 15);
    };

    const spawnedCmds: string[][] = [];
    try {
      const baf = await execCli(
        [
          'ota',
          'build-and-flash',
          'cyd-desk',
          '--project',
          fakeProj,
          '--version',
          '1.2.1',
        ],
        {
          spawnImpl: async (cmd) => {
            spawnedCmds.push(cmd);
            return { exitCode: 0, stdout: 'SUCCESS', stderr: '' };
          },
        },
      );
      expect(baf.code).toBe(0);
      expect(spawnedCmds).toEqual([['pio', 'run']]);
      expect(baf.stdout).toContain('1/3');
      expect(baf.stdout).toContain('2/3');
      expect(baf.stdout).toContain('3/3');
      expect(baf.stdout).toContain('succeeded');
    } finally {
      onWsOpenHook = null;
    }
  });
});

describe('CLI staged rollouts, ota apply, and device tags', () => {
  it('creates a rollout from a release version and --wave specs', async () => {
    const res = await execCli([
      'rollout',
      'create',
      '1.2.0',
      '--fleet',
      'lab',
      '--wave',
      'devices=cyd-desk checks=came_back,manual',
      '--wave',
      'tag=desk soak=30m checks=came_back,"error_logs <= baseline"',
      '--wave',
      'rest',
    ]);
    expect(res.code).toBe(0);
    expect(recorded.at(-1)).toMatchObject({
      method: 'POST',
      pathname: '/api/v1/rollouts',
      body: {
        release_id: 7,
        fleet: 'lab',
        waves: [
          { devices: ['cyd-desk'], checks: ['came_back', 'manual'] },
          { tag: 'desk', soak: '30m', checks: ['came_back', 'error_logs <= baseline'] },
          { rest: true },
        ],
      },
    });
    expect(res.stdout).toContain('Started rollout #5');
    expect(res.stdout).toContain('atom ota apply 42');
  });

  it('reads waves from a YAML file', async () => {
    const file = join(tmpDir, 'rollout.yaml');
    await writeFile(
      file,
      'release_id: 7\nwaves:\n  - devices: [cyd-desk]\n    checks: [came_back, "error_logs <= baseline"]\n  - rest: true\n',
    );
    const res = await execCli(['rollout', 'create', '--file', file, '--json']);
    expect(res.code).toBe(0);
    expect(recorded.at(-1)?.body).toEqual({
      release_id: 7,
      waves: [
        { devices: ['cyd-desk'], checks: ['came_back', 'error_logs <= baseline'] },
        { rest: true },
      ],
    });
  });

  it('lists, shows, continues, and reports a 409 on abort', async () => {
    const list = await execCli(['rollout', 'list', '--status', 'running']);
    expect(list.code).toBe(0);
    expect(recorded.at(-1)?.search).toBe('?status=running');
    expect(list.stdout).toContain('1/1 cyd-desk');

    rolloutStatuses = ['halted'];
    const status = await execCli(['rollout', 'status', '5']);
    expect(status.code).toBe(0);
    expect(status.stdout).toContain('Halted: wave 1 (cyd-desk): came_back failed');

    const cont = await execCli(['rollout', 'continue', '5', '--note', 'looked fine', '--json']);
    expect(cont.code).toBe(0);
    expect(recorded.at(-1)?.body).toEqual({ note: 'looked fine' });

    const abort = await execCli(['rollout', 'abort', '5']);
    expect(abort.code).toBe(1);
    expect(abort.stderr).toContain('[HTTP 409] This rollout already completed.');
  });

  it('waits with wait=25 until the rollout leaves running and exits by status', async () => {
    rolloutStatuses = ['running', 'running', 'waiting'];
    const waiting = await execCli(['rollout', 'wait', '5', '--json']);
    expect(waiting.code).toBe(0);
    expect(JSON.parse(waiting.stdout).rollout.status).toBe('waiting');
    expect(recorded.slice(-3).map((r) => r.search)).toEqual(['', '?wait=25', '?wait=25']);

    rolloutStatuses = ['running', 'halted'];
    expect((await execCli(['rollout', 'wait', '5'])).code).toBe(3);

    rolloutStatuses = ['aborted'];
    expect((await execCli(['rollout', 'wait', '5'])).code).toBe(4);
  });

  it('applies a staged deployment', async () => {
    const res = await execCli(['ota', 'apply', '42', '--json']);
    expect(res.code).toBe(0);
    expect(JSON.parse(res.stdout).sent).toBe(true);
  });

  it('tags, untags, and filters devices by tag', async () => {
    const tag = await execCli(['devices', 'tag', 'cyd-desk', 'bench', 'desk']);
    expect(tag.code).toBe(0);
    expect(recorded.at(-1)).toMatchObject({
      method: 'PATCH',
      body: { tags: ['desk', 'bench'] },
    });

    const untag = await execCli(['devices', 'untag', 'cyd-desk', 'desk']);
    expect(untag.code).toBe(0);
    expect(recorded.at(-1)?.body).toEqual({ tags: [] });
    expect(untag.stdout).toContain('tags: none');

    const list = await execCli(['devices', 'list', '--tag', 'desk']);
    expect(list.code).toBe(0);
    expect(recorded.at(-1)?.search).toBe('?tag=desk');
    expect(list.stdout).toContain('TAGS');
  });
});

describe('CLI fleets', () => {
  it('lists fleets, releases firmware, locks, approves, and binds tokens to a fleet', async () => {
    const list = await execCli(['fleet', 'list']);
    expect(list.code).toBe(0);
    expect(list.stdout).toContain('lab');
    expect(list.stdout).toContain('v1.2.0');

    const show = await execCli(['fleet', 'get', 'lab']);
    expect(show.code).toBe(0);
    expect(show.stdout).toContain('wait in quarantine');
    expect(show.stdout).toContain('cyd-desk');

    const released = await execCli(['fleet', 'release', 'lab', '1.2.0']);
    expect(released.code).toBe(0);
    expect(recorded.at(-1)).toMatchObject({ method: 'PUT', pathname: '/api/v1/fleets/lab/firmware', body: { release_id: 7 } });

    await execCli(['fleet', 'update', 'lab', '--auto-approve', 'on']);
    expect(recorded.at(-1)).toMatchObject({ method: 'PATCH', body: { auto_approve: true } });
    expect((await execCli(['fleet', 'update', 'lab', '--auto-approve', 'maybe'])).code).toBe(1);

    await execCli(['fleet', 'lock', 'cyd-desk', '1.2.0']);
    expect(recorded.at(-1)).toMatchObject({ method: 'PUT', pathname: '/api/v1/devices/1/firmware-lock', body: { release_id: 7 } });
    await execCli(['fleet', 'unlock', 'cyd-desk']);
    expect(recorded.at(-1)).toMatchObject({ method: 'DELETE', pathname: '/api/v1/devices/1/firmware-lock' });

    const denied = await execCli(['fleet', 'deny', 'cyd-desk', '--json']);
    expect(JSON.parse(denied.stdout).device.approval).toBe('denied');
    await execCli(['fleet', 'approve', '1']);
    expect(recorded.at(-1)).toMatchObject({ body: { approval: 'approved' } });

    await execCli(['tokens', 'create', 'units', '--scope', 'provision', '--fleet', 'lab']);
    expect(recorded.at(-1)).toMatchObject({ method: 'POST', pathname: '/api/v1/tokens', body: { scope: 'provision', fleet_id: 3 } });
  });
});

describe('CLI serial & virtual-device', () => {
  it('lists serial ports and provisions ESP32 over serial', async () => {
    const list = await execCli(['serial', 'list', '--json'], {
      listSerialPortsImpl: async () => ['/dev/cu.usbserial-0001'],
    });
    expect(list.code).toBe(0);
    expect(JSON.parse(list.stdout).ports).toEqual(['/dev/cu.usbserial-0001']);

    const legacy = fakeBoard((line, print) => {
      if (line === 'status') print(statusBlock('MyNet'));
    });
    const prov = await execCli(
      [
        'serial',
        'provision',
        '--port',
        '/dev/cu.usbserial-0001',
        '--ssid',
        'MyNet',
        '--pass',
        'secret 123',
        '--url',
        baseUrl,
        '--token',
        'dev_tok_1',
        '--json',
      ],
      { openSerialImpl: () => legacy.link },
    );
    expect(prov.code).toBe(0);
    expect(legacy.sent).toEqual(['wifi set MyNet secret 123', `cloud set ${baseUrl} dev_tok_1`, 'status']);
    expect(JSON.parse(prov.stdout).provisioned).toBe(true);
  });

  it('claims a board over serial and adds it to the team', async () => {
    const board = fakeBoard((line, print) => {
      if (line === 'status') print(statusBlock('(unset)'));
      if (line.startsWith('wifi set ')) {
        print('[Atom] Wi-Fi connected: 10.0.0.9 (RSSI -48 dBm)\n[Atom] Claim this board with code BCDF-GHJK at https://a.test/devices/new');
      }
    });
    onClaimAccepted = () => board.print('[Atom] Claimed as device 1. Connecting to Atom.');
    try {
      const res = await execCli(
        ['serial', 'provision', '--ssid', 'Home Net', '--pass', 'pa ss', '--name', 'kitchen', '--fleet', 'lab', '--json'],
        {
          env: { ATOM_URL: baseUrl, ATOM_TOKEN: 'tok_admin' },
          listSerialPortsImpl: async () => ['/dev/ttyUSB0'],
          openSerialImpl: () => board.link,
        },
      );
      expect(res.stderr).toBe('');
      expect(res.code).toBe(0);
      expect(board.sent).toEqual(['status', `cloud set ${baseUrl}`, 'wifi set "Home Net" pa ss']);
      expect(recorded.find((r) => r.pathname === '/api/v1/claim-acceptances')?.body).toEqual({
        code: 'BCDF-GHJK',
        name: 'kitchen',
        fleet: 'lab',
      });
      expect(JSON.parse(res.stdout)).toMatchObject({ provisioned: true, port: '/dev/ttyUSB0', device: { id: 1 } });
    } finally {
      onClaimAccepted = null;
    }
  });

  it('connects a live virtual-device and responds to function.call frames', async () => {
    const controller = new AbortController();
    let fnResultFrame: Record<string, unknown> | undefined;
    let vitalsFrame: Record<string, unknown> | undefined;

    onWsMessageHook = (ws, msg) => {
      if (msg.type === 'device.hello') {
        ws.send(JSON.stringify({ type: 'connected', client_id: 'v1', device_id: 1 }));
        ws.send(
          JSON.stringify({
            type: 'function.call',
            call_id: 'fc_1',
            name: 'echo',
            arg: 'hello-cli',
          }),
        );
      } else if (msg.type === 'function.result') {
        fnResultFrame = msg;
        ws.send(JSON.stringify({ type: 'device.command', command: 'vitals', command_id: 'k1' }));
      } else if (msg.type === 'device.vitals') {
        vitalsFrame = msg;
        controller.abort();
      }
    };

    try {
      const res = await execCli(
        [
          'virtual-device',
          '--token',
          'dev_tok_v1',
          '--var',
          'temp=21.5',
          '--fn',
          'echo=$arg',
          '--json',
        ],
        { signal: controller.signal },
      );
      expect(res.code).toBe(0);
      expect(fnResultFrame).toEqual({
        type: 'function.result',
        call_id: 'fc_1',
        return_value: 'hello-cli',
      });
      expect(res.stdout).toContain('hello-cli');
      expect(typeof (vitalsFrame?.vitals as { system?: { uptime?: unknown } })?.system?.uptime).toBe('number');
    } finally {
      onWsMessageHook = null;
    }
  });
});
