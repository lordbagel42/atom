import { createHash, timingSafeEqual } from "node:crypto";
import { createServer, type IncomingMessage, type ServerResponse } from "node:http";

/**
 * The Observe MCP server: agents such as b read Atom's traces, logs, error groups, devices and metrics here.
 * Observe itself is a private deployment that API clients can't reach, so this public one checks a bearer token
 * (OBSERVE_MCP_TOKEN) and calls Observe's API on the same host (OBSERVE_URL). It keeps agents to the limits the
 * contract with b sets: list pages of 200 rows by default, read-only SQL of at most 2,000 rows over at most 30 days,
 * and 20 seconds per query.
 */
const port = Number(process.env.PORT ?? 3004);
const observe = (process.env.OBSERVE_URL ?? "http://127.0.0.1:3001").replace(/\/$/, "");
const token = process.env.OBSERVE_MCP_TOKEN ?? "";

const VERSIONS = ["2025-11-25", "2025-06-18", "2025-03-26"];
const PAGE = 200;
const MAX_ROWS = 2000;
const MAX_SINCE_MS = 30 * 86_400_000;
const TIMEOUT_MS = 20_000;
const MAX_BODY = 1 << 20;

type Args = Record<string, unknown>;
type Json = Record<string, unknown>;

class ToolError extends Error {}

const UNITS: Record<string, number> = { m: 60_000, h: 3_600_000, d: 86_400_000 };

/** "15m", "6h", "7d" or milliseconds, never more than 30 days. Defaults to an hour. */
const sinceMs = (value: unknown): number => {
	if (value === undefined || value === null || value === "") return UNITS.h;
	const match = /^(\d+)\s*([mhd])$/.exec(String(value).trim());
	const ms = match ? Number(match[1]) * UNITS[match[2]] : Number(value);
	if (!Number.isFinite(ms) || ms <= 0) throw new ToolError(`since must look like 15m, 6h or 7d, not ${value}`);
	return Math.min(ms, MAX_SINCE_MS);
};

const page = (args: Args) => {
	const limit = Math.min(Math.max(Math.floor(Number(args.limit ?? PAGE)) || PAGE, 1), MAX_ROWS);
	const offset = Math.max(Math.floor(Number(args.offset ?? 0)) || 0, 0);
	return { limit, offset };
};

const paged = (items: unknown[], args: Args) => {
	const { limit, offset } = page(args);
	return { items: items.slice(offset, offset + limit), total: items.length, offset, limit };
};

/** Only one SELECT or WITH statement; Observe also runs it on a read-only connection. */
const readOnlySql = (query: unknown, limit: number) => {
	const q = String(query ?? "")
		.trim()
		.replace(/;\s*$/, "");
	if (!/^(select|with)\b/i.test(q)) throw new ToolError("Only a SELECT or WITH query can run here.");
	if (q.includes(";")) throw new ToolError("Run one statement at a time.");
	if (/\/\*|--/.test(q)) throw new ToolError("Leave comments out of the query.");
	return `SELECT * FROM (${q}\n) LIMIT ${limit + 1}`;
};

const call = async (method: "GET" | "POST", path: string, body?: unknown) => {
	const res = await fetch(observe + path, {
		method,
		headers: body === undefined ? {} : { "content-type": "application/json" },
		body: body === undefined ? undefined : JSON.stringify(body),
		signal: AbortSignal.timeout(TIMEOUT_MS),
	}).catch((e: unknown) => {
		throw new ToolError(
			e instanceof Error && e.name === "TimeoutError" ? "Observe took longer than 20 seconds." : `Observe: ${e}`,
		);
	});
	const value = (await res.json().catch(() => null)) as unknown;
	if (!res.ok) throw new ToolError((value as { error?: string } | null)?.error ?? `Observe answered ${res.status}`);
	return value;
};

const qs = (params: Record<string, unknown>) => {
	const p = new URLSearchParams();
	for (const [k, v] of Object.entries(params)) if (v !== undefined && v !== null && v !== "") p.set(k, String(v));
	const s = p.toString();
	return s ? `?${s}` : "";
};

