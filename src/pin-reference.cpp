#include "pin-reference.hpp"
#include "png.hpp"

#include <QPainter>
#include <algorithm>
#include <cmath>
#include <utility>

void PinReference::open(QImage image, const QSize &available) {
  const bool replacing = active();
  image_ = std::move(image);
  logical_ = pngLogicalSize(image_);
  if (logical_.isEmpty())
    logical_ = image_.size();
  if (replacing)
    scale_ = std::min(scale_, fit(available));
  else
    reset(available);
}

qreal PinReference::fit(const QSize &available) const {
  return std::min(qreal(available.width()) / logical_.width(),
                  qreal(available.height()) / logical_.height());
}

void PinReference::reset(const QSize &available) {
  scale_ = std::min(1.0, fit(available));
  opacity_ = 100;
}

void PinReference::zoom(int steps, const QSize &available) {
  const qreal maximum = fit(available);
  scale_ = std::clamp(scale_ * std::pow(1.1, steps), std::min(0.1, maximum),
                      maximum);
}

void PinReference::fade(int steps) {
  opacity_ = std::clamp(opacity_ + steps * 5, 15, 100);
}

QSize PinReference::frame() const {
  // Leave room for the existing hover actions around very small images.
  return (logical_ * scale_).expandedTo({200, 76});
}

void PinReference::paint(QPainter &painter, const QRect &bounds) const {
  QRect imageRect(QPoint(), (logical_ * scale_).expandedTo({1, 1}));
  imageRect.moveCenter(bounds.center());
  painter.save();
  painter.setOpacity(painter.opacity() * opacity_ / 100.0);
  painter.drawImage(imageRect, image_);
  painter.restore();
}
