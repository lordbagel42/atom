# Laravel for Go Application

This is a full-stack Laravel for Go application with an Inertia + Svelte 5 + TypeScript + Tailwind frontend.

## Project Layout

- `bootstrap/app.go` — Application options (`bootstrap.Options()`), routes, middleware, database drivers, migrations, seeders, commands, schedule, listeners, jobs, and services.
- `routes/` — Route definitions (`web.go`, `api.go`, `channels.go`).
- `handlers/` — Request handler packages organized by resource.
- `models/` — Database models (and `CurrentUser`).
- `services/` — Application services built in `services.New` and accessed via `services.From(ctx)`.
- `commands/` — Console commands and scheduled tasks.
- `jobs/` — Queued jobs.
- `events/` & `listeners/` — Application events and listeners.
- `database/` — Migrations, seeders, and factories.
- `resources/js/pages/` — Inertia Svelte page components.
- `tests/feature/` — Feature and direct component tests using `tests.New(t)`.
- `telemetry/` — Exports server log lines and device telemetry (spans, logs, sensor channels) as OTLP next to Laravel's own traces. `actions/telemetry.go` also stores device telemetry in the app database for the device page's Telemetry tab (logs and spans 7 days, readings 24 hours).
- `uipreview/` — Device screen previews: the firmware's screen renderer as WebAssembly (`atom-ui.wasm`), the element catalog, and the agent design guide. Rebuild the wasm with `firmware/sdk/tools/build_preview.sh` after changing `firmware/sdk/src/AtomUI*.cpp`, and regenerate fonts and icons with `uv run firmware/sdk/tools/gen_ui_assets.py`. `docs/ui.md` describes the screen system.
- `observe/` — The trace viewer and its OpenTelemetry collector, deployed to raygen's homelab. Read `observe/AGENTS.md` to query production traces, logs, errors, and devices.

## Tenancy and Auth

- Every device, token, event, firmware release, and OTA deployment belongs to a team (`team_id`). Query them through `middleware.Scoped[T](ctx)`, never `model.Query[T]` directly, so one team cannot read another's rows.
- `middleware.CallerFrom(ctx)` is who is acting: a signed-in user in their current team, or a bearer token for its team. Set `TeamID` from `caller.Team.ID` when creating rows.
- `/api/v1` accepts a bearer token or the browser's session cookie (`middleware.Authenticate`). Gate each route with `middleware.Require{Ability}`: `Provision` (provisioning keys, which reach only `POST /provisions`), `Connect` (device tokens), `Operate` (members and fleet tokens), `Manage` (owners, admins, and admin tokens).
- A fleet token with a `fleet_id` sets `caller.Fleet`, and `middleware.Scoped[T]` then also filters fleet-owned rows (devices, releases, rollouts, events, and device-child rows) to that fleet. Code that lists or writes fleet-owned rows any other way, such as `actions.LoadFleets` or a fleet named in a request body, must check `caller.Fleet` itself (`caller.InFleet`).
- A device token only works while its device is approved; devices that provision themselves start quarantined (`middleware.TokenCaller` refuses them).
- The event hub, WebSocket, and SSE streams are team-scoped; publish and subscribe with the caller's team and fleet (`Hub.Register(teamID, caller.Fleet, …)`), and set `Fleet` on the events you broadcast.
- Rollout waves have no `team_id`; load them through a rollout found with `middleware.Scoped[models.Rollout]`. The `evaluate-rollouts` tick in `bootstrap/app.go` moves running rollouts forward every 15 seconds, which relies on Atom running one server process.
- Tests need at least two teams for anything tenant-scoped; see `tests/feature/tenancy_test.go` and `helpers_test.go`.

## Commands

- Run tests: `go test ./...` (filter by name, e.g. `go test ./tests/feature -run Posts`)
- Run app commands: `laravel <command>` (e.g. `laravel route:list`, `laravel list`, `laravel migrate`), or `go run . <command>` if the `laravel` CLI is not installed
- Vet Go: `go vet ./...`
- Format Go: `gofmt -w .`
- Typecheck frontend: `bun run types:check`
- Lint/format frontend: `bun run check` / `bun run check:fix`
- Build frontend assets: `bun run build` (or `bun run build:ssr` for SSR)

## Production