const SEVERITY: Record<string, number> = { trace: 1, debug: 5, info: 9, warn: 13, error: 17, fatal: 21 };

const since = { type: "string", description: "How far back: 15m, 1h, 6h, 24h, 7d, up to 30d. Default 1h." };
const limit = { type: "integer", minimum: 1, maximum: MAX_ROWS, description: `Rows per page, default ${PAGE}.` };
const offset = { type: "integer", minimum: 0, description: "Rows to skip, for the next page." };

type Tool = {
	name: string;
	title: string;
	description: string;
	properties: Record<string, unknown>;
	required?: string[];
	write?: boolean;
	run: (args: Args) => Promise<unknown>;
};

const tools: Tool[] = [
	{
		name: "get_overview",
		title: "Overview",
		description:
			"Span and error counts over time, totals, and every operation with its count, errors and p50/p95/p99 latency.",
		properties: { since },
		run: (a) => call("GET", `/api/overview${qs({ since: sinceMs(a.since) })}`),
	},
	{
		name: "list_traces",
		title: "List traces",
		description:
			"Recent root spans, newest first, with each trace's span and error counts. q matches a trace ID, span name or attribute.",
		properties: {
			since,
			q: { type: "string" },
			errors_only: { type: "boolean" },
			min_ms: { type: "number", description: "Only traces at least this slow." },
			limit,
			offset,
		},
		run: async (a) =>
			paged(
				(await call(
					"GET",
					`/api/traces${qs({ since: sinceMs(a.since), q: a.q, errors: a.errors_only ? 1 : undefined, min: a.min_ms })}`,
				)) as unknown[],
				a,
			),
	},
	{
		name: "get_trace",
		title: "Get trace",
		description: "Every span of a trace, in start order with parents, and the log records written in it.",
		properties: { trace_id: { type: "string" } },
		required: ["trace_id"],
		run: async (a) => {
			const t = (await call("GET", `/api/traces/${encodeURIComponent(String(a.trace_id))}`)) as {
				spans: unknown[];
				logs: unknown[];
			};
			return {
				spans: t.spans.slice(0, 500),
				logs: t.logs.slice(0, 300),
				truncated: t.spans.length > 500 || t.logs.length > 300,
			};
		},
	},
	{
		name: "search_logs",
		title: "Search logs",
		description:
			"Log records from Atom's server and every device, newest first. q matches the body, attributes or a trace ID. Pass before (ms since the epoch, the last record's time) to read further back.",
		properties: {
			since,
			q: { type: "string" },
			min_severity: { type: "string", enum: Object.keys(SEVERITY) },
			before: { type: "number" },
			limit,
			offset,
		},
		run: async (a) =>
			paged(
				(await call(
					"GET",
					`/api/logs${qs({ since: sinceMs(a.since), q: a.q, severity: SEVERITY[String(a.min_severity)], before: a.before })}`,
				)) as unknown[],
				a,
			),
	},
	{
		name: "get_operation",
		title: "Get operation",
		description: "One operation (span name): latency percentiles, a histogram, its rate over time, and slow or failed examples.",
		properties: { name: { type: "string" }, since },
		required: ["name"],
		run: (a) => call("GET", `/api/operations/${encodeURIComponent(String(a.name))}${qs({ since: sinceMs(a.since) })}`),
	},
	{
		name: "list_error_groups",
		title: "List error groups",
		description:
			"Errors grouped by fingerprint, most recent first: every failed span and every log at ERROR or worse.",
		properties: { status: { type: "string", enum: ["open", "fixed", "ignored", "all"] }, limit, offset },
		run: async (a) => paged((await call("GET", `/api/errors${qs({ status: a.status ?? "open" })}`)) as unknown[], a),
	},
	{
		name: "get_error_group",
		title: "Get error group",
		description: "One error group with its latest 20 occurrences, each with its trace ID, attributes and stack trace.",
		properties: { fingerprint: { type: "string" } },
		required: ["fingerprint"],
		run: async (a) => {
			const group = await call("GET", `/api/errors/${encodeURIComponent(String(a.fingerprint))}`);
			if (!group) throw new ToolError(`No error group ${a.fingerprint}.`);
			return group;
		},
	},
	{
		name: "update_error_group",
		title: "Update error group",
		description:
			"Mark an error group fixed (it is reported again if it fails after now), ignore it, or reopen it, with a note saying why.",
		properties: {
			fingerprint: { type: "string" },
			action: { type: "string", enum: ["fixed", "ignore", "reopen"] },
			note: { type: "string" },
		},
		required: ["fingerprint", "action"],
		write: true,
		run: (a) => {
			if (!["fixed", "ignore", "reopen"].includes(String(a.action)))
				throw new ToolError("action is fixed, ignore or reopen.");
			return call("POST", `/api/errors/${encodeURIComponent(String(a.fingerprint))}/${encodeURIComponent(String(a.action))}`, {
				note: a.note ?? "",
			});
		},
	},
	{
		name: "list_devices",
		title: "List devices",
		description: "Devices that sent telemetry, latest first, with span, failure and error-log counts and their sys gauges.",
		properties: { since, limit, offset },
		run: async (a) => paged((await call("GET", `/api/devices${qs({ since: sinceMs(a.since) })}`)) as unknown[], a),
	},
	{
		name: "get_device",
		title: "Get device",
		description: "One device's telemetry by UID: its gauges over time, recent spans and logs.",
		properties: { uid: { type: "string" }, since },
		required: ["uid"],
		run: (a) => call("GET", `/api/devices/${encodeURIComponent(String(a.uid))}${qs({ since: sinceMs(a.since) })}`),
	},
	{
		name: "list_metrics",
		title: "List metrics",
		description: "Every metric name with its unit and kind, such as sys.heap_free or bno055.heading.",
		properties: { limit, offset },
		run: async (a) => paged((await call("GET", "/api/metrics")) as unknown[], a),
	},
	{
		name: "get_metric",
		title: "Get metric",
		description: "One metric's series over time, one per service and attribute set.",
		properties: { name: { type: "string" }, since },
		required: ["name"],
		run: (a) => call("GET", `/api/metrics/${encodeURIComponent(String(a.name))}${qs({ since: sinceMs(a.since) })}`),
	},
	{
		name: "query_sql",
		title: "Query SQL",
		description:
			"One read-only SELECT or WITH over Observe's SQLite: spans, logs, series, points, metrics, errors, occurrences. Times are ms since the epoch; :since and :now are bound to the window's start and now. Attributes are JSON, read with attributes->>'$.\"device.uid\"'.",
		properties: { query: { type: "string" }, since, limit },
		required: ["query"],
		run: async (a) => {
			const { limit: rows } = page(a);
			const result = (await call("POST", `/api/sql${qs({ since: sinceMs(a.since) })}`, {
				query: readOnlySql(a.query, rows),
			})) as { columns: string[]; rows: unknown[]; truncated: boolean };
			return {
				columns: result.columns,
				rows: result.rows.slice(0, rows),
				truncated: result.truncated || result.rows.length > rows,
			};
		},
	},
];

