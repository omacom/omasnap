/** The scroll status pill joins the button row, clear of the region. */
#include "status-pill-smoke.hpp"

#include "overlay-chrome.hpp"
#include "scroll-capture.hpp"

#include <QApplication>
#include <QColor>
#include <QImage>
#include <QPainter>
#include <QRect>
#include <QString>
#include <QVector>

namespace {
int countOpaque(const QImage &img, const QRect &where) {
  int n = 0;
  for (int y = where.top(); y <= where.bottom(); ++y)
    for (int x = where.left(); x <= where.right(); ++x)
      if (img.pixelColor(x, y).alpha() > 0)
        ++n;
  return n;
}

/// The pill slot as the scroll panel computes it: last member of the button
/// row, which scrollOverlayPillRect lays out clear of the region.
QRect pillSlot(const QRect &bounds, const QRect &region, int rowCount) {
  const QSize pillSize = statusPillSize(
      QStringLiteral("Auto-scrolling\u2026 \u00b7 keep the pointer still \u00b7 "
                     "Done stitches it"));
  return scrollOverlayPillRect(bounds, region, rowCount, rowCount,
                               pillSize.width(), 40, 12)
      .adjusted(0, (40 - pillSize.height()) / 2, 0, 0);
}
} // namespace

bool runStatusPillSmoke(QApplication &application, QString &error) {
  Q_UNUSED(application)
  const QRect bounds(0, 0, 1200, 900);
  const QString text =
      QStringLiteral("Auto-scrolling\u2026 \u00b7 keep the pointer still \u00b7 "
                     "Done stitches it");

  // The bottom-reaching region from the bug: the button row is pushed above
  // the region, and the pill rides in that row — never in the region
  // (captured with every frame) and never over the buttons.
  const QRect bottomRegion(0, 200, 1200, 700);
  const int rowCount = 3;
  const QRect pill = pillSlot(bounds, bottomRegion, rowCount);
  if (pill.intersects(bottomRegion)) {
    error = QStringLiteral("Status pill slot intersects the capture region");
    return false;
  }
  for (int index = 0; index < rowCount; ++index) {
    const QRect button =
        scrollOverlayPillRect(bounds, bottomRegion, rowCount, index, 132, 40,
                              12);
    if (pill.intersects(button)) {
      error = QStringLiteral("Status pill slot covers a control button");
      return false;
    }
  }
  QImage bottomImg(bounds.size(), QImage::Format_ARGB32_Premultiplied);
  bottomImg.fill(Qt::transparent);
  {
    QPainter painter(&bottomImg);
    drawStatusPillAt(painter, pill, text);
  }
  if (countOpaque(bottomImg, bottomRegion) != 0) {
    error = QStringLiteral("Status pill painted inside the capture region");
    return false;
  }
  for (int index = 0; index < rowCount; ++index) {
    const QRect button =
        scrollOverlayPillRect(bounds, bottomRegion, rowCount, index, 132, 40,
                              12);
    if (countOpaque(bottomImg, button) != 0) {
      error = QStringLiteral("Status pill painted over a control button");
      return false;
    }
  }

  // A mid-screen region: the row below it keeps the same guarantees.
  const QRect midRegion(0, 100, 1200, 600);
  const QRect midPill = pillSlot(bounds, midRegion, rowCount);
  if (midPill.intersects(midRegion)) {
    error = QStringLiteral("Status pill slot intersects a mid-screen region");
    return false;
  }

  // The editor keeps the bottom-center position when nothing places it.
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