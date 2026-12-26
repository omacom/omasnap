#include "output-image.hpp"
#include "png.hpp"

#include <QSize>
#include <QtCore/qnumeric.h>
#include <QtCore/qnamespace.h>

QImage prepareOutputImage(const QImage &image, bool logicalSize) {
  if (!logicalSize)
    return image;

  // Rendering has already rounded both axes, including odd-sized scrolls,
  // crop edges and backdrops. Never derive a second scale from those pixels.
  const QSize size = pngLogicalSize(image);
  if (size.isEmpty() || size == image.size())
    return image;

  QImage output =
      image.scaled(size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
  output.setDevicePixelRatio(1.0);
  // Keep the physical print size stable when the pixel count changes.
  output.setDotsPerMeterX(qRound(double(image.dotsPerMeterX()) * size.width() /
                                 image.width()));
  output.setDotsPerMeterY(qRound(double(image.dotsPerMeterY()) * size.height() /
                                 image.height()));
  setPngLogicalSize(output, size);
  return output;
}