const listed = tools.map((t) => ({
	name: t.name,
	title: t.title,
	description: t.description,
	inputSchema: { type: "object", properties: t.properties, required: t.required ?? [], additionalProperties: false },
	annotations: { title: t.title, readOnlyHint: !t.write, destructiveHint: false, idempotentHint: true, openWorldHint: false },
}));

const result = (value: unknown, isError = false) => {
	const structured = value !== null && typeof value === "object" && !Array.isArray(value) ? value : { value };
	return {
		content: [{ type: "text", text: isError ? String(value) : JSON.stringify(value) }],
		...(isError ? { isError: true } : { structuredContent: structured }),
	};
};

const rpc = async (msg: Json): Promise<unknown> => {
	const params = (msg.params ?? {}) as Json;
	switch (msg.method) {
		case "initialize": {
			const asked = String(params.protocolVersion ?? "");
			return {
				protocolVersion: VERSIONS.includes(asked) ? asked : VERSIONS[0],
				capabilities: { tools: { listChanged: false } },
				serverInfo: { name: "atom-observe", title: "Atom Observe", version: "1.0.0" },
				instructions:
					"Atom's telemetry: traces, logs, error groups, devices and metrics from the Atom server and every device. Start with get_overview or list_error_groups.",
			};
		}
		case "ping":
			return {};
		case "tools/list":
			return { tools: listed };
		case "tools/call": {
			const tool = tools.find((t) => t.name === params.name);
			if (!tool) throw Object.assign(new Error(`Unknown tool ${params.name}`), { code: -32602 });
			const args = (params.arguments ?? {}) as Args;
			for (const name of tool.required ?? [])
				if (args[name] === undefined || args[name] === "") return result(`${name} is required.`, true);
			try {
				return result(await tool.run(args));
			} catch (e) {
				if (e instanceof ToolError) return result(e.message, true);
				throw e;
			}
		}
		default:
			throw Object.assign(new Error(`Method not found: ${msg.method}`), { code: -32601 });
	}
};

