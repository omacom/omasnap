/**
 * @fileoverview Virtual desktop bounds, sizing, and pixel compositing across
 * multiple frozen monitor captures.
 *
 * Wayland layer surfaces attach to one output at a time, so a cross-monitor
 * region selection spans the active overlay and sibling MonitorVeils in global
 * logical desktop coordinates. This module owns all translation and compositing
 * across those captures: virtual desktop bounds, exported pixel dimensions, and
 * compositing intersecting monitors (including mixed DPI scales, rotations,
 * negative offsets, and non-rectangular gaps) into one self-contained image and
 * window list.
 */
#pragma once

#include "capture.hpp"

#include <QImage>
#include <QRectF>
#include <QSize>
#include <QVector>

/** Result of compositing a global logical selection across captured monitors.
 *  `image` is null when the selection covers no captured monitor area. */
struct MonitorSpanComposite {
  QImage image;
  /** Logical size of `image`, for OperationLog::previewSize and HiDPI tags. */
  QSize previewSize;
  /** Windows from intersecting monitors, translated into composite logical
   *  coordinates and clipped to `previewSize`, for dominant-app filenames. */
  QVector<WindowTarget> windows;
};

/**
 * Bounding rectangle covering every usable monitor in `monitors`, in global
 * logical desktop coordinates. Empty when none has a valid geometry and frame.
 */
[[nodiscard]] QRectF capturedDesktopBounds(const QVector<CaptureData> &monitors);

/**
 * Distinct monitors in `monitors` whose logical geometry has a non-empty
 * intersection with `globalSelection`.
 */
[[nodiscard]] QVector<const CaptureData *>
intersectingMonitors(const QVector<CaptureData> &monitors,
                     const QRectF &globalSelection);

/**
 * Pixel dimensions `compositeMonitorSpan()` produces for `globalSelection`,
 * using the highest effective display scale among intersecting monitors
 * (clamped to [1, 4]). Empty when no captured monitor intersects the selection.
 */
[[nodiscard]] QSize monitorSpanPixelSize(const QVector<CaptureData> &monitors,
                                         const QRectF &globalSelection);

/**
 * Composites `globalSelection` (in global logical desktop coordinates) across
 * every intersecting monitor in `monitors`.
 *
 * Output uses the highest effective scale among intersecting monitors (clamped
 * to [1, 4]): monitors at that scale copy natively without resampling, while
 * lower-scale monitors scale up smoothly so content aligns seamlessly across
 * monitor edges. Uncovered dead space in non-rectangular monitor layouts stays
 * transparent. Pure value work: safe to run on any worker thread.
 */
[[nodiscard]] MonitorSpanComposite
compositeMonitorSpan(const QVector<CaptureData> &monitors,
                     const QRectF &globalSelection);
