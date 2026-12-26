# Customize Omasnap

## Theme

Omasnap reads the current Omarchy palette from
`~/.local/state/omarchy/current/theme/colors.toml` and uses the surface, control,
tooltip, and border colors in `shell.toml` when present. Theme changes update
open windows automatically; missing or invalid values use readable defaults.
Chrome fonts stay pinned, and loading colors does not load a desktop Qt theme
plugin or add a startup dependency.

## Configuration (optional)

Omasnap has no settings UI and runs fine with no config at all. If you want to
change where screenshots land or what they are called, create
`~/.config/omasnap/omasnap.conf` (INI format); every key is optional:

```ini
[editor]
# overlay (default): the editor fills the screen as a fullscreen overlay.
# window: the editor opens as a normal compositor window, tiled or floated
# by the compositor, so a capture can be annotated next to another window.
# W switches a live editor between the two either way, and --editor
# window|overlay overrides this per invocation.
# This chooses the on-demand editor's presentation; fresh captures still
# copy and show a timed preview unless --editor is explicitly passed.
mode = overlay
# floating (default): a windowed editor asks the compositor to float it at
# the capture's natural size. tiled: it joins the tiling layout instead.
window = floating
# opaque (default): a windowed editor paints a solid backdrop.
# translucent: it keeps the overlay's see-through dim.
backdrop = opaque

[output]
# Save fresh captures while still copying and showing the timed preview.
# Default: true. Set false to opt out.
autosave = true
# Where saved screenshots go. Default: ~/Pictures/Screenshots
directory = ~/Pictures/Captures
# Filename pattern, without extension (.png is appended).
# Default: screenshot-{date}_{time}-{app}
filename = screenshot-{date}_{time}-{app}

[colors]
# Up to eight preset colors for the palette, and the initial custom color.
palette = #ff375f, #ff9f0a, #ffd60a, #30d158, #0a84ff, #bf5af2, #000000, #ffffff
custom = #ff375f

[background]
# An image used as a "Custom" backdrop. B (or the toolbar button) cycles
# through the four gradients, this image when readable, shadowed/flat window
# gray, and Off.
image = ~/Pictures/backdrops/desk.jpg
# Style a fresh capture starts with: none, off, slate, aurora, sunset, lagoon,
# violet, or custom. `none` still allows Framed canvas growth to add its
# automatic window-gray mat; `off` stays transparent. `custom` only takes
# effect once `image` above loads successfully.
default = custom
```

Filename tokens:

| Token | Expands to |
|---|---|
| `{date}` | `2026-08-23` (yyyy-MM-dd) |
| `{time}` | `14-05-09` (HH-mm-ss) |
| `{app}` | Slug of the app under the selection, e.g. `firefox`, `alacritty`, `nautilus` (from the Hyprland window class). Empty for fullscreen captures, file edits, and when nothing is known — the separator before or after it is dropped too, so the default pattern gives `screenshot-2026-08-23_14-05-09.png`. |

The default keeps the date first so the folder always sorts chronologically:
`screenshot-2026-08-23_14-05-09-firefox.png`. Anything else in the pattern is
literal text (`screenshot-` is just a string). A name that already exists
gets `-2`, `-3`, … appended.

Environment overrides (`OMASNAP_SCREENSHOT_DIR` takes precedence over the config):

```bash
OMASNAP_SCREENSHOT_DIR="$HOME/Pictures/Captures" omasnap
OMASNAP_OCR_LANGS="eng+deu" omasnap
# Thai plus English:
OMASNAP_OCR_LANGS="tha+eng" omasnap
```

Install the corresponding Tesseract language data before adding a language to
`OMASNAP_OCR_LANGS`. When unset, omasnap falls back to Omarchy's
`OMARCHY_OCR_LANGS` (which commonly includes the user's script, e.g.
`tha+eng`), then to `eng`.
