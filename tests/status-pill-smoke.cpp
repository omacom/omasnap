/** The scroll status pill must clear the capture region and the button row. */
#include "status-pill-smoke.hpp"

#include "overlay-chrome.hpp"
#include "scroll-capture.hpp"

#include <QApplication>
#include <QColor>
#include <QImage>
#include <QPainter>
#include <QRect>

#include <QString>

namespace {
int countOpaque(const QImage &img, const QRect &where) {
  int n = 0;
  for (int y = where.top(); y <= where.bottom(); ++y)
    for (int x = where.left(); x <= where.right(); ++x)
      if (img.pixelColor(x, y).alpha() > 0)
        ++n;
  return n;
}

QImage paintPill(const QRect &bounds, const QVector<QRect> &keepOuts) {
  QImage img(bounds.size(), QImage::Format_ARGB32_Premultiplied);
  img.fill(Qt::transparent);
  QPainter painter(&img);
  drawStatusPill(
      painter, bounds,
      QStringLiteral("Auto-scrolling\u2026 \u00b7 keep the pointer still \u00b7 "
                     "Done stitches it"),
      keepOuts);
  return img;
}
} // namespace

bool runStatusPillSmoke(QApplication &application, QString &error) {
  Q_UNUSED(application)
  const QRect bounds(0, 0, 1200, 900);
  const QString text =
      QStringLiteral("Auto-scrolling\u2026 \u00b7 keep the pointer still \u00b7 "
                     "Done stitches it");

  // The bottom-reaching region from the bug: the button row is pushed above
  // the region, and the pill must clear both instead of covering the row or
  // being captured with every frame.
  const QRect bottomRegion(0, 200, 1200, 700);
  const QRect bottomRow =
      scrollOverlayPillRect(bounds, bottomRegion, 3, 0, 132, 40, 12);
  const QImage bottom = paintPill(bounds, {bottomRegion, bottomRow});
  if (countOpaque(bottom, bottomRegion) != 0) {
    error = QStringLiteral("Status pill painted inside a bottom-reaching "
                           "region; it is captured with every frame");
    return false;
  }
  if (countOpaque(bottom, bottomRow) != 0) {
    error = QStringLiteral("Status pill painted over the button row");
    return false;
  }
  if (countOpaque(bottom, bounds) == 0) {
    error = QStringLiteral("Status pill was not drawn at all");
    return false;
  }

  // A mid-screen region leaves the default position outside already; the
  // keep-outs must not disturb it.
  const QRect midRegion(0, 100, 1200, 600);
  const QRect midRow =
      scrollOverlayPillRect(bounds, midRegion, 3, 0, 132, 40, 12);
  const QImage mid = paintPill(bounds, {midRegion, midRow});
  if (countOpaque(mid, midRegion) != 0) {
    error = QStringLiteral("Status pill painted inside a mid-screen region");
    return false;
  }
  if (countOpaque(mid, midRow) != 0) {
    error = QStringLiteral("Status pill painted over the button row");
    return false;
  }

  // The editor keeps the bottom-center position when nothing is kept out.
  QImage editor(bounds.size(), QImage::Format_ARGB32_Premultiplied);
  editor.fill(Qt::transparent);
  {
    QPainter painter(&editor);
    drawStatusPill(painter, bounds, text);
  }
  const QRect bottomBand(0, bounds.height() - 42, bounds.width(), 42);
  if (countOpaque(editor, bottomBand) == 0) {
    error = QStringLiteral("Editor status pill missing from the bottom band");
    return false;
  }
  return true;
}