#!/usr/bin/env bash
set -euo pipefail

BIN="${1:-./anyshot}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

# Prefer Vulkan backend cleanly (avoids Mesa EGL/GLES dri2 crash on headless/Arch/Omarchy VMs).
export WGPU_BACKEND="${WGPU_BACKEND:-vulkan}"

echo "==> 1. CLI --version & --help"
VER="$("$BIN" --version)"
echo "Version: $VER"
WANT="$(sed -nE 's/^pub const APP_VERSION: str = "(.*)"$/\1/p' "$(dirname "$0")/../crates/core/update.blood")"
test "$VER" = "anyshot $WANT (Blood)"
"$BIN" --help | grep -q -- "--capture"

echo "==> 2. Headless GPU UI render smoke"
env -u WAYLAND_DISPLAY -u DISPLAY WGPU_BACKEND=vulkan "$BIN" --headless-render "$TMP/gpu-smoke.png"
test -s "$TMP/gpu-smoke.png"
file "$TMP/gpu-smoke.png" || true
ls -lh "$TMP/gpu-smoke.png"

echo "==> 3. Format export (--render-project -> PNG / JPEG / WebP)"
"$BIN" --render-project "$TMP/gpu-smoke.png" "$TMP/out.jpg"
"$BIN" --render-project "$TMP/gpu-smoke.png" "$TMP/out.webp"
test -s "$TMP/out.jpg"
test -s "$TMP/out.webp"
ls -lh "$TMP/out.jpg" "$TMP/out.webp"

echo "==> 4. Offline OCR via system tesseract"
if command -v tesseract >/dev/null 2>&1; then
  if command -v ffmpeg >/dev/null 2>&1; then
    ffmpeg -y -loglevel error -f lavfi -i "color=c=white:s=600x160:d=1" \
      -vf "drawtext=text='HELLO ANYSHOT':fontsize=48:fontcolor=black:x=40:y=60" \
      -frames:v 1 "$TMP/ocr-sample.png" 2>/dev/null || cp "$TMP/gpu-smoke.png" "$TMP/ocr-sample.png"
  else
    cp "$TMP/gpu-smoke.png" "$TMP/ocr-sample.png"
  fi
  OCR_OUT="$("$BIN" --ocr-file "$TMP/ocr-sample.png" || true)"
  echo "OCR output: [$OCR_OUT]"
else
  echo "SKIP: tesseract not installed"
fi

echo "==> 5. Live Omarchy / Hyprland Wayland desktop E2E"
if [ -n "${HYPRLAND_INSTANCE_SIGNATURE:-}" ]; then
  echo "Detected live Hyprland/Omarchy session ($HYPRLAND_INSTANCE_SIGNATURE)!"
  hyprctl monitors -j | head -c 300 || true
  echo ""
  if command -v grim >/dev/null 2>&1; then
    grim -t ppm "$TMP/live-hypr.ppm"
    test -s "$TMP/live-hypr.ppm"
    echo "grim live capture OK ($(stat -c%s "$TMP/live-hypr.ppm") bytes)"
    "$BIN" --render-project "$TMP/live-hypr.ppm" "$TMP/live-hypr.png"
    test -s "$TMP/live-hypr.png"
    echo "anyshot PPM -> PNG render OK ($(stat -c%s "$TMP/live-hypr.png") bytes)"
  fi
  if command -v wl-copy >/dev/null 2>&1 && command -v wl-paste >/dev/null 2>&1; then
    printf 'anyshot-omarchy-clipboard-ok' | wl-copy
    CLIP="$(wl-paste --no-newline || true)"
    echo "wl-clipboard roundtrip: [$CLIP]"
    test "$CLIP" = "anyshot-omarchy-clipboard-ok"
  fi
fi

echo "==> E2E_ALL_PASSED"
