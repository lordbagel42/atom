import { createHash } from 'node:crypto';
import {
  access,
  constants,
  mkdir,
  readFile,
  realpath,
  rename,
  rm,
  writeFile,
} from 'node:fs/promises';
import { basename, dirname, join } from 'node:path';
import { gunzipSync } from 'node:zlib';
import { parseArgs } from './args.js';
import { getConfigPath, resolveConfig } from './config.js';

declare const ATOM_CLI_BUILD: string | undefined;

/** Set by `bun run build:release`; undefined when running from source. */
export const CLI_BUILD: string | undefined =
  typeof ATOM_CLI_BUILD === 'string' ? ATOM_CLI_BUILD : undefined;

export interface Manifest {
  build: string;
  targets: Record<string, ManifestTarget>;
}

export interface ManifestTarget {
  /** The whole binary, gzipped, for install.sh and CLIs from before chunked updates. */
  path: string;
  sha256: string;
  /** A ChunkIndex, so an update downloads only the chunks that changed. */
  index?: string;
}

/** The binary split into fixed-size chunks, each served gzipped at chunks/<sha256>.gz. */
export interface ChunkIndex {
  size: number;
  sha256: string;
  chunk_size: number;
  chunks: string[];
}

export interface UpdateProgress {
  build: string;
  done: number;
  total: number;
}

export interface UpdateOptions {
  url: string;
  current: string;
  execPath: string;
  target?: string;
  fetchImpl?: typeof fetch;
  checkTimeoutMs?: number;
  downloadTimeoutMs?: number;
  onProgress?: (progress: UpdateProgress) => void;
}

export type UpdateResult =
  | { status: 'current'; build: string }
  | { status: 'updated'; from: string; to: string; downloaded: number };

/** Raised once a newer build is known, so callers can tell a failed install from an unreachable server. */
export class InstallError extends Error {}

export function currentTarget(): string {
  return `${process.platform}-${process.arch}`;
}

const sha256 = (data: Uint8Array) => createHash('sha256').update(data).digest('hex');
const cliBase = (url: string) => `${url.replace(/\/+$/, '')}/cli/`;

export async function fetchManifest(
  url: string,
  fetchImpl: typeof fetch = fetch,
  timeoutMs = 3000,
): Promise<Manifest> {
  const res = await fetchImpl(`${cliBase(url)}manifest.json`, {
    signal: AbortSignal.timeout(timeoutMs),
    headers: { 'cache-control': 'no-cache' },
  });
  if (!res.ok) {
    throw new Error(`update check failed: HTTP ${res.status}`);
  }
  return (await res.json()) as Manifest;
}

/**
 * Replaces the binary at execPath with the server's build when it differs.
 * The server is the source of truth, so a rolled-back deploy rolls the CLI back too.
 */
export async function update(opts: UpdateOptions): Promise<UpdateResult> {
  const manifest = await fetchManifest(opts.url, opts.fetchImpl, opts.checkTimeoutMs);
  if (manifest.build === opts.current) {
    return { status: 'current', build: opts.current };
  }
  const downloaded = await install(manifest, opts);
  return { status: 'updated', from: opts.current, to: manifest.build, downloaded };
}

/** Installs the manifest's build over execPath and returns how many bytes it downloaded. */
export async function install(
  manifest: Manifest,
  opts: Omit<UpdateOptions, 'current' | 'checkTimeoutMs'>,
): Promise<number> {
  const fetchImpl = opts.fetchImpl ?? fetch;
  const base = cliBase(opts.url);
  const target = opts.target ?? currentTarget();
  const asset = manifest.targets[target];
  if (!asset) {
    throw new InstallError(`the server has no atom build for ${target}`);
  }

  // Check before downloading, so an install we can't replace doesn't fetch the build on every run.
  const execPath = await realpath(opts.execPath);
  try {
    await access(dirname(execPath), constants.W_OK);
  } catch {
    throw new InstallError(`${dirname(execPath)} is not writable; reinstall atom somewhere you own`);
  }

  const signal = AbortSignal.timeout(opts.downloadTimeoutMs ?? 120_000);
  const get = async (path: string): Promise<Uint8Array> => {
    const res = await fetchImpl(new URL(path, base), { signal });
    if (!res.ok) throw new Error(`HTTP ${res.status} for ${path}`);
    return new Uint8Array(await res.arrayBuffer());
  };
  const report = (done: number, total: number) =>
    opts.onProgress?.({ build: manifest.build, done, total });

  let binary: Uint8Array;
  let downloaded = 0;
  try {
    if (asset.index) {
      const index = JSON.parse(new TextDecoder().decode(await get(asset.index))) as ChunkIndex;
      ({ binary, downloaded } = await assembleFromChunks(index, execPath, get, report));
    } else {
      report(0, 0);
      const gz = await get(asset.path);
      if (sha256(gz) !== asset.sha256) {
        throw new InstallError('downloaded build failed its checksum');
      }
      binary = gunzipSync(gz);
      downloaded = gz.length;
      report(gz.length, gz.length);
    }
  } catch (err) {
    if (err instanceof InstallError) throw err;
    throw new InstallError(`download failed: ${err instanceof Error ? err.message : String(err)}`);
  }

  // Renaming a new file over the binary keeps a running copy intact and
  // gives macOS a fresh inode, so it doesn't reuse the old code signature.
  const tmp = join(dirname(execPath), `.${basename(execPath)}.${process.pid}.download`);
  try {
    await writeFile(tmp, binary, { mode: 0o755 });
    await rename(tmp, execPath);
  } catch (err) {
    await rm(tmp, { force: true });
    throw new InstallError(
      `could not replace ${execPath}: ${err instanceof Error ? err.message : String(err)}`,
    );
  }
  return downloaded;
}

