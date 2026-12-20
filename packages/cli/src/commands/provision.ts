import * as p from '@clack/prompts';
import type { Atom, Device } from '@atom/sdk';
import { getFlag, hasFlag } from '../args.js';
import type { CommandContext } from '../context.js';
import { listSerialPorts, openSerialPort, waitForLine, type SerialLink } from '../serialport.js';

const claimCodePattern = /Claim this board with code ([A-Z]{4}-[A-Z]{4})/;
const claimedPattern = /Claimed as device (\d+)/;

class Cancelled extends Error {}

async function ask<T>(prompt: Promise<T>): Promise<Exclude<T, symbol>> {
  const answer = await prompt;
  if (p.isCancel(answer)) throw new Cancelled();
  return answer as Exclude<T, symbol>;
}

/** What the board's `status` command reports. */
export interface BoardStatus {
  ssid: string | null;
  wifiConnected: boolean;
  serverUrl: string | null;
  hasToken: boolean;
  cloudConnected: boolean;
}

interface WifiNetwork {
  ssid: string;
  rssi: number;
}

/** Reports progress as a spinner in a terminal, or as plain lines otherwise. */
interface Ui {
  step(message: string): void;
  info(message: string): void;
  done(message: string): void;
  fail(): void;
}

// The SDK and the nRF shell both read a quoted SSID. The password goes bare:
// the SDK takes it as the rest of the line, quotes included.
const quote = (value: string) => (/[\s"']/.test(value) ? `"${value.replace(/["\\]/g, '\\$&')}"` : value);

export async function runSerialProvision(ctx: CommandContext): Promise<number> {
  const s = ctx.style;
  const interactive = ctx.isTTY && !ctx.json && Boolean(process.stdin.isTTY) && !hasFlag(ctx.args, 'yes');
  const baud = Number(getFlag(ctx.args, 'baud') ?? '115200');
  const open = ctx.openSerialImpl ?? openSerialPort;

  if (getFlag(ctx.args, 'token')) {
    return await provisionWithToken(ctx, open, baud);
  }

  const client = (() => {
    try {
      return ctx.requireClient();
    } catch {
      throw new Error('Run `atom login` first: provisioning adds the board to your team.');
    }
  })();
  const url = (getFlag(ctx.args, 'url') ?? ctx.config.url).replace(/\/+$/, '');

  const ui: Ui = interactive ? spinnerUi() : plainUi(ctx);
  if (interactive) p.intro(s.bold('Set up a board over USB'));

  let link: SerialLink | null = null;
  try {
    const port = await choosePort(ctx, interactive, ui);
    link = open(port, baud);
    const board = link;

    ui.step(`Talking to the board on ${port}`);
    const status = await readStatus(board);
    ui.done(`Board on ${port}: ${describeStatus(status, url)}`);

    if (interactive && status.hasToken && status.cloudConnected && status.serverUrl === url) {
      const again = await ask(
        p.confirm({ message: 'This board is already connected to Atom. Set it up again?', initialValue: false }),
      );
      if (!again) {
        p.outro('Left the board as it was.');
        return 0;
      }
    }

    const wifi = await chooseWifi(ctx, interactive, status, board, ui);
    const name =
      getFlag(ctx.args, 'name') ??
      (interactive
        ? (await ask(p.text({ message: 'Device name', placeholder: 'Leave empty to name it later' }))).trim()
        : '');
    const fleet = getFlag(ctx.args, 'fleet') ?? (interactive ? await chooseFleet(client, ui) : '');

    const device = await claimBoard(board, client, {
      url,
      wifi,
      wifiUp: status.wifiConnected && !wifi,
      name,
      fleet,
      ui,
    });

    const link_ = `${url}/devices/${device.id}`;
    if (ctx.json) {
      ctx.printJson({ provisioned: true, port, device });
    } else if (interactive) {
      p.outro(
        `${s.green('✓')} ${s.bold(device.name)} is ${device.online ? 'online' : 'set up'} in fleet ${device.fleet}  ${s.dim(link_)}`,
      );
    } else {
      ctx.stdout(`${s.green('✓')} ${device.name} is ${device.online ? 'online' : 'set up'} in fleet ${device.fleet}: ${link_}\n`);
    }
    return 0;
  } catch (err) {
    if (err instanceof Cancelled) {
      p.cancel('Cancelled. Nothing was sent to the board.');
      return 130;
    }
    ui.fail();
    throw err;
  } finally {
    link?.close();
  }
}

async function choosePort(
  ctx: CommandContext,
  interactive: boolean,
  ui: Ui,
): Promise<string> {
  const flag = getFlag(ctx.args, 'port');
  if (flag) return flag;

  const list = ctx.listSerialPortsImpl ?? listSerialPorts;
  let ports = await list();
  if (ports.length === 0) {
    if (!interactive) {
      throw new Error('No USB serial port found. Connect a board or pass --port <port>.');
    }
    ui.step('Plug in a board over USB');
    while (ports.length === 0) {
      await new Promise((resolve) => setTimeout(resolve, 400));
      ports = await list();
    }
    // A port that just appeared needs a moment before it answers.
    await new Promise((resolve) => setTimeout(resolve, 1500));
  }

  if (ports.length === 1) {
    ui.done(`Found ${ports[0]}`);
    return ports[0]!;
  }
  if (!interactive) {
    throw new Error(`Found ${ports.length} serial ports (${ports.join(', ')}). Pick one with --port <port>.`);
  }
  return await ask(
    p.select({ message: 'Which board?', options: ports.map((port) => ({ value: port, label: port })) }),
  );
}

/** Asks the board for its status, retrying while it boots: opening the port resets some ESP32 boards. */
export async function readStatus(link: SerialLink): Promise<BoardStatus> {
  for (let attempt = 0; attempt < 4; attempt++) {
    const lines: string[] = [];
    const stop = link.onLine((line) => lines.push(line));
    try {
      const end = waitForLine(link, /^-{6,}$/, 2000);
      await link.send('status');
      await end;
      const field = (label: string) => {
        const line = lines.find((l) => l.startsWith(`${label}:`));
        return line ? line.slice(label.length + 1).trim() : null;
      };
      const ssid = field('Wi-Fi SSID');
      const server = field('Server URL');
      return {
        ssid: ssid && ssid !== '(unset)' ? ssid : null,
        wifiConnected: field('Wi-Fi State') === 'CONNECTED',
        serverUrl: server && server !== '(unset)' ? server.replace(/\/+$/, '') : null,
        hasToken: field('Token') === '(configured)',
        cloudConnected: field('Cloud WS') === 'CONNECTED',
      };
    } catch {
      // No answer yet.
    } finally {
      stop();
    }
  }
  throw new Error(
    "The board didn't answer. Check that it runs Atom firmware, or run `atom serial monitor` to see what it prints.",
  );
}

function describeStatus(status: BoardStatus, url: string): string {
  const wifi = status.ssid
    ? `Wi-Fi ${status.ssid} (${status.wifiConnected ? 'connected' : 'not connected'})`
    : 'no Wi-Fi set';
  let atom = 'not on Atom yet';
  if (status.hasToken && status.serverUrl === url) {
    atom = status.cloudConnected ? 'connected to Atom' : 'set up for Atom, not connected';
  } else if (status.hasToken && status.serverUrl) {
    atom = `set up for ${status.serverUrl}`;
  }
  return `${wifi}, ${atom}`;
}

async function chooseWifi(
  ctx: CommandContext,
  interactive: boolean,
  status: BoardStatus,
  link: SerialLink,
  ui: Ui,
): Promise<{ ssid: string; pass: string } | null> {
  const ssidFlag = getFlag(ctx.args, 'ssid');
  if (ssidFlag) {
    return { ssid: ssidFlag, pass: getFlag(ctx.args, 'pass', 'password') ?? '' };
  }
  if (!interactive) {
    if (status.ssid) return null;
    throw new Error('The board has no Wi-Fi network. Pass --ssid <network> [--pass <password>].');
  }

  ui.step('Scanning for Wi-Fi networks');
  const networks = await scanWifi(link);
  ui.done(networks.length > 0 ? `Found ${networks.length} Wi-Fi networks` : 'The board found no Wi-Fi networks');

  const keep = '\u0000keep';
  const other = '\u0000other';
  const options: { value: string; label: string; hint?: string }[] = [];
  if (status.ssid) {
    options.push({
      value: keep,
      label: `Keep ${status.ssid}`,
      hint: status.wifiConnected ? 'connected' : 'saved, not connected',
    });
  }
  for (const n of networks) {
    if (n.ssid !== status.ssid || !status.wifiConnected) {
      options.push({ value: n.ssid, label: n.ssid, hint: signalBars(n.rssi) });
    }
  }
  options.push({ value: other, label: 'Another network…' });

  const choice = await ask(p.select({ message: 'Wi-Fi network', options, maxItems: 10 }));
  if (choice === keep) return null;
  const ssid =
    choice === other
      ? await ask(p.text({ message: 'Network name', validate: (v) => (v?.trim() ? undefined : 'Enter a network name') }))
      : choice;
  const pass = await ask(p.password({ message: `Password for ${ssid}` }));
  return { ssid: ssid.trim(), pass };
}

/** Runs the board's `wifi scan` and returns its networks, strongest first, one per name. */
export async function scanWifi(link: SerialLink): Promise<WifiNetwork[]> {
  const found = new Map<string, number>();
  return await new Promise((resolve) => {
    let idle: ReturnType<typeof setTimeout> | undefined;
    const finish = () => {
      clearTimeout(idle);
      clearTimeout(limit);
      stop();
      resolve([...found].map(([ssid, rssi]) => ({ ssid, rssi })).sort((a, b) => b.rssi - a.rssi));
    };
    const limit = setTimeout(finish, 12_000);
    const stop = link.onLine((line) => {
      if (/No networks found|only supported/.test(line)) return finish();
      const m = line.match(/^\s*\d+\. (.+) \((-?\d+) dBm\)$/);
      if (!m) return;
      const [, ssid, rssi] = m;
      if (ssid!.trim()) found.set(ssid!, Math.max(Number(rssi), found.get(ssid!) ?? -999));
      clearTimeout(idle);
      idle = setTimeout(finish, 500);
    });
    void link.send('wifi scan');
  });
}

function signalBars(rssi: number): string {
  const bars = rssi >= -55 ? 4 : rssi >= -65 ? 3 : rssi >= -75 ? 2 : 1;
  return `${'▮'.repeat(bars)}${'▯'.repeat(4 - bars)} ${rssi} dBm`;
}

async function chooseFleet(
  client: Atom,
  ui: Ui,
): Promise<string> {
  let names: string[];
  try {
    names = (await client.fleets.list()).map((f) => f.name);
  } catch {
    names = [];
  }
  if (names.length === 0) names = ['default'];
  if (names.length === 1) {
    ui.info(`Fleet: ${names[0]}`);
    return names[0]!;
  }
  const other = '\u0000new';
  const choice = await ask(
    p.select({
      message: 'Fleet',
      options: [...names.map((n) => ({ value: n, label: n })), { value: other, label: 'New fleet…' }],
      initialValue: names.includes('default') ? 'default' : names[0],
    }),
  );
  if (choice !== other) return choice;
  return (await ask(p.text({ message: 'Fleet name', validate: (v) => (v?.trim() ? undefined : 'Enter a name') }))).trim();
}

/**
 * Points the board at Atom with no token, so it asks to be claimed, accepts
 * the claim code it prints, and waits for it to come online, as the console's
 * Add device page does.
 */
export async function claimBoard(
  link: SerialLink,
  client: Atom,
  opts: {
    url: string;
    wifi: { ssid: string; pass: string } | null;
    wifiUp: boolean;
    name: string;
    fleet: string;
    ui: Ui;
    timeoutMs?: number;
  },
): Promise<Device> {
  const { ui } = opts;
  const recent: string[] = [];
  let wifiUp = opts.wifiUp;
  let wifiTimeouts = 0;
  let claimFailure = '';
  let accepted = '';

  const deviceId = await new Promise<number>((resolve, reject) => {
    const fail = (message: string) => {
      clearTimeout(timer);
      stop();
      const tail = recent.slice(-8).map((l) => `  ${l}`).join('\n');
      reject(new Error(tail ? `${message}\nThe board said:\n${tail}` : message));
    };
    const wifiName = opts.wifi?.ssid ?? 'its Wi-Fi network';
    const timer = setTimeout(() => {
      if (!wifiUp) fail(`The board didn't join ${wifiName}. Check the password, and that the network is 2.4 GHz.`);
      else if (claimFailure) fail(`The board is on Wi-Fi but couldn't reach ${opts.url} (${claimFailure}).`);
      else fail(`The board didn't ask ${opts.url} to be claimed.`);
    }, opts.timeoutMs ?? 120_000);

    const stop = link.onLine((line) => {
      recent.push(line);
      if (recent.length > 40) recent.shift();

      if (/Wi-Fi connected/.test(line)) {
        wifiUp = true;
        ui.step('Asking Atom for a claim code');
      } else if (/Wi-Fi connect timed out/.test(line) && ++wifiTimeouts >= 2) {
        fail(`The board couldn't join ${wifiName}. Check the password, and that the network is 2.4 GHz.`);
      }
      const failed = line.match(/Claim request failed: HTTP (-?\d+)/);
      if (failed) claimFailure = Number(failed[1]) > 0 ? `HTTP ${failed[1]}` : 'no connection';

      const code = line.match(claimCodePattern)?.[1];
      if (code && code !== accepted) {
        accepted = code;
        ui.step(`Adding it to your team with code ${code}`);
        client.devices
          .acceptClaim({ code, ...(opts.name ? { name: opts.name } : {}), ...(opts.fleet ? { fleet: opts.fleet } : {}) })
          .then(() => ui.step('Waiting for the board to pick up its token'))
          .catch((err: Error) => fail(`Atom refused the claim: ${err.message}`));
      }
      const claimed = line.match(claimedPattern);
      if (claimed) {
        clearTimeout(timer);
        stop();
        resolve(Number(claimed[1]));
      }
    });

    ui.step(opts.wifi ? `Joining ${opts.wifi.ssid}` : 'Asking Atom for a claim code');
    void (async () => {
      await link.send(`cloud set ${opts.url}`);
      if (opts.wifi) await link.send(`wifi set ${quote(opts.wifi.ssid)} ${opts.wifi.pass}`.trimEnd());
    })().catch((err: Error) => fail(err.message));
  });

  ui.step(`Claimed as device ${deviceId}. Waiting for it to come online`);
  let device = await client.devices.get(deviceId);
  const deadline = Date.now() + 45_000;
  while (!device.online && Date.now() < deadline) {
    await new Promise((resolve) => setTimeout(resolve, 1000));
    device = await client.devices.get(deviceId);
  }
  ui.done(device.online ? `Device ${deviceId} is online` : `Device ${deviceId} is claimed but hasn't connected yet`);
  return device;
}

