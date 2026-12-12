<div align="center">

<img src="resources/icon-256.png" width="96" height="96" alt="anyshot logo">

# anyshot

**Capture, annotate and record your screen on Windows and Linux.**

</div>

> **Credit:** All inspiration and feature ideas for anyshot are taken from [macshot](https://github.com/sw33tLie/macshot) by sw33tLie.
> anyshot is an independent implementation written from scratch for Windows and Linux. It contains no macshot code or assets, and is released under the MIT licence.

![Selecting an area and annotating it in the capture overlay](docs/screenshots/overlay.png)

anyshot sits quietly in your tray until you need it. Press a shortcut, drag over any part of your screen, and mark it up right there with arrows, text, highlights, numbered steps or blur. Then copy it, save it, pin it on top of your other windows or upload it in one keystroke. It also records your screen to MP4 or GIF, stitches scrolling pages into one tall image, and reads text out of screenshots offline.

<table>
  <tr>
    <td width="50%"><img src="docs/screenshots/editor-beautify.png" alt="Editor with censored text, arrows and a gradient Beautify frame"></td>
    <td width="50%"><img src="docs/screenshots/beautify-on.png" alt="Beautify frame with gradient background, padding, rounded corners and shadow"></td>
  </tr>
  <tr>
    <td align="center"><sub>Annotate, blur sensitive details and frame the result</sub></td>
    <td align="center"><sub>One click turns any capture into a polished image</sub></td>
  </tr>
  <tr>
    <td width="50%"><img src="docs/screenshots/history-preview.png" alt="History window with a quick-look preview of a capture"></td>
    <td width="50%"><img src="docs/screenshots/settings-theme-dark.png" alt="Settings window in dark mode"></td>
  </tr>
  <tr>
    <td align="center"><sub>Every capture and recording, a keystroke away</sub></td>
    <td align="center"><sub>Light and dark themes with your own accent colour</sub></td>
  </tr>
</table>

## What it does

- **Capture anything.** An area, a whole screen, the last area again, or just the text in it. Works across multiple monitors at full resolution, with an optional countdown.
- **Annotate in place.** Pencil, lines, arrows, shapes, highlighter, text, numbered badges, stamps, spotlight, magnifier, measuring and a colour picker, with full undo and redo.
- **Hide what matters.** Pixelate, blur or black out passwords, emails and anything else you don't want to share.
- **Make it look good.** Beautify wraps a capture in a gradient background with padding, rounded corners and a soft shadow. Colour adjustments and presets are built in.
- **Share it your way.** Copy, save as PNG, JPEG or WebP, pin it on screen, drag it into another app, or upload to your own server or S3-compatible storage.
- **Record your screen.** Save an area as MP4 or GIF, with your microphone (and system audio on Windows). Controls beside the area show the time and pause, resume or stop the recording.
- **Scrolling capture.** Scroll through a long page and get one stitched image.
- **Read text from images.** Offline OCR copies the text out of any capture.
- **Pick up where you left off.** A history of everything you've captured, and an editor for captures, image files and your clipboard. Annotations stay editable.
- **Stays out of the way.** No windows and next to no resources while idle. Every shortcut and option is yours to change.

## Screenshots on Linux

On GNOME and Plasma with Wayland, allow screenshot access when your desktop asks. Regular screenshots use the screenshot portal. Recording and scrolling capture use screen sharing and can still ask you to choose a display. When available, XWayland keeps [previews in your chosen corner](docs/screenshots/linux-preview.png) without taking focus.

Your desktop may also ask you to approve global shortcuts. GNOME needs a desktop entry to register them. The Debian package includes one. For a standalone AppImage, install its `anyshot.desktop` in `~/.local/share/applications/` with `Exec` pointing to the AppImage, then restart anyshot. You can also bind `--capture` or `--capture-screen` to the executable in your desktop's keyboard settings.

On niri and other compositors with the screen-copy protocol, install `grim` for direct capture. Install `wl-clipboard` for reliable copying on Plasma and native Wayland.

On niri, recording controls appear beside the selection without a border around the recording. If the selection fills the screen, use the tray menu to pause or stop recording.

## Updates

Settings → About and the tray menu can check for new releases. Windows installers, AppImages, and Debian packages with `pkexec` can install updates in the app. RPM builds link to the release page for manual updates. GitHub Releases publishes Linux installers as Debian packages and AppImages.

## Licence

[MIT](LICENSE)
