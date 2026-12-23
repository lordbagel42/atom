# The images compose.yaml runs: one stage per service.
FROM node:26.15.1-slim AS build
WORKDIR /app
RUN npm install --global pnpm@10.24.0
COPY package.json pnpm-lock.yaml ./
RUN pnpm install --frozen-lockfile
COPY . .
RUN pnpm build

FROM otel/opentelemetry-collector-contrib:0.166.0 AS collector
COPY collector/config.yaml /etc/otelcol-contrib/config.yaml

FROM node:26.15.1-slim AS mcp
WORKDIR /app
COPY gateway/server.ts ./
USER node
CMD ["node", "server.ts"]

FROM node:26.15.1-slim AS observe
WORKDIR /app
COPY --from=build /app/dist ./dist
COPY package.json q.ts AGENTS.md ./
COPY server ./server
RUN install -d -o node -g node /data
USER node
CMD ["node", "server/main.ts"]
