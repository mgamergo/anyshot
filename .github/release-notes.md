- anyshot is now a native app written in Blood instead of an Electron app
- Much smaller: the Windows installer is about 2 MB instead of 141 MB
- Your settings, history and start at login carry over
- If you upload captures, enter your upload password or key again once
- Recordings on Windows have no sound yet

## Updating

Version 0.5.0 finds this release by itself: choose **Update** in its window. You can also install a file below over it. Before the first start changes anything, your old settings and history list are kept beside the new ones, as `settings.json.electron` and `index.json.electron`.

## Downloads

| File | For |
|---|---|
| `anyshot-Setup-{{version}}-x64.exe` | Windows 10 and 11. Windows 11 on ARM runs this file too |
| `anyshot_{{version}}_amd64.deb` | Debian 12, Ubuntu 22.04 and newer (x64): `sudo apt install ./anyshot_{{version}}_amd64.deb` |
| `anyshot-{{version}}-x86_64.AppImage` | Other x64 Linux distributions of the same age: `chmod +x` the file and run it |

The Windows installer is not code-signed yet, so SmartScreen may warn the first time: choose **More info** and then **Run anyway**.

## Good to know

- Linux needs a Vulkan graphics driver. Most desktops already have one.
- Reading text from a capture on Linux uses `tesseract`, which the `.deb` recommends.
- On X11 and KDE with a high-resolution screen, the windows are small: they don't follow the desktop's scaling yet.
- There is no native ARM build for Windows any more.
- The Electron version stays available as [0.5.0](https://github.com/mgamergo/anyshot/releases/tag/v0.5.0), with its code on the [`electron` branch](https://github.com/mgamergo/anyshot/tree/electron).
