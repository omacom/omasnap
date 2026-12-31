# Controls

Press `?` in the capture picker or fullscreen annotator for a readable shortcuts
card in the lower left. It is off by default; once opened it stays open for later
captures until `?` or a click on its **Shortcuts** header closes it. The card scrolls on shorter screens; `?` still types normally in a text
annotation. The windowed editor shares this choice and shows its guide above
the toolbar, giving that space back to the capture when hidden.

## Capture selection

The default smart picker infers the capture kind from the gesture: drag for a
region, click a window for that window, or click open space for the full
focused monitor. Whatever is lit is what will be captured.

Press `S` before drawing to select a scrolling region; once drawn, the page
inside it goes live and the scroll controls appear in place. A small **Scroll
capture** button under an image already open in the editor turns that region
into a scrolling capture. Explicit `region`, `windows`, `fullscreen`, and
`scroll` command-line targets remain available for scripts and keybindings.
While scrolling, use the on-screen Done and Cancel buttons, or `Enter` and
`Esc` when the overlay has keyboard focus. Move the pointer back over the
controls to return focus from the live page.

| Input | Action |
|---|---|
| Click | In smart mode, capture the window under the pointer, or the full monitor outside any window |
| Drag | Select a region, with its native pixel size shown at the pointer |
| `Tab` / `Shift+Tab` | Cycle the region's shape: free (default), square, 3:4, 16:9; works mid-drag |
| `S` | Toggle scrolling-region mode |
| `E` / `A` | Toggle annotation after capture; the capture guide shows on/off, and the choice also applies to scrolling captures |
| `R` | Restore the last drawn region, including from a previous Omasnap launch in this login session (same monitor and overlay size) |
| `SUPER + Arrow` | Move among windows in window mode |
| `Enter` | Capture the highlighted window |
| `Ctrl+A` | Select the full focused monitor |
| `Space` | Show or hide the recent captures (hidden by default); the choice is remembered |
| Hover the right-edge stack | Fan out the five most recent captures; click one to reopen it |
| `Esc` | Dismiss; cancel a selection drag if one is in progress |

Region memory is stored in Omasnap's private runtime directory. It survives
closing and reopening Omasnap and lasts until those runtime files are removed
(normally when the login session ends). A region from another monitor, a
different overlay size, or outside the current screen is ignored; draw a new
region after changing the display layout.

## Annotation editor

