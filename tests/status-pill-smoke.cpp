/** The scroll status pill rides in a row bound to the button row. */
#include "status-pill-smoke.hpp"

#include "overlay-chrome.hpp"
#include "scroll-capture.hpp"

#include <QApplication>
#include <QColor>
#include <QImage>
#include <QPainter>
#include <QRect>
#include <QString>
#include <QSize>

namespace {
int countOpaque(const QImage &img, const QRect &where) {
  int n = 0;
  for (int y = where.top(); y <= where.bottom(); ++y)
    for (int x = where.left(); x <= where.right(); ++x)
      if (img.pixelColor(x, y).alpha() > 0)
        ++n;
  return n;
}

/// The pill slot for a phase's button row, as the panel computes it.
QRect pillSlot(const QRect &bounds, const QRect &region, int rowCount) {
  const QSize pillSize = statusPillSize(
      QStringLiteral("Auto-scrolling\u2026 \u00b7 keep the pointer still \u00b7 "
                     "Done stitches it"));
  const QRect first =
      scrollOverlayPillRect(bounds, region, rowCount, 0, 132, 40, 12);
  const QRect last =
      scrollOverlayPillRect(bounds, region, rowCount, rowCount - 1, 132, 40,
                            12);
  return statusPillSlot(bounds, region, first.united(last), pillSize);
}

bool checkSlot(const QRect &bounds, const QRect &region, int rowCount,
               QString &error) {
  const QRect pill = pillSlot(bounds, region, rowCount);
  if (pill.intersects(region)) {
    error = QStringLiteral("Status pill slot intersects the capture region");
    return false;
  }
  for (int index = 0; index < rowCount; ++index) {
    const QRect button =
        scrollOverlayPillRect(bounds, region, rowCount, index, 132, 40, 12);
    if (pill.intersects(button)) {
      error = QStringLiteral("Status pill slot covers a control button");
      return false;
    }
  }
  if (pill.x() < 12 || pill.right() > bounds.width() - 12 ||
      pill.y() < 12 || pill.bottom() > bounds.height() - 12) {
    error = QStringLiteral("Status pill slot leaves the surface");
    return false;
  }
  QImage img(bounds.size(), QImage::Format_ARGB32_Premultiplied);
  img.fill(Qt::transparent);
  {
    QPainter painter(&img);
    drawStatusPillAt(painter, pill,
                     QStringLiteral("Auto-scrolling\u2026 \u00b7 keep the "
                                    "pointer still \u00b7 Done stitches it"));
  }
  if (countOpaque(img, region) != 0) {
    error = QStringLiteral("Status pill painted inside the capture region");
    return false;
  }
  if (countOpaque(img, bounds) == 0) {
    error = QStringLiteral("Status pill was not drawn at all");
    return false;
  }
  return true;
}
} // namespace

bool runStatusPillSmoke(QApplication &application, QString &error) {
  Q_UNUSED(application)
  const QRect bounds(0, 0, 1200, 900);
  const QString text =
      QStringLiteral("Auto-scrolling\u2026 \u00b7 keep the pointer still \u00b7 "
                     "Done stitches it");

  // The bottom-reaching region from the bug: the button row is pushed above
  // the region, and the pill rides above it — clear of both.
  const QRect bottomRegion(0, 200, 1200, 700);
  if (!checkSlot(bounds, bottomRegion, 3, error))
    return false;

  // A full-surface selection: the region is trimmed for the button and
  // status rows, so both sit below it and stay on screen.
  const QRect trimmedRegion(0, 0, 1200, 900 - (40 + 18 + 12 + 30 + 12));
  if (!checkSlot(bounds, trimmedRegion, 3, error))
    return false;

  // A mid-screen region: the row below it keeps the same guarantees.
  const QRect midRegion(0, 100, 1200, 600);
  if (!checkSlot(bounds, midRegion, 3, error))
    return false;

  // A narrow region on the right edge: the pill is clamped with the row,
  // never pushed off-screen.
  const QRect narrowRegion(900, 100, 300, 600);
  if (!checkSlot(bounds, narrowRegion, 5, error))
    return false;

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