/** @fileoverview Virtual desktop geometry and compositing across monitors. */
#include "monitor-span.hpp"

#include <QPainter>
#include <QPointF>
#include <QRect>
#include <QRectF>
#include <QSize>
#include <QSizeF>
#include <Qt>
#include <QtMath>

#include <algorithm>
#include <cmath>

namespace {
constexpr qreal kMinCompositeScale = 1.0;
// Matches the HiDPI scale bound enforced by Omasnap's logical-size PNG tag.
constexpr qreal kMaxCompositeScale = 4.0;

bool usableCapture(const CaptureData &capture) {
  return !capture.source.isNull() && !capture.monitor.geometry.isEmpty() &&
         !capture.previewSize.isEmpty();
}

qreal effectiveScaleX(const CaptureData &capture) {
  return capture.source.width() /
         static_cast<qreal>(capture.previewSize.width());
}

qreal effectiveScaleY(const CaptureData &capture) {
  return capture.source.height() /
         static_cast<qreal>(capture.previewSize.height());
}

qreal compositeScaleFor(const QVector<const CaptureData *> &hits) {
  qreal scale = kMinCompositeScale;
  for (const CaptureData *capture : hits) {
    scale = std::max({scale, effectiveScaleX(*capture),
                      effectiveScaleY(*capture)});
  }
  return std::clamp(scale, kMinCompositeScale, kMaxCompositeScale);
}

QRect compositePixelRect(const QRectF &selection, qreal scale) {
  const QRectF normalized = selection.normalized();
  const int left = static_cast<int>(std::floor(normalized.left() * scale));
  const int top = static_cast<int>(std::floor(normalized.top() * scale));
  const int right = static_cast<int>(std::ceil(normalized.right() * scale));
  const int bottom = static_cast<int>(std::ceil(normalized.bottom() * scale));
  return QRect(left, top, std::max(0, right - left), std::max(0, bottom - top));
}
} // namespace

QRectF capturedDesktopBounds(const QVector<CaptureData> &monitors) {
  QRectF bounds;
  for (const CaptureData &capture : monitors) {
    if (!usableCapture(capture))
      continue;
    const QRectF geometry(capture.monitor.geometry);
    bounds = bounds.isEmpty() ? geometry : bounds.united(geometry);
  }
  return bounds;
}

QVector<const CaptureData *>
intersectingMonitors(const QVector<CaptureData> &monitors,
                     const QRectF &globalSelection) {
  QVector<const CaptureData *> hits;
  const QRectF normalized = globalSelection.normalized();
  if (normalized.isEmpty())
    return hits;
  for (const CaptureData &capture : monitors) {
    if (!usableCapture(capture))
      continue;
    if (!normalized.intersected(QRectF(capture.monitor.geometry)).isEmpty())
      hits.push_back(&capture);
  }
  return hits;
}

QSize monitorSpanPixelSize(const QVector<CaptureData> &monitors,
                           const QRectF &globalSelection) {
  const QVector<const CaptureData *> hits =
      intersectingMonitors(monitors, globalSelection);
  if (hits.isEmpty())
    return {};
  const qreal scale = compositeScaleFor(hits);
  return compositePixelRect(globalSelection, scale).size();
}

MonitorSpanComposite compositeMonitorSpan(const QVector<CaptureData> &monitors,
                                          const QRectF &globalSelection) {
  MonitorSpanComposite result;
  const QRectF normalized = globalSelection.normalized();
  const QVector<const CaptureData *> hits =
      intersectingMonitors(monitors, normalized);
  if (hits.isEmpty())
    return result;

  const qreal scale = compositeScaleFor(hits);
  const QRect pixelRect = compositePixelRect(normalized, scale);
  if (pixelRect.isEmpty())
    return result;

  QImage canvas(pixelRect.size(), QImage::Format_ARGB32_Premultiplied);
  if (canvas.isNull())
    return result;
  canvas.fill(Qt::transparent);

  QPainter painter(&canvas);
  painter.setCompositionMode(QPainter::CompositionMode_Source);
  for (const CaptureData *capture : hits) {
    const QRectF monitorRect(capture->monitor.geometry);
    const QRectF overlap = normalized.intersected(monitorRect);
    if (overlap.isEmpty())
      continue;

    const qreal srcScaleX = effectiveScaleX(*capture);
    const qreal srcScaleY = effectiveScaleY(*capture);
    const QRectF localOverlap = overlap.translated(-monitorRect.topLeft());
    const QRectF srcRect(localOverlap.x() * srcScaleX,
                         localOverlap.y() * srcScaleY,
                         localOverlap.width() * srcScaleX,
                         localOverlap.height() * srcScaleY);
    const QRectF dstRect(overlap.x() * scale - pixelRect.left(),
                         overlap.y() * scale - pixelRect.top(),
                         overlap.width() * scale, overlap.height() * scale);

    // Avoid filtering when a monitor already sits at the composite scale so
    // native pixels survive untouched.
    const bool nativeScale =
        qFuzzyCompare(srcScaleX, scale) && qFuzzyCompare(srcScaleY, scale);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, !nativeScale);
    painter.drawImage(dstRect, capture->source, srcRect);
  }
  painter.end();

  const QSize logicalSize(
      std::max(1, qRound(pixelRect.width() / scale)),
      std::max(1, qRound(pixelRect.height() / scale)));
  const QRect compositeBounds(QPoint(), logicalSize);
  for (const CaptureData *capture : hits) {
    const QPoint monitorOrigin = capture->monitor.geometry.topLeft();
    for (const WindowTarget &window : capture->windows) {
      const QRectF globalWindow =
          QRectF(window.rect).translated(monitorOrigin);
      const QRectF clipped = globalWindow.intersected(normalized);
      if (clipped.isEmpty())
        continue;
      const QRect translated =
          clipped.translated(-normalized.topLeft())
              .toAlignedRect()
              .intersected(compositeBounds);
      if (translated.isEmpty())
        continue;
      result.windows.push_back(
          {translated, window.stableId, window.title, window.appClass});
    }
  }

  result.image = std::move(canvas);
  result.previewSize = logicalSize;
  return result;
}
