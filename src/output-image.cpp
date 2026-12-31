#include "output-image.hpp"
#include "capture.hpp"
#include "png.hpp"

#include <QSize>
#include <QtCore/qnamespace.h>
#include <QtCore/qnumeric.h>

CaptureData captureForOutput(CaptureData capture, bool logicalSize) {
  if (logicalSize && capture.originalScale > 1.0) {
    capture.monitor.scale = capture.originalScale;
    capture.preserveSourceResolution = false;
  }
  return capture;
}

QImage prepareOutputImage(const QImage &image, const QSize &size,
                          bool enabled) {
  // Use the renderer's dimensions, not a round trip through the PNG import
  // validator. A 401 px crop at 4× rounds to 100 logical pixels, but a tag
  // claiming 401 / 100 would exceed the safety limit on imported files.
  if (!enabled || size.isEmpty() || size == image.size() ||
      size.width() > image.width() || size.height() > image.height())
    return image;

  QImage output =
      image.scaled(size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
  output.setDevicePixelRatio(1.0);
  // Keep the physical print size stable when the pixel count changes.
  output.setDotsPerMeterX(
      qRound(double(image.dotsPerMeterX()) * size.width() / image.width()));
  output.setDotsPerMeterY(
      qRound(double(image.dotsPerMeterY()) * size.height() / image.height()));
  setPngLogicalSize(output, size);
  return output;
}