| Input | Action |
|---|---|
| `V` | Select/move/resize layers; carrying one past the source grows the canvas; drag empty canvas for a marquee; multi-select outlines each layer without treating the canvas as one layer; wheel scales the selected layer |
| `A` | Arrow; press again to cycle Standard, Pointy, Curved, and Double styles |
| `S` | Spotlight/loupe; press again to cycle ellipse, rectangle, rounded |
| `L` | Straight line |
| `F` | Freehand pen; medium `3/6` smoothing by default, while `0/6` preserves the raw pointer path |
| `H` | Highlighter; Snap mode uses a mouse-following I-beam at the nearby text height, then locks the drag straight to that row. Press `H` again (or click the active toolbar button) for Normal freehand mode, where wheel or `Alt`+wheel changes thickness; Snap keeps detected-row height automatic and wheel sets only its off-text fallback |
| `I` | Eyedropper in the color popover · sample the image as the custom color |
| `C` | Numbered marker |
| `R` | Rectangle; hover the shape button for rectangle, ellipse, and fill controls; `Alt`+wheel rounds corners |
| `E` | Ellipse; shares the shape submenu and filled/hollow toggle |
| `D` | Redact; press again to toggle randomized pixelation or solid redaction |
| `X` | Cut out a band; drag to preview the crossed-out strip, then release to remove and collapse it. **Ctrl** (with Cut armed, or **Ctrl+X**) inserts a band instead; the cut icon becomes a split-plus |
| `T` | Text on a cream readability pill, with Neucha as the default. Click for a one-line label, or drag a box to give it room for several lines: Enter moves to the next line while there is room and commits on the last one; `Shift+Enter` always adds a line; `Esc` commits the text and dismisses the annotator; long text wraps at the current canvas edge by default, while moving it or dragging its width handle beyond that edge expands the canvas; clicking away keeps the text; press T again to toggle the pill |
| `Shift+T` | Cycle the next or selected text through Neucha, JetBrains Mono, and Inter Display |
| `O` | Recognize and copy all text in the current image |
| `B` | Cycle shadowed colors, window gray (shadowed and flat), and Off |
| `Shift+B` | Toggle the screenshot card's drop shadow; on by default |
| `G` / `Shift+G` | Cycle canvas boundaries forward/backward: Framed, Overflow, Image. Framed auto-grows with the normal frame; Overflow grows only the sides needed by annotations with no frame; Image clips at the original screenshot edge |
| `W` | Re-present the editor as a normal compositor window, or back as the fullscreen overlay; selection, layers, and undo history carry over |
| `1`–`8` | Set annotation color; `7` is black and `8` is white |
| Wheel | Scale selected layer, magnify the spotlight under the cursor, or change active tool size (`Alt`+wheel: selected pen smoothing from 0–6, the next pen's smoothing when none is selected, rectangle corner radius, or spotlight border); while just viewing a zoomed capture, scroll it like a document |
| `Shift`+wheel | Scroll a zoomed capture sideways (a wide stitch); never changes the zoom |
| `Ctrl`+wheel · middle-drag | Zoom about the cursor · pan by dragging |
| `+` / `-` / `0` (also with `Ctrl`) | Zoom in / out / fit |
| Hold `Shift` while dragging | Make rectangles, ellipses, and spotlights 1:1; snap line and arrow endpoints to 45°; keep curved-arrow bends centered; while dragging a selected layer's handle, keep a rectangle, redaction or spotlight's aspect ratio |
| Hold `Alt` while dragging | Center rectangles, ellipses, and spotlights on the press point; add `Shift` for a centered square/circle |
| `←` `↑` `→` `↓` | Nudge the selected layer 1 px; hold `Shift` for 10 px (a held key is one undo step). With nothing selected, pan a zoomed capture |
| Double-click text · `Enter` on a selected text | Reopen text editing |
| `Delete` | Delete selected layer |
| `Alt+D` | Duplicate selected layer (offset down-left, or away from a nearby edge); the copy becomes the selection |
| `Ctrl+Z` | Undo |
| `Ctrl+Shift+Z`, `Ctrl+Y` | Redo |
| `Ctrl+C` | Copy PNG only |
| `Ctrl+S` | Save PNG only |
| `Ctrl+Shift+S` | Save As: choose a PNG destination (`.png` is added when omitted; other formats are rejected) |
| `Enter` | Copy and save (with a text layer selected: edit it) |
| `Ctrl+P` / `P` | Keep the capture pinned on screen and close the editor |
| `Esc` / `Super+W` | Dismiss the annotator; keep an originating pin in place with its edits and undo history |
| Right-click | Return to Select; cancel active drawing |

Save As opens a centered file chooser. Saving from the editor with Save, Save As,
or Copy + Save closes it and shows an unpinned preview in the lower-right stack,
replacing an originating preview or pin. The preview has the usual 7-second idle
timeout; its folder and Copy path buttons refer to the exact PNG you saved.
Cancel or a failed save keeps the editor open. Recent captures retain the editable
layers and undo history.

## Capture previews and pins

Normal captures show a preview that fades after 7 seconds of idle time, replacing
the completion notification. Hovering the stack and in-progress
actions pause the countdown; it resumes when the preview is idle again. Clicking,
scrolling, copying, or editing does not pin the preview. The pin button,
`Ctrl+P` on a focused preview, or `T` ("tack") while hovered keeps it until closed.
Dragging the preview also pins it, even if the drag only reorders the stack.
`T` remains the Text shortcut in the editor. Kept shots show a
pin icon in the active window-border color, even when the other controls are
hidden. Unpinning starts a fresh
7-second countdown.
New captures always go in front of the existing stack, including kept shots.
Opening Edit leaves the preview's expiry policy unchanged; pin it first to keep
the preview available throughout annotation.

In the editor, `Ctrl+P` or `P` renders a capture that stays pinned. It writes a
`pin-<pid>-<n>-<random>.png` under the runtime snapshot directory, and launches
the same `omasnap` executable in
detached pin mode. Hyprland floats and pins each window on every workspace.
Idle pins overlap in a compact deck at the focused monitor's bottom-right
corner, newest in front. The front card stays straight; the cards behind it
alternate the same growing lean as the recents shelf: −3°, +6°, −9°, +12°.
Omasnap paints the rounded frames with the images so their edges tilt together,
with transparent corners that take no input. Theme changes keep this single frame
without adding a second compositor outline.
Hover to straighten and fan them upward into fully exposed cards, wrapping into
further columns when needed. The front card stays anchored; moving between cards
keeps the fan open, and leaving folds it after a short delay. Placement accounts for
monitor origins, scaling and rotation, respecting bars on any edge and leaving
a 14-pixel gap inside the usable area. It reserves each new target while the
compositor animates it. If no on-screen slot fits, automatic packing leaves the window
where the compositor placed it.

Captures use fast lossless PNG encoding. The corner card loads a separate small
display image; the clipboard, saved files, and editor retain every original pixel.

The preview is 200 logical pixels wide with the display's aspect ratio (height
clamped to 50–400 pixels). It fills that frame with a top-anchored cover crop;
copy, edit and drag-out still use the complete full-resolution image. Drag the
image background, or use `Super`+left-drag, to move a pin. Dragging over the stack
opens an insertion gap, and releasing snaps it into that gap. The fan stays open
during a drag. Moving or closing a stacked pin closes the gap; pins dragged entirely clear of the stack
stay freely placed and are left alone when the stack folds or opens.
A drop partly outside the usable area returns fully inside the monitor where the
drag started, keeping the same 14-pixel edge gap.

