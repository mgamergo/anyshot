<div align="center">

<img src="resources/icon-256.png" width="96" height="96" alt="anyshot logo">

# anyshot

**Capture, annotate, OCR, and record your screen on Linux (including Omarchy/Hyprland) and Windows — rewritten natively in [Blood](https://github.com/anomalyco/blood).**

</div>

> **Credit:** Original feature inspiration comes from [macshot](https://github.com/sw33tLie/macshot) by sw33tLie.
> anyshot is an independent MIT-licensed implementation ported to native Blood for instant startup, minimal idle RAM, and a compact installer footprint.

## Why Native Blood?

- **Zero Chromium / Electron overhead:** Compiles to a native machine-code binary with Blood's GPU-accelerated `pkg/ui` (Vulkan via `wgpu-native` on Linux; Direct3D 12 + DirectWrite with zero external DLLs on Windows).
- **Tiny installer footprint (Option 1 architecture):**
  - Pure-Blood image pipeline (`pkg/image` for PNG / JPEG / WebP, built-in animated **GIF89a** quantizer & LZW encoder, scroll-capture stitcher, Beautify gradient/shadow compositor, and AWS SigV4 S3 + HTTP uploaders).
  - Native OS / system backends for heavy codecs & OCR: a small bundled `ffmpeg` and the system's `tesseract` on Linux, Windows Media Foundation + WinRT `Windows.Media.Ocr` on Windows.
- **Wayland / Hyprland / Omarchy first-class support:** Silent `grim -t ppm` capture, `hyprctl monitors -j` multi-monitor awareness, `zwlr_layer_shell_v1` overlays, `wl-clipboard`, and sub-2ms Unix-socket single-instance CLI triggers (`anyshot --capture`).

## Workspace Layout

| Crate | Purpose |
|---|---|
| `crates/core` | Geometry, sRGB/RGBA8 color math, settings schema, filename templates, CLI parser, `.anyshot` container, recording presets, update checks |
| `crates/engine` | Annotation model (all 15 tools), undo/redo `DocStore`, JSON codec, RGBA8 compositor (censor privacy, spotlight, magnify, arrows, measure, Beautify, color adjustments), scroll `Stitcher`, pure-Blood animated `GifWriter` |
| `crates/storage` | XDG / Windows profile paths, atomic file I/O, settings & history stores (PNG + WebP thumbnails + editable `.anyshot`), pure-Blood SHA-256 / HMAC-SHA256 / AWS SigV4, HTTP & S3 uploaders |
| `crates/platform` | Desktop session detection (Hyprland/Omarchy, Sway, Niri, GNOME, Plasma, X11, Windows), PPM/BGRA decoders, thin C23 FFI shims (`XCB`, `D-Bus`, Unix-socket IPC, Win32 `BitBlt`), clipboard, OCR, MP4 & GIF recording |
| `crates/app` | Multi-window native `pkg/ui` + `pkg/ui/app` desktop UI (Editor, Capture Overlay, Floating Preview, History, Settings, OCR, Recording HUD, Pin) + headless CLI utilities |

## Building & Testing

Requires Blood 0.0.25 (pinned in `workspace.blood`) and Clang 19 or newer. On Ubuntu 22.04 or newer, `sudo packaging/linux/setup.sh` installs everything.

```sh
blood pkg fetch
blood check
blood test
blood build anyshot.main -o ./anyshot
./tests/e2e-linux.sh ./anyshot
```

### Packaging

- **`.deb` and AppImage:** `packaging/linux/setup.sh`, then `packaging/linux/package.sh VERSION`, both as root in an `ubuntu:22.04` container. Files built there also run on newer systems.
- **Arch / Omarchy:** `packaging/linux/PKGBUILD`
- **Windows:** `packaging/windows/setup.ps1`, then `packaging/windows/build-windows.ps1`

### Releasing

Raise `APP_VERSION` in `crates/core/update.blood`, write what's new at the top of `.github/release-notes.md` (the first list is what the app shows before an update), merge to `main`, then run the **Release** workflow. It also writes `latest.yml` and `latest-linux.yml`, where version 0.5.0 and older look for updates.

The Electron version (0.5.0 and older) lives on the [`electron`](https://github.com/mgamergo/anyshot/tree/electron) branch.

## CLI

```sh
anyshot --capture                  # Interactive capture overlay
anyshot --capture-screen           # Full-screen capture
anyshot --capture-ocr              # Capture + offline OCR
anyshot --history                  # Open capture history
anyshot --settings                 # Open settings
anyshot --check-updates            # Look for a new version
anyshot --render-project IN OUT    # Render .anyshot project to PNG/JPEG/WebP
anyshot --ocr-file IN              # Run offline OCR on an image file
anyshot --headless-render OUT.png  # Headless GPU render smoke test
```

## Licence

[MIT](LICENSE)
