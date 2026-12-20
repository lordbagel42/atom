// Builds the binaries and manifest the Atom server hosts under /cli, which
// installed CLIs update themselves from. Usage: bun run build:release [outDir]
import { $ } from 'bun';
import { createHash } from 'node:crypto';
import { copyFile, mkdir, mkdtemp, readFile, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import type { ChunkIndex, Manifest } from '../src/update.js';

const targets = ['darwin-arm64', 'darwin-x64', 'linux-x64', 'linux-arm64'];
const root = resolve(import.meta.dir, '..');
const out = resolve(process.argv[2] ?? join(root, 'dist/release'));
const sha256 = (data: string | Uint8Array) => createHash('sha256').update(data).digest('hex');

// The build ID is the bundled code's hash, so any change to the CLI or SDK
// ships as a new build and an unchanged deploy leaves installed CLIs alone.
const bundle = await Bun.build({ entrypoints: [join(root, 'src/cli.ts')], target: 'bun' });
if (!bundle.success) throw new AggregateError(bundle.logs, 'bundle failed');
const build = sha256(await bundle.outputs[0]!.text()).slice(0, 12);

const work = await mkdtemp(join(tmpdir(), 'atom-release-'));
await mkdir(out, { recursive: true });

// Updates download only the chunks their binary lacks. Builds differ in a few
// chunks because the Bun runtime, nearly all of each binary, stays put.
const chunkSize = 128 * 1024;
await mkdir(join(out, 'chunks'), { recursive: true });
await mkdir(join(out, 'index'), { recursive: true });

const manifest: Manifest = { build, targets: {} };
for (const target of targets) {
  const binaryPath = join(work, `atom-${target}`);
  await $`bun build ${join(root, 'src/cli.ts')} --compile --minify --target=bun-${target} --define ${`ATOM_CLI_BUILD="${build}"`} --outfile ${binaryPath}`.quiet();
  const binary = new Uint8Array(await readFile(binaryPath));

  const gz = Bun.gzipSync(binary, { level: 9 });
  const path = `atom-${target}.gz`;
  await writeFile(join(out, path), gz);

  const index: ChunkIndex = { size: binary.length, sha256: sha256(binary), chunk_size: chunkSize, chunks: [] };
  for (let at = 0; at < binary.length; at += chunkSize) {
    const chunk = binary.subarray(at, at + chunkSize);
    const hash = sha256(chunk);
    index.chunks.push(hash);
    await writeFile(join(out, 'chunks', `${hash}.gz`), Bun.gzipSync(chunk, { level: 9 }));
  }
  const indexPath = `index/${index.sha256}.json`;
  await writeFile(join(out, indexPath), JSON.stringify(index));

  manifest.targets[target] = { path, sha256: sha256(gz), index: indexPath };
}

await copyFile(join(root, 'install.sh'), join(out, 'install.sh'));
await writeFile(join(out, 'manifest.json'), `${JSON.stringify(manifest, null, 2)}\n`);
await rm(work, { recursive: true, force: true });

console.log(`atom build ${build} → ${out}`);