Pinning neither touches the clipboard nor writes to the screenshot directory; it is a
fourth output alongside copy, save, and copy-and-save. `Ctrl+P` / `P` closes the editor and releases
the single-instance lock immediately. Pins from separate captures accumulate as independent
processes.

Hover the pin to reveal its controls and use its keyboard shortcuts; the cursor
becomes a pointing hand over each button. **Edit** and **Copy** sit in the center
of the image, with text labels and no tooltips. The pin button sits beside **×**
at the top-right; the drag handle, file-path button, and folder button sit at
the top-left.
Icon buttons use compact, dark tooltips for their actions and shortcuts.
Pins follow normal mouse focus while hovered and keep focus with the current
app when first created.
Closing an active or hovered pin focuses the next pin on that monitor, starting
with the front of the remaining stack, so repeated `X` presses dismiss them
without needing another mouse movement. Opening a pin for annotation keeps
the pin in place and gives focus to the editor. One `Esc` dismisses the editor
and updates that same pin, including any text being typed. Reopening it restores
the editable layers and undo history. `P` / `Ctrl+P` in that editor returns to
the existing pin too.
While the overlay is open, a compositor close aimed at a pin (including stock
`Super+W`) dismisses the overlay as `Esc` would, leaving the pins in place.
Automatic expiry compacts the stack without transferring keyboard focus.

| Input on a pin | Action |
|---|---|
| Pin button, `Ctrl+P` while focused, `T` while hovered | Keep on screen; press again to unpin and restart the countdown |
| Drag the image background, `Super`+left-drag | Move the preview and keep it on screen, including when reordering the stack |
| Edit button, `A` / `E` while hovered | Annotate the capture while keeping the same pin |
| Link button, `L` / `F` while hovered | Save the capture if needed and copy its file path |
| Folder button, `R` while hovered | Save the capture if needed and show it in the default file browser |
| Copy button, `C` while hovered, `Ctrl+C` | Copy the full-resolution PNG |
| Top-left six-dot drag handle | Drag the PNG into a file-capable drop target |
| Wheel | Keep the fixed preview size |
| Close button, `X` / `Super+W` while focused, `Esc`, middle-click | Close and focus the next pin |

Image and path copying use `wl-copy` rather than `QClipboard`, so clipboard data remains
available after the pin is closed. Copying a temporary capture's path or showing
it in its folder first saves its PNG in the configured screenshots directory.
Both actions reuse that file;
closing or expiring the preview leaves the saved copy available. A pin opened from
an existing file copies that file's original path.
The folder button follows the default `inode/directory` application. It asks
that application to select the screenshot through `FileManager1.ShowItems` when
supported, otherwise opens the containing folder with `xdg-open`.

Hyprland placement uses runtime dispatches and
requires no user window rules. The controls use the annotation toolbar’s vector
icons, including Lucide’s pin drawn directly by the renderer.

Canvas boundary changes affect only preview and export clipping. The complete vector
geometry stays in the operation log, so switching back to Grow restores every off-canvas
part of a layer.

Creation tools return to Select after one placement without selecting the new layer. In
Select mode, lines and straight arrows show two endpoint handles; curved and double arrows
add an on-curve handle for bending the arc (hold `Shift` to keep that bend centered). Other
layers show a selection boundary. The eight handles outside the image recrop
its corners or edges. The image stays in place while dragging a crop handle, then
re-centers when released. After the canvas grows, those crop handles remain on the
original source frame.
