# `@atom/cli` (`atom`)

Ergonomic, zero-bloat terminal CLI for **Atom**, built with Bun and `@atom/sdk`.

Manage devices, variables, remote functions, live pub/sub event streams, firmware releases, OTA deployments (with live progress bars), USB serial provisioning, and simulated test devices — all from your terminal, with crisp ANSI tables and `--json` output on every command.

## Installation

```bash
curl -fsSL https://atom.raygen.dev/cli/install.sh | sh
atom login
```

The installer puts `atom` in `~/.local/bin` (`ATOM_INSTALL_DIR` changes that). While a command runs, an installed `atom` checks the HTTPS server it is configured for (config file or `ATOM_URL`, not a one-off `--url`), at most once a minute, and replaces itself with the server's build when they differ. It downloads only the parts of the binary that changed, usually well under 1 MB, says so when it updates, and the next command runs the new build. Set `ATOM_NO_UPDATE=1` to skip the check, or run `atom update` to update without running anything else.

## Development

```bash
cd packages/cli
bun install

# Run directly in dev mode
bun run dev -- --help

# Compile a standalone single-file binary for macOS / Linux
bun run build:bin
./dist/atom --help

# Build the binaries and manifest the server hosts under /cli (the Dockerfile runs this)
bun run build:release
```

## Configuration

Config is stored at `~/.config/atom/config.json` (or `$XDG_CONFIG_HOME/atom/config.json`, overridable via `ATOM_CONFIG`).

Precedence (highest to lowest):
1. CLI flags: `--url`, `--token`
2. Environment variables: `ATOM_URL` / `ATOM_TOKEN`
3. Config file: `~/.config/atom/config.json`

```bash
# Prints a code and opens the browser, where you approve it while signed in to Atom.
# The CLI gets a token for your current team that reaches as far as your role does.
atom login
atom login --url http://localhost:8080 --no-browser

# Or save a token from Team settings → API tokens
atom login --token <your-token>

# Or configure directly
atom config set --url http://localhost:8080 --token <your-token>
atom config show
atom config path
```

## Command Reference

### Status & Tokens
```bash
atom status
atom status --json

atom tokens list
atom tokens create ci-deployer --scope fleet
atom tokens delete 5
```

### Devices, Variables & Remote Functions
Devices can be referenced by **numeric ID**, **UID**, or **exact name**:

```bash
atom devices list [--fleet greenhouse] [--platform esp32-cyd]
atom devices get greenhouse-01
atom devices create cyd-desk --fleet lab --platform esp32-cyd
atom devices update cyd-desk --fleet prod
atom devices delete cyd-desk

atom vars get cyd-desk
atom vars get cyd-desk temp        # live read; falls back to the stored value
atom get cyd-desk temp             # same as above
atom vars set cyd-desk target_temp 22.5

atom call cyd-desk rgb "255,0,128" --timeout 5000
```

### Device Control & Vitals
```bash
atom signal cyd-desk               # start the identify blink
atom signal cyd-desk off
atom reset cyd-desk                # plain reset
atom reset cyd-desk --safe-mode
atom reset cyd-desk --factory
atom command cyd-desk setup        # reset | safe_mode | factory_reset | setup | vitals

atom vitals cyd-desk --limit 10    # stored vitals, newest first
atom vitals cyd-desk --refresh     # ask the device for fresh vitals first
```

### Ledgers
Instance scopes are a device UID, a fleet name, or `team`.

```bash
atom ledger list
atom ledger create config --scope fleet --direction cloud_to_device --description "Desk settings"
atom ledger get config             # definition and every instance
atom ledger get config lab         # one instance's data
atom ledger set config lab interval=30 mode=eco --merge
atom ledger set config lab '{"interval":30}'
atom ledger delete config lab      # one instance
atom ledger delete config          # the whole ledger
```

### Event Bus (Pub / Sub)
```bash
atom pub cyd/rgb '{"r":0,"g":255,"b":128}' --fleet lab
atom pub cyd/state '{"on":true}' --content-type application/json --ttl 300
atom sub cyd/ --fleet lab          # WebSocket stream
atom sub temp/ --sse               # Fetch-based SSE stream
atom sub atom/status               # cloud system events (online/offline)
```

The cloud's own system events use the `atom/` prefix instead of Particle's `spark/`: subscribe to `atom/status`, not `spark/status`. Atom never publishes `spark/*` events. See [docs/protocol.md](../../docs/protocol.md#events) for the full list of names.

### Firmware Releases & OTA Updates
```bash
# Upload a compiled firmware binary
atom ota upload firmware.bin --version 1.2.0 --platform esp32-cyd --fleet lab --notes "TFT RGB"

# List or delete releases
atom ota releases
atom ota releases delete 7

# Check deployment history
atom ota status
atom ota status --device cyd-desk

# Flash a single device and watch live WS progress bar
atom ota flash cyd-desk 7 --watch

# Roll out to an entire fleet
atom ota rollout lab 7 --online-only --watch

# Fleets work like Particle products: release firmware once and every device stays on it
atom fleet create lab --platform esp32
atom fleet release lab 1.2.0
atom fleet lock cyd-desk 1.1.0          # keep one device on another release
atom fleet unlock cyd-desk

# Let devices provision themselves into a fleet, then approve them out of quarantine
atom tokens create lab-units --scope provision --fleet lab
atom fleet get lab
atom fleet approve esp32-3c71bf
atom tokens create lab-ci --scope fleet --fleet lab   # a token that reaches only this fleet

# Install even on devices that have updates disabled (otherwise they report "deferred")
atom ota flash cyd-desk 7 --force

# One-command PlatformIO build -> upload -> flash -> watch
atom ota build-and-flash cyd-desk \
  --project firmware/examples/esp32-cyd \
  --version 1.2.1 \
  --platform esp32-cyd \
  --fleet lab
```

### USB Serial & Simulated Devices
```bash
# Discover connected USB serial ports
atom serial list

# Set up a board running Atom over USB: picks the port (or asks which, when
# there are several), scans for Wi-Fi, asks for a name and fleet, then claims
# the board for your team and waits for it to come online.
atom serial provision

# The same without questions, for scripts
atom serial provision --port /dev/cu.usbserial-0001 --ssid MyWiFi --pass MySecret --name desk --fleet lab

# Write a device token you already have instead of claiming the board
atom serial provision --port /dev/cu.usbserial-0001 --ssid MyWiFi --pass MySecret --token <device-token>

# Open serial monitor (uses PlatformIO or screen)
atom serial monitor --port /dev/cu.usbserial-0001 --baud 115200

# Simulate a device for testing apps without hardware (no OTA or provisioning).
# It answers live variable reads, prints signal/command frames, and replies to the vitals command.
atom virtual-device \
  --token <device-token> \
  --var temp=21.5 --var mode=auto \
  --fn ping=pong --fn echo='$arg'
```

## Global Flags

| Flag | Description |
| --- | --- |
| `--url <url>`, `-u` | Override server URL (`ATOM_URL`) |
| `--token <tok>`, `-t` | Override API token (`ATOM_TOKEN`) |
| `--json`, `-j` | Output machine-readable JSON |
| `--no-color` | Disable ANSI colors |
| `--help`, `-h` | Show usage help |
| `--version`, `-v` | Show CLI version |
