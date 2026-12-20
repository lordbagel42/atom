import { afterAll, beforeAll, describe, expect, it } from 'bun:test';
import { createHash } from 'node:crypto';
import { chmod, mkdir, mkdtemp, readFile, rm, stat, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import type { Server } from 'bun';
import { InstallError, update } from '../src/update.js';

const newBinary = new TextEncoder().encode('#!/bin/sh\necho new\n');
const gz = Bun.gzipSync(newBinary);
let checksum = createHash('sha256').update(gz).digest('hex');
const sha256 = (data: string | Uint8Array) => createHash('sha256').update(data).digest('hex');

// Chunks of 8 bytes: the new build changes the second chunk and adds a short last one.
const chunkSize = 8;
const oldChunked = 'AAAAAAAABBBBBBBBCCCCCCCC';
const newChunked = 'AAAAAAAAXXXXXXXXCCCCCCCCDDD';
const chunkHashes = (newChunked.match(/.{1,8}/g) ?? []).map(sha256);
const chunkRequests: string[] = [];

let server: Server<unknown>;
let url: string;
let dir: string;

beforeAll(async () => {
  dir = await mkdtemp(join(tmpdir(), 'atom-update-test-'));
  server = Bun.serve({
    port: 0,
    hostname: '127.0.0.1',
    fetch(req) {
      const { pathname } = new URL(req.url);
      if (pathname === '/cli/manifest.json') {
        return Response.json({
          build: 'new',
          targets: {
            'test-x64': { path: 'atom-test-x64.gz', sha256: checksum },
            'test-chunked': { path: 'unused.gz', sha256: '', index: 'index/new.json' },
          },
        });
      }
      if (pathname === '/cli/atom-test-x64.gz') return new Response(gz);
      if (pathname === '/cli/index/new.json') {
        return Response.json({ size: newChunked.length, sha256: sha256(newChunked), chunk_size: chunkSize, chunks: chunkHashes });
      }
      const chunk = pathname.match(/^\/cli\/chunks\/(\w+)\.gz$/)?.[1];
      const body = (newChunked.match(/.{1,8}/g) ?? []).find((c) => sha256(c) === chunk);
      if (body) {
        chunkRequests.push(body);
        return new Response(Bun.gzipSync(new TextEncoder().encode(body)));
      }
      return new Response('not found', { status: 404 });
    },
  });
  url = `http://127.0.0.1:${server.port}`;
});

afterAll(async () => {
  server.stop(true);
  await rm(dir, { recursive: true, force: true });
});

describe('self-update', () => {
  it('replaces an outdated binary with the server build and leaves a current one alone', async () => {
    const execPath = join(dir, 'atom');
    await writeFile(execPath, 'old', { mode: 0o755 });

    const result = await update({ url, current: 'old', execPath, target: 'test-x64' });
    expect(result).toEqual({ status: 'updated', from: 'old', to: 'new', downloaded: gz.length });
    expect(new Uint8Array(await readFile(execPath))).toEqual(newBinary);
    expect((await stat(execPath)).mode & 0o777).toBe(0o755);

    expect(await update({ url, current: 'new', execPath, target: 'test-x64' })).toEqual({
      status: 'current',
      build: 'new',
    });
  });

  it('downloads only the chunks the installed binary lacks', async () => {
    const execPath = join(dir, 'atom-chunked');
    await writeFile(execPath, oldChunked, { mode: 0o755 });

    const result = await update({ url, current: 'old', execPath, target: 'test-chunked' });
    expect(result.status).toBe('updated');
    expect(await readFile(execPath, 'utf8')).toBe(newChunked);
    expect(chunkRequests.sort()).toEqual(['DDD', 'XXXXXXXX']);
  });

  it('refuses an install it cannot replace before downloading anything', async () => {
    const locked = join(dir, 'locked');
    await mkdir(locked);
    const execPath = join(locked, 'atom');
    await writeFile(execPath, 'old', { mode: 0o755 });
    await chmod(locked, 0o555);
    let downloaded = false;
    try {
      await expect(
        update({ url, current: 'old', execPath, target: 'test-x64', onProgress: () => (downloaded = true) }),
      ).rejects.toBeInstanceOf(InstallError);
    } finally {
      await chmod(locked, 0o755);
    }
    expect(downloaded).toBe(false);
    expect(await readFile(execPath, 'utf8')).toBe('old');
  });

  it('keeps the old binary when the download fails its checksum', async () => {
    const execPath = join(dir, 'atom-tampered');
    await writeFile(execPath, 'old', { mode: 0o755 });
    const good = checksum;
    checksum = '0'.repeat(64);
    try {
      await expect(update({ url, current: 'old', execPath, target: 'test-x64' })).rejects.toBeInstanceOf(
        InstallError,
      );
    } finally {
      checksum = good;
    }
    expect(await readFile(execPath, 'utf8')).toBe('old');
  });
});
