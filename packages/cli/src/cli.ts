#!/usr/bin/env bun
import { runCli } from './app.js';
import { startAutoUpdate } from './update.js';

const argv = process.argv.slice(2);

const autoUpdate = startAutoUpdate(argv, process.env);
const exitCode = await runCli(argv);
await autoUpdate?.finish((t) => process.stderr.write(t), Boolean(process.stderr.isTTY));
process.exit(exitCode);