const digest = (s: string) => createHash("sha256").update(s).digest();
const authorized = (req: IncomingMessage) => {
	const given = /^Bearer\s+(.+)$/i.exec(req.headers.authorization ?? "")?.[1] ?? "";
	return token !== "" && timingSafeEqual(digest(given), digest(token));
};

const send = (res: ServerResponse, status: number, value?: unknown, headers: Record<string, string> = {}) => {
	res.writeHead(status, { "content-type": "application/json", "cache-control": "no-store", ...headers });
	res.end(value === undefined ? undefined : JSON.stringify(value));
};

const readBody = async (req: IncomingMessage) => {
	const chunks: Buffer[] = [];
	let size = 0;
	for await (const chunk of req) {
		size += (chunk as Buffer).length;
		if (size > MAX_BODY) throw new Error("too large");
		chunks.push(chunk as Buffer);
	}
	return Buffer.concat(chunks).toString("utf8");
};

const handle = async (req: IncomingMessage, res: ServerResponse) => {
	const path = new URL(req.url ?? "/", "http://localhost").pathname;
	if (path === "/healthz") return send(res, 200, { ok: true });
	if (path !== "/mcp") return send(res, 404, { error: "POST JSON-RPC to /mcp" });
	if (!authorized(req))
		return send(res, 401, { error: "Send Authorization: Bearer <OBSERVE_MCP_TOKEN>." }, {
			"www-authenticate": 'Bearer realm="atom-observe"',
		});
	if (req.method !== "POST") return send(res, 405, { error: "POST JSON-RPC to /mcp" }, { allow: "POST" });

	let msg: Json;
	try {
		msg = JSON.parse(await readBody(req)) as Json;
	} catch {
		return send(res, 400, { jsonrpc: "2.0", id: null, error: { code: -32700, message: "Parse error" } });
	}
	if (msg === null || typeof msg !== "object" || Array.isArray(msg) || msg.jsonrpc !== "2.0")
		return send(res, 400, { jsonrpc: "2.0", id: null, error: { code: -32600, message: "Invalid request" } });
	if (msg.id === undefined) return send(res, 202);

	try {
		send(res, 200, { jsonrpc: "2.0", id: msg.id, result: await rpc(msg) });
	} catch (e) {
		const code = (e as { code?: number }).code ?? -32603;
		if (code === -32603) console.error(`${msg.method} failed:`, e);
		send(res, 200, { jsonrpc: "2.0", id: msg.id, error: { code, message: e instanceof Error ? e.message : String(e) } });
	}
};

createServer((req, res) =>
	handle(req, res).catch((e: unknown) => {
		console.error(`${req.method} ${req.url} failed:`, e);
		if (!res.headersSent) send(res, 500, { error: "internal error" });
	}),
).listen(port, "0.0.0.0", () => console.log(`observe MCP listening on :${port}, reading ${observe}`));
