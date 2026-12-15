#!/usr/bin/env bash
# Builds the images the console's Add device page installs over USB, with the
# default sketch, into public/firmware. Run from a Zephyr workspace's
# environment (west on PATH, ZEPHYR_BASE set).
set -euo pipefail

app="$(cd "$(dirname "$0")/.." && pwd)"
out="$app/../../public/firmware"
mkdir -p "$out"

for board in argon xenon; do
	west build -b "particle_$board" -d "$app/build/onboarding-$board" "$app" -p always
	cp "$app/build/onboarding-$board/zephyr/atom-particle_$board.bin" "$out/atom-$board.bin"
done
sha256sum "$out"/atom-*.bin
