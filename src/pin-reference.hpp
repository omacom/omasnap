#pragma once

#include <QImage>
#include <QRect>

/// Presentation only. Copy, drag and Edit still use the pin's original file.
class PinReference {
public:
  bool active() const { return !image_.isNull(); }
  void open(QImage image, const QSize &available);
  void reset(const QSize &available);
  void zoom(int steps, const QSize &available);
  void fade(int steps);
  int opacity() const { return opacity_; }
  int percent() const { return qRound(scale_ * 100); }
  QSize frame() const;
  void paint(QPainter &painter, const QRect &bounds) const;

private:
  qreal fit(const QSize &available) const;
  QImage image_;
  QSize logical_;
  qreal scale_ = 1;
  int opacity_ = 100;
};