// The old flow: write a token the caller already has straight to the board.
async function provisionWithToken(
  ctx: CommandContext,
  open: (path: string, baud: number) => SerialLink,
  baud: number,
): Promise<number> {
  const port = getFlag(ctx.args, 'port');
  if (!port) {
    throw new Error('Usage: atom serial provision --port <port> --token <device-token> [--ssid <ssid>] [--pass <pass>] [--url <url>]');
  }
  const ssid = getFlag(ctx.args, 'ssid');
  const pass = getFlag(ctx.args, 'pass', 'password') ?? '';
  const url = (getFlag(ctx.args, 'url') ?? ctx.config.url).replace(/\/+$/, '');
  const commands = [
    ...(ssid ? [`wifi set ${quote(ssid)} ${pass}`.trimEnd()] : []),
    `cloud set ${url} ${getFlag(ctx.args, 'token')}`,
    'status',
  ];

  const link = open(port, baud);
  const output: string[] = [];
  const stop = link.onLine((line) => output.push(line));
  try {
    for (const command of commands) await link.send(command);
    await waitForLine(link, /^-{6,}$/, 2000).catch(() => {});
  } finally {
    stop();
    link.close();
  }

  if (ctx.json) {
    ctx.printJson({
      provisioned: true,
      port,
      baud,
      commands_sent: commands.map((c) =>
        c.startsWith('cloud set ') ? 'cloud set <url> <redacted>' : c.startsWith('wifi set ') ? `wifi set ${ssid} <redacted>` : c,
      ),
      output: output.join('\n'),
    });
    return 0;
  }
  ctx.stdout(`${ctx.style.green('✓')} Provisioned device on ${ctx.style.cyan(port)} @ ${baud} baud\n`);
  if (output.length) ctx.stdout(`${ctx.style.dim(output.join('\n'))}\n`);
  return 0;
}

function spinnerUi(): Ui {
  const spin = p.spinner();
  let spinning = false;
  return {
    step(message) {
      if (spinning) spin.message(message);
      else spin.start(message);
      spinning = true;
    },
    info(message) {
      if (spinning) spin.stop(message);
      else p.log.info(message);
      spinning = false;
    },
    done(message) {
      if (spinning) spin.stop(message);
      else p.log.success(message);
      spinning = false;
    },
    fail() {
      if (spinning) spin.error('Failed');
      spinning = false;
    },
  };
}

function plainUi(ctx: CommandContext): Ui {
  const line = (message: string) => {
    if (!ctx.json) ctx.stderr(`${message}\n`);
  };
  let last = '';
  return {
    step(message) {
      if (message !== last) line(`… ${message}`);
      last = message;
    },
    info: line,
    done: line,
    fail() {},
  };
}
