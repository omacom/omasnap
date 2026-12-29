/** @fileoverview Samples opaque source colors from the displayed crop. */
#include "eyedropper.hpp"

#include <algorithm>
#include <cmath>

QColor sampleSourceColor(const QImage &source, const QRect &pixels,
                         const QRectF &displayRect,
                         const QPointF &displayPoint) {
  const QRect crop = pixels.intersected(source.rect());
  if (crop.isEmpty() || displayRect.isEmpty())
    return {};
  // The editor stretches these pixels across the frame, so walk the same way.
  const auto index = [](qreal offset, qreal extent, int count) {
    return std::clamp(static_cast<int>(std::floor(offset / extent * count)), 0,
                      count - 1);
  };
  const QColor sampled = source.pixelColor(
      crop.left() + index(displayPoint.x() - displayRect.left(),
                          displayRect.width(), crop.width()),
      crop.top() + index(displayPoint.y() - displayRect.top(),
                         displayRect.height(), crop.height()));
  return QColor(sampled.red(), sampled.green(), sampled.blue());
}
