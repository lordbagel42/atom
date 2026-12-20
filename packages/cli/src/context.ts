import { Atom, type WebSocketConstructor } from '@atom/sdk';
import type { ParsedArgs } from './args.js';
import type { ResolvedConfig } from './config.js';
import type { Style } from './format.js';
import type { SerialLink } from './serialport.js';

export interface CommandContext {
  args: ParsedArgs;
  config: ResolvedConfig;
  json: boolean;
  style: Style;
  isTTY: boolean;
  env: Record<string, string | undefined>;
  stdout: (text: string) => void;
  stderr: (text: string) => void;
  fetchImpl?: typeof fetch;
  WebSocketImpl?: WebSocketConstructor;
  signal?: AbortSignal;
  /** Spawn hook for testing external commands like pio/screen/python */
  spawnImpl?: (
    cmd: string[],
    opts?: { cwd?: string; inheritStdio?: boolean },
  ) => Promise<{ exitCode: number; stdout: string; stderr: string }>;
  /** Override serial port listing in tests */
  listSerialPortsImpl?: () => Promise<string[]>;
  /** Override opening a serial port in tests */
  openSerialImpl?: (path: string, baud: number) => SerialLink;
  requireClient(): Atom;
  printJson(data: unknown): void;
}

export function createClientFromContext(ctx: {
  config: ResolvedConfig;
  fetchImpl?: typeof fetch;
  WebSocketImpl?: WebSocketConstructor;
}): Atom {
  if (!ctx.config.token) {
    throw new Error(
      'No API token configured. Run `atom login` or set ATOM_TOKEN / --token.',
    );
  }
  return new Atom({
    baseUrl: ctx.config.url,
    token: ctx.config.token,
    ...(ctx.fetchImpl ? { fetchImpl: ctx.fetchImpl } : {}),
    ...(ctx.WebSocketImpl ? { WebSocketImpl: ctx.WebSocketImpl } : {}),
  });
}
