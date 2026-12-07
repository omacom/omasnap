/** The scroll status pill rides in a row bound to the button row. */
#include "status-pill-smoke.hpp"

#include "overlay-chrome.hpp"
#include "scroll-capture.hpp"
#include "capture.hpp"

#include <QApplication>
#include <QColor>
#include <QImage>
#include <QPainter>
#include <QRect>
#include <QString>
#include <QSize>
#include <QtTest/qtestmouse.h>

#include <cstdio>

namespace {
int countOpaque(const QImage &img, const QRect &where) {
  int n = 0;
  for (int y = where.top(); y <= where.bottom(); ++y)
    for (int x = where.left(); x <= where.right(); ++x)
      if (img.pixelColor(x, y).alpha() > 0)
        ++n;
  return n;
}

constexpr int kMinRegion = 32;
constexpr int kChromeStrip = 40 + 18 + 12 + 30 + 12;

/// The panel's reserveChromeStrip: the chrome strip (button row + status
/// row) is reserved on the side it settles on, so a tall region that starts
/// near the top gets its space above — the case the bottom-only trim
/// missed, which clamped the row and the status line inside the region.
QRect reserveRegion(const QRect &bounds, QRect region) {
  if (region.bottom() > bounds.height() - kChromeStrip &&
      region.top() < kChromeStrip) {
    if (region.height() - kChromeStrip >= kMinRegion)
      region.setBottom(bounds.height() - kChromeStrip);
    else if (region.top() == 0 &&
             region.height() >= kChromeStrip + kMinRegion)
      region.setTop(kChromeStrip);
  }
  return region;
}

/// The pill slot for a phase's button row over a (already trimmed) region,
/// as the panel computes it: the row settles beside the region, and the
/// pill rides bound to that row.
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

bool checkSlot(const QRect &bounds, QRect region, int rowCount,
               QString &error) {
  region = reserveRegion(bounds, region);
  const QRect pill = pillSlot(bounds, region, rowCount);
  if (pill.intersects(region)) {
    error = QStringLiteral("Status pill enters the capture region");
    return false;
  }
  for (int index = 0; index < rowCount; ++index) {
    const QRect button =
        scrollOverlayPillRect(bounds, region, rowCount, index, 132, 40, 12);
    if (pill.intersects(button) || button.intersects(region)) {
      error = QStringLiteral("Status pill or button row collides");
      return false;
    }
  }
  if (pill.x() < 12 || pill.right() > bounds.width() - 12 ||
      pill.y() < 12 || pill.bottom() > bounds.height() - 12) {
    error = QStringLiteral("Status pill leaves the surface");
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

  // The bottom-reaching region from the bug: the strip is reserved below it,
  // the row and the pill ride below, clear of both.
  const QRect bottomRegion(0, 200, 1200, 700);
  if (!checkSlot(bounds, bottomRegion, 3, error))
    return false;

  // A tall region starting near the top: the strip is reserved above it, so
  // the row and the status line stay out of the capture (found in testing:
  // trimming only the bottom clamped both inside the region and captured).
  const QRect tallTopRegion(0, 30, 1200, 870);
  if (!checkSlot(bounds, tallTopRegion, 3, error)) {
    std::fprintf(stderr, "ERR tallTop: %s\n", error.toUtf8().constData());
    return false;
  }
  const QRect tallNarrowTopRegion(0, 12, 632, 770);
  if (!checkSlot(bounds, tallNarrowTopRegion, 3, error))
    return false;

  // A full-surface selection: trimmed for both rows below it.
  const QRect fullRegion(0, 0, 1200, 900);
  if (!checkSlot(bounds, fullRegion, 3, error))
    return false;

  // A region selected mid-screen and dragged to the bottom with a grip:
  // reserveChromeStrip re-runs after the edit, trimming it so the chrome
  // stays below (found in review: without the re-trim the +42 check moved
  // the buttons inside the edited region).
  const QRect gripRegion(0, 0, 1200, 799);
  if (!checkSlot(bounds, gripRegion, 3, error))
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

  // A real grip edit on a live panel: select mid-screen, drag the bottom
  // grip to the screen's bottom edge. The panel must re-trim the region so
  // the chrome stays outside the edited region — this is what guards the
  // reserveChromeStrip call in applyGrip (a copied helper would pass even
  // without it).
  {
    MonitorInfo monitor;
    monitor.geometry = QRect(0, 0, 1200, 900);
    monitor.scale = 1;
    ScrollCapturePanel panel(monitor, nullptr, nullptr);
    panel.resize(1200, 900);
    panel.region_ = QRect(0, 0, 1200, 700);
    panel.phase_ = ScrollCapturePanel::Phase::Selected;
    panel.show();
    application.processEvents();
    // Bottom-right grip arm: QRect(1183, 701, 34x16).
    QTest::mousePress(&panel, Qt::LeftButton, Qt::KeyboardModifiers(),
                      QPoint(1190, 709));
    QTest::mouseMove(&panel, QPoint(1190, 799));
    QTest::mouseRelease(&panel, Qt::LeftButton, Qt::KeyboardModifiers(),
                        QPoint(1190, 799));
    application.processEvents();
    if (panel.region_.bottom() != 900 - kChromeStrip) {
      error = QStringLiteral("Grip edit did not re-trim the region: bottom is %1")
                  .arg(panel.region_.bottom());
      return false;
    }
    // the four mode buttons plus Cancel, per modeButtonRect
    for (int index = 0; index < 5; ++index) {
      const QRect button = panel.modeButtonRect(index);
      if (button.intersects(panel.region_)) {
        error = QStringLiteral("Mode button painted inside the edited region");
        return false;
      }
    }
  }

  // The editor keeps the bottom-center position when nothing places it.
  QImage editor(bounds.size(), QImage::Format_ARGB32_Premultiplied);
  editor.fill(Qt::transparent);
  {
    QPainter painter(&editor);
    drawStatusPill(painter, bounds,
                   QStringLiteral("Auto-scrolling\u2026 \u00b7 keep the "
                                  "pointer still \u00b7 Done stitches it"));
  }
  const QRect bottomBand(0, bounds.height() - 42, bounds.width(), 42);
  if (countOpaque(editor, bottomBand) == 0) {
    error = QStringLiteral("Editor status pill missing from the bottom band");
    return false;
  }
  return true;
}