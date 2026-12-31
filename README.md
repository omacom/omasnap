# Omasnap

Capture, annotate and share screenshots on Omarchy. Omasnap runs on Wayland
with Hyprland and keeps the original pixels on scaled displays.

[![Looping Omasnap demonstration](assets/omasnap.gif)](assets/omasnap.mp4)

## Take a screenshot

Omarchy includes Omasnap. Run `omasnap` or press `Print` if you have the
[screenshot binding](docs/setup.md#hyprland-binding).

- Drag to capture a region, click a window to capture it, or click open space
  to capture the focused monitor.
- Press `S` before dragging to capture a scrolling page.
- Press `E` to open the editor after selecting. Press `?` to see the shortcuts.

By default, a fresh capture goes to the clipboard and
`~/Pictures/Screenshots`. Hover over the preview to pause its seven-second
timer. Choose **Edit** to add annotations, drag the image into another app,
or press `Ctrl+P` over the preview to keep it on screen.

## Guides

| I want to… | Guide |
| --- | --- |
| See what Omasnap can do | [Features](docs/features.md) |
| Configure Hyprland shortcuts | [Setup and platform support](docs/setup.md) |
| Capture from a script or edit an existing image | [Command line and recent captures](docs/usage.md) |
| Find a tool or keyboard shortcut | [Selection, editor and pin controls](docs/controls.md) |
| Change the save folder, filename or colors | [Configuration and theme](docs/configuration.md) |
| Build from source or run tests | [Contributing](CONTRIBUTING.md) |
| Check what changed | [Releases](https://github.com/omacom/omasnap/releases) |

## Acknowledgements

The capture and annotation workflow is inspired by three excellent screenshot tools:

- [Shottr](https://shottr.cc/) — fast region/window capture, OCR, and polished backdrops.
- [Satty](https://github.com/Satty-org/Satty) — a focused, Wayland-native annotation workflow.
- [Flameshot](https://github.com/flameshot-org/flameshot) — selection-first capture and an
  approachable annotation toolbar.

Thanks to their authors and contributors for establishing the interaction patterns that made
this project possible. Omasnap is an independent implementation and is not
affiliated with those projects.

## Project history

This standalone repository was extracted with `git filter-repo` from the original Omarchy
system-customization repository. The former `omasnap/` directory was promoted to
the repository root while retaining its relevant commit history.

The bundled Neucha, JetBrains Mono, and Inter Display fonts are distributed
under the SIL Open Font License. Their provenance and hashes are recorded in
`assets/FONTS.md`; their licenses are installed with the application.
