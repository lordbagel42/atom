import { hostname } from 'node:os';
import { getFlag, hasFlag } from '../args.js';
import { maskToken, writeConfig } from '../config.js';
import type { CommandContext } from '../context.js';
import { CLI_BUILD, progressLine, update } from '../update.js';

export async function runConfigCommand(ctx: CommandContext): Promise<number> {
  const sub = ctx.args.positionals[1] ?? 'show';

  if (sub === 'path') {
    if (ctx.json) {
      ctx.printJson({ path: ctx.config.configPath });
    } else {
      ctx.stdout(`${ctx.config.configPath}\n`);
    }
    return 0;
  }

  if (sub === 'show') {
    if (ctx.json) {
      ctx.printJson({
        config_path: ctx.config.configPath,
        url: ctx.config.url,
        token: ctx.config.token ? maskToken(ctx.config.token) : null,
        token_configured: Boolean(ctx.config.token),
        source: ctx.config.source,
      });
      return 0;
    }

    const s = ctx.style;
    ctx.stdout(`${s.bold('Atom Configuration')}\n`);
    ctx.stdout(`  Path:   ${s.dim(ctx.config.configPath)}\n`);
    ctx.stdout(
      `  URL:    ${s.cyan(ctx.config.url)} ${s.dim(`(${ctx.config.source.url})`)}\n`,
    );
    ctx.stdout(
      `  Token:  ${ctx.config.token ? s.green(maskToken(ctx.config.token)) : s.yellow('(not set)')} ${s.dim(`(${ctx.config.source.token})`)}\n`,
    );
    return 0;
  }

  if (sub === 'set') {
    const url = getFlag(ctx.args, 'url');
    const token = getFlag(ctx.args, 'token');
    if (!url && !token) {
      throw new Error(
        'Usage: atom config set [--url <url>] [--token <token>]',
      );
    }
    const updated = await writeConfig(
      {
        ...(url ? { url } : {}),
        ...(token ? { token } : {}),
      },
      ctx.config.configPath,
    );
    if (ctx.json) {
      ctx.printJson({
        saved: true,
        path: ctx.config.configPath,
        url: updated.url ?? null,
        token_configured: Boolean(updated.token),
      });
    } else {
      ctx.stdout(
        `${ctx.style.green('✓')} Saved configuration to ${ctx.style.dim(ctx.config.configPath)}\n`,
      );
      if (url) ctx.stdout(`  URL:   ${ctx.style.cyan(updated.url ?? '')}\n`);
      if (token) {
        ctx.stdout(`  Token: ${ctx.style.green(maskToken(updated.token ?? ''))}\n`);
      }
    }
    return 0;
  }

  throw new Error(`Unknown config subcommand "${sub}". Use: set, show, path.`);
}

export async function runLoginCommand(ctx: CommandContext): Promise<number> {
  const url = (getFlag(ctx.args, 'url') ?? ctx.config.url).replace(/\/+$/, '');
  const given = getFlag(ctx.args, 'token');
  const { token, team } = given
    ? { token: given, team: undefined }
    : await signInWithBrowser(ctx, url);

  await writeConfig({ url, token }, ctx.config.configPath);

  if (ctx.json) {
    ctx.printJson({
      logged_in: true,
      url,
      team: team ?? null,
      token: maskToken(token),
      config_path: ctx.config.configPath,
    });
  } else {
    const s = ctx.style;
    ctx.stdout(
      `${s.green('✓')} Logged in to ${s.cyan(url)}${team ? ` as ${s.bold(team.name)}` : ''}\n`,
    );
    ctx.stdout(`  Config: ${s.dim(ctx.config.configPath)}\n`);
  }
  return 0;
}

interface StartedLogin {
  code: string;
  secret: string;
  verification_uri_complete: string;
  expires_at: string;
  interval: number;
}

interface Team {
  id: number;
  name: string;
}

/** Device-code sign-in: a signed-in member approves this terminal's code in the browser. */
async function signInWithBrowser(
  ctx: CommandContext,
  url: string,
): Promise<{ token: string; team: Team }> {
  const fetchImpl = ctx.fetchImpl ?? fetch;
  const post = (path: string, body: unknown) =>
    fetchImpl(`${url}${path}`, {
      method: 'POST',
      headers: { 'content-type': 'application/json', accept: 'application/json' },
      body: JSON.stringify(body),
      signal: ctx.signal,
    });

  const started = await post('/api/v1/cli-logins', { name: hostname() });
  if (!started.ok) {
    throw new Error(`Could not start sign-in at ${url} (HTTP ${started.status}).`);
  }
  const login = (await started.json()) as StartedLogin;

  const s = ctx.style;
  ctx.stderr(`Your sign-in code is ${s.bold(login.code)}\n`);
  ctx.stderr(`Approve it at ${s.cyan(login.verification_uri_complete)}\n`);
  if (ctx.isTTY && !hasFlag(ctx.args, 'no-browser')) {
    await openBrowser(ctx, login.verification_uri_complete);
  }
  ctx.stderr(s.dim('Waiting for approval…\n'));

  const deadline = Date.parse(login.expires_at);
  while (Date.now() < deadline) {
    await sleep(login.interval * 1000, ctx.signal);
    const res = await post('/api/v1/cli-login-tokens', { secret: login.secret });
    if (res.status === 202) continue;
    if (res.status === 201) {
      return (await res.json()) as { token: string; team: Team };
    }
    if (res.status === 410) break;
    throw new Error(`Sign-in failed (HTTP ${res.status}).`);
  }
  throw new Error('This sign-in expired. Run `atom login` again.');
}

async function openBrowser(ctx: CommandContext, link: string): Promise<void> {
  const cmd =
    process.platform === 'darwin'
      ? ['open', link]
      : process.platform === 'win32'
        ? ['cmd', '/c', 'start', '', link]
        : ['xdg-open', link];
  try {
    if (ctx.spawnImpl) {
      await ctx.spawnImpl(cmd);
    } else {
      Bun.spawn(cmd, { stdio: ['ignore', 'ignore', 'ignore'] });
    }
  } catch {
    // No browser here; the printed link still works from another device.
  }
}

function sleep(ms: number, signal?: AbortSignal): Promise<void> {
  return new Promise((resolve, reject) => {
    if (signal?.aborted) return reject(signal.reason);
    const timer = setTimeout(resolve, ms);
    signal?.addEventListener(
      'abort',
      () => {
        clearTimeout(timer);
        reject(signal.reason);
      },
      { once: true },
    );
  });
}

export async function runUpdateCommand(ctx: CommandContext): Promise<number> {
  if (!CLI_BUILD) {
    throw new Error(
      'This atom runs from source, so it does not update itself. Pull the repository instead.',
    );
  }

  const tty = ctx.isTTY && !ctx.json;
  const result = await update({
    url: ctx.config.url,
    current: CLI_BUILD,
    execPath: process.execPath,
    fetchImpl: ctx.fetchImpl,
    ...(ctx.json ? {} : { onProgress: progressLine(ctx.stderr, tty) }),
  });

  if (ctx.json) {
    ctx.printJson(result);
  } else if (result.status === 'updated') {
    if (tty) ctx.stderr('\r\x1b[2K');
    ctx.stdout(
      `${ctx.style.green('✓')} Updated atom to build ${result.to} (${(result.downloaded / 1_000_000).toFixed(1)} MB downloaded)\n`,
    );
  } else {
    ctx.stdout(`atom is up to date (build ${result.build})\n`);
  }
  return 0;
}