// Builds share almost every chunk (the Bun runtime), so this reuses the
// running binary's chunks and downloads only the ones that changed.
async function assembleFromChunks(
  index: ChunkIndex,
  execPath: string,
  get: (path: string) => Promise<Uint8Array>,
  report: (done: number, total: number) => void,
): Promise<{ binary: Uint8Array; downloaded: number }> {
  const have = new Map<string, Uint8Array>();
  const current = new Uint8Array(await readFile(execPath));
  for (let at = 0; at < current.length; at += index.chunk_size) {
    const chunk = current.subarray(at, at + index.chunk_size);
    have.set(sha256(chunk), chunk);
  }

  const missing = [...new Set(index.chunks.filter((h) => !have.has(h)))];
  let done = 0;
  let downloaded = 0;
  const total = missing.length * index.chunk_size;
  report(0, total);
  const queue = [...missing];
  const worker = async () => {
    for (let hash = queue.shift(); hash; hash = queue.shift()) {
      const gz = await get(`chunks/${hash}.gz`);
      const chunk = gunzipSync(gz);
      if (sha256(chunk) !== hash) {
        throw new InstallError('a downloaded chunk failed its checksum');
      }
      have.set(hash, chunk);
      downloaded += gz.length;
      done += index.chunk_size;
      report(Math.min(done, total), total);
    }
  };
  await Promise.all(Array.from({ length: 8 }, worker));

  const binary = new Uint8Array(index.size);
  index.chunks.forEach((hash, i) => binary.set(have.get(hash)!, i * index.chunk_size));
  if (sha256(binary) !== index.sha256) {
    throw new InstallError('the assembled build failed its checksum');
  }
  return { binary, downloaded };
}

const mb = (bytes: number) => `${(bytes / 1_000_000).toFixed(1)} MB`;

/** Draws download progress on one terminal line, or prints one line when stderr isn't a terminal. */
export function progressLine(
  stderr: (text: string) => void,
  isTTY: boolean,
): (progress: UpdateProgress) => void {
  let announced = false;
  return ({ build, done, total }) => {
    if (!isTTY) {
      if (!announced) stderr(`atom: updating to build ${build}…\n`);
      announced = true;
      return;
    }
    const width = 24;
    const filled = total > 0 ? Math.round((done / total) * width) : 0;
    const bar = total > 0 ? `${'█'.repeat(filled)}${'░'.repeat(width - filled)} ${mb(done)} / ${mb(total)}` : '';
    stderr(`\r\x1b[2Katom: updating to build ${build}  ${bar}`);
    announced = true;
  };
}

export interface AutoUpdate {
  /** Waits for the check, finishes installing what it found, and says what happened. */
  finish(stderr: (text: string) => void, isTTY: boolean): Promise<void>;
}

/** How long a check that found this build current is trusted before checking again. */
const recheckMs = 60_000;

/**
 * Checks the server for a newer build while the command runs, and downloads it
 * in the background, so a command never waits on the network to start.
 * The new build takes effect from the next command.
 */
export function startAutoUpdate(
  argv: string[],
  env: Record<string, string | undefined>,
  now = Date.now(),
): AutoUpdate | null {
  const build = CLI_BUILD;
  if (!build || env.ATOM_NO_UPDATE) return null;
  if (parseArgs(argv).positionals[0] === 'update') return null;

  const statePath = join(dirname(getConfigPath(env)), 'update-check.json');
  let progress: UpdateProgress | null = null;
  let draw: ((p: UpdateProgress) => void) | null = null;

  const run = async (): Promise<UpdateResult | null> => {
    try {
      const state = JSON.parse(await readFile(statePath, 'utf8')) as { build?: string; checked_at?: number };
      if (state.build === build && now - (state.checked_at ?? 0) < recheckMs) return null;
    } catch {
      // No record of a check yet.
    }

    // Only the server atom is configured for may replace it, and only over
    // HTTPS: a one-off --url, or anyone on a plain-HTTP path, must not install code.
    const config = await resolveConfig({ env });
    if (!config.url.startsWith('https://')) return null;

    const manifest = await fetchManifest(config.url, fetch, 1500);
    if (manifest.build === build) {
      await mkdir(dirname(statePath), { recursive: true });
      await writeFile(statePath, JSON.stringify({ build, checked_at: now }));
      return { status: 'current', build };
    }
    const downloaded = await install(manifest, {
      url: config.url,
      execPath: process.execPath,
      onProgress: (p) => {
        progress = p;
        draw?.(p);
      },
    });
    return { status: 'updated', from: build, to: manifest.build, downloaded };
  };
  const result = run();
  // finish() reports failures; this only keeps an early one from going unhandled.
  result.catch(() => {});

  return {
    async finish(stderr, isTTY) {
      draw = progressLine(stderr, isTTY);
      if (progress) draw(progress);
      try {
        const done = await result;
        if (done?.status === 'updated') {
          if (isTTY) stderr('\r\x1b[2K');
          stderr(
            `${isTTY ? '\x1b[32m✓\x1b[0m' : '✓'} atom updated to build ${done.to} (${mb(done.downloaded)} downloaded). Your next command uses it.\n`,
          );
        }
      } catch (err) {
        if (progress && isTTY) stderr('\r\x1b[2K');
        // An unreachable server shouldn't get in the way of the command itself.
        if (err instanceof InstallError) {
          stderr(`atom: auto-update skipped: ${err.message}\n`);
        }
      }
    },
  };
}
