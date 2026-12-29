/** @fileoverview Maps displayed editor coordinates to source pixels. */
#pragma once

#include <QColor>
#include <QImage>
#include <QPointF>
#include <QRect>
#include <QRectF>

[[nodiscard]] QColor sampleSourceColor(const QImage &source,
                                       const QRect &pixels,
                                       const QRectF &displayRect,
                                       const QPointF &displayPoint);
