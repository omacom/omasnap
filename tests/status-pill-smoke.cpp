#include "status-pill-smoke.hpp"

#include "capture.hpp"
#include "overlay-chrome.hpp"
#include "scroll-capture.hpp"

#include <QApplication>
#include <QImage>
#include <QPainter>
#include <QtTest/qtestmouse.h>

bool runStatusPillSmoke(QApplication &application, QString &error) {
  const QRect bounds(0, 0, 1200, 900);
  MonitorInfo monitor;
  monitor.geometry = bounds;
  monitor.scale = 1;
  ScrollCapturePanel panel(monitor, nullptr, nullptr);
  panel.resize(bounds.size());
  panel.show();
  application.processEvents();

  const QString status = QStringLiteral(
      "Auto-scrolling… · keep the pointer still · Done stitches it");
  for (const QRect &selection :
       {QRect(0, 200, 1200, 700), QRect(0, 30, 1200, 870),
        QRect(0, 12, 632, 770), bounds, QRect(0, 100, 1200, 600),
        QRect(900, 100, 300, 600)}) {
    panel.begin(selection);
    for (const auto phase : {ScrollCapturePanel::Phase::Selected,
                             ScrollCapturePanel::Phase::Capturing}) {
      panel.phase_ = phase;
      panel.setStatus({});
      const QImage withoutStatus = panel.grab().toImage();
      panel.setStatus(status);
      const QImage withStatus = panel.grab().toImage();
      if (withoutStatus.copy(panel.region_) != withStatus.copy(panel.region_)) {
        error = QStringLiteral("Status pill painted inside the capture region");
        return false;
      }
      const auto buttons =
          phase == ScrollCapturePanel::Phase::Selected
              ? panel.modeButtonRect(0).united(panel.selectedCancelButtonRect())
              : panel.doneButtonRect().united(panel.cancelButtonRect());
      if (buttons.intersects(panel.region_) ||
          withoutStatus.copy(buttons) != withStatus.copy(buttons) ||
          withoutStatus == withStatus) {
        error = QStringLiteral("Scroll status is missing or covers a control");
        return false;
      }
    }
  }

  panel.resize(640, 250);
  panel.begin(QRect(0, 110, 640, 61));
  panel.phase_ = ScrollCapturePanel::Phase::Capturing;
  panel.setStatus({});
  const QImage withoutStatus = panel.grab().toImage();
  panel.setStatus(status);
  if (panel.grab().toImage() != withoutStatus) {
    error = QStringLiteral("Painted a status pill when neither slot was clear");
    return false;
  }
  panel.resize(bounds.size());

  const auto drag = [&](QPoint from, QPoint to) {
    QTest::mousePress(&panel, Qt::LeftButton, Qt::NoModifier, from);
    QTest::mouseMove(&panel, to);
    QTest::mouseRelease(&panel, Qt::LeftButton, Qt::NoModifier, to);
  };
  panel.begin(QRect(0, 0, 1200, 700));
  drag(QPoint(600, 709), QPoint(600, 799));
  if (panel.region_ != QRect(QPoint(0, 0), QPoint(1199, 788))) {
    error = QStringLiteral("Bottom grip did not stop at the chrome strip");
    return false;
  }

  panel.begin(QRect(0, 200, 1200, 700));
  drag(QPoint(600, 190), QPoint(600, 30));
  if (panel.region_ != QRect(QPoint(0, 112), QPoint(1199, 899))) {
    error = QStringLiteral("Top grip moved the bottom of the region");
    return false;
  }

  panel.begin(QRect(0, 150, 1200, 700));
  const QPoint center = panel.region_.center();
  drag(center, center - QPoint(0, 47));
  if (panel.region_ != QRect(0, 112, 1200, 700)) {
    error = QStringLiteral("Moving the region changed its size");
    return false;
  }

  QImage editor(bounds.size(), QImage::Format_ARGB32_Premultiplied);
  editor.fill(Qt::transparent);
  {
    QPainter painter(&editor);
    drawStatusPill(painter, bounds, status);
  }
  if (editor.pixelColor(bounds.center().x(), bounds.height() - 30).alpha() ==
      0) {
    error = QStringLiteral("Editor status pill missing from the bottom band");
    return false;
  }
  return true;
}
