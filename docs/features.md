# Omasnap features

- Smart selection by default: drag a freeform region, click a window to crop
  it, or click open monitor space for the full monitor. Explicit region,
  window, fullscreen, and scrolling-region modes remain available.
- Fresh captures save, copy to the clipboard, and show a floating preview for 7 seconds
  without taking keyboard focus. Hover for Pin, Edit, Copy, file drag, and Close
  controls. Use the pin button, `Ctrl+P`, `T` while hovered, or drag the preview to
  keep it on screen. Edit opens on the preview's current monitor.
- A pointer-side readout that turns any drag into a ruler: the pointer position
  while the crosshair is idle, then the frame size in native export pixels while a
  region, a hovered window, or a crop handle is being sized. Crosshair guides
  appear without requiring an initial mouse movement.
- Window capture is a crop of the focused-monitor frame. Overlapping windows stay
  visible; there is no second clean-window recapture.
- Select/move/resize layers, mouse-wheel scaling, and eight external recropping handles.
- Start arrows, shapes, strokes, markers, spotlights, or text in the unused
  fullscreen workspace around a screenshot, or resize and carry an existing
  layer past its edge, to grow the canvas. Source-based tools (redact, cut,
  OCR, and eyedropper) stay on the screenshot.
  Framed growth is the default, with 15 px of mat kept beyond any layer that
  outgrows the normal frame; `G` cycles to tight Overflow growth (only the
  sides needed by annotations, with no frame), then Image (the original canvas
  size, clipping every outside annotation). `Shift+G` cycles backward without
  changing layer geometry. New framed strips start in window gray with the
  original screenshot's card shadow, and follow a layer live while it is drawn
  or carried past the edge, or back inside it; a label being typed out there
  counts from the moment its caret is placed. `B` cycles through the colorful backdrops,
  shadowed and flat window gray, and Off so a background can always be removed.
  Overflow with no backdrop leaves its added pixels transparent. `Shift+B`
  toggles the current shadow directly, and undo/delete can contract grown strips.
- Standard, pointy, curved, and double-headed arrows; straight lines; smoothed
  freehand strokes; and translucent highlighter
  strokes that automatically match and stay straight across screenshot text (with
  freehand fallback), plus hollow or filled rectangles (optionally rounded) and
  ellipses, numbered markers, editable text in Neucha, JetBrains Mono, or Inter
  Display (plain, outlined, or on a readability pill), and secure redaction with
  opaque or randomized non-spatial mosaic output.
- Per-layer preset or custom colors (including highlighter ink), undo/redo history,
  one-click whole-image or drag-region OCR (the recognized text is shown beside
  the image and copied to the clipboard),
  mesh-gradient backdrops, and rendered drop shadows on standard backdrop cards.
  The editor previews the same background padding, rounding, and shadow as the
  saved image, including when zoomed or fitted to a smaller window.
- Dragging an arrow head, tail, or bend, or a line endpoint, hides the cursor
  and drag handles for precise placement. They return on release or cancellation.
- A subtle dotted image boundary stays visible with every tool. Select mode
  brightens it and shows crop handles when no annotation is selected.
- Drag the Cut tool across a band of the image to remove it and close the gap.
  The preview marks the seam with a dashed line. Annotations inside the band
  disappear and layers past the cut move with the image. Cuts through a
  pixelated redaction keep the surviving mosaic tiles in place. Text and
  numbered markers go with their anchor points. One undo restores the image
  and its layers.
  Hold **Ctrl** (or **Ctrl+X**) to insert a transparent band instead. The toolbar
  icon swaps to a split-plus while Ctrl is down.
  Moving or resizing an existing layer suspends the armed tool's action until
  release, then leaves the tool ready for the next canvas gesture.
- Pin a finished capture as a bottom-right floating compositor window, launched
  from the same `omasnap` executable and visible on every workspace.
  Pins form a compact deck with the recents shelf's alternating tilt while
  idle; hover to straighten and fan them out.
  Dropping a pin partly off-screen or underneath a bar brings it fully back
  inside the monitor where the drag started, with the same 14-pixel gap as
  the stack from any screen edge or reserved bar area.
- Crash-resistant working documents under `/run/user/<UID>/omasnap/` (falling back to
  a private `/tmp/omasnap-<UID>/`): the original source image plus a sidecar JSON
  operation log. Undo still works after a crash or `--file` reopen. Saving and
  copying write a normal flattened PNG to the clipboard or `~/Pictures/Screenshots`.
- Verified PNG clipboard output through `wl-copy`/`wl-paste`, plus timestamped files
  under `~/Pictures/Screenshots` by default.
- Open an image already on the clipboard directly in the annotation editor.
- An opt-in recents shelf: press `Space` in the select overlay to stack small cards
  of the last five captures along the right edge; hover to fan them out, click one
  to reopen it in the editor with its layers still editable instead of taking a new
  screenshot. The shelf stays on until `Space` hides it again.
- Correct native-pixel export on fractional or integer-scaled monitors.
- Pins, editor controls, tooltips, and selection outlines follow the current
  Omarchy theme, including live theme changes. Screenshot pixels, annotation
  colors, and exported backdrops keep their chosen colors.
