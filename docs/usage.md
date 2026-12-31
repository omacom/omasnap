# Capture and edit images

## CLI capture modes

Running without arguments opens smart selection. Drag for a freeform region,
click a window to capture it, or click outside every window to capture the
focused monitor:

```bash
omasnap
```

Explicit starting modes:

```bash
omasnap --capture-region
omasnap --capture-window
omasnap --capture-fullscreen
```

Scroll capture stitches a region that is taller (or wider) than the screen:

```bash
omasnap --scroll
```

Drag a region, then pick a direction: **Scroll ↓ / →** scrolls the page
yourself while omasnap captures each step, and **Auto ↓ / →** scrolls it for
you, one acknowledged notch at a time, stopping when the page stops moving.
The frames are aligned and stitched into one image, copied, and shown in a timed
preview. Keep it with the pin button, `Ctrl+P`, or `T` while hovered, or open its
editor to annotate it; `Ctrl`+wheel zooms and the wheel scrolls it.

Positional capture modes are also accepted:

```bash
omasnap region
omasnap windows
omasnap fullscreen
omasnap smart
```

These options choose what is initially selected. Completing a selection saves it, copies it,
and shows a preview that fades after 7 seconds of idle time unless kept. Existing
previews and pins are ordinary compositor windows and remain visible in later
screen captures; close or move them aside when they cover the next capture area.

For annotation before any output, add `--editor overlay` or `--editor window`.
You can also press `E` (edit) or `A` (annotate) in the capture picker to keep
the annotator open after the capture. Press either key again to turn it off.
The editor then controls whether the result is copied, saved, or both.

Fresh captures automatically save as well as copying to the clipboard and
showing a preview. Set `[output] autosave = false` to opt out. Preview expiry leaves the saved PNG intact. Explicit
`--copy` remains copy-only; annotation before output still waits for your chosen
Copy or Save action.

Quick output skips the preview as well as the annotation editor. Add `--copy` to copy
only, `--save` to save only, or both flags to copy and save. Region and window captures output after selection;
fullscreen captures output immediately. Quick output cannot be combined with `--file`,
`--clipboard`, or `--pin`.

Add `--notify` to announce every saved capture in a notification instead of a preview,
like Omarchy's saved screen recordings: the capture's thumbnail and size, with **Open**
to view the saved PNG and **Edit** to annotate it, worded in Omarchy's language through
`omarchy-i18n`. Omarchy passes it once its `omarchy-notification-send` takes `--action`
buttons. Pins and editors opened from that
capture keep the option. With autosave disabled, a normal capture still
shows its timed preview because there is no file to open. Explicit `--copy`
skips the preview.

### One instance, toggled by the same hotkey

Only one capture overlay runs at a time, guarded by a lock file in the runtime snapshot
directory. Starting omasnap while an overlay is open sends the running instance `SIGTERM`,
which it handles with a clean Qt shutdown; the new process then exits without capturing.
Pressing `PRINT` therefore opens the overlay and pressing it again dismisses it.

Every capture invocation dismisses this way, quick output included: `--copy`/`--save`
while an overlay is open closes the overlay and outputs nothing, rather than screenshotting
the overlay that is still on screen.

Editing an existing image is never cancelled this way: `--file`, `--clipboard`, or an
image path stops the running instance, waits up to two seconds for the lock, and opens the
editor on that image. That is how a pin's Edit button and a notification click always land
in the editor.

A lock left behind by a crashed instance is removed and reclaimed. A lock file that cannot
be read or written at all is reported on stderr instead of being mistaken for a running
instance.

Exit codes:

| Code | Meaning |
|---|---|
| `0` | Success, including dismissing a running overlay |
| `1` | Capture, image, or single-instance lock failure |
| `2` | Usage error |

### Edit an existing or clipboard image

Point omasnap at any readable image and it opens straight into the annotation editor
with the whole image selected, skipping the screen-capture step:

```bash
omasnap ~/Pictures/Screenshots/screenshot-2026-08-11_10-00-00.png
# or
omasnap --file /path/to/capture.png
```

New PNG exports retain their logical display size, so reopening a 2× capture
from Omaroll or a file browser keeps its original size in the annotator while
preserving every native pixel. This also covers cropped, framed, and scrolling
captures. Images without this metadata use their pixel dimensions; print DPI
alone is not treated as a screenshot's display scale.

Omasnap is also listed under Open With for images in a file manager, such as
Folio, without becoming the default image viewer. After a manual install into
`~/.local`, run `update-desktop-database ~/.local/share/applications` once so
the list picks it up (it comes with `desktop-file-utils`, which GTK already
pulls in); a packaged install does this on its own.

To open the image currently on the Wayland clipboard:

```bash
omasnap --clipboard
```

The clipboard must offer readable image data. Text-only clipboard contents return an
error instead of opening an empty editor. Reading an image format stops as soon as it
passes 256 MiB, and the next offered format is tried; the image is refused if none fits.

File URLs are accepted too. A saved capture notification's "Click to edit" action launches
`omasnap` on the finished screenshot, so it can be reopened and re-annotated. The action is
handed to `omarchy-notification-send` as `--exec <omasnap> <file:// URL>`, separate argv
words after a trailing `--exec`, which the shell runs directly without shell parsing.

### Recent captures

Every completed capture keeps its working document, source plus operation log,
on a shelf of the five most recent under
`~/.local/state/omasnap/recent/` (`OMASNAP_RECENT_DIR` overrides). The shelf is
hidden by default: press `Space` in the select overlay to show them as a small
stack of cards on the right; hovering fans them out and clicking one reopens that
capture in the editor, undo history intact, in place of a new screenshot. Later
captures keep the shelf shown until `Space` hides it again. No annotation, Copy, Save, or pin action is required: the
shot remains available after its floating preview expires or closes. Dismissing
the editor with `Esc` also remembers its current edits. Editing the same shot
updates its existing entry; cancelling before selecting a capture adds nothing.
If retaining a recent fails after Copy or Save, the worker keeps the existing
recovery document and attempts to update it with the final source and history.
The output still completes immediately. Persistence errors are logged.