- Production runs on raygen's Hack Club Nest container `bagel` (Amp runner `nest-bagel`), served at https://atom.raygen.dev through the Cloudflare Tunnel `atom`. Every push to `main` builds `ghcr.io/lordbagel42/atom:main` (`.github/workflows/deploy.yml`), whose `deploy` job then calls the host's hook (https://atom-deploy.raygen.dev/hooks/deploy) and polls `/hooks/status` until that revision answers `/up`, so a failed deploy fails CI. The host rolls a failed image back to the previous one and keeps it as the stopped container `atom-failed`. Agents may deploy without asking for approval.
- Never deploy code that is not on GitHub. Deploy by pushing to `main`, not by building on the host; production must always match a commit on `origin/main`.
- On the host, the container is `atom`, its data is `/var/lib/atom` (mounted at `/data`), its environment is `/etc/atom/atom.env`, and `journalctl -u atom-update` lists the revisions it started. The tunnel only trusts Let's Encrypt certificates on the zone's side because the Argon firmware trusts ISRG Root X2 alone; keep the `raygen.dev` Universal SSL authority on Let's Encrypt.
- After deploying, check that pages load their built `/build/assets/...` scripts, not a Vite dev server URL, since `/up` passes either way.
- Change production data through the app (API, MCP, or a `laravel` command) rather than raw SQL. If you must open `/data/database.sqlite` yourself, add `_pragma=foreign_keys(1)` to the DSN and run `pragma foreign_key_check` before committing: SQLite leaves foreign keys off by default, and a delete without them once left `device_variables` rows for a deleted device that failed every later migration and crash-looped the server.

## Conventions

- Check the installed framework docs first. Never guess Laravel for Go APIs from Laravel PHP or other Go frameworks—use the `writing-laravel-go-apps` skill to locate and read the exact Markdown docs for the installed `go.laravel.com` version.
- Check sibling files before adding new code and match the application's existing patterns. Be disciplined about creating new folders—organize cleanly by domain, keep a model's authorization policy alongside the model (or in `policies/` if the project uses one), and group small sets of events or listeners together rather than splitting every type into its own file.
- Keep handlers lean and resource-oriented, using standard CRUD actions (`Index`, `Show`, `Create`, `Store`, `Edit`, `Update`, `Destroy`). When an operation doesn't fit those verbs, create a focused sub-resource handler package rather than adding custom verb functions to an existing resource.
- Write expressive, direct, idiomatic Go. Favor clear domain names, short cohesive functions, and shallow structure over layers of indirection (no speculative repositories or abstract wrappers). Use comments sparingly—only for a non-obvious *why*, never to narrate what the code does.
- Keep tests straightforward and focused on app behavior. Write HTTP feature tests (`client.Get`, `client.Post`, etc.) with subsystem fakes (`queuetest.New`, `mailtest.New`, etc.), and test jobs, listeners, and scheduled logic directly in their own test files. Verify changes with real tests rather than throwaway scripts, and do not test framework behavior itself.

## Console UI

The console is Svelte 5 on Inertia, built from `@ui-sdk/svelte` components and themed in `resources/css/app.css`.

- Before using ui-sdk, read `node_modules/@ui-sdk/svelte/docs/llms.txt` and the page of each component you use under `docs/components/`. The skill that ships in `node_modules/@ui-sdk/core/skills/ui-sdk/` covers building a component ui-sdk lacks.
- Use a ui-sdk component for every control: buttons, inputs, selects, menus, dialogs, tabs, toasts. Pass `class` to them as a string; a class array reaches them unjoined.
- Colors, type sizes and radii come from the `@theme` tokens in `app.css` (`bg-canvas`, `text-fg-muted`, `border-line`, `text-signal`). Do not use Tailwind palette colors such as `zinc` or `cyan`.
- Green (`signal`) means live or online and nothing else. Primary actions are the white `data-variant="solid"` button; `destructive` is for deletes.
- Geist Mono is for IDs, versions, hashes, payloads and timestamps. Labels and headings are Geist Sans in sentence case.
- Pages render inside `layouts/AppShell.svelte`; sign-in and other signed-out pages use `layouts/AuthLayout.svelte`. Tables use the `data-table` class, bordered groups use `panel`.

## Skills

Load the relevant skill under `.agents/skills/` when working on these areas:

- `writing-laravel-go-apps` — Locating version-matched framework docs, application structure, resource handlers, action functions, and Go style.
- `database-and-models` — Models, queries, relationships, forward-only migrations, schema builder, and factories.
- `validation-and-input` — Typed request bodies (`r.Validate`), query structs (`r.Query`), `validation.For` rules, and custom rules.
- `auth-and-authorization` — Session/request authentication, `models.CurrentUser`, `auth.Ability` policies, and permission checks.
- `queues-and-workflows` — Queued jobs, durable workflows, events, listeners, and scheduled tasks.
- `testing-laravel-go-apps` — Writing feature tests, database/factory/seeder setup, faking subsystems, and testing jobs and scheduled code directly.
- `inertia-frontend` — Building Inertia v3 + React + TypeScript pages, forms, shared props, and Vite Plus assets.
- `upgrading-laravel-go` — Upgrading `go.laravel.com` to the latest release and applying applicable changes from the bundled `docs/upgrade.md`.
