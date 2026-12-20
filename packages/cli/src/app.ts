import { AtomError, type WebSocketConstructor } from '@atom/sdk';
import { getFlag, hasFlag, parseArgs } from './args.js';
import {
  runConfigCommand,
  runLoginCommand,
  runUpdateCommand,
} from './commands/config.js';
import {
  runDeviceCommand,
  runResetCommand,
  runSignalCommand,
  runVitalsCommand,
} from './commands/control.js';
import {
  runCallCommand,
  runDevicesCommand,
  runGetCommand,
  runPubCommand,
  runStatusCommand,
  runSubCommand,
  runTokensCommand,
  runVarsCommand,
} from './commands/core.js';
import { runFleetCommand } from './commands/fleet.js';
import { runLedgerCommand } from './commands/ledger.js';
import { runOtaCommand } from './commands/ota.js';
import { runRolloutCommand } from './commands/rollout.js';
import {
  runSerialCommand,
  runVirtualDeviceCommand,
} from './commands/serial.js';
import { resolveConfig } from './config.js';
import { createClientFromContext, type CommandContext } from './context.js';
import { createStyle } from './format.js';
import { CLI_VERSION, formatMainHelp } from './help.js';
import { CLI_BUILD } from './update.js';

export interface RunCliOptions {
  env?: Record<string, string | undefined>;
  isTTY?: boolean;
  stdout?: (text: string) => void;
  stderr?: (text: string) => void;
  fetchImpl?: typeof fetch;
  WebSocketImpl?: WebSocketConstructor;
  signal?: AbortSignal;
  spawnImpl?: CommandContext['spawnImpl'];
  listSerialPortsImpl?: CommandContext['listSerialPortsImpl'];
  openSerialImpl?: CommandContext['openSerialImpl'];
}

export async function runCli(
  argv: string[],
  opts: RunCliOptions = {},
): Promise<number> {
  const args = parseArgs(argv);
  const env = opts.env ?? process.env;
  const stdout = opts.stdout ?? ((t: string) => process.stdout.write(t));
  const stderr = opts.stderr ?? ((t: string) => process.stderr.write(t));
  const isTTY = opts.isTTY ?? Boolean(process.stdout.isTTY);
  const json = hasFlag(args, 'json');
  const colorEnabled =
    !json &&
    !hasFlag(args, 'no-color') &&
    !env.NO_COLOR &&
    (isTTY || env.FORCE_COLOR === '1');
  const style = createStyle(colorEnabled);

  const cmd = args.positionals[0];

  if (!cmd && hasFlag(args, 'version')) {
    if (json) {
      stdout(
        `${JSON.stringify({ version: CLI_VERSION, ...(CLI_BUILD ? { build: CLI_BUILD } : {}) })}\n`,
      );
    } else {
      stdout(`atom v${CLI_VERSION}${CLI_BUILD ? ` (build ${CLI_BUILD})` : ''}\n`);
    }
    return 0;
  }

  if (!cmd || cmd === 'help' || hasFlag(args, 'help')) {
    stdout(`${formatMainHelp(style)}\n`);
    return 0;
  }

  const config = await resolveConfig({
    flagUrl: getFlag(args, 'url'),
    flagToken: getFlag(args, 'token'),
    env,
  });

  const ctx: CommandContext = {
    args,
    config,
    json,
    style,
    isTTY,
    env,
    stdout,
    stderr,
    fetchImpl: opts.fetchImpl,
    WebSocketImpl: opts.WebSocketImpl,
    signal: opts.signal,
    spawnImpl: opts.spawnImpl,
    listSerialPortsImpl: opts.listSerialPortsImpl,
    openSerialImpl: opts.openSerialImpl,
    requireClient: () =>
      createClientFromContext({
        config,
        fetchImpl: opts.fetchImpl,
        WebSocketImpl: opts.WebSocketImpl,
      }),
    printJson: (data: unknown) => {
      stdout(`${JSON.stringify(data, null, 2)}\n`);
    },
  };

  try {
    switch (cmd) {
      case 'config':
        return await runConfigCommand(ctx);
      case 'login':
        return await runLoginCommand(ctx);
      case 'update':
        return await runUpdateCommand(ctx);
      case 'status':
        return await runStatusCommand(ctx);
      case 'tokens':
        return await runTokensCommand(ctx);
      case 'devices':
      case 'device':
        return await runDevicesCommand(ctx);
      case 'vars':
      case 'var':
        return await runVarsCommand(ctx);
      case 'get':
        return await runGetCommand(ctx);
      case 'call':
        return await runCallCommand(ctx);
      case 'signal':
        return await runSignalCommand(ctx);
      case 'reset':
        return await runResetCommand(ctx);
      case 'command':
        return await runDeviceCommand(ctx);
      case 'vitals':
        return await runVitalsCommand(ctx);
      case 'fleet':
      case 'fleets':
        return await runFleetCommand(ctx);
      case 'ledger':
      case 'ledgers':
        return await runLedgerCommand(ctx);
      case 'pub':
      case 'publish':
        return await runPubCommand(ctx);
      case 'sub':
      case 'subscribe':
        return await runSubCommand(ctx);
      case 'ota':
        return await runOtaCommand(ctx);
      case 'rollout':
      case 'rollouts':
        return await runRolloutCommand(ctx);
      case 'serial':
        return await runSerialCommand(ctx);
      case 'virtual-device':
      case 'vdev':
        return await runVirtualDeviceCommand(ctx);
      default:
        throw new Error(
          `Unknown command "${cmd}". Run \`atom --help\` to see available commands.`,
        );
    }
  } catch (err) {
    const message = err instanceof Error ? err.message : String(err);
    if (json) {
      const payload: Record<string, unknown> = { error: message };
      if (err instanceof AtomError) {
        payload.status = err.status;
        if (err.code) payload.code = err.code;
      }
      stderr(`${JSON.stringify(payload)}\n`);
    } else if (err instanceof AtomError) {
      stderr(
        `${style.red('error')} ${style.dim(`[HTTP ${err.status}]`)} ${message}\n`,
      );
    } else {
      stderr(`${style.red('error')} ${message}\n`);
    }
    return 1;
  }
}
