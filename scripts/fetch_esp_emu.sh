#!/usr/bin/env bash
set -euo pipefail

ESP_EMU_VERSION="${ESP_EMU_VERSION:-1.6.0}"
OUT_DIR="${1:-build/site/esp32}"
URL="https://github.com/espressif/esp-emulator/releases/download/v${ESP_EMU_VERSION}/esp-emu-${ESP_EMU_VERSION}-wasm.tar.gz"

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

echo "[esp-emu] Fetching v${ESP_EMU_VERSION} WASM bundle..."
curl -fsSL "$URL" -o "$TMP/esp-emu-wasm.tar.gz"
tar -xzf "$TMP/esp-emu-wasm.tar.gz" -C "$TMP"

SRC="$TMP/esp-emu-${ESP_EMU_VERSION}-wasm/www"
rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR"
cp -a "$SRC/." "$OUT_DIR/"

test -f "$OUT_DIR/index.html"
test -f "$OUT_DIR/pkg/esp_emu_bg.wasm"
echo "[esp-emu] Ready in $OUT_DIR ($(du -sh "$OUT_DIR" | cut -f1))"
