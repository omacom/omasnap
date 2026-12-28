/** Headless smoke coverage for the select-phase control bar, delayed live
 *  capture, backing-store parity, cancellation safety, and CLI validation. */
#include "delayed-capture-smoke.hpp"

#include "capture.hpp"
#include "delayed-capture.hpp"
#include "editor.hpp"
#include "output-config.hpp"
#include "overlay-dismissal.hpp"
#include "overlay-toast.hpp"
#include "pin-file.hpp"
#include "scroll-capture.hpp"
#include "shortcut-guide.hpp"

#include <LayerShellQt/Window>

#include <QApplication>
#include <QBackingStore>
#include <QColor>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEnterEvent>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QList>
#include <QPaintDevice>
#include <QPainter>
#include <QPair>
#include <QPlainTextEdit>
#include <QPoint>
#include <QPointF>
#include <QPointer>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRect>
#include <QRectF>
#include <QRegion>
#include <QRgb>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QSize>
#include <QStandardPaths>
#include <QStringList>
#include <QTemporaryDir>
#include <QTest>
#include <QThreadPool>
#include <QWindow>
#include <Qt>
#include <QtTypes>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>

namespace {
CaptureData makeSolidCapture(const QColor &fill, const QSize &size = {960, 640}) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("eDP-1");
  capture.monitor.geometry = QRect(QPoint(), size);
  capture.monitor.pixelSize = size;
  capture.monitor.scale = 1.0;
  capture.previewSize = size;
  capture.source = QImage(size, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(fill);
  return capture;
}

CaptureData makeHiDpiOffsetCapture(const QColor &baseFill,
                                   const QSize &previewSize = {960, 640},
                                   qreal scale = 1.5,
                                   const QPoint &origin = {1920, 1080}) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("DP-2");
  capture.monitor.geometry = QRect(origin, previewSize);
  capture.monitor.pixelSize = QSize(qRound(previewSize.width() * scale),
                                    qRound(previewSize.height() * scale));
  capture.monitor.scale = scale;
  capture.previewSize = previewSize;
  capture.source =
      QImage(capture.monitor.pixelSize, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(baseFill);
  return capture;
}

void paintPreviewMarker(CaptureData &capture, const QRectF &previewRect,
                        const QColor &borderColor, const QColor &fillColor) {
  const qreal sx = capture.source.width() /
                   static_cast<qreal>(std::max(1, capture.previewSize.width()));
  const qreal sy = capture.source.height() /
                   static_cast<qreal>(std::max(1, capture.previewSize.height()));
  const QRect native(qRound(previewRect.x() * sx), qRound(previewRect.y() * sy),
                     qRound(previewRect.width() * sx),
                     qRound(previewRect.height() * sy));
  QPainter painter(&capture.source);
  painter.setCompositionMode(QPainter::CompositionMode_Source);
  painter.fillRect(native.adjusted(-6, -6, 6, 6), borderColor);
  painter.fillRect(native, fillColor);
}

bool waitUntil(QApplication &application, const std::function<bool()> &pred,
               int timeoutMs = 2000) {
  QElapsedTimer clock;
  clock.start();
  while (true) {
    if (pred())
      return true;
    if (clock.elapsed() >= timeoutMs)
      return false;
    application.processEvents(QEventLoop::AllEvents, 20);
    QTest::qWait(10);
  }
}

bool runExpectingLastWindowClosed(QApplication &application,
                                  const std::function<void()> &action,
                                  int timeoutMs = 1500) {
  const QSignalSpy lastClosedSpy(&application,
                                 &QGuiApplication::lastWindowClosed);
  bool timedOut = false;
  QTimer watchdog;
  watchdog.setSingleShot(true);
  QObject::connect(&watchdog, &QTimer::timeout, &application, [&] {
    timedOut = true;
    application.quit();
  });
  watchdog.start(timeoutMs);
  if (action)
    QTimer::singleShot(0, &application, action);
  QApplication::exec();
  return !timedOut && lastClosedSpy.count() == 1;
}

bool writeExecutable(const QString &path, const QByteArray &contents) {
  QFile file(path);
  if (!file.open(QIODevice::WriteOnly) ||
      file.write(contents) != contents.size())
    return false;
  file.close();
  return QFile::setPermissions(path, QFileDevice::ReadOwner |
                                         QFileDevice::WriteOwner |
                                         QFileDevice::ExeOwner);
}

QString storedRegionFilePath() {
  const QString runtime = secureRuntimeDirectory();
  return runtime.isEmpty()
             ? QString()
             : QDir(runtime).filePath(QStringLiteral("capture-region"));
}

bool writeStoredRegionFile(const QString &monitor, const QSize &surface,
                           const QRect &region) {
  const QString path = storedRegionFilePath();
  if (path.isEmpty())
    return false;
  QFile file(path);
  if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
    return false;
  const QString line = QStringLiteral("%1 %2 %3 %4 %5 %6 %7")
                           .arg(monitor)
                           .arg(surface.width())
                           .arg(surface.height())
                           .arg(region.x())
                           .arg(region.y())
                           .arg(region.width())
                           .arg(region.height());
  return file.write(line.toUtf8()) >= 0;
}

QString readTextFile(const QString &path) {
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly))
    return {};
  return QString::fromUtf8(file.readAll());
}

qint64 backingStoreStalePixels(QWidget &widget, int slop = 16) {
  if (!widget.backingStore())
    return -1;
  QPaintDevice *device = widget.backingStore()->paintDevice();
  if (!device || device->devType() != QInternal::Image)
    return -1;
  const QImage shown = static_cast<QImage *>(device)->convertToFormat(
      QImage::Format_ARGB32_Premultiplied);
  const QImage fresh = widget.grab().toImage().convertToFormat(
      QImage::Format_ARGB32_Premultiplied);
  if (shown.size() != fresh.size())
    return -1;
  qint64 stale = 0;
  for (int y = 0; y < shown.height(); ++y) {
    const auto *was = reinterpret_cast<const QRgb *>(shown.constScanLine(y));
    const auto *want = reinterpret_cast<const QRgb *>(fresh.constScanLine(y));
    for (int x = 0; x < shown.width(); ++x) {
      if (std::abs(qRed(was[x]) - qRed(want[x])) > slop ||
          std::abs(qGreen(was[x]) - qGreen(want[x])) > slop ||
          std::abs(qBlue(was[x]) - qBlue(want[x])) > slop ||
          std::abs(qAlpha(was[x]) - qAlpha(want[x])) > slop) {
        ++stale;
      }
    }
  }
  return stale;
}

bool checkAllTransparent(const QImage &image, const QString &label,
                         QString &error) {
  const QImage argb = image.convertToFormat(QImage::Format_ARGB32_Premultiplied);
  for (int y = 0; y < argb.height(); ++y) {
    const auto *row = reinterpret_cast<const QRgb *>(argb.constScanLine(y));
    for (int x = 0; x < argb.width(); ++x) {
      if (qAlpha(row[x]) != 0) {
        error = QStringLiteral("%1 had non-zero alpha %2 at (%3,%4)")
                    .arg(label)
                    .arg(qAlpha(row[x]))
                    .arg(x)
                    .arg(y);
        return false;
      }
    }
  }
  return true;
}

bool runSelectBarControlsAndLayoutChecks(QApplication &application,
                                         QString &error) {
  const QColor initialBlue(QStringLiteral("#224488"));

  // 1a. Select-phase control bar buttons, delay cycling, right-click reset,
  //     D hotkey, and Edit toggle.
  {
    CaptureEditor editor(makeSolidCapture(initialBlue),
                         CaptureEditor::CaptureMode::Smart,
                         QuickOutputMode::CopyAndPreview);
    editor.setSuppressSnapshots(true);
    editor.resize(960, 640);
    editor.show();
    if (!QTest::qWaitForWindowExposed(&editor)) {
      error = QStringLiteral("Select bar editor was never exposed");
      return false;
    }
    application.processEvents();

    for (const QString &action :
         {QStringLiteral("select-region"), QStringLiteral("select-window"),
          QStringLiteral("select-screen"), QStringLiteral("select-scroll"),
          QStringLiteral("select-delay"), QStringLiteral("select-annotate"),
          QStringLiteral("select-close")}) {
      if (editor.selectToolbarButtonRectForTest(action).isEmpty()) {
        error = QStringLiteral("Select toolbar missing button: %1").arg(action);
        return false;
      }
    }

    const QPoint delayCenter =
        editor.selectToolbarButtonRectForTest(QStringLiteral("select-delay"))
            .center()
            .toPoint();
    for (const int expected : {3, 5, 10, 0}) {
      QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, delayCenter);
      application.processEvents();
      if (editor.captureDelaySeconds() != expected) {
        error = QStringLiteral("Expected delay %1s after click, got %2s")
                    .arg(expected)
                    .arg(editor.captureDelaySeconds());
        return false;
      }
    }

    QTest::keyClick(&editor, Qt::Key_D);
    application.processEvents();
    if (editor.captureDelaySeconds() != 3) {
      error = QStringLiteral("Expected D key to arm 3s delay, got %1s")
                  .arg(editor.captureDelaySeconds());
      return false;
    }

    const QPoint armedDelayCenter =
        editor.selectToolbarButtonRectForTest(QStringLiteral("select-delay"))
            .center()
            .toPoint();
    QTest::mouseClick(&editor, Qt::RightButton, Qt::NoModifier,
                      armedDelayCenter);
    application.processEvents();
    if (editor.captureDelaySeconds() != 0) {
      error = QStringLiteral("Right-clicking Delay did not reset to 0s");
      return false;
    }

    // Select-bar hover/tooltip incremental repaint parity vs grab() (both
    // initial QEnterEvent off-bar transition and subsequent mouseMove transitions).
    const QPoint offBar(203, 307);
    const QPoint hoverDelay =
        editor.selectToolbarButtonRectForTest(QStringLiteral("select-delay"))
            .center()
            .toPoint();
    const QPoint hoverScreen =
        editor.selectToolbarButtonRectForTest(QStringLiteral("select-screen"))
            .center()
            .toPoint();
    for (const QPoint &pt : {offBar, hoverDelay, hoverScreen, offBar}) {
      QTest::mouseMove(&editor, pt, 10);
      qint64 stale = -1;
      if (!waitUntil(
              application,
              [&] {
                stale = backingStoreStalePixels(editor);
                return stale == 0;
              },
              1000)) {
        if (stale < 0 || !editor.backingStore() ||
            !editor.backingStore()->paintDevice()) {
          error = QStringLiteral(
              "Select bar backing store paint device unavailable for parity check");
          return false;
        }
        QPaintDevice *dev = editor.backingStore()->paintDevice();
        const QImage shown = static_cast<QImage *>(dev)->convertToFormat(
            QImage::Format_ARGB32_Premultiplied);
        const QImage fresh = editor.grab().toImage().convertToFormat(
            QImage::Format_ARGB32_Premultiplied);
        error = QStringLiteral(
                    "Select bar hover/tooltip repaint left %1 stale pixels at "
                    "(%2,%3): shown(50,50)=%4 fresh(50,50)=%5 "
                    "shown(203,307)=%6 fresh(203,307)=%7")
                    .arg(stale)
                    .arg(pt.x())
                    .arg(pt.y())
                    .arg(shown.pixelColor(50, 50).name())
                    .arg(fresh.pixelColor(50, 50).name())
                    .arg(shown.pixelColor(203, 307).name())
                    .arg(fresh.pixelColor(203, 307).name());
        return false;
      }
    }

    const QPoint editCenter =
        editor.selectToolbarButtonRectForTest(QStringLiteral("select-annotate"))
            .center()
            .toPoint();
    QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, editCenter);
    application.processEvents();
    if (!editor.statusForTest().contains(QStringLiteral("enabled"))) {
      error = QStringLiteral("Clicking Edit did not toggle annotate mode: %1")
                  .arg(editor.statusForTest());
      return false;
    }

    // Arming Scroll (S) then choosing Screen (Ctrl+A) or returnToSelect()
    // must clear scrollMode_.
    QTest::keyClick(&editor, Qt::Key_S);
    application.processEvents();
    if (!editor.scrollModeForTest()) {
      error = QStringLiteral("Pressing S did not enable scrollMode_");
      return false;
    }
    QTest::keyClick(&editor, Qt::Key_A, Qt::ControlModifier);
    application.processEvents();
    if (editor.scrollModeForTest() || !editor.editingForTest()) {
      error = QStringLiteral("selectFullscreen() did not clear scrollMode_");
      return false;
    }
    editor.returnToSelectForTest();
    application.processEvents();
    QTest::keyClick(&editor, Qt::Key_S);
    application.processEvents();
    if (!editor.scrollModeForTest()) {
      error = QStringLiteral("Pressing S after returnToSelect() failed");
      return false;
    }
    editor.returnToSelectForTest();
    application.processEvents();
    if (editor.scrollModeForTest()) {
      error = QStringLiteral("returnToSelect() did not clear scrollMode_");
      return false;
    }
    editor.close();
  }

  // 1b. Narrow-width (width = 360) select-bar buttons stay inside rect()
  //     and never overlap each other (even with Delay + Last present).
  {
    const QTemporaryDir runtime;
    if (!runtime.isValid()) {
      error = QStringLiteral("Could not create narrow-bar runtime dir");
      return false;
    }
    const QByteArray oldRuntime = qgetenv("XDG_RUNTIME_DIR");
    const auto restoreRuntime = qScopeGuard([&] {
      if (oldRuntime.isNull())
        qunsetenv("XDG_RUNTIME_DIR");
      else
        qputenv("XDG_RUNTIME_DIR", oldRuntime);
    });
    qputenv("XDG_RUNTIME_DIR", QFile::encodeName(runtime.path()));

    CaptureData narrowCapture = makeSolidCapture(initialBlue, {360, 640});
    if (!writeStoredRegionFile(narrowCapture.monitor.name, {360, 640},
                               {40, 80, 120, 90})) {
      error = QStringLiteral("Could not seed narrow-bar capture-region file");
      return false;
    }

    CaptureEditor editor(narrowCapture, CaptureEditor::CaptureMode::Smart,
                         QuickOutputMode::CopyAndPreview, {}, nullptr, false,
                         5);
    editor.setSuppressSnapshots(true);
    editor.resize(360, 640);
    editor.show();
    if (!waitUntil(application,
                   [&] {
                     return !editor
                                 .selectToolbarButtonRectForTest(
                                     QStringLiteral("select-last"))
                                 .isEmpty();
                   },
                   1500)) {
      error = QStringLiteral("Narrow select bar did not load Last button");
      return false;
    }

    const QRectF bounds(editor.rect());
    QVector<QRectF> buttonRects;
    for (const QString &action :
         {QStringLiteral("select-region"), QStringLiteral("select-window"),
          QStringLiteral("select-screen"), QStringLiteral("select-scroll"),
          QStringLiteral("select-delay"), QStringLiteral("select-annotate"),
          QStringLiteral("select-last"), QStringLiteral("select-close")}) {
      const QRectF r = editor.selectToolbarButtonRectForTest(action);
      if (r.isEmpty() || !bounds.contains(r)) {
        error = QStringLiteral(
                    "Narrow-width (360) select button %1 escaped rect(): %2,%3 %4x%5")
                    .arg(action)
                    .arg(r.x())
                    .arg(r.y())
                    .arg(r.width())
                    .arg(r.height());
        return false;
      }
      for (const QRectF &prev : std::as_const(buttonRects)) {
        if (prev.intersects(r)) {
          error = QStringLiteral(
              "Narrow-width (360) select button %1 overlapped another button")
                      .arg(action);
          return false;
        }
      }
      buttonRects.push_back(r);
    }
    const QImage rendered = editor.grab().toImage();
    if (rendered.isNull()) {
      error = QStringLiteral("Narrow-width select bar grab returned null");
      return false;
    }
    editor.close();
  }

  return true;
}

bool runBasicDelayedFlowChecks(QApplication &application, QString &error) {
  const QColor initialBlue(QStringLiteral("#224488"));
  const QColor freshGreen(QStringLiteral("#22aa44"));

  // Region-first delayed live capture replaces stale pixels with live frame.
  {
    CaptureEditor editor(makeSolidCapture(initialBlue),
                         CaptureEditor::CaptureMode::Region,
                         QuickOutputMode::None, {}, nullptr, false, 3);
    editor.setSuppressSnapshots(true);
    editor.setDelayedTickIntervalForTest(25);
    editor.setDelayedSettleDelayForTest(0);
    std::atomic<int> grabs{0};
    editor.setDelayedCaptureRunnerForTest(
        [&](const MonitorInfo &monitor, CaptureData &out, QString &) {
          ++grabs;
          out = makeSolidCapture(freshGreen, monitor.pixelSize);
          return true;
        });
    editor.resize(960, 640);
    editor.show();
    application.processEvents();

    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(160, 140));
    QTest::mouseMove(&editor, QPoint(420, 320), 10);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(420, 320));
    application.processEvents();

    if (!editor.delayedPanelActiveForTest()) {
      error = QStringLiteral(
          "Delayed capture panel did not start after dragging region");
      return false;
    }
    DelayedCapturePanel *panel = editor.delayedPanelForTest();
    if (panel->pillRectForTest().intersects(QRectF(160, 140, 260, 180))) {
      error = QStringLiteral(
          "Countdown pill overlapped the selected capture region");
      return false;
    }
    if (panel->badgeRectForTest().isEmpty() ||
        panel->badgeRectForTest().intersects(panel->pillRectForTest())) {
      error = QStringLiteral(
          "Prominent countdown badge missing or overlapping control pill");
      return false;
    }

    if (!waitUntil(application, [&] { return editor.editingForTest(); }, 2500)) {
      error = QStringLiteral("Delayed capture did not finish into Edit phase");
      return false;
    }
    if (grabs.load() != 1) {
      error = QStringLiteral("Expected 1 live grab, got %1").arg(grabs.load());
      return false;
    }
    if (editor.currentSelection().toRect() != QRect(160, 140, 260, 180)) {
      error = QStringLiteral("Delayed capture lost region geometry");
      return false;
    }
    const QImage output = editor.renderCurrentOutput();
    if (output.pixelColor(20, 20) != freshGreen) {
      error = QStringLiteral(
          "Delayed capture exported stale pixels instead of fresh live frame");
      return false;
    }
    editor.close();
  }

  // Clicking "Now" snaps immediately without waiting for remaining seconds.
  {
    CaptureEditor editor(makeSolidCapture(initialBlue),
                         CaptureEditor::CaptureMode::Region,
                         QuickOutputMode::None, {}, nullptr, false, 10);
    editor.setSuppressSnapshots(true);
    editor.setDelayedTickIntervalForTest(5000);
    editor.setDelayedSettleDelayForTest(0);
    editor.setDelayedCaptureRunnerForTest(
        [&](const MonitorInfo &monitor, CaptureData &out, QString &) {
          out = makeSolidCapture(freshGreen, monitor.pixelSize);
          return true;
        });
    editor.resize(960, 640);
    editor.show();
    application.processEvents();

    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(120, 120));
    QTest::mouseMove(&editor, QPoint(360, 280), 10);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(360, 280));
    application.processEvents();

    DelayedCapturePanel *panel = editor.delayedPanelForTest();
    if (!panel) {
      error = QStringLiteral("Delayed panel missing before Now click");
      return false;
    }
    QTest::mouseClick(panel, Qt::LeftButton, Qt::NoModifier,
                      panel->nowButtonRectForTest().center().toPoint());
    if (!waitUntil(application, [&] { return editor.editingForTest(); }, 1500)) {
      error = QStringLiteral("Clicking Now did not immediately capture");
      return false;
    }
    editor.close();
  }

  // Clicking Cancel aborts countdown and returns cleanly to Select.
  {
    CaptureEditor editor(makeSolidCapture(initialBlue),
                         CaptureEditor::CaptureMode::Region,
                         QuickOutputMode::None, {}, nullptr, false, 10);
    editor.setSuppressSnapshots(true);
    editor.setDelayedTickIntervalForTest(5000);
    editor.setDelayedSettleDelayForTest(0);
    editor.resize(960, 640);
    editor.show();
    application.processEvents();

    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(120, 120));
    QTest::mouseMove(&editor, QPoint(360, 280), 10);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(360, 280));
    application.processEvents();

    DelayedCapturePanel *panel = editor.delayedPanelForTest();
    if (!panel) {
      error = QStringLiteral("Delayed panel missing before Cancel click");
      return false;
    }
    QTest::mouseClick(panel, Qt::LeftButton, Qt::NoModifier,
                      panel->cancelButtonRectForTest().center().toPoint());
    application.processEvents();
    if (editor.delayedPanelActiveForTest() || !editor.selectingForTest() ||
        editor.captureDelaySeconds() != 10) {
      error = QStringLiteral(
          "Cancel did not cleanly return to Select with delay preserved");
      return false;
    }
    editor.close();
  }

  // Pointer entering the countdown badge shifts it toward the approach origin.
  {
    CaptureEditor editor(makeSolidCapture(initialBlue),
                         CaptureEditor::CaptureMode::Fullscreen,
                         QuickOutputMode::None, {}, nullptr, false, 10);
    editor.setSuppressSnapshots(true);
    editor.setDelayedTickIntervalForTest(5000);
    editor.setDelayedSettleDelayForTest(0);
    editor.resize(960, 640);
    editor.show();
    if (!waitUntil(application,
                   [&] { return editor.delayedPanelActiveForTest(); }, 1500)) {
      error = QStringLiteral(
          "Fullscreen delayed capture panel did not start for dodge test");
      return false;
    }

    DelayedCapturePanel *panel = editor.delayedPanelForTest();
    const QPointF initialCenter = panel->badgeRectForTest().center();
    if (std::abs(initialCenter.x() - 480.0) > 2.0 ||
        std::abs(initialCenter.y() - 320.0) > 2.0) {
      error = QStringLiteral("Expected centered badge at (480, 320)");
      return false;
    }

    panel->handlePointerPositionForTest(QPointF(140, 320));
    panel->handlePointerPositionForTest(QPointF(260, 320));
    panel->handlePointerPositionForTest(QPointF(460, 320));
    application.processEvents();

    if (panel->badgeTargetForTest().x() >= 360.0) {
      error = QStringLiteral(
                  "Expected badge target to dodge left toward approach origin, "
                  "got x=%1")
                  .arg(panel->badgeTargetForTest().x());
      return false;
    }

    if (!waitUntil(
            application,
            [&] {
              const QRectF current = panel->badgeRectForTest();
              return !current.isEmpty() && current.center().x() < 360.0 &&
                     !current.contains(QPointF(460, 320));
            },
            1000)) {
      error = QStringLiteral(
                  "Badge did not animate out from under pointer (x=%1)")
                  .arg(panel->badgeRectForTest().center().x());
      return false;
    }

    const QRectF shifted = panel->badgeRectForTest();
    if (shifted.isEmpty() || shifted.intersects(panel->pillRectForTest())) {
      error = QStringLiteral(
          "Dodged countdown badge disappeared or overlapped control pill");
      return false;
    }
    editor.close();
  }

  return true;
}

bool runHiDpiOffsetAndTransformCheck(QApplication &application,
                                     QString &error) {
  const QColor staleBlue(QStringLiteral("#223355"));
  const QColor freshBase(QStringLiteral("#112233"));
  const QColor sentinelRed(QStringLiteral("#cc2244"));
  const QColor regionGreen(QStringLiteral("#22aa44"));
  const QColor windowGold(QStringLiteral("#ddaa22"));
  const QColor cornerCyan(QStringLiteral("#33ccff"));
  const QRectF previewRegion(100, 120, 240, 160);
  const QRect windowRect(420, 220, 300, 200);

  const auto makeRichFresh = [&](const QSize &previewSize,
                                 const QRectF &regionMarker) {
    CaptureData fresh = makeHiDpiOffsetCapture(freshBase, previewSize, 1.5,
                                               {1920, 1080});
    paintPreviewMarker(fresh, regionMarker, sentinelRed, regionGreen);
    paintPreviewMarker(fresh, QRectF(windowRect), sentinelRed, windowGold);
    paintPreviewMarker(fresh,
                       QRectF(previewSize.width() - 40,
                              previewSize.height() - 40, 40, 40),
                       sentinelRed, cornerCyan);
    return fresh;
  };

  // Region delayed capture at 1.5x + offset (1920, 1080), both 1:1 widget and
  // mismatched widget size (480x320 over 960x640 preview).
  for (const QSize &widgetSize : {QSize(960, 640), QSize(480, 320)}) {
    CaptureData initial = makeHiDpiOffsetCapture(staleBlue);
    CaptureEditor editor(initial, CaptureEditor::CaptureMode::Region,
                         QuickOutputMode::None, {}, nullptr, false, 3);
    editor.setSuppressSnapshots(true);
    editor.setDelayedTickIntervalForTest(20);
    editor.setDelayedSettleDelayForTest(0);
    editor.setDelayedCaptureRunnerForTest(
        [&](const MonitorInfo &monitor, CaptureData &out, QString &) {
          if (monitor.geometry != QRect(1920, 1080, 960, 640) ||
              monitor.pixelSize != QSize(1440, 960) ||
              !qFuzzyCompare(monitor.scale, 1.5))
            return false;
          out = makeRichFresh({960, 640}, previewRegion);
          return true;
        });
    editor.resize(widgetSize);
    editor.show();
    application.processEvents();

    const qreal wx = widgetSize.width() / 960.0;
    const qreal wy = widgetSize.height() / 640.0;
    const QPoint p0(qRound(previewRegion.left() * wx),
                    qRound(previewRegion.top() * wy));
    const QPoint p1(qRound(previewRegion.right() * wx),
                    qRound(previewRegion.bottom() * wy));
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, p0);
    QTest::mouseMove(&editor, p1, 10);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, p1);

    if (!waitUntil(application, [&] { return editor.editingForTest(); }, 2500)) {
      error = QStringLiteral("1.5x offset Region delayed capture did not finish");
      return false;
    }
    if (editor.currentSelection().toRect() != previewRegion.toRect()) {
      error = QStringLiteral("1.5x offset Region selection drifted: %1,%2 %3x%4")
                  .arg(editor.currentSelection().x())
                  .arg(editor.currentSelection().y())
                  .arg(editor.currentSelection().width())
                  .arg(editor.currentSelection().height());
      return false;
    }
    const QImage output = editor.renderCurrentOutput();
    if (output.size() != QSize(360, 240) ||
        output.pixelColor(0, 0) != regionGreen ||
        output.pixelColor(180, 120) != regionGreen ||
        output.pixelColor(359, 239) != regionGreen) {
      error = QStringLiteral(
          "1.5x offset Region output wrong size (%1x%2) or shifted crop")
                  .arg(output.width())
                  .arg(output.height());
      return false;
    }
    editor.close();
  }

  // Window delayed capture at 1.5x + offset (1920, 1080).
  {
    CaptureData initial = makeHiDpiOffsetCapture(staleBlue);
    initial.windows = {{windowRect, QStringLiteral("w1"),
                        QStringLiteral("Target"), QStringLiteral("app")}};
    CaptureEditor editor(initial, CaptureEditor::CaptureMode::Window,
                         QuickOutputMode::None, {}, nullptr, false, 3);
    editor.setSuppressSnapshots(true);
    editor.setDelayedTickIntervalForTest(20);
    editor.setDelayedSettleDelayForTest(0);
    editor.setDelayedCaptureRunnerForTest(
        [&](const MonitorInfo &, CaptureData &out, QString &) {
          out = makeRichFresh({960, 640}, previewRegion);
          return true;
        });
    editor.resize(960, 640);
    editor.show();
    application.processEvents();

    QTest::mouseMove(&editor, windowRect.center(), 10);
    QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                      windowRect.center());
    if (!waitUntil(application, [&] { return editor.editingForTest(); }, 2500)) {
      error = QStringLiteral("1.5x offset Window delayed capture did not finish");
      return false;
    }
    if (editor.currentSelection().toRect() != windowRect) {
      error = QStringLiteral("1.5x offset Window lost selection rect");
      return false;
    }
    const QImage output = editor.renderCurrentOutput();
    if (output.size() != QSize(450, 300) ||
        output.pixelColor(0, 0) != windowGold ||
        output.pixelColor(449, 299) != windowGold) {
      error = QStringLiteral(
          "1.5x offset Window output wrong size (%1x%2) or wrong pixels")
                  .arg(output.width())
                  .arg(output.height());
      return false;
    }
    editor.close();
  }

  // Fullscreen delayed capture at 1.5x + offset (1920, 1080).
  {
    CaptureData initial = makeHiDpiOffsetCapture(staleBlue);
    CaptureEditor editor(initial, CaptureEditor::CaptureMode::Fullscreen,
                         QuickOutputMode::None, {}, nullptr, false, 3);
    editor.setSuppressSnapshots(true);
    editor.setDelayedTickIntervalForTest(20);
    editor.setDelayedSettleDelayForTest(0);
    editor.setDelayedCaptureRunnerForTest(
        [&](const MonitorInfo &, CaptureData &out, QString &) {
          out = makeRichFresh({960, 640}, previewRegion);
          return true;
        });
    editor.resize(960, 640);
    editor.show();
    if (!waitUntil(application, [&] { return editor.editingForTest(); }, 2500)) {
      error = QStringLiteral(
          "1.5x offset Fullscreen delayed capture did not finish");
      return false;
    }
    const QImage output = editor.renderCurrentOutput();
    if (output.size() != QSize(1440, 960) ||
        output.pixelColor(180, 210) != regionGreen ||
        output.pixelColor(1420, 940) != cornerCyan) {
      error = QStringLiteral(
          "1.5x offset Fullscreen output wrong size (%1x%2) or wrong pixels")
                  .arg(output.width())
                  .arg(output.height());
      return false;
    }
    editor.close();
  }

  // Resolution / previewSize change mid-countdown (+ DelayedCapturePanel resize).
  {
    CaptureData initial = makeHiDpiOffsetCapture(staleBlue, {960, 640}, 1.5);
    CaptureEditor editor(initial, CaptureEditor::CaptureMode::Region,
                         QuickOutputMode::None, {}, nullptr, false, 10);
    editor.setSuppressSnapshots(true);
    editor.setDelayedTickIntervalForTest(5000);
    editor.setDelayedSettleDelayForTest(0);
    const QRectF rescaledExpected(160.0 * 1280.0 / 960.0, 120.0 * 800.0 / 640.0,
                                  240.0 * 1280.0 / 960.0,
                                  180.0 * 800.0 / 640.0);
    editor.setDelayedCaptureRunnerForTest(
        [&](const MonitorInfo &, CaptureData &out, QString &) {
          out = makeRichFresh({1280, 800}, rescaledExpected);
          return true;
        });
    editor.resize(960, 640);
    editor.show();
    application.processEvents();

    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(160, 120));
    QTest::mouseMove(&editor, QPoint(400, 300), 10);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(400, 300));
    application.processEvents();
    if (!editor.delayedPanelActiveForTest()) {
      error = QStringLiteral(
          "Delayed panel did not start before mid-countdown resize");
      return false;
    }

    editor.resize(1280, 800);
    application.processEvents();
    DelayedCapturePanel *panel = editor.delayedPanelForTest();
    if (!panel || panel->size() != QSize(1280, 800) ||
        !QRectF(panel->rect()).contains(panel->pillRectForTest())) {
      error = QStringLiteral("DelayedCapturePanel did not adapt to resize");
      return false;
    }
    QTest::mouseClick(panel, Qt::LeftButton, Qt::NoModifier,
                      panel->nowButtonRectForTest().center().toPoint());
    if (!waitUntil(application, [&] { return editor.editingForTest(); }, 2000)) {
      error = QStringLiteral(
          "Mid-countdown resolution change capture did not finish");
      return false;
    }
    const QRectF actualSel = editor.currentSelection();
    if (std::abs(actualSel.x() - rescaledExpected.x()) > 1.5 ||
        std::abs(actualSel.y() - rescaledExpected.y()) > 1.5 ||
        std::abs(actualSel.width() - rescaledExpected.width()) > 1.5 ||
        std::abs(actualSel.height() - rescaledExpected.height()) > 1.5) {
      error = QStringLiteral(
                  "Mid-countdown previewSize change did not rescale selection: "
                  "%1,%2 %3x%4")
                  .arg(actualSel.x())
                  .arg(actualSel.y())
                  .arg(actualSel.width())
                  .arg(actualSel.height());
      return false;
    }
    const QImage output = editor.renderCurrentOutput();
    if (output.size() != QSize(480, 338) ||
        output.pixelColor(240, 169) != regionGreen) {
      error = QStringLiteral(
          "Mid-countdown resolution change crop wrong size (%1x%2) or pixels")
                  .arg(output.width())
                  .arg(output.height());
      return false;
    }
    editor.close();
  }

  // parseMonitor odd-transform pixelSize swap via probeFocusedMonitor().
  {
    QTemporaryDir binDir;
    if (!binDir.isValid()) {
      error = QStringLiteral("Could not create hyprctl mock dir");
      return false;
    }
    const QString fakeHyprctl =
        binDir.filePath(QStringLiteral("hyprctl"));
    const QByteArray script = QByteArrayLiteral(
        "#!/usr/bin/env bash\n"
        "if [[ \"$1 $2\" == \"monitors -j\" ]]; then\n"
        "  printf '%s\\n' "
        "'[{\"focused\":true,\"scale\":1.5,\"width\":1440,\"height\":960,"
        "\"transform\":1,\"name\":\"DP-2\",\"x\":1920,\"y\":1080,"
        "\"activeWorkspace\":{\"id\":4}}]'\n"
        "  exit 0\n"
        "fi\n"
        "printf '[]\\n'\n");
    if (!writeExecutable(fakeHyprctl, script)) {
      error = QStringLiteral("Could not write fake hyprctl for transform test");
      return false;
    }
    const QByteArray oldPath = qgetenv("PATH");
    const auto restorePath = qScopeGuard([&] { qputenv("PATH", oldPath); });
    qputenv("PATH", QFile::encodeName(binDir.path()) + ':' + oldPath);

    MonitorInfo rotated;
    QString probeError;
    if (!probeFocusedMonitor(rotated, probeError, 2000)) {
      error = QStringLiteral("probeFocusedMonitor failed: %1").arg(probeError);
      return false;
    }
    if (rotated.name != QStringLiteral("DP-2") ||
        rotated.geometry != QRect(1920, 1080, 640, 960) ||
        rotated.pixelSize != QSize(960, 1440) ||
        !qFuzzyCompare(rotated.scale, 1.5) || rotated.workspaceId != 4) {
      error = QStringLiteral(
                  "Odd-transform parseMonitor mismatch: geom=%1,%2 %3x%4 "
                  "pixel=%5x%6")
                  .arg(rotated.geometry.x())
                  .arg(rotated.geometry.y())
                  .arg(rotated.geometry.width())
                  .arg(rotated.geometry.height())
                  .arg(rotated.pixelSize.width())
                  .arg(rotated.pixelSize.height());
      return false;
    }
  }

  return true;
}

bool runWindowSmartFullscreenAndQuickOutputCheck(QApplication &application,
                                                 QString &error) {
  const QColor initialBlue(QStringLiteral("#224488"));
  const QColor freshGreen(QStringLiteral("#22aa44"));
  const QRect windowRect(140, 120, 280, 200);

  // 1. Window mode delayed capture: Cancel preserves windowMode_ and refreshes
  //    hover; completion captures windowRect.
  {
    CaptureData initial = makeSolidCapture(initialBlue);
    initial.windows = {{windowRect, QStringLiteral("w1"),
                        QStringLiteral("Win"), QStringLiteral("term")}};
    CaptureEditor editor(initial, CaptureEditor::CaptureMode::Window,
                         QuickOutputMode::None, {}, nullptr, false, 10);
    editor.setSuppressSnapshots(true);
    editor.setDelayedTickIntervalForTest(5000);
    editor.setDelayedSettleDelayForTest(0);
    editor.setDelayedCaptureRunnerForTest(
        [&](const MonitorInfo &monitor, CaptureData &out, QString &) {
          out = makeSolidCapture(freshGreen, monitor.pixelSize);
          return true;
        });
    editor.resize(960, 640);
    editor.show();
    application.processEvents();

    QTest::mouseMove(&editor, windowRect.center(), 10);
    QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                      windowRect.center());
    application.processEvents();
    DelayedCapturePanel *panel = editor.delayedPanelForTest();
    if (!panel) {
      error = QStringLiteral("Window delayed capture did not open panel");
      return false;
    }
    QTest::mouseClick(panel, Qt::LeftButton, Qt::NoModifier,
                      panel->cancelButtonRectForTest().center().toPoint());
    application.processEvents();
    if (editor.delayedPanelActiveForTest() || !editor.selectingForTest() ||
        !editor.windowModeForTest()) {
      error = QStringLiteral(
          "Cancelling Window delayed capture did not preserve Window mode");
      return false;
    }

    QTest::mouseMove(&editor, QPoint(windowRect.center().x() + 5,
                                     windowRect.center().y() + 5),
                     10);
    QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                      windowRect.center());
    application.processEvents();
    panel = editor.delayedPanelForTest();
    if (!panel) {
      error = QStringLiteral("Second Window delayed capture did not open panel");
      return false;
    }
    QTest::mouseClick(panel, Qt::LeftButton, Qt::NoModifier,
                      panel->nowButtonRectForTest().center().toPoint());
    if (!waitUntil(application, [&] { return editor.editingForTest(); }, 2000)) {
      error = QStringLiteral("Window delayed capture did not complete");
      return false;
    }
    if (editor.currentSelection().toRect() != windowRect ||
        editor.renderCurrentOutput().pixelColor(10, 10) != freshGreen) {
      error = QStringLiteral(
          "Window delayed capture lost rect or fresh pixels");
      return false;
    }
    editor.close();
  }

  // 2. Smart mode delayed capture: click-window (plus cancel preserves Smart),
  //    click-empty-monitor, and drag-region.
  {
    CaptureData initial = makeSolidCapture(initialBlue);
    initial.windows = {{windowRect, QStringLiteral("w1"),
                        QStringLiteral("Win"), QStringLiteral("term")}};

    // 2a. Smart click-window + Cancel preserves smartMode_ + complete.
    {
      CaptureEditor editor(initial, CaptureEditor::CaptureMode::Smart,
                           QuickOutputMode::None, {}, nullptr, false, 10);
      editor.setSuppressSnapshots(true);
      editor.setDelayedTickIntervalForTest(5000);
      editor.setDelayedSettleDelayForTest(0);
      editor.setDelayedCaptureRunnerForTest(
          [&](const MonitorInfo &monitor, CaptureData &out, QString &) {
            out = makeSolidCapture(freshGreen, monitor.pixelSize);
            return true;
          });
      editor.resize(960, 640);
      editor.show();
      application.processEvents();

      QTest::mouseMove(&editor, windowRect.center(), 10);
      QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                        windowRect.center());
      application.processEvents();
      DelayedCapturePanel *panel = editor.delayedPanelForTest();
      if (!panel) {
        error = QStringLiteral("Smart click-window did not start delay panel");
        return false;
      }
      QTest::mouseClick(panel, Qt::LeftButton, Qt::NoModifier,
                        panel->cancelButtonRectForTest().center().toPoint());
      application.processEvents();
      if (!editor.smartModeForTest() || editor.windowModeForTest() ||
          editor.delayedPanelActiveForTest()) {
        error = QStringLiteral(
            "Cancelling Smart delayed capture did not preserve Smart mode");
        return false;
      }

      QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                        windowRect.center());
      application.processEvents();
      panel = editor.delayedPanelForTest();
      if (!panel) {
        error = QStringLiteral("Smart click-window retry did not start panel");
        return false;
      }
      QTest::mouseClick(panel, Qt::LeftButton, Qt::NoModifier,
                        panel->nowButtonRectForTest().center().toPoint());
      if (!waitUntil(application, [&] { return editor.editingForTest(); },
                     2000) ||
          editor.currentSelection().toRect() != windowRect ||
          editor.renderCurrentOutput().pixelColor(10, 10) != freshGreen) {
        error = QStringLiteral("Smart click-window delayed capture failed");
        return false;
      }
      editor.close();
    }

    // 2b. Smart click-empty-monitor -> fullscreen delayed capture.
    {
      CaptureEditor editor(initial, CaptureEditor::CaptureMode::Smart,
                           QuickOutputMode::None, {}, nullptr, false, 3);
      editor.setSuppressSnapshots(true);
      editor.setDelayedTickIntervalForTest(20);
      editor.setDelayedSettleDelayForTest(0);
      editor.setDelayedCaptureRunnerForTest(
          [&](const MonitorInfo &monitor, CaptureData &out, QString &) {
            out = makeSolidCapture(freshGreen, monitor.pixelSize);
            return true;
          });
      editor.resize(960, 640);
      editor.show();
      application.processEvents();

      const QPoint emptySpot(760, 520);
      QTest::mouseMove(&editor, emptySpot, 10);
      QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, emptySpot);
      if (!waitUntil(application, [&] { return editor.editingForTest(); },
                     2500) ||
          editor.currentSelection().toRect() != QRect(0, 0, 960, 640) ||
          editor.renderCurrentOutput().pixelColor(760, 520) != freshGreen) {
        error = QStringLiteral(
            "Smart click-empty-monitor delayed capture failed");
        return false;
      }
      editor.close();
    }

    // 2c. Smart drag-region -> region delayed capture.
    {
      CaptureEditor editor(initial, CaptureEditor::CaptureMode::Smart,
                           QuickOutputMode::None, {}, nullptr, false, 3);
      editor.setSuppressSnapshots(true);
      editor.setDelayedTickIntervalForTest(20);
      editor.setDelayedSettleDelayForTest(0);
      editor.setDelayedCaptureRunnerForTest(
          [&](const MonitorInfo &monitor, CaptureData &out, QString &) {
            out = makeSolidCapture(freshGreen, monitor.pixelSize);
            return true;
          });
      editor.resize(960, 640);
      editor.show();
      application.processEvents();

      QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(180, 160));
      QTest::mouseMove(&editor, QPoint(460, 380), 10);
      QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                          QPoint(460, 380));
      if (!waitUntil(application, [&] { return editor.editingForTest(); },
                     2500) ||
          editor.currentSelection().toRect() != QRect(180, 160, 280, 220) ||
          editor.renderCurrentOutput().pixelColor(20, 20) != freshGreen) {
        error = QStringLiteral("Smart drag-region delayed capture failed");
        return false;
      }
      editor.close();
    }
  }

  // 3. Fullscreen startPendingFullscreenDelay() with null t=0 source +
  //    QuickOutputMode::CopyAndPreview and QuickOutputMode::Copy completion.
  {
    CaptureData skippedInitial;
    skippedInitial.monitor.name = QStringLiteral("eDP-1");
    skippedInitial.monitor.geometry = QRect(0, 0, 960, 640);
    skippedInitial.monitor.pixelSize = QSize(960, 640);
    skippedInitial.previewSize = QSize(960, 640);

    CaptureEditor editor(skippedInitial, CaptureEditor::CaptureMode::Fullscreen,
                         QuickOutputMode::None, {}, nullptr, false, 3);
    editor.setSuppressSnapshots(true);
    editor.setDelayedTickIntervalForTest(20);
    editor.setDelayedSettleDelayForTest(0);
    editor.setDelayedCaptureRunnerForTest(
        [&](const MonitorInfo &monitor, CaptureData &out, QString &) {
          out = makeSolidCapture(freshGreen, monitor.pixelSize);
          return true;
        });
    editor.resize(960, 640);
    editor.startPendingFullscreenDelay();
    if (!editor.delayedPanelActiveForTest()) {
      error = QStringLiteral(
          "startPendingFullscreenDelay() did not activate panel before show()");
      return false;
    }
    editor.show();
    if (!waitUntil(application, [&] { return editor.editingForTest(); }, 2500) ||
        editor.currentSelection().toRect() != QRect(0, 0, 960, 640) ||
        editor.renderCurrentOutput().pixelColor(50, 50) != freshGreen) {
      error = QStringLiteral("startPendingFullscreenDelay() capture failed");
      return false;
    }
    editor.close();
  }

  // 4. QuickOutputMode::CopyAndPreview & QuickOutputMode::Copy completion.
  {
    QTemporaryDir tempRoot;
    if (!tempRoot.isValid()) {
      error = QStringLiteral("Could not create quick-output temp dir");
      return false;
    }
    const QString runtimeDir = tempRoot.filePath(QStringLiteral("runtime"));
    const QString configDir = tempRoot.filePath(QStringLiteral("config"));
    const QString binDir = tempRoot.filePath(QStringLiteral("bin"));
    const QString savedDir = tempRoot.filePath(QStringLiteral("saved"));
    QDir().mkpath(runtimeDir);
    QDir().mkpath(configDir);
    QDir().mkpath(binDir);
    QDir().mkpath(savedDir);
    QFile::setPermissions(runtimeDir, QFileDevice::ReadOwner |
                                          QFileDevice::WriteOwner |
                                          QFileDevice::ExeOwner);

    const QString clipboardFile =
        tempRoot.filePath(QStringLiteral("clipboard.png"));
    if (!writeExecutable(
            QDir(binDir).filePath(QStringLiteral("wl-copy")),
            QByteArrayLiteral("#!/bin/sh\ncat > \"$OMASNAP_TEST_CLIPBOARD\"\n")) ||
        !writeExecutable(
            QDir(binDir).filePath(QStringLiteral("wl-paste")),
            QByteArrayLiteral("#!/bin/sh\ncat \"$OMASNAP_TEST_CLIPBOARD\"\n"))) {
      error = QStringLiteral("Could not create fake wl-copy/wl-paste");
      return false;
    }

    const QByteArray oldRuntime = qgetenv("XDG_RUNTIME_DIR");
    const QByteArray oldConfig = qgetenv("XDG_CONFIG_HOME");
    const QByteArray oldSaveDir = qgetenv("OMASNAP_SCREENSHOT_DIR");
    const QByteArray oldPath = qgetenv("PATH");
    const QByteArray oldClip = qgetenv("OMASNAP_TEST_CLIPBOARD");
    const auto restoreEnv = qScopeGuard([&] {
      oldRuntime.isNull() ? qunsetenv("XDG_RUNTIME_DIR")
                          : qputenv("XDG_RUNTIME_DIR", oldRuntime);
      oldConfig.isNull() ? qunsetenv("XDG_CONFIG_HOME")
                         : qputenv("XDG_CONFIG_HOME", oldConfig);
      oldSaveDir.isNull() ? qunsetenv("OMASNAP_SCREENSHOT_DIR")
                          : qputenv("OMASNAP_SCREENSHOT_DIR", oldSaveDir);
      qputenv("PATH", oldPath);
      oldClip.isNull() ? qunsetenv("OMASNAP_TEST_CLIPBOARD")
                       : qputenv("OMASNAP_TEST_CLIPBOARD", oldClip);
    });
    qputenv("XDG_RUNTIME_DIR", QFile::encodeName(runtimeDir));
    qputenv("XDG_CONFIG_HOME", QFile::encodeName(configDir));
    qputenv("OMASNAP_SCREENSHOT_DIR", QFile::encodeName(savedDir));
    qputenv("PATH", QFile::encodeName(binDir) + ':' + oldPath);
    qputenv("OMASNAP_TEST_CLIPBOARD", QFile::encodeName(clipboardFile));

    QDir().mkpath(QFileInfo(defaultConfigPath()).absolutePath());
    QFile configFile(defaultConfigPath());
    if (!configFile.open(QIODevice::WriteOnly) ||
        configFile.write("[output]\nautosave = false\n") < 0) {
      error = QStringLiteral("Could not write test omasnap.conf");
      return false;
    }
    configFile.close();

    // 4a. Fullscreen + CopyAndPreview.
    {
      CaptureData skippedInitial;
      skippedInitial.monitor.name = QStringLiteral("eDP-1");
      skippedInitial.monitor.geometry = QRect(0, 0, 960, 640);
      skippedInitial.monitor.pixelSize = QSize(960, 640);
      skippedInitial.previewSize = QSize(960, 640);

      CaptureEditor editor(skippedInitial,
                           CaptureEditor::CaptureMode::Fullscreen,
                           QuickOutputMode::CopyAndPreview, {}, nullptr, false,
                           3);
      editor.setSuppressSnapshots(true);
      editor.setDelayedTickIntervalForTest(20);
      editor.setDelayedSettleDelayForTest(0);
      editor.setDelayedCaptureRunnerForTest(
          [&](const MonitorInfo &monitor, CaptureData &out, QString &) {
            out = makeSolidCapture(freshGreen, monitor.pixelSize);
            return true;
          });
      QString previewPin;
      editor.setProcessLauncherForTest(
          [&](const QString &, const QStringList &args) {
            if (args.size() == 2 && args.first() == QStringLiteral("--preview")) {
              previewPin = args.last();
              return true;
            }
            return false;
          });
      const auto cleanupPin = qScopeGuard([&] {
        if (!previewPin.isEmpty()) {
          QFile::remove(previewPin);
          QFile::remove(operationLogPath(previewPin));
          QFile::remove(PinSnapshotFile::thumbnailPath(previewPin));
        }
      });
      editor.resize(960, 640);
      editor.startPendingFullscreenDelay();
      editor.show();
      if (!waitUntil(application,
                     [&] {
                       return editor.exportingForTest() || !editor.isVisible();
                     },
                     2500)) {
        error = QStringLiteral(
            "CopyAndPreview delayed fullscreen did not enter export");
        return false;
      }
      editor.waitForExport();
      const QImage clipImage(clipboardFile);
      const QImage pinImage(previewPin);
      if (editor.isVisible() || previewPin.isEmpty() ||
          clipImage.size() != QSize(960, 640) ||
          clipImage.pixelColor(20, 20) != freshGreen ||
          pinImage.pixelColor(20, 20) != freshGreen) {
        error = QStringLiteral(
            "CopyAndPreview delayed fullscreen did not copy/preview fresh frame");
        return false;
      }
    }

    // 4b. Region + QuickOutputMode::Copy.
    {
      QFile::remove(clipboardFile);
      CaptureEditor editor(makeSolidCapture(initialBlue),
                           CaptureEditor::CaptureMode::Region,
                           QuickOutputMode::Copy, {}, nullptr, false, 3);
      editor.setSuppressSnapshots(true);
      editor.setDelayedTickIntervalForTest(20);
      editor.setDelayedSettleDelayForTest(0);
      editor.setDelayedCaptureRunnerForTest(
          [&](const MonitorInfo &monitor, CaptureData &out, QString &) {
            out = makeSolidCapture(freshGreen, monitor.pixelSize);
            return true;
          });
      editor.setProcessLauncherForTest(
          [](const QString &, const QStringList &) { return true; });
      editor.resize(960, 640);
      editor.show();
      application.processEvents();

      QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(120, 100));
      QTest::mouseMove(&editor, QPoint(360, 280), 10);
      QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                          QPoint(360, 280));
      if (!waitUntil(application,
                     [&] {
                       return editor.exportingForTest() || !editor.isVisible();
                     },
                     2500)) {
        error = QStringLiteral("Copy delayed region did not enter export");
        return false;
      }
      editor.waitForExport();
      const QImage clipImage(clipboardFile);
      if (editor.isVisible() || clipImage.size() != QSize(240, 180) ||
          clipImage.pixelColor(10, 10) != freshGreen) {
        error = QStringLiteral(
            "Copy delayed region did not output cropped fresh frame");
        return false;
      }
    }
  }

  return true;
}

bool runLastRegionPreservedOnCancelCheck(QApplication &application,
                                         QString &error) {
  QTemporaryDir runtime;
  if (!runtime.isValid()) {
    error = QStringLiteral("Could not create Last-region temp runtime dir");
    return false;
  }
  const QByteArray oldRuntime = qgetenv("XDG_RUNTIME_DIR");
  const auto restoreRuntime = qScopeGuard([&] {
    if (oldRuntime.isNull())
      qunsetenv("XDG_RUNTIME_DIR");
    else
      qputenv("XDG_RUNTIME_DIR", oldRuntime);
  });
  qputenv("XDG_RUNTIME_DIR", QFile::encodeName(runtime.path()));

  const QColor initialBlue(QStringLiteral("#224488"));
  const QColor freshGreen(QStringLiteral("#22aa44"));
  const QRect originalRegion(80, 90, 200, 150);
  const QRect completedRegion(320, 220, 260, 220);

  if (!writeStoredRegionFile(QStringLiteral("eDP-1"), {960, 640},
                             originalRegion)) {
    error = QStringLiteral("Could not seed capture-region file");
    return false;
  }
  const QString seededText = readTextFile(storedRegionFilePath());

  // 1. Cancel delayed capture on Region B must NOT overwrite seeded Region A.
  {
    CaptureEditor editor(makeSolidCapture(initialBlue),
                         CaptureEditor::CaptureMode::Region,
                         QuickOutputMode::None, {}, nullptr, false, 10);
    editor.setSuppressSnapshots(true);
    editor.setDelayedTickIntervalForTest(5000);
    editor.setDelayedSettleDelayForTest(0);
    editor.resize(960, 640);
    editor.show();

    if (!waitUntil(application,
                   [&] {
                     return !editor
                                 .selectToolbarButtonRectForTest(
                                     QStringLiteral("select-last"))
                                 .isEmpty();
                   },
                   1500)) {
      error = QStringLiteral("Seeded Last region did not load in toolbar");
      return false;
    }

    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(300, 200));
    QTest::mouseMove(&editor, QPoint(560, 420), 10);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(560, 420));
    application.processEvents();

    DelayedCapturePanel *panel = editor.delayedPanelForTest();
    if (!panel) {
      error = QStringLiteral("Delayed panel missing before Last cancel check");
      return false;
    }
    QTest::mouseClick(panel, Qt::LeftButton, Qt::NoModifier,
                      panel->cancelButtonRectForTest().center().toPoint());
    application.processEvents();
    if (editor.delayedPanelActiveForTest() || !editor.selectingForTest()) {
      error = QStringLiteral("Cancel did not return to Select phase");
      return false;
    }
    if (readTextFile(storedRegionFilePath()) != seededText) {
      error = QStringLiteral(
          "Cancelling delayed capture overwrote capture-region on disk");
      return false;
    }

    // Disarm delay and verify R still restores originalRegion.
    const QPoint delayCenter =
        editor.selectToolbarButtonRectForTest(QStringLiteral("select-delay"))
            .center()
            .toPoint();
    QTest::mouseClick(&editor, Qt::RightButton, Qt::NoModifier, delayCenter);
    application.processEvents();
    QTest::keyClick(&editor, Qt::Key_R);
    application.processEvents();
    if (!editor.editingForTest() ||
        editor.currentSelection().toRect() != originalRegion) {
      error = QStringLiteral(
          "R did not restore original Last region after Cancel (got %1,%2 %3x%4)")
                  .arg(editor.currentSelection().x())
                  .arg(editor.currentSelection().y())
                  .arg(editor.currentSelection().width())
                  .arg(editor.currentSelection().height());
      return false;
    }
    editor.close();
  }

  // 2. Completing a delayed Region capture asynchronously updates Last.
  {
    CaptureEditor editor(makeSolidCapture(initialBlue),
                         CaptureEditor::CaptureMode::Region,
                         QuickOutputMode::None, {}, nullptr, false, 3);
    editor.setSuppressSnapshots(true);
    editor.setDelayedTickIntervalForTest(20);
    editor.setDelayedSettleDelayForTest(0);
    editor.setDelayedCaptureRunnerForTest(
        [&](const MonitorInfo &monitor, CaptureData &out, QString &) {
          out = makeSolidCapture(freshGreen, monitor.pixelSize);
          return true;
        });
    editor.resize(960, 640);
    editor.show();
    application.processEvents();

    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                      completedRegion.topLeft());
    QTest::mouseMove(&editor, completedRegion.bottomRight() + QPoint(1, 1), 10);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        completedRegion.bottomRight() + QPoint(1, 1));

    if (!waitUntil(application, [&] { return editor.editingForTest(); }, 2500)) {
      error = QStringLiteral(
          "Completed delayed Region capture did not enter Edit");
      return false;
    }
    editor.close();
  }

  // Verify the async save landed on disk and restores in a new editor.
  {
    CaptureEditor verifyEditor(makeSolidCapture(initialBlue),
                               CaptureEditor::CaptureMode::Region);
    verifyEditor.setSuppressSnapshots(true);
    verifyEditor.resize(960, 640);
    verifyEditor.show();
    if (!waitUntil(application,
                   [&] {
                     return !verifyEditor
                                 .selectToolbarButtonRectForTest(
                                     QStringLiteral("select-last"))
                                 .isEmpty();
                   },
                   1500)) {
      error = QStringLiteral(
          "Updated Last region did not load in follow-up editor");
      return false;
    }
    QTest::mouseClick(&verifyEditor, Qt::LeftButton, Qt::NoModifier,
                      verifyEditor
                          .selectToolbarButtonRectForTest(
                              QStringLiteral("select-last"))
                          .center()
                          .toPoint());
    application.processEvents();
    if (!verifyEditor.editingForTest() ||
        verifyEditor.currentSelection().toRect() != completedRegion) {
      error = QStringLiteral(
          "Completed delayed Region did not update Last region (got %1,%2 %3x%4)")
                  .arg(verifyEditor.currentSelection().x())
                  .arg(verifyEditor.currentSelection().y())
                  .arg(verifyEditor.currentSelection().width())
                  .arg(verifyEditor.currentSelection().height());
      return false;
    }
    verifyEditor.close();
  }

  return true;
}

bool runDelayedPanelBackingStoreAndBleedCheck(QApplication &application,
                                              QString &error) {
  const QColor initialBlue(QStringLiteral("#224488"));
  const QColor freshGreen(QStringLiteral("#22aa44"));
  const QRect region(140, 120, 480, 320);

  struct Gate {
    std::mutex mutex;
    std::condition_variable cv;
    bool started = false;
    bool unblock = false;
  };
  auto gate = std::make_shared<Gate>();

  CaptureEditor editor(makeSolidCapture(initialBlue),
                       CaptureEditor::CaptureMode::Region,
                       QuickOutputMode::None, {}, nullptr, false, 10);
  editor.setSuppressSnapshots(true);
  editor.setDelayedTickIntervalForTest(5000);
  editor.setDelayedSettleDelayForTest(250);
  editor.setDelayedCaptureRunnerForTest(
      [gate, freshGreen](const MonitorInfo &monitor, CaptureData &out,
                         QString &) {
        {
          std::unique_lock lock(gate->mutex);
          gate->started = true;
          gate->cv.notify_all();
          gate->cv.wait(lock, [&gate] { return gate->unblock; });
        }
        out = makeSolidCapture(freshGreen, monitor.pixelSize);
        return true;
      });
  const auto releaseGate = qScopeGuard([&] {
    {
      std::lock_guard lock(gate->mutex);
      gate->unblock = true;
    }
    gate->cv.notify_all();
  });

  editor.resize(960, 640);
  editor.show();
  if (!QTest::qWaitForWindowExposed(&editor)) {
    error = QStringLiteral("Delayed panel backing-store editor never exposed");
    return false;
  }
  application.processEvents();

  // First ensure Select painted dimmedBackdrop_ into the backing store.
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, region.topLeft());
  QTest::mouseMove(&editor, region.bottomRight() + QPoint(1, 1), 10);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      region.bottomRight() + QPoint(1, 1));
  application.processEvents();

  DelayedCapturePanel *panel = editor.delayedPanelForTest();
  if (!panel) {
    error = QStringLiteral("Delayed panel missing in backing-store check");
    return false;
  }

  // Trigger a badge dodge and let animTimer_ run incremental dirty repaints.
  panel->handlePointerPositionForTest(QPointF(190, 280));
  panel->handlePointerPositionForTest(QPointF(280, 280));
  panel->handlePointerPositionForTest(QPointF(370, 280));
  QTest::qWait(90);
  application.processEvents();

  if (!waitUntil(
          application,
          [&] {
            const QRectF current = panel->badgeRectForTest();
            return !current.isEmpty() && !current.contains(QPointF(370, 280));
          },
          1000)) {
    error = QStringLiteral("Badge did not dodge during backing-store test");
    return false;
  }

  // Verify incremental backing-store parity vs grab() (no stale dimmedBackdrop_
  // or badge ghosting).
  qint64 stale = -1;
  if (!waitUntil(
          application,
          [&] {
            stale = backingStoreStalePixels(editor);
            return stale == 0;
          },
          1000)) {
    if (stale < 0 || !editor.backingStore() ||
        !editor.backingStore()->paintDevice()) {
      error = QStringLiteral(
          "Delayed panel backing store paint device unavailable");
      return false;
    }
    const QImage shown =
        static_cast<QImage *>(editor.backingStore()->paintDevice())
            ->convertToFormat(QImage::Format_ARGB32_Premultiplied);
    const QImage fresh = editor.grab().toImage().convertToFormat(
        QImage::Format_ARGB32_Premultiplied);
    QRect diffBounds;
    QPoint sample;
    for (int y = 0; y < shown.height(); ++y) {
      const auto *was = reinterpret_cast<const QRgb *>(shown.constScanLine(y));
      const auto *want = reinterpret_cast<const QRgb *>(fresh.constScanLine(y));
      for (int x = 0; x < shown.width(); ++x) {
        if (std::abs(qRed(was[x]) - qRed(want[x])) > 16 ||
            std::abs(qGreen(was[x]) - qGreen(want[x])) > 16 ||
            std::abs(qBlue(was[x]) - qBlue(want[x])) > 16 ||
            std::abs(qAlpha(was[x]) - qAlpha(want[x])) > 16) {
          diffBounds = diffBounds.united(QRect(x, y, 1, 1));
          sample = QPoint(x, y);
        }
      }
    }
    error = QStringLiteral(
                "DelayedCapturePanel incremental repaint left %1 stale pixels "
                "vs grab() in bounds %2,%3 %4x%5 (sample %6,%7 shown=%8 "
                "fresh=%9 badge=%10,%11 pill=%12,%13)")
                .arg(stale)
                .arg(diffBounds.x())
                .arg(diffBounds.y())
                .arg(diffBounds.width())
                .arg(diffBounds.height())
                .arg(sample.x())
                .arg(sample.y())
                .arg(shown.pixelColor(sample).name(QColor::HexArgb))
                .arg(fresh.pixelColor(sample).name(QColor::HexArgb))
                .arg(panel->badgeRectForTest().x())
                .arg(panel->badgeRectForTest().y())
                .arg(panel->pillRectForTest().x())
                .arg(panel->pillRectForTest().y());
    return false;
  }

  // Verify zero frame/halo/corner-bracket alpha inside region_ (no bleed).
  const QImage panelGrab =
      panel->grab().toImage().convertToFormat(QImage::Format_ARGB32_Premultiplied);
  const qreal dpr = panelGrab.devicePixelRatio();
  const QRect badgeKeepout =
      panel->badgeRectForTest().adjusted(-20.0, -20.0, 20.0, 20.0).toAlignedRect();
  const QRect pillKeepout =
      panel->pillRectForTest().adjusted(-8.0, -8.0, 8.0, 8.0).toAlignedRect();
  for (int y = region.top(); y <= region.bottom(); ++y) {
    for (int x = region.left(); x <= region.right(); ++x) {
      if (badgeKeepout.contains(x, y) || pillKeepout.contains(x, y))
        continue;
      const int px = std::clamp(qRound(x * dpr), 0, panelGrab.width() - 1);
      const int py = std::clamp(qRound(y * dpr), 0, panelGrab.height() - 1);
      const int alpha = qAlpha(panelGrab.pixel(px, py));
      if (alpha != 0) {
        error = QStringLiteral(
                    "Frame/halo/bracket bled into region_ at (%1,%2) alpha=%3")
                    .arg(x)
                    .arg(y)
                    .arg(alpha);
        return false;
      }
    }
  }

  // Trigger capture with settleDelayMs_ > 0 so capturing_ == true paints a
  // completely transparent pre-grab frame.
  QTest::mouseClick(panel, Qt::LeftButton, Qt::NoModifier,
                    panel->nowButtonRectForTest().center().toPoint());
  if (!panel->capturing()) {
    error = QStringLiteral("Panel did not enter capturing_ == true on Now");
    return false;
  }

  if (QPaintDevice *device = editor.backingStore()->paintDevice();
      device && device->devType() == QInternal::Image) {
    if (!checkAllTransparent(*static_cast<QImage *>(device),
                             QStringLiteral("capturing backing store"), error))
      return false;
  }
  if (!checkAllTransparent(panel->grab().toImage(),
                           QStringLiteral("capturing panel->grab()"), error) ||
      !checkAllTransparent(editor.grab().toImage(),
                           QStringLiteral("capturing editor.grab()"), error)) {
    return false;
  }

  {
    std::lock_guard lock(gate->mutex);
    gate->unblock = true;
  }
  gate->cv.notify_all();

  if (!waitUntil(application, [&] { return editor.editingForTest(); }, 2500)) {
    error = QStringLiteral("Unblocked capture did not enter Edit phase");
    return false;
  }
  editor.close();
  return true;
}

bool runNonBlockingReleaseCheck(QApplication &application, QString &error) {
  struct Gate {
    std::mutex mutex;
    std::condition_variable cv;
    bool started = false;
    bool unblock = false;
    bool finished = false;
  };

  const auto runCase = [&](bool useEscapeKey, const QString &label) -> bool {
    auto gate = std::make_shared<Gate>();
    auto editor = std::make_unique<CaptureEditor>(
        makeSolidCapture(QColor(QStringLiteral("#224488"))),
        CaptureEditor::CaptureMode::Fullscreen, QuickOutputMode::None,
        OperationLog{}, nullptr, false, 1);
    editor->setSuppressSnapshots(true);
    editor->setDelayedTickIntervalForTest(15);
    editor->setDelayedSettleDelayForTest(0);
    editor->setDelayedCaptureRunnerForTest(
        [gate](const MonitorInfo &, CaptureData &, QString &) {
          {
            std::unique_lock lock(gate->mutex);
            gate->started = true;
            gate->cv.notify_all();
            gate->cv.wait(lock, [&gate] { return gate->unblock; });
            gate->finished = true;
          }
          gate->cv.notify_all();
          return false;
        });
    const auto unblockWorker = qScopeGuard([gate] {
      {
        std::lock_guard lock(gate->mutex);
        gate->unblock = true;
      }
      gate->cv.notify_all();
      std::unique_lock lock(gate->mutex);
      gate->cv.wait_for(lock, std::chrono::milliseconds(2000),
                        [&gate] { return gate->finished; });
    });

    editor->resize(960, 640);
    editor->show();
    if (!waitUntil(
            application,
            [&] {
              std::lock_guard lock(gate->mutex);
              return gate->started;
            },
            2000)) {
      error = QStringLiteral("%1: blocked capture worker never started").arg(label);
      return false;
    }

    QElapsedTimer timer;
    timer.start();
    if (useEscapeKey) {
      QTest::keyClick(editor.get(), Qt::Key_Escape);
    } else {
      editor->releasePanels();
    }
    const qint64 releaseMs = timer.elapsed();
    bool finishedDuringRelease = false;
    {
      std::lock_guard lock(gate->mutex);
      finishedDuringRelease = gate->finished;
    }
    if (releaseMs >= 100 || finishedDuringRelease) {
      error = QStringLiteral(
                  "%1: release blocked UI thread (%2ms, workerFinished=%3)")
                  .arg(label)
                  .arg(releaseMs)
                  .arg(finishedDuringRelease);
      return false;
    }

    timer.restart();
    editor.reset();
    const qint64 destroyMs = timer.elapsed();
    if (destroyMs >= 100) {
      error = QStringLiteral("%1: ~CaptureEditor blocked UI thread (%2ms)")
                  .arg(label)
                  .arg(destroyMs);
      return false;
    }
    return true;
  };

  if (!runCase(true, QStringLiteral("Escape during blocked capture")) ||
      !runCase(false, QStringLiteral("releasePanels/destroy during blocked capture"))) {
    return false;
  }
  return true;
}

bool runOffMonitorPointerIsolationCheck(QApplication &application,
                                        QString &error) {
  CaptureData capture =
      makeHiDpiOffsetCapture(QColor(QStringLiteral("#224488")));
  CaptureEditor editor(capture, CaptureEditor::CaptureMode::Fullscreen,
                       QuickOutputMode::None, {}, nullptr, false, 10);
  editor.setSuppressSnapshots(true);
  editor.setDelayedTickIntervalForTest(5000);
  editor.setDelayedSettleDelayForTest(0);
  editor.resize(960, 640);
  editor.show();
  if (!waitUntil(application, [&] { return editor.delayedPanelActiveForTest(); },
                 1500)) {
    error = QStringLiteral(
        "Off-monitor isolation test panel did not start");
    return false;
  }

  DelayedCapturePanel *panel = editor.delayedPanelForTest();
  // Seed a left-side point, then feed out-of-bounds coordinates which must
  // reset pointerTrail_ instead of polluting future approach direction.
  panel->handlePointerPositionForTest(QPointF(140, 320));
  panel->handlePointerPositionForTest(QPointF(-10, 320));
  panel->handlePointerPositionForTest(QPointF(970, 320));
  panel->handlePointerPositionForTest(QPointF(480, -5));
  panel->handlePointerPositionForTest(
      QPointF(std::numeric_limits<qreal>::quiet_NaN(), 320));
  application.processEvents();

  // Approach from the right: if (-10, 320) had polluted pointerTrail_, or
  // (140, 320) had survived, the badge could dodge left instead of right.
  panel->handlePointerPositionForTest(QPointF(820, 320));
  panel->handlePointerPositionForTest(QPointF(700, 320));
  panel->handlePointerPositionForTest(QPointF(500, 320));
  application.processEvents();

  if (panel->badgeTargetForTest().x() <= 580.0) {
    error = QStringLiteral(
                "Out-of-bounds pointer polluted dodge trail: target x=%1")
                .arg(panel->badgeTargetForTest().x());
    return false;
  }

  if (!waitUntil(application,
                 [&] {
                   return !panel->badgeRectForTest().contains(QPointF(500, 320));
                 },
                 1000)) {
    error = QStringLiteral("Right-approach dodge did not settle");
    return false;
  }

  editor.close();

  // Edge-placed region badge: (-1, 320) is well inside triggerRadius if bounds
  // were not checked, and must be completely ignored.
  CaptureEditor edgeEditor(capture, CaptureEditor::CaptureMode::Region,
                           QuickOutputMode::None, {}, nullptr, false, 10);
  edgeEditor.setSuppressSnapshots(true);
  edgeEditor.setDelayedTickIntervalForTest(5000);
  edgeEditor.setDelayedSettleDelayForTest(0);
  edgeEditor.resize(960, 640);
  edgeEditor.show();
  application.processEvents();

  QTest::mousePress(&edgeEditor, Qt::LeftButton, Qt::NoModifier,
                    QPoint(0, 240));
  QTest::mouseMove(&edgeEditor, QPoint(160, 400), 10);
  QTest::mouseRelease(&edgeEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(160, 400));
  application.processEvents();

  DelayedCapturePanel *edgePanel = edgeEditor.delayedPanelForTest();
  if (!edgePanel) {
    error = QStringLiteral("Edge region delayed panel did not start");
    return false;
  }
  const QPointF edgeTargetBefore = edgePanel->badgeTargetForTest();
  edgePanel->handlePointerPositionForTest(QPointF(-10, 320));
  edgePanel->handlePointerPositionForTest(QPointF(-1, 320));
  application.processEvents();
  if (edgePanel->badgeTargetForTest() != edgeTargetBefore) {
    error = QStringLiteral(
        "Out-of-bounds pointer near edge triggered badge dodge");
    return false;
  }
  edgeEditor.close();
  return true;
}

bool runSelectBarHoverOffWindowParityCheck(QApplication &application,
                                           QString &error) {
  const QColor bgBlue(QStringLiteral("#224488"));
  const QColor winBorder(QStringLiteral("#dd8833"));
  const QColor winFill(QStringLiteral("#3399aa"));
  const QRect windowRect(120, 0, 720, 420);

  CaptureData capture = makeSolidCapture(bgBlue, {960, 640});
  paintPreviewMarker(capture, windowRect, winBorder, winFill);
  capture.windows.push_back({windowRect, QStringLiteral("underlying"),
                             QStringLiteral("Underlying"), QString{}});

  for (const CaptureEditor::CaptureMode mode :
       {CaptureEditor::CaptureMode::Smart,
        CaptureEditor::CaptureMode::Window}) {
    const QString modeLabel =
        mode == CaptureEditor::CaptureMode::Smart ? QStringLiteral("Smart")
                                                  : QStringLiteral("Window");
    CaptureEditor editor(capture, mode, QuickOutputMode::None);
    editor.setSuppressSnapshots(true);
    editor.resize(960, 640);
    editor.show();
    if (!QTest::qWaitForWindowExposed(&editor)) {
      error = QStringLiteral("%1 hover-off-bar editor never exposed")
                  .arg(modeLabel);
      return false;
    }
    application.processEvents();

    const QPointF barPos =
        editor.selectToolbarButtonRectForTest(QStringLiteral("select-window"))
            .center();
    if (barPos.isNull() || !windowRect.contains(barPos.toPoint())) {
      error = QStringLiteral("%1 select-window button not over test window")
                  .arg(modeLabel);
      return false;
    }

    QEnterEvent enter(barPos, barPos, editor.mapToGlobal(barPos));
    QCoreApplication::sendEvent(&editor, &enter);
    QTest::mouseMove(&editor, barPos.toPoint());
    if (!waitUntil(
            application, [&] { return backingStoreStalePixels(editor) == 0; },
            1000)) {
      error = QStringLiteral(
                  "%1 mode had stale backing-store pixels while over select bar")
                  .arg(modeLabel);
      return false;
    }

    const QPoint samplePoint(220, 180);
    const QImage onBarGrab = editor.grab().toImage();
    if (onBarGrab.pixelColor(samplePoint) ==
        capture.source.pixelColor(samplePoint)) {
      error = QStringLiteral(
                  "%1 mode failed to dim underlying window while on select bar")
                  .arg(modeLabel);
      return false;
    }

    const QPoint offBarPos(480, 220);
    QTest::mouseMove(&editor, offBarPos);
    if (!waitUntil(
            application, [&] { return backingStoreStalePixels(editor) == 0; },
            1000)) {
      error = QStringLiteral(
                  "%1 mode left stale backing-store pixels after moving off "
                  "select bar onto window (stale=%2)")
                  .arg(modeLabel)
                  .arg(backingStoreStalePixels(editor));
      return false;
    }

    const QImage afterMoveGrab = editor.grab().toImage();
    if (afterMoveGrab.pixelColor(samplePoint) !=
        capture.source.pixelColor(samplePoint)) {
      error = QStringLiteral(
                  "%1 mode did not un-dim underlying window after moving off "
                  "select bar")
                  .arg(modeLabel);
      return false;
    }

    QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, offBarPos);
    application.processEvents();
    if (!editor.editingForTest() ||
        editor.currentSelection().toRect() != windowRect) {
      error = QStringLiteral(
                  "%1 mode click-selection outside select bar failed")
                  .arg(modeLabel);
      return false;
    }
    editor.close();
  }
  return true;
}

bool runAsyncPendingRestoreLastRegionCheck(QApplication &application,
                                           QString &error) {
  const QTemporaryDir runtime;
  if (!runtime.isValid()) {
    error = QStringLiteral("Could not create async Key_R runtime dir");
    return false;
  }
  const QByteArray oldRuntime = qgetenv("XDG_RUNTIME_DIR");
  const auto restoreRuntime = qScopeGuard([&] {
    if (oldRuntime.isNull())
      qunsetenv("XDG_RUNTIME_DIR");
    else
      qputenv("XDG_RUNTIME_DIR", oldRuntime);
  });
  qputenv("XDG_RUNTIME_DIR", QFile::encodeName(runtime.path()));

  const QColor initialBlue(QStringLiteral("#224488"));
  const QRect targetRegion(110, 120, 240, 180);
  if (!writeStoredRegionFile(QStringLiteral("eDP-1"), {960, 640},
                             targetRegion)) {
    error = QStringLiteral("Could not seed async Key_R capture-region file");
    return false;
  }

  // Pressing R right after construction completes asynchronously once the load
  // finishes, without blocking the UI thread.
  {
    CaptureEditor editor(makeSolidCapture(initialBlue),
                         CaptureEditor::CaptureMode::Smart);
    editor.setSuppressSnapshots(true);
    editor.resize(960, 640);
    editor.show();

    QElapsedTimer timer;
    timer.start();
    QTest::keyClick(&editor, Qt::Key_R);
    const qint64 keyMs = timer.elapsed();
    if (keyMs >= 100) {
      error = QStringLiteral("Immediate Key_R blocked UI thread (%1ms)")
                  .arg(keyMs);
      return false;
    }

    if (!waitUntil(application, [&] { return editor.editingForTest(); }, 2000)) {
      error = QStringLiteral(
          "Immediate Key_R did not restore last region asynchronously");
      return false;
    }
    if (editor.currentSelection().toRect() != targetRegion) {
      error = QStringLiteral(
                  "Async Key_R restored wrong region (%1,%2 %3x%4)")
                  .arg(editor.currentSelection().x())
                  .arg(editor.currentSelection().y())
                  .arg(editor.currentSelection().width())
                  .arg(editor.currentSelection().height());
      return false;
    }
    editor.close();
  }

  // A superseding mode switch before the async load lands clears the pending R.
  {
    CaptureEditor editor(makeSolidCapture(initialBlue),
                         CaptureEditor::CaptureMode::Smart);
    editor.setSuppressSnapshots(true);
    editor.resize(960, 640);
    editor.show();

    QTest::keyClick(&editor, Qt::Key_R);
    QTest::keyClick(&editor, Qt::Key_S);
    if (!waitUntil(
            application,
            [&] {
              return !editor
                          .selectToolbarButtonRectForTest(
                              QStringLiteral("select-last"))
                          .isEmpty();
            },
            1500)) {
      error = QStringLiteral("Superseded editor did not finish loading region");
      return false;
    }
    application.processEvents();
    if (!editor.selectingForTest() || !editor.scrollModeForTest() ||
        editor.editingForTest()) {
      error = QStringLiteral(
          "Mode switch after immediate Key_R did not cancel pending restore");
      return false;
    }
    editor.close();
  }

  return true;
}

bool runDelayedPanelEnterLeaveHoverCheck(QApplication &application,
                                         QString &error) {
  const QColor initialBlue(QStringLiteral("#224488"));
  const QRect region(140, 120, 480, 320);

  CaptureEditor editor(makeSolidCapture(initialBlue),
                       CaptureEditor::CaptureMode::Region,
                       QuickOutputMode::None, {}, nullptr, false, 10);
  editor.setSuppressSnapshots(true);
  editor.setDelayedTickIntervalForTest(5000);
  editor.setDelayedSettleDelayForTest(0);
  editor.resize(960, 640);
  editor.show();
  if (!QTest::qWaitForWindowExposed(&editor)) {
    error = QStringLiteral("Delayed panel hover editor never exposed");
    return false;
  }
  application.processEvents();

  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, region.topLeft());
  QTest::mouseMove(&editor, region.bottomRight() + QPoint(1, 1), 10);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      region.bottomRight() + QPoint(1, 1));
  application.processEvents();

  DelayedCapturePanel *panel = editor.delayedPanelForTest();
  if (!panel) {
    error = QStringLiteral("Delayed panel missing in enter/leave hover check");
    return false;
  }
  QTest::qWait(260);
  application.processEvents();

  const QRect nowRect = panel->nowButtonRectForTest().toAlignedRect();
  const QImage idleNow =
      panel->grab(nowRect).toImage().convertToFormat(
          QImage::Format_ARGB32_Premultiplied);

  const QPointF nowCenter = panel->nowButtonRectForTest().center();
  QEnterEvent enter(nowCenter, nowCenter, panel->mapToGlobal(nowCenter));
  QCoreApplication::sendEvent(panel, &enter);
  application.processEvents();

  if (panel->cursor().shape() != Qt::PointingHandCursor) {
    error = QStringLiteral(
        "DelayedCapturePanel::enterEvent onto Now did not set PointingHandCursor");
    return false;
  }
  const QImage hoveredNow =
      panel->grab(nowRect).toImage().convertToFormat(
          QImage::Format_ARGB32_Premultiplied);
  if (hoveredNow == idleNow) {
    error = QStringLiteral(
        "DelayedCapturePanel::enterEvent onto Now did not paint hovered state");
    return false;
  }

  QEvent leave(QEvent::Leave);
  QCoreApplication::sendEvent(panel, &leave);
  application.processEvents();

  if (panel->cursor().shape() != Qt::ArrowCursor) {
    error = QStringLiteral(
        "DelayedCapturePanel::leaveEvent did not reset cursor to ArrowCursor");
    return false;
  }
  const QImage afterLeaveNow =
      panel->grab(nowRect).toImage().convertToFormat(
          QImage::Format_ARGB32_Premultiplied);
  if (afterLeaveNow != idleNow) {
    error = QStringLiteral(
        "DelayedCapturePanel::leaveEvent left Now button painted hovered");
    return false;
  }
  qint64 stale = -1;
  if (!waitUntil(
          application,
          [&] {
            stale = backingStoreStalePixels(editor);
            return stale == 0;
          },
          1000)) {
    if (stale < 0 || !editor.backingStore() ||
        !editor.backingStore()->paintDevice()) {
      error = QStringLiteral(
          "Delayed panel leaveEvent backing store paint device unavailable");
      return false;
    }
    const QImage shown =
        static_cast<QImage *>(editor.backingStore()->paintDevice())
            ->convertToFormat(QImage::Format_ARGB32_Premultiplied);
    const QImage fresh = editor.grab().toImage().convertToFormat(
        QImage::Format_ARGB32_Premultiplied);
    QRect diffBounds;
    QPoint sample;
    for (int y = 0; y < shown.height(); ++y) {
      const auto *was = reinterpret_cast<const QRgb *>(shown.constScanLine(y));
      const auto *want = reinterpret_cast<const QRgb *>(fresh.constScanLine(y));
      for (int x = 0; x < shown.width(); ++x) {
        if (std::abs(qRed(was[x]) - qRed(want[x])) > 16 ||
            std::abs(qGreen(was[x]) - qGreen(want[x])) > 16 ||
            std::abs(qBlue(was[x]) - qBlue(want[x])) > 16 ||
            std::abs(qAlpha(was[x]) - qAlpha(want[x])) > 16) {
          diffBounds = diffBounds.united(QRect(x, y, 1, 1));
          sample = QPoint(x, y);
        }
      }
    }
    error = QStringLiteral(
                "DelayedCapturePanel::leaveEvent left %1 stale backing-store "
                "pixels in bounds %2,%3 %4x%5 (sample %6,%7 shown=%8 fresh=%9)")
                .arg(stale)
                .arg(diffBounds.x())
                .arg(diffBounds.y())
                .arg(diffBounds.width())
                .arg(diffBounds.height())
                .arg(sample.x())
                .arg(sample.y())
                .arg(shown.pixelColor(sample).name(QColor::HexArgb))
                .arg(fresh.pixelColor(sample).name(QColor::HexArgb));
    return false;
  }

  editor.close();
  return true;
}

bool runSettleFloorAndCompactPillCheck(QApplication &application,
                                      QString &error) {
  const QColor initialBlue(QStringLiteral("#224488"));
  const QColor freshGreen(QStringLiteral("#22aa44"));

  // 1. Refresh-rate-aware minimum settle floor: two immediate UpdateRequests
  //    must not cut settleDelayMs_ = 250 short.
  {
    CaptureEditor editor(makeSolidCapture(initialBlue),
                         CaptureEditor::CaptureMode::Fullscreen,
                         QuickOutputMode::None, {}, nullptr, false, 10);
    editor.setSuppressSnapshots(true);
    editor.setDelayedTickIntervalForTest(5000);
    editor.setDelayedSettleDelayForTest(250);
    std::atomic<bool> runnerFired{false};
    editor.setDelayedCaptureRunnerForTest(
        [&](const MonitorInfo &monitor, CaptureData &out, QString &) {
          runnerFired.store(true, std::memory_order_release);
          out = makeSolidCapture(freshGreen, monitor.pixelSize);
          return true;
        });
    editor.resize(960, 640);
    editor.show();
    if (!QTest::qWaitForWindowExposed(&editor) ||
        !waitUntil(application,
                   [&] { return editor.delayedPanelActiveForTest(); }, 1500)) {
      error = QStringLiteral(
          "Settle floor check editor/panel did not become exposed and active");
      return false;
    }

    DelayedCapturePanel *panel = editor.delayedPanelForTest();
    QWindow *win = editor.windowHandle();
    if (!panel || !win || !win->isExposed()) {
      error = QStringLiteral("Settle floor check missing exposed window");
      return false;
    }

    QElapsedTimer settleClock;
    settleClock.start();
    QTest::mouseClick(panel, Qt::LeftButton, Qt::NoModifier,
                      panel->nowButtonRectForTest().center().toPoint());
    if (!panel->capturing()) {
      error = QStringLiteral(
          "Settle floor check panel did not enter capturing state on Now");
      return false;
    }

    QCoreApplication::postEvent(win, new QEvent(QEvent::UpdateRequest));
    QCoreApplication::postEvent(win, new QEvent(QEvent::UpdateRequest));
    application.processEvents();
    QTest::qWait(25);
    application.processEvents();
    if (settleClock.elapsed() < 200 &&
        runnerFired.load(std::memory_order_acquire)) {
      error = QStringLiteral(
          "UpdateRequest cut minSettleMs floor short (runner fired at %1ms)")
                  .arg(settleClock.elapsed());
      return false;
    }

    if (!waitUntil(
            application,
            [&] {
              return runnerFired.load(std::memory_order_acquire) &&
                     editor.editingForTest();
            },
            2500)) {
      error = QStringLiteral(
          "Delayed capture runner did not fire cleanly after 250ms floor");
      return false;
    }
    editor.close();
  }

  // 2. Ultra-narrow width (240x480 logical): compact pill label fits inside
  //    panel->rect() and keeps Now + Cancel buttons strictly inside the pill.
  {
    CaptureEditor editor(makeSolidCapture(initialBlue, {240, 480}),
                         CaptureEditor::CaptureMode::Fullscreen,
                         QuickOutputMode::None, {}, nullptr, false, 10);
    editor.setSuppressSnapshots(true);
    editor.setDelayedTickIntervalForTest(5000);
    editor.setDelayedSettleDelayForTest(0);
    editor.resize(640, 480);
    editor.show();
    if (!QTest::qWaitForWindowExposed(&editor) ||
        !waitUntil(application,
                   [&] { return editor.delayedPanelActiveForTest(); }, 1500)) {
      error = QStringLiteral(
          "Compact pill check editor/panel did not become exposed and active");
      return false;
    }

    editor.resize(240, 480);
    application.processEvents();

    DelayedCapturePanel *panel = editor.delayedPanelForTest();
    if (!panel || panel->size() != QSize(240, 480)) {
      error = QStringLiteral(
          "DelayedCapturePanel did not resize to 240x480 logical");
      return false;
    }

    const QRectF pill = panel->pillRectForTest();
    if (!panel->rect().contains(pill.toAlignedRect())) {
      error = QStringLiteral(
                  "Compact pill escaped 240x480 panel rect: %1,%2 %3x%4")
                  .arg(pill.x())
                  .arg(pill.y())
                  .arg(pill.width())
                  .arg(pill.height());
      return false;
    }

    const auto strictlyInside = [](const QRectF &inner, const QRectF &outer) {
      return !inner.isEmpty() && inner.left() > outer.left() &&
             inner.top() > outer.top() && inner.right() < outer.right() &&
             inner.bottom() < outer.bottom();
    };
    const QRectF nowRect = panel->nowButtonRectForTest();
    const QRectF cancelRect = panel->cancelButtonRectForTest();
    if (!strictlyInside(nowRect, pill) || !strictlyInside(cancelRect, pill)) {
      error = QStringLiteral(
          "Compact pill action buttons did not lie strictly inside pillRect");
      return false;
    }
    if (nowRect.intersects(cancelRect)) {
      error = QStringLiteral(
          "Compact pill Now and Cancel buttons overlapped");
      return false;
    }

    const QImage rendered = panel->grab().toImage();
    if (rendered.isNull()) {
      error = QStringLiteral("Compact pill panel grab returned null");
      return false;
    }
    editor.close();
  }

  return true;
}

bool runNotificationLayerOcclusionChecks(QString &error) {
  if (isNotificationLayerOccludedInJson(QByteArrayLiteral("{}"),
                                        QStringLiteral("eDP-1")) ||
      isNotificationLayerOccludedInJson(QByteArrayLiteral("not-json"),
                                        QStringLiteral("eDP-1")) ||
      isNotificationLayerOccludedInJson(
          QByteArrayLiteral("{\"eDP-1\":{\"levels\":{\"3\":[]}}}"), QString())) {
    error = QStringLiteral("Invalid/empty occlusion inputs returned true");
    return false;
  }

  const QByteArray unoccludedJson = QByteArrayLiteral(
      "{\"eDP-1\":{\"levels\":{\"3\":["
      "{\"namespace\":\"below-layer\",\"w\":300,\"h\":200,\"alpha\":1},"
      "{\"namespace\":\"omarchy-notifications\",\"w\":579,\"h\":720,\"alpha\":1}"
      "]}}}");
  if (isNotificationLayerOccludedInJson(unoccludedJson,
                                        QStringLiteral("eDP-1"))) {
    error = QStringLiteral(
        "Layer below omarchy-notifications falsely counted as occlusion");
    return false;
  }

  const QByteArray ignoredLayersJson = QByteArrayLiteral(
      "{\"eDP-1\":{\"levels\":{\"3\":["
      "{\"namespace\":\"omarchy-notifications\",\"w\":579,\"h\":720,\"alpha\":1},"
      "{\"namespace\":\"omasnap\",\"w\":1280,\"h\":720,\"alpha\":1},"
      "{\"namespace\":\"omasnap-toast\",\"w\":376,\"h\":111,\"alpha\":1},"
      "{\"namespace\":\"hidden-alpha\",\"w\":400,\"h\":300,\"alpha\":0},"
      "{\"namespace\":\"zero-width\",\"w\":0,\"h\":300,\"alpha\":1},"
      "{\"namespace\":\"zero-height\",\"w\":400,\"h\":0,\"alpha\":1}"
      "]}}}");
  if (isNotificationLayerOccludedInJson(ignoredLayersJson,
                                        QStringLiteral("eDP-1"))) {
    error = QStringLiteral(
        "Ignored omasnap* or zero-alpha/zero-size layers counted as occlusion");
    return false;
  }

  const QByteArray multiMonitorJson = QByteArrayLiteral(
      "{\"eDP-1\":{\"levels\":{\"3\":["
      "{\"namespace\":\"omarchy-notifications\",\"w\":579,\"h\":720,\"alpha\":1},"
      "{\"namespace\":\"omasnap\",\"w\":1280,\"h\":720,\"alpha\":1}"
      "]}},"
      "\"DP-2\":{\"levels\":{\"3\":["
      "{\"namespace\":\"omarchy-notifications\",\"w\":579,\"h\":720,\"alpha\":1},"
      "{\"namespace\":\"omarchy-keyboard-panel\",\"w\":420,\"h\":280,\"alpha\":1}"
      "]}}}");
  if (isNotificationLayerOccludedInJson(multiMonitorJson,
                                        QStringLiteral("eDP-1")) ||
      !isNotificationLayerOccludedInJson(multiMonitorJson,
                                         QStringLiteral("DP-2")) ||
      isNotificationLayerOccludedInJson(multiMonitorJson,
                                        QStringLiteral("HDMI-A-1"))) {
    error = QStringLiteral(
        "Multi-monitor occlusion check failed for eDP-1/DP-2/missing");
    return false;
  }

  // Exercise live isNotificationLayerOccluded() via mock hyprctl in PATH.
  {
    QTemporaryDir tempDir;
    if (!tempDir.isValid()) {
      error = QStringLiteral("Could not create occlusion mock bin dir");
      return false;
    }
    const QString binDir = tempDir.filePath(QStringLiteral("bin"));
    QDir().mkpath(binDir);
    if (!writeExecutable(
            QDir(binDir).filePath(QStringLiteral("hyprctl")),
            QByteArrayLiteral(
                "#!/bin/sh\n"
                "if [ \"$1 $2\" = \"-j layers\" ]; then\n"
                "  printf '%s\\n' \"$OMASNAP_TEST_LAYERS_JSON\"\n"
                "  exit 0\n"
                "fi\n"
                "exit 1\n"))) {
      error = QStringLiteral("Could not create mock hyprctl for occlusion");
      return false;
    }
    const QByteArray oldPath = qgetenv("PATH");
    const QByteArray oldJson = qgetenv("OMASNAP_TEST_LAYERS_JSON");
    const auto restore = qScopeGuard([&] {
      qputenv("PATH", oldPath);
      oldJson.isNull() ? qunsetenv("OMASNAP_TEST_LAYERS_JSON")
                       : qputenv("OMASNAP_TEST_LAYERS_JSON", oldJson);
    });
    qputenv("PATH", QFile::encodeName(binDir) + ':' + oldPath);
    qputenv("OMASNAP_TEST_LAYERS_JSON", multiMonitorJson);
    if (!isNotificationLayerOccluded(QStringLiteral("DP-2")) ||
        isNotificationLayerOccluded(QStringLiteral("eDP-1")) ||
        isNotificationLayerOccluded(QString())) {
      error = QStringLiteral(
          "isNotificationLayerOccluded() did not match mock hyprctl layers");
      return false;
    }
  }

  return true;
}

bool runDelayedPanelOpenLayerRaiseChecks(QApplication &application,
                                         QString &error) {
  const QColor initialBlue(QStringLiteral("#224488"));

  // 1. Namespace filtering, 90 ms debounce, 250 ms selfRaiseCooldown_, hover
  //    reset, and input mask reapplication.
  {
    CaptureEditor editor(makeSolidCapture(initialBlue),
                         CaptureEditor::CaptureMode::Fullscreen,
                         QuickOutputMode::None, {}, nullptr, false, 10);
    editor.setSuppressSnapshots(true);
    editor.setDelayedTickIntervalForTest(5000);
    editor.setDelayedSettleDelayForTest(0);
    editor.resize(960, 640);
    editor.show();
    if (!QTest::qWaitForWindowExposed(&editor) ||
        !waitUntil(application,
                   [&] { return editor.delayedPanelActiveForTest(); }, 1500)) {
      error = QStringLiteral(
          "Open-layer raise check panel did not start");
      return false;
    }

    DelayedCapturePanel *panel = editor.delayedPanelForTest();
    panel->handleOpenLayerEventForTest(QString());
    panel->handleOpenLayerEventForTest(QStringLiteral("omasnap"));
    panel->handleOpenLayerEventForTest(QStringLiteral("omasnap-helper"));
    panel->handleOpenLayerEventForTest(QStringLiteral("omarchy-notifications"));
    QTest::qWait(140);
    application.processEvents();
    if (panel->raiseCountForTest() != 0) {
      error = QStringLiteral(
          "Ignored openlayer namespaces triggered raiseCount=%1")
                  .arg(panel->raiseCountForTest());
      return false;
    }

    const QPointF nowCenter = panel->nowButtonRectForTest().center();
    QEnterEvent enter(nowCenter, nowCenter, panel->mapToGlobal(nowCenter));
    QCoreApplication::sendEvent(panel, &enter);
    application.processEvents();
    if (panel->cursor().shape() != Qt::PointingHandCursor) {
      error = QStringLiteral("Expected PointingHandCursor before raise reset");
      return false;
    }

    // Trigger valid openlayer>> event and verify 90 ms debounce restarts on a
    // second burst event.
    QElapsedTimer debounceClock;
    debounceClock.start();
    panel->handleOpenLayerEventForTest(QStringLiteral("omarchy-keyboard-panel"));
    if (panel->raiseCountForTest() != 0) {
      error = QStringLiteral("Openlayer raise fired without 90 ms debounce");
      return false;
    }
    QTest::qWait(25);
    application.processEvents();
    if (debounceClock.elapsed() < 80) {
      debounceClock.restart();
      panel->handleOpenLayerEventForTest(
          QStringLiteral("omarchy-keyboard-panel"));
      QTest::qWait(25);
      application.processEvents();
      if (debounceClock.elapsed() < 80 && panel->raiseCountForTest() != 0) {
        error = QStringLiteral(
            "Second openlayer event did not restart 90 ms debounce");
        return false;
      }
    }

    if (!waitUntil(application,
                   [&] { return panel->raiseCountForTest() == 1; }, 1000)) {
      error = QStringLiteral(
          "Debounced openlayer raise did not fire (count=%1)")
                  .arg(panel->raiseCountForTest());
      return false;
    }
    if (panel->cursor().shape() != Qt::ArrowCursor) {
      error = QStringLiteral("Openlayer raise did not reset cursor to ArrowCursor");
      return false;
    }
    if (!editor.windowHandle() ||
        editor.windowHandle()->mask() !=
            QRegion(panel->pillRectForTest().toAlignedRect())) {
      error = QStringLiteral("Openlayer raise did not reapply pill input mask");
      return false;
    }

    // Immediate re-trigger inside 250 ms selfRaiseCooldown_ must be ignored.
    QElapsedTimer cooldownClock;
    cooldownClock.start();
    panel->handleOpenLayerEventForTest(QStringLiteral("omarchy-keyboard-panel"));
    QTest::qWait(140);
    application.processEvents();
    if (panel->raiseCountForTest() != 1) {
      error = QStringLiteral(
          "250 ms selfRaiseCooldown_ did not suppress immediate re-raise");
      return false;
    }

    // After 250 ms cooldown expires, another popup event raises again.
    while (cooldownClock.elapsed() < 265)
      QTest::qWait(15);
    panel->handleOpenLayerEventForTest(QStringLiteral("omarchy-keyboard-panel"));
    if (!waitUntil(application,
                   [&] { return panel->raiseCountForTest() == 2; }, 1000)) {
      error = QStringLiteral(
          "Openlayer raise did not recover after 250 ms cooldown");
      return false;
    }
    editor.close();
  }

  // 2. Pre-shutter guard (< 220 ms remaining) ignores openlayer events.
  {
    CaptureEditor editor(makeSolidCapture(initialBlue),
                         CaptureEditor::CaptureMode::Fullscreen,
                         QuickOutputMode::None, {}, nullptr, false, 1);
    editor.setSuppressSnapshots(true);
    editor.setDelayedTickIntervalForTest(190);
    editor.setDelayedSettleDelayForTest(0);
    editor.setDelayedCaptureRunnerForTest(
        [](const MonitorInfo &monitor, CaptureData &out, QString &) {
          out = makeSolidCapture(QColor(QStringLiteral("#22aa44")),
                                 monitor.pixelSize);
          return true;
        });
    editor.resize(960, 640);
    editor.show();
    if (!QTest::qWaitForWindowExposed(&editor) ||
        !waitUntil(application,
                   [&] { return editor.delayedPanelActiveForTest(); }, 1500)) {
      error = QStringLiteral("Pre-shutter guard panel did not start");
      return false;
    }
    const QPointer<DelayedCapturePanel> panel(editor.delayedPanelForTest());
    if (!panel) {
      error = QStringLiteral("Pre-shutter guard panel pointer was null");
      return false;
    }
    panel->handleOpenLayerEventForTest(QStringLiteral("omarchy-keyboard-panel"));
    if (!waitUntil(application, [&] { return editor.editingForTest(); }, 2000)) {
      error = QStringLiteral("Pre-shutter editor did not finish capture");
      return false;
    }
    if (panel && panel->raiseCountForTest() != 0) {
      error = QStringLiteral(
          "Pre-shutter < 220 ms guard allowed openlayer raise");
      return false;
    }
    editor.close();
  }

  return true;
}

bool runDelayedPanelLayerShellAndRecoveryChecks(QApplication &application,
                                                QString &error) {
  const QColor initialBlue(QStringLiteral("#224488"));
  const QColor freshGreen(QStringLiteral("#22aa44"));

  // 1. DelayedCapturePanel with LayerShellQt::Window: hover Exclusive/None,
  //    late Leave after release() ignored, Esc cancels to Select + restores
  //    Exclusive & activateOnShow(true), Super+W closes overlay + lastWindowClosed,
  //    and OverlayDismissal stays bound during performOverlayRaise().
  {
    QTemporaryDir tempRoot;
    if (!tempRoot.isValid()) {
      error = QStringLiteral("Could not create delayed layer temp dir");
      return false;
    }
    const QString runtimeDir = tempRoot.filePath(QStringLiteral("runtime"));
    QDir().mkpath(runtimeDir);
    QFile::setPermissions(runtimeDir, QFileDevice::ReadOwner |
                                          QFileDevice::WriteOwner |
                                          QFileDevice::ExeOwner);
    const QByteArray oldRuntime = qgetenv("XDG_RUNTIME_DIR");
    const auto restoreRuntime = qScopeGuard([&] {
      oldRuntime.isNull() ? qunsetenv("XDG_RUNTIME_DIR")
                          : qputenv("XDG_RUNTIME_DIR", oldRuntime);
    });
    qputenv("XDG_RUNTIME_DIR", QFile::encodeName(runtimeDir));

    CaptureEditor editor(makeSolidCapture(initialBlue),
                         CaptureEditor::CaptureMode::Region,
                         QuickOutputMode::None, {}, nullptr, false, 10);
    editor.setSuppressSnapshots(true);
    editor.setDelayedTickIntervalForTest(5000);
    editor.setDelayedSettleDelayForTest(0);
    editor.resize(960, 640);
    static_cast<void>(editor.winId());
    LayerShellQt::Window *layer =
        LayerShellQt::Window::get(editor.windowHandle());
    if (!layer) {
      error = QStringLiteral("Could not create LayerShellQt window for delayed test");
      return false;
    }
    layer->setKeyboardInteractivity(
        LayerShellQt::Window::KeyboardInteractivityExclusive);
    layer->setActivateOnShow(true);
    editor.setLayerWindow(layer);
    OverlayDismissal overlayDismissal(editor);

    editor.show();
    if (!QTest::qWaitForWindowExposed(&editor)) {
      error = QStringLiteral("LayerShell delayed editor never exposed");
      return false;
    }
    application.processEvents();

    const QString overlaySockPath =
        QDir(secureRuntimeDirectory()).filePath(QStringLiteral("overlay-close.sock"));
    if (!QFileInfo::exists(overlaySockPath)) {
      error = QStringLiteral("overlay-close.sock not bound before delayed capture");
      return false;
    }

    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(120, 120));
    QTest::mouseMove(&editor, QPoint(380, 320), 10);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(380, 320));
    application.processEvents();

    const QPointer<DelayedCapturePanel> panel(editor.delayedPanelForTest());
    if (!panel) {
      error = QStringLiteral("DelayedCapturePanel did not activate with LayerShell");
      return false;
    }
    if (layer->keyboardInteractivity() !=
        LayerShellQt::Window::KeyboardInteractivityNone) {
      error = QStringLiteral(
          "DelayedCapturePanel::begin() did not drop Exclusive focus");
      return false;
    }

    // Hovering pill switches to Exclusive; leaving switches back to None.
    const QPointF nowCenter = panel->nowButtonRectForTest().center();
    QEnterEvent enter(nowCenter, nowCenter, panel->mapToGlobal(nowCenter));
    QCoreApplication::sendEvent(panel, &enter);
    application.processEvents();
    if (layer->keyboardInteractivity() !=
        LayerShellQt::Window::KeyboardInteractivityExclusive) {
      error = QStringLiteral("Hovering delayed pill did not set Exclusive focus");
      return false;
    }
    QEvent leave(QEvent::Leave);
    QCoreApplication::sendEvent(panel, &leave);
    application.processEvents();
    if (layer->keyboardInteractivity() !=
        LayerShellQt::Window::KeyboardInteractivityNone) {
      error = QStringLiteral("Leaving delayed pill did not restore None focus");
      return false;
    }

    // Internal raise (top->hide(); top->show()) must keep overlay-close.sock
    // bound and avoid dropping concurrent dismissActiveOverlay().
    panel->handleOpenLayerEventForTest(QStringLiteral("omarchy-keyboard-panel"));
    if (!waitUntil(application,
                   [&] { return panel && panel->raiseCountForTest() == 1; },
                   1000)) {
      error = QStringLiteral("LayerShell delayed panel did not perform raise");
      return false;
    }
    if (!QFileInfo::exists(overlaySockPath) || layer->activateOnShow()) {
      error = QStringLiteral(
          "overlay-close.sock missing or activateOnShow stayed true after performOverlayRaise()");
      return false;
    }

    // Esc on focused panel cancels back to Select and restores Exclusive +
    // activateOnShow(true); a late Leave after release() must not steal focus.
    QCoreApplication::sendEvent(panel, &enter);
    application.processEvents();
    QTest::keyClick(panel, Qt::Key_Escape);
    application.processEvents();
    if (editor.delayedPanelActiveForTest() || !editor.selectingForTest() ||
        layer->keyboardInteractivity() !=
            LayerShellQt::Window::KeyboardInteractivityExclusive ||
        !layer->activateOnShow()) {
      error = QStringLiteral(
          "Esc on focused DelayedCapturePanel did not restore Select/Exclusive");
      return false;
    }
    if (panel) {
      QEvent lateLeave(QEvent::Leave);
      QCoreApplication::sendEvent(panel, &lateLeave);
      application.processEvents();
      if (layer->keyboardInteractivity() !=
          LayerShellQt::Window::KeyboardInteractivityExclusive) {
        error = QStringLiteral(
            "Late Leave after DelayedCapturePanel::release() dropped Exclusive");
        return false;
      }
    }

    // Re-trigger delay and verify Super+W on focused panel closes overlay.
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(140, 140));
    QTest::mouseMove(&editor, QPoint(360, 300), 10);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(360, 300));
    application.processEvents();
    DelayedCapturePanel *panel2 = editor.delayedPanelForTest();
    if (!panel2) {
      error = QStringLiteral("Second delayed panel did not start");
      return false;
    }
    const QPointF nowCenter2 = panel2->nowButtonRectForTest().center();
    QEnterEvent enter2(nowCenter2, nowCenter2, panel2->mapToGlobal(nowCenter2));
    QCoreApplication::sendEvent(panel2, &enter2);
    application.processEvents();
    const bool closedInExec = runExpectingLastWindowClosed(application, [&] {
      QTest::keyClick(panel2, Qt::Key_W, Qt::MetaModifier);
    });
    if (editor.delayedPanelActiveForTest() || editor.isVisible() ||
        !closedInExec) {
      error = QStringLiteral(
          "Super+W on focused DelayedCapturePanel did not close overlay cleanly");
      return false;
    }
  }

  // 2. --capture-fullscreen --delay with null source: failed and cancelled
  //    recovery leaves clean Phase::Select without null-source Edit/Export.
  {
    CaptureData skippedInitial;
    skippedInitial.monitor.name = QStringLiteral("eDP-1");
    skippedInitial.monitor.geometry = QRect(0, 0, 960, 640);
    skippedInitial.monitor.pixelSize = QSize(960, 640);
    skippedInitial.previewSize = QSize(960, 640);

    CaptureEditor editor(skippedInitial, CaptureEditor::CaptureMode::Fullscreen,
                         QuickOutputMode::None, {}, nullptr, false, 3);
    editor.setSuppressSnapshots(true);
    editor.setDelayedTickIntervalForTest(15);
    editor.setDelayedSettleDelayForTest(0);
    editor.setDelayedCaptureRunnerForTest(
        [](const MonitorInfo &, CaptureData &, QString &err) {
          err = QStringLiteral("mock capture error");
          return false;
        });
    editor.resize(960, 640);
    editor.show();
    if (!waitUntil(application,
                   [&] {
                     return !editor.delayedPanelActiveForTest() &&
                            editor.statusForTest().contains(
                                QStringLiteral("mock capture error"));
                   },
                   2000)) {
      error = QStringLiteral("Delayed fullscreen failed handler did not fire");
      return false;
    }
    if (!editor.selectingForTest() || !editor.currentSelection().isEmpty() ||
        !editor.selectToolbarButtonRectForTest(QStringLiteral("select-screen"))
             .isEmpty()) {
      error = QStringLiteral(
          "Delayed failure with null source left selection or active toolbar");
      return false;
    }
    // Null source must block Ctrl+A and mouse drags from entering Edit/Export.
    QTest::keyClick(&editor, Qt::Key_A, Qt::ControlModifier);
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(100, 100));
    QTest::mouseMove(&editor, QPoint(300, 300), 10);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(300, 300));
    application.processEvents();
    if (editor.editingForTest() || editor.exportingForTest()) {
      error = QStringLiteral(
          "Null-source Select allowed Ctrl+A/drag into Edit/Export");
      return false;
    }
    const bool closedInExec = runExpectingLastWindowClosed(
        application, [&] { QTest::keyClick(&editor, Qt::Key_Escape); });
    if (editor.isVisible() || !closedInExec) {
      error = QStringLiteral("Esc on failed null-source Select did not close");
      return false;
    }
  }

  // 3. Real launchWorker() (no runner hook) preserves capture_.windows for {app}
  //    slugs, AND cancelled null-source fullscreen recovers via startCapture().
  {
    QTemporaryDir tempRoot;
    if (!tempRoot.isValid()) {
      error = QStringLiteral("Could not create real launchWorker temp dir");
      return false;
    }
    const QString binDir = tempRoot.filePath(QStringLiteral("bin"));
    const QString savedDir = tempRoot.filePath(QStringLiteral("saved"));
    QDir().mkpath(binDir);
    QDir().mkpath(savedDir);

    const QString livePng = tempRoot.filePath(QStringLiteral("live.png"));
    QImage liveImg(960, 640, QImage::Format_ARGB32_Premultiplied);
    liveImg.fill(freshGreen);
    if (!liveImg.save(livePng, "PNG")) {
      error = QStringLiteral("Could not save live PNG for launchWorker test");
      return false;
    }

    const QByteArray fakeHyprctl = QByteArrayLiteral(
        "#!/bin/sh\n"
        "if [ \"$1 $2\" = \"-j clients\" ] || [ \"$1 $2\" = \"clients -j\" ]; then\n"
        "  printf '%s\\n' '[{\"mapped\":true,\"hidden\":false,\"workspace\":{\"id\":1},"
        "\"at\":[100,100],\"size\":[400,300],\"class\":\"kitty\",\"title\":\"Term\"}]'\n"
        "  exit 0\n"
        "fi\n"
        "printf '[]\\n'\n");
    if (!writeExecutable(QDir(binDir).filePath(QStringLiteral("hyprctl")),
                         fakeHyprctl) ||
        !writeExecutable(
            QDir(binDir).filePath(QStringLiteral("omarchy-notification-send")),
            QByteArrayLiteral("#!/bin/sh\nexit 0\n"))) {
      error = QStringLiteral("Could not create mock hyprctl for launchWorker");
      return false;
    }

    const QByteArray oldPath = qgetenv("PATH");
    const QByteArray oldCapture = qgetenv("OMASNAP_TEST_CAPTURE");
    const QByteArray oldSaveDir = qgetenv("OMASNAP_SCREENSHOT_DIR");
    const auto restore = qScopeGuard([&] {
      qputenv("PATH", oldPath);
      oldCapture.isNull() ? qunsetenv("OMASNAP_TEST_CAPTURE")
                          : qputenv("OMASNAP_TEST_CAPTURE", oldCapture);
      oldSaveDir.isNull() ? qunsetenv("OMASNAP_SCREENSHOT_DIR")
                          : qputenv("OMASNAP_SCREENSHOT_DIR", oldSaveDir);
    });
    qputenv("PATH", QFile::encodeName(binDir) + ':' + oldPath);
    qputenv("OMASNAP_TEST_CAPTURE", QFile::encodeName(livePng));
    qputenv("OMASNAP_SCREENSHOT_DIR", QFile::encodeName(savedDir));

    // 3a. Cancelled fullscreen delay with null source invokes startCapture()
    //     and populates capture_.source + capture_.windows.
    {
      CaptureData skippedInitial;
      skippedInitial.monitor.name = QStringLiteral("eDP-1");
      skippedInitial.monitor.workspaceId = 1;
      skippedInitial.monitor.geometry = QRect(0, 0, 960, 640);
      skippedInitial.monitor.pixelSize = QSize(960, 640);
      skippedInitial.previewSize = QSize(960, 640);

      CaptureEditor editor(skippedInitial,
                           CaptureEditor::CaptureMode::Fullscreen,
                           QuickOutputMode::None, {}, nullptr, false, 10);
      editor.setSuppressSnapshots(true);
      editor.setDelayedTickIntervalForTest(5000);
      editor.setDelayedSettleDelayForTest(0);
      editor.resize(960, 640);
      editor.show();
      if (!waitUntil(application,
                     [&] { return editor.delayedPanelActiveForTest(); },
                     1500)) {
        error = QStringLiteral("Null-source fullscreen delay panel did not start");
        return false;
      }
      DelayedCapturePanel *panel = editor.delayedPanelForTest();
      QTest::mouseClick(panel, Qt::LeftButton, Qt::NoModifier,
                        panel->cancelButtonRectForTest().center().toPoint());
      if (!waitUntil(application,
                     [&] {
                       return !editor.captureData().source.isNull() &&
                              !editor.selectToolbarButtonRectForTest(
                                   QStringLiteral("select-screen"))
                                   .isEmpty();
                     },
                     2500)) {
        error = QStringLiteral(
            "Cancelling null-source delayed fullscreen did not recover live Select");
        return false;
      }
      editor.close();
    }

    // 3b. Delayed region capture without runner hook preserves capture_.windows
    //     and produces a -{app}.png filename slug on Save.
    {
      CaptureData initial = makeSolidCapture(initialBlue);
      initial.monitor.workspaceId = 1;
      CaptureEditor editor(initial, CaptureEditor::CaptureMode::Region,
                           QuickOutputMode::Save, {}, nullptr, false, 1);
      editor.setSuppressSnapshots(true);
      editor.setDelayedTickIntervalForTest(15);
      editor.setDelayedSettleDelayForTest(0);
      QString savedPath;
      std::mutex savedMutex;
      editor.setProcessLauncherForTest(
          [&](const QString &program, const QStringList &args) {
            if (program == QLatin1String("omarchy-notification-send")) {
              const qsizetype idx = args.indexOf(QStringLiteral("--image"));
              if (idx >= 0 && idx + 1 < args.size()) {
                const std::lock_guard lock(savedMutex);
                savedPath = args.at(idx + 1);
              }
            }
            return true;
          });
      editor.resize(960, 640);
      editor.show();
      application.processEvents();

      QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(120, 120));
      QTest::mouseMove(&editor, QPoint(420, 340), 10);
      QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                          QPoint(420, 340));
      if (!waitUntil(application,
                     [&] {
                       const std::lock_guard lock(savedMutex);
                       return !savedPath.isEmpty();
                     },
                     3000)) {
        error = QStringLiteral(
            "Real launchWorker() delayed save did not complete");
        return false;
      }
      editor.waitForExport();
      std::lock_guard lock(savedMutex);
      if (editor.captureData().windows.isEmpty() ||
          !savedPath.endsWith(QStringLiteral("-kitty.png"))) {
        error = QStringLiteral(
                    "Real launchWorker() lost capture_.windows (%1) or {app} slug (%2)")
                    .arg(editor.captureData().windows.size())
                    .arg(savedPath);
        return false;
      }
    }
  }

  return true;
}

bool runOccludedNotifyToastFlowChecks(QApplication &application,
                                      QString &error) {
  QTemporaryDir tempRoot;
  if (!tempRoot.isValid()) {
    error = QStringLiteral("Could not create toast smoke temp dir");
    return false;
  }
  const QString runtimeDir = tempRoot.filePath(QStringLiteral("runtime"));
  const QString configDir = tempRoot.filePath(QStringLiteral("config"));
  const QString stateDir = tempRoot.filePath(QStringLiteral("state"));
  const QString binDir = tempRoot.filePath(QStringLiteral("bin"));
  const QString savedDir = tempRoot.filePath(QStringLiteral("saved"));
  QDir().mkpath(runtimeDir);
  QDir().mkpath(configDir);
  QDir().mkpath(stateDir);
  QDir().mkpath(binDir);
  QDir().mkpath(savedDir);
  QFile::setPermissions(runtimeDir, QFileDevice::ReadOwner |
                                        QFileDevice::WriteOwner |
                                        QFileDevice::ExeOwner);

  const QString clipboardFile = tempRoot.filePath(QStringLiteral("clip.png"));
  if (!writeExecutable(
          QDir(binDir).filePath(QStringLiteral("wl-copy")),
          QByteArrayLiteral("#!/bin/sh\ncat > \"$OMASNAP_TEST_CLIPBOARD\"\n")) ||
      !writeExecutable(
          QDir(binDir).filePath(QStringLiteral("wl-paste")),
          QByteArrayLiteral("#!/bin/sh\ncat \"$OMASNAP_TEST_CLIPBOARD\"\n"))) {
    error = QStringLiteral("Could not create fake wl-copy/wl-paste for toast");
    return false;
  }

  const QByteArray oldRuntime = qgetenv("XDG_RUNTIME_DIR");
  const QByteArray oldConfig = qgetenv("XDG_CONFIG_HOME");
  const QByteArray oldState = qgetenv("XDG_STATE_HOME");
  const QByteArray oldSaveDir = qgetenv("OMASNAP_SCREENSHOT_DIR");
  const QByteArray oldRecentDir = qgetenv("OMASNAP_RECENT_DIR");
  const QByteArray oldPath = qgetenv("PATH");
  const QByteArray oldClip = qgetenv("OMASNAP_TEST_CLIPBOARD");
  const QByteArray oldNotify = qgetenv("OMASNAP_NOTIFY");
  const QByteArray oldHypr = qgetenv("HYPRLAND_INSTANCE_SIGNATURE");
  const QByteArray oldWayland = qgetenv("WAYLAND_DISPLAY");
  const auto restoreEnv = qScopeGuard([&] {
    oldRuntime.isNull() ? qunsetenv("XDG_RUNTIME_DIR")
                        : qputenv("XDG_RUNTIME_DIR", oldRuntime);
    oldConfig.isNull() ? qunsetenv("XDG_CONFIG_HOME")
                       : qputenv("XDG_CONFIG_HOME", oldConfig);
    oldState.isNull() ? qunsetenv("XDG_STATE_HOME")
                      : qputenv("XDG_STATE_HOME", oldState);
    oldSaveDir.isNull() ? qunsetenv("OMASNAP_SCREENSHOT_DIR")
                        : qputenv("OMASNAP_SCREENSHOT_DIR", oldSaveDir);
    oldRecentDir.isNull() ? qunsetenv("OMASNAP_RECENT_DIR")
                          : qputenv("OMASNAP_RECENT_DIR", oldRecentDir);
    qputenv("PATH", oldPath);
    oldClip.isNull() ? qunsetenv("OMASNAP_TEST_CLIPBOARD")
                     : qputenv("OMASNAP_TEST_CLIPBOARD", oldClip);
    oldNotify.isNull() ? qunsetenv("OMASNAP_NOTIFY")
                       : qputenv("OMASNAP_NOTIFY", oldNotify);
    oldHypr.isNull() ? qunsetenv("HYPRLAND_INSTANCE_SIGNATURE")
                     : qputenv("HYPRLAND_INSTANCE_SIGNATURE", oldHypr);
    oldWayland.isNull() ? qunsetenv("WAYLAND_DISPLAY")
                        : qputenv("WAYLAND_DISPLAY", oldWayland);
  });
  qputenv("XDG_RUNTIME_DIR", QFile::encodeName(runtimeDir));
  qputenv("XDG_CONFIG_HOME", QFile::encodeName(configDir));
  qputenv("XDG_STATE_HOME", QFile::encodeName(stateDir));
  qputenv("OMASNAP_SCREENSHOT_DIR", QFile::encodeName(savedDir));
  qputenv("OMASNAP_RECENT_DIR",
          QFile::encodeName(tempRoot.filePath(QStringLiteral("recents"))));
  qputenv("PATH", QFile::encodeName(binDir) + ':' + oldPath);
  qputenv("OMASNAP_TEST_CLIPBOARD", QFile::encodeName(clipboardFile));
  qputenv("OMASNAP_NOTIFY", "1");
  qunsetenv("HYPRLAND_INSTANCE_SIGNATURE");
  qunsetenv("WAYLAND_DISPLAY");

  if (!QApplication::quitOnLastWindowClosed()) {
    error = QStringLiteral("Expected QApplication::quitOnLastWindowClosed() to be true");
    return false;
  }

  const QString toastSockPath =
      QDir(secureRuntimeDirectory()).filePath(QStringLiteral("toast-close.sock"));
  const QString overlaySockPath =
      QDir(secureRuntimeDirectory()).filePath(QStringLiteral("overlay-close.sock"));
  const QColor captureGreen(QStringLiteral("#22aa44"));

  struct LaunchCall {
    QString program;
    QStringList args;
  };
  const auto runCaptureToToast = [&](QuickOutputMode mode,
                                     QList<LaunchCall> &launches,
                                     int &lockReleaseCount,
                                     std::unique_ptr<CaptureEditor> &outEditor,
                                     bool *outToastLiveAtRelease = nullptr,
                                     LayerShellQt::Window **outLayer = nullptr) -> bool {
    outEditor = std::make_unique<CaptureEditor>(
        makeSolidCapture(captureGreen), CaptureEditor::CaptureMode::Region,
        mode);
    outEditor->setSuppressSnapshots(true);
    outEditor->setForceOverlayToastForTest(true);
    outEditor->setProcessLauncherForTest(
        [&](const QString &program, const QStringList &args) {
          launches.push_back({program, args});
          return true;
        });
    outEditor->resize(960, 640);
    static_cast<void>(outEditor->winId());
    LayerShellQt::Window *layer =
        LayerShellQt::Window::get(outEditor->windowHandle());
    if (!layer) {
      error = QStringLiteral("Could not obtain LayerShellQt window for toast test");
      return false;
    }
    layer->setKeyboardInteractivity(
        LayerShellQt::Window::KeyboardInteractivityExclusive);
    outEditor->setLayerWindow(layer);
    if (outLayer)
      *outLayer = layer;
    outEditor->setReleaseInstanceLockCallback([&, layer] {
      ++lockReleaseCount;
      if (outToastLiveAtRelease) {
        *outToastLiveAtRelease =
            outEditor->toastPanelActiveForTest() && outEditor->isVisible() &&
            QFileInfo::exists(toastSockPath) &&
            layer->keyboardInteractivity() ==
                LayerShellQt::Window::KeyboardInteractivityNone;
      }
    });
    outEditor->show();
    if (!QTest::qWaitForWindowExposed(outEditor.get())) {
      error = QStringLiteral("Toast test editor was never exposed");
      return false;
    }
    application.processEvents();
    QTest::mousePress(outEditor.get(), Qt::LeftButton, Qt::NoModifier,
                      QPoint(120, 120));
    QTest::mouseMove(outEditor.get(), QPoint(360, 300), 10);
    QTest::mouseRelease(outEditor.get(), Qt::LeftButton, Qt::NoModifier,
                        QPoint(360, 300));
    if (!waitUntil(application,
                   [&] { return outEditor->toastPanelActiveForTest(); }, 2500)) {
      error = QStringLiteral("Occluded --notify capture did not show toast");
      return false;
    }
    outEditor->waitForExport();
    return true;
  };

  // 1. Both (save + copy): lock released AFTER toast + socket live, notification
  //    still fired, card layout, click-through mask, hover keyboard grab + pause,
  //    and × close.
  {
    QList<LaunchCall> launches;
    int lockReleaseCount = 0;
    bool toastLiveAtRelease = false;
    LayerShellQt::Window *layer = nullptr;
    std::unique_ptr<CaptureEditor> editor;
    if (!runCaptureToToast(QuickOutputMode::Both, launches, lockReleaseCount,
                           editor, &toastLiveAtRelease, &layer))
      return false;

    if (lockReleaseCount != 1 || !toastLiveAtRelease) {
      error = QStringLiteral(
                  "Expected lock release once after toast/socket live (count=%1, live=%2)")
                  .arg(lockReleaseCount)
                  .arg(toastLiveAtRelease);
      return false;
    }
    if (layer->keyboardInteractivity() !=
        LayerShellQt::Window::KeyboardInteractivityNone) {
      error = QStringLiteral("Unhovered toast did not release keyboard grab");
      return false;
    }
    const bool sentNotif = std::any_of(
        launches.cbegin(), launches.cend(), [](const LaunchCall &call) {
          return call.program == QLatin1String("omarchy-notification-send");
        });
    if (!sentNotif) {
      error = QStringLiteral(
          "Occluded fallback skipped sendCaptureNotification history call");
      return false;
    }

    OverlayToastPanel *toast = editor->toastPanelForTest();
    if (!toast || !editor->isVisible()) {
      error = QStringLiteral("OverlayToastPanel missing or editor hidden");
      return false;
    }
    if (toast->titleForTest() != QStringLiteral("Screenshot saved and copied") ||
        !toast->subtitleForTest().contains(QStringLiteral("240 × 180"))) {
      error = QStringLiteral("Unexpected toast text: title='%1' sub='%2'")
                  .arg(toast->titleForTest(), toast->subtitleForTest());
      return false;
    }

    const QRectF card = toast->cardRectForTest();
    if (card.top() < 38.0 || !editor->rect().contains(card.toAlignedRect()) ||
        std::abs(card.center().x() - editor->rect().center().x()) > 1.5) {
      error = QStringLiteral("Toast card misplaced: %1,%2 %3x%4")
                  .arg(card.x())
                  .arg(card.y())
                  .arg(card.width())
                  .arg(card.height());
      return false;
    }
    if (!editor->windowHandle() ||
        editor->windowHandle()->mask() != QRegion(card.toAlignedRect())) {
      error = QStringLiteral("Toast surface mask did not match cardRect");
      return false;
    }

    const QImage grabbed = editor->grab().toImage().convertToFormat(
        QImage::Format_ARGB32_Premultiplied);
    if (qAlpha(grabbed.pixel(10, 10)) != 0 ||
        qAlpha(grabbed.pixel(qRound(card.center().x()),
                             qRound(card.center().y()))) == 0) {
      error = QStringLiteral(
          "Toast rendering failed transparency outside card or opacity inside");
      return false;
    }
    if (!QFileInfo::exists(toastSockPath)) {
      error = QStringLiteral("toast-close.sock was not created when shown");
      return false;
    }

    // Hover pauses countdown; leaving resumes it.
    const qreal initialProgress = toast->progressRemainingForTest();
    const QPointF cardCenter = card.center();
    QEnterEvent enter(cardCenter, cardCenter, toast->mapToGlobal(cardCenter));
    QCoreApplication::sendEvent(toast, &enter);
    application.processEvents();
    if (!toast->hoveredForTest() ||
        layer->keyboardInteractivity() !=
            LayerShellQt::Window::KeyboardInteractivityExclusive) {
      error = QStringLiteral(
          "enterEvent on card did not mark toast hovered / enable Exclusive focus");
      return false;
    }
    const qreal pausedAt = toast->progressRemainingForTest();
    QTest::qWait(140);
    application.processEvents();
    if (std::abs(toast->progressRemainingForTest() - pausedAt) > 0.001) {
      error = QStringLiteral("Hover did not pause toast countdown");
      return false;
    }

    QEvent leave(QEvent::Leave);
    QCoreApplication::sendEvent(toast, &leave);
    application.processEvents();
    if (toast->hoveredForTest() ||
        layer->keyboardInteractivity() !=
            LayerShellQt::Window::KeyboardInteractivityNone) {
      error = QStringLiteral(
          "leaveEvent did not unpause toast / restore KeyboardInteractivityNone");
      return false;
    }
    // Moving outside cardRect while remaining inside the widget also unpauses.
    QCoreApplication::sendEvent(toast, &enter);
    application.processEvents();
    if (!toast->hoveredForTest()) {
      error = QStringLiteral("Re-enter onto card did not mark toast hovered");
      return false;
    }
    QMouseEvent moveOutside(QEvent::MouseMove, QPointF(4.0, 4.0),
                            toast->mapToGlobal(QPointF(4.0, 4.0)), Qt::NoButton,
                            Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(toast, &moveOutside);
    application.processEvents();
    if (toast->hoveredForTest() ||
        layer->keyboardInteractivity() !=
            LayerShellQt::Window::KeyboardInteractivityNone) {
      error = QStringLiteral(
          "mouseMoveEvent outside cardRect did not unpause toast");
      return false;
    }
    QTest::qWait(140);
    application.processEvents();
    if (toast->progressRemainingForTest() >= initialProgress - 0.01) {
      error = QStringLiteral("Countdown did not resume after leaveEvent");
      return false;
    }

    // Click × to dismiss cleanly and emit QGuiApplication::lastWindowClosed.
    const bool closedInExec = runExpectingLastWindowClosed(application, [&] {
      QTest::mouseClick(toast, Qt::LeftButton, Qt::NoModifier,
                        toast->closeButtonRectForTest().center().toPoint());
    });
    if (editor->toastPanelActiveForTest() || editor->isVisible() ||
        QFileInfo::exists(toastSockPath) || !closedInExec) {
      error = QStringLiteral(
          "Clicking × did not cleanly close toast and emit lastWindowClosed");
      return false;
    }
  }

  // 2. Save-only title + dismissActiveToast() IPC + lastWindowClosed.
  {
    QList<LaunchCall> launches;
    int lockReleaseCount = 0;
    std::unique_ptr<CaptureEditor> editor;
    if (!runCaptureToToast(QuickOutputMode::Save, launches, lockReleaseCount,
                           editor))
      return false;
    OverlayToastPanel *toast = editor->toastPanelForTest();
    if (toast->titleForTest() != QStringLiteral("Screenshot saved")) {
      error = QStringLiteral("Save-only toast title mismatch: %1")
                  .arg(toast->titleForTest());
      return false;
    }
    bool dismissOk = false;
    const bool closedInExec = runExpectingLastWindowClosed(application, [&] {
      dismissOk = dismissActiveToast(150);
    });
    if (!dismissOk) {
      error = QStringLiteral("dismissActiveToast() returned false for active toast");
      return false;
    }
    if (editor->toastPanelActiveForTest() || editor->isVisible() ||
        QFileInfo::exists(toastSockPath) || !closedInExec) {
      error = QStringLiteral(
          "dismissActiveToast() did not close active toast and emit lastWindowClosed");
      return false;
    }
    if (dismissActiveToast(30)) {
      error = QStringLiteral("dismissActiveToast() returned true when idle");
      return false;
    }
  }

  // 3. Open button, Edit button, natural expiry, and spontaneous closeEvent.
  {
    QList<LaunchCall> launches;
    int lockReleaseCount = 0;
    std::unique_ptr<CaptureEditor> editor;
    if (!runCaptureToToast(QuickOutputMode::Save, launches, lockReleaseCount,
                           editor))
      return false;
    OverlayToastPanel *toast = editor->toastPanelForTest();
    const int beforeCount = static_cast<int>(launches.size());
    const bool closedInExec = runExpectingLastWindowClosed(application, [&] {
      QTest::mouseClick(toast, Qt::LeftButton, Qt::NoModifier,
                        toast->openButtonRectForTest().center().toPoint());
    });
    if (editor->toastPanelActiveForTest() || editor->isVisible() ||
        !closedInExec ||
        launches.size() != beforeCount + 1 ||
        launches.last().program != QStringLiteral("xdg-open") ||
        launches.last().args.size() != 1) {
      error = QStringLiteral("Toast Open button did not launch xdg-open and close");
      return false;
    }
  }
  {
    QList<LaunchCall> launches;
    int lockReleaseCount = 0;
    std::unique_ptr<CaptureEditor> editor;
    if (!runCaptureToToast(QuickOutputMode::Save, launches, lockReleaseCount,
                           editor))
      return false;
    OverlayToastPanel *toast = editor->toastPanelForTest();
    const int beforeCount = static_cast<int>(launches.size());
    const bool closedInExec = runExpectingLastWindowClosed(application, [&] {
      QTest::mouseClick(toast, Qt::LeftButton, Qt::NoModifier,
                        toast->editButtonRectForTest().center().toPoint());
    });
    if (editor->toastPanelActiveForTest() || editor->isVisible() ||
        !closedInExec ||
        launches.size() != beforeCount + 1 ||
        !launches.last().program.endsWith(QStringLiteral("omasnap")) ||
        !launches.last().args.contains(QStringLiteral("--recent"))) {
      error = QStringLiteral("Toast Edit button did not launch omasnap --recent");
      return false;
    }
  }
  {
    QList<LaunchCall> launches;
    int lockReleaseCount = 0;
    std::unique_ptr<CaptureEditor> editor;
    if (!runCaptureToToast(QuickOutputMode::Save, launches, lockReleaseCount,
                           editor))
      return false;
    const bool closedInExec = runExpectingLastWindowClosed(application, [&] {
      editor->toastPanelForTest()->setDurationForTest(120);
    });
    if (editor->toastPanelActiveForTest() || editor->isVisible() ||
        !closedInExec) {
      error = QStringLiteral(
          "Toast did not close automatically on expiry and emit lastWindowClosed");
      return false;
    }
  }

  // 4. Hovered toast accepts Esc / Super+W directly, and focused-pin Super+W
  //    dismissActiveOverlay() also dismisses an active toast when overlay-close.sock
  //    is absent.
  for (const bool superW : {false, true}) {
    QList<LaunchCall> launches;
    int lockReleaseCount = 0;
    LayerShellQt::Window *layer = nullptr;
    std::unique_ptr<CaptureEditor> editor;
    if (!runCaptureToToast(QuickOutputMode::Save, launches, lockReleaseCount,
                           editor, nullptr, &layer))
      return false;
    OverlayToastPanel *toast = editor->toastPanelForTest();
    const QPointF cardCenter = toast->cardRectForTest().center();
    QEnterEvent enter(cardCenter, cardCenter, toast->mapToGlobal(cardCenter));
    QCoreApplication::sendEvent(toast, &enter);
    application.processEvents();
    if (layer->keyboardInteractivity() !=
        LayerShellQt::Window::KeyboardInteractivityExclusive) {
      error = QStringLiteral("Hovering toast did not grant Exclusive keyboard input");
      return false;
    }
    const bool closedInExec = runExpectingLastWindowClosed(application, [&] {
      if (superW)
        QTest::keyClick(toast, Qt::Key_W, Qt::MetaModifier);
      else
        QTest::keyClick(toast, Qt::Key_Escape);
    });
    if (editor->toastPanelActiveForTest() || editor->isVisible() ||
        !closedInExec || QFileInfo::exists(toastSockPath) ||
        layer->keyboardInteractivity() !=
            LayerShellQt::Window::KeyboardInteractivityNone) {
      error = QStringLiteral("%1 did not cleanly dismiss active toast")
                  .arg(superW ? QStringLiteral("Super+W")
                              : QStringLiteral("Esc"));
      return false;
    }
  }
  {
    QList<LaunchCall> launches;
    int lockReleaseCount = 0;
    std::unique_ptr<CaptureEditor> editor;
    if (!runCaptureToToast(QuickOutputMode::Save, launches, lockReleaseCount,
                           editor))
      return false;
    QFile::remove(overlaySockPath);
    bool overlayDismissOk = false;
    const bool closedInExec = runExpectingLastWindowClosed(application, [&] {
      overlayDismissOk = dismissActiveOverlay();
    });
    if (!overlayDismissOk) {
      error = QStringLiteral(
          "dismissActiveOverlay() returned false while OverlayToastPanel was active");
      return false;
    }
    if (editor->toastPanelActiveForTest() || editor->isVisible() ||
        !closedInExec || QFileInfo::exists(toastSockPath)) {
      error = QStringLiteral(
          "dismissActiveOverlay() did not dismiss active OverlayToastPanel");
      return false;
    }
  }

  // 5. Ctrl+S while InlineTextEdit is active commits the draft, hides
  //    InlineTextEdit, and keeps the toast overlay clean outside cardRect.
  {
    QList<LaunchCall> launches;
    int lockReleaseCount = 0;
    CaptureEditor editor(makeSolidCapture(captureGreen),
                         CaptureEditor::CaptureMode::Region,
                         QuickOutputMode::None);
    editor.setSuppressSnapshots(true);
    editor.setForceOverlayToastForTest(true);
    editor.setReleaseInstanceLockCallback([&] { ++lockReleaseCount; });
    editor.setProcessLauncherForTest(
        [&](const QString &program, const QStringList &args) {
          launches.push_back({program, args});
          return true;
        });
    editor.resize(960, 640);
    editor.show();
    if (!QTest::qWaitForWindowExposed(&editor)) {
      error = QStringLiteral("Edit-mode toast test editor was never exposed");
      return false;
    }
    application.processEvents();
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(120, 120));
    QTest::mouseMove(&editor, QPoint(420, 360), 10);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(420, 360));
    application.processEvents();
    QTest::keyClick(&editor, Qt::Key_T);
    application.processEvents();
    QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(220, 220));
    application.processEvents();
    auto *textEditor = editor.findChild<QPlainTextEdit *>();
    if (!textEditor || !textEditor->isVisible()) {
      error = QStringLiteral("Edit-mode text editor did not open for Ctrl+S check");
      return false;
    }
    QTest::keyClicks(textEditor, QStringLiteral("Toast label"));
    QTest::keyClick(textEditor, Qt::Key_S, Qt::ControlModifier);
    if (!waitUntil(application,
                   [&] { return editor.toastPanelActiveForTest(); }, 2500)) {
      error = QStringLiteral("Ctrl+S from active text editor did not show toast");
      return false;
    }
    editor.waitForExport();
    if (textEditor->isVisible()) {
      error = QStringLiteral("InlineTextEdit stayed visible over OverlayToastPanel");
      return false;
    }
    const QImage grabbed = editor.grab().toImage().convertToFormat(
        QImage::Format_ARGB32_Premultiplied);
    if (qAlpha(grabbed.pixel(10, 10)) != 0 ||
        qAlpha(grabbed.pixel(230, 230)) != 0) {
      error = QStringLiteral("Toast background had non-transparent pixels after text edit");
      return false;
    }
    const auto notif = std::find_if(
        launches.cbegin(), launches.cend(), [](const LaunchCall &call) {
          return call.program == QLatin1String("omarchy-notification-send");
        });
    if (notif == launches.cend() || notif->args.isEmpty() ||
        !QFileInfo::exists(notif->args.last())) {
      error = QStringLiteral("Ctrl+S from text editor did not save output file");
      return false;
    }
    const QImage savedImage(notif->args.last());
    bool foundNonGreen = false;
    for (int y = 0; y < savedImage.height() && !foundNonGreen; ++y) {
      for (int x = 0; x < savedImage.width(); ++x) {
        if (savedImage.pixelColor(x, y) != captureGreen) {
          foundNonGreen = true;
          break;
        }
      }
    }
    if (!foundNonGreen) {
      error = QStringLiteral("Ctrl+S from text editor did not commit typed text");
      return false;
    }
    QTest::keyClick(&editor, Qt::Key_Escape);
    application.processEvents();
    if (editor.toastPanelActiveForTest() || editor.isVisible()) {
      error = QStringLiteral("Esc did not dismiss edit-mode toast");
      return false;
    }
  }

  // 6. Real detached launch via QtConcurrent::run survives immediate teardown
  //    after clicking Open without a test launcher hook.
  {
    const QString openedMarker = tempRoot.filePath(QStringLiteral("opened-path.txt"));
    if (!writeExecutable(
            QDir(binDir).filePath(QStringLiteral("xdg-open")),
            QByteArrayLiteral("#!/bin/sh\nprintf '%s' \"$1\" > \"$OMASNAP_TEST_OPENED\"\n")) ||
        !writeExecutable(
            QDir(binDir).filePath(QStringLiteral("omarchy-notification-send")),
            QByteArrayLiteral("#!/bin/sh\nexit 0\n"))) {
      error = QStringLiteral("Could not create fake xdg-open/omarchy-notification-send for toast");
      return false;
    }
    const QByteArray oldOpened = qgetenv("OMASNAP_TEST_OPENED");
    const auto restoreOpened = qScopeGuard([&] {
      oldOpened.isNull() ? qunsetenv("OMASNAP_TEST_OPENED")
                         : qputenv("OMASNAP_TEST_OPENED", oldOpened);
    });
    qputenv("OMASNAP_TEST_OPENED", QFile::encodeName(openedMarker));

    auto editor = std::make_unique<CaptureEditor>(
        makeSolidCapture(captureGreen), CaptureEditor::CaptureMode::Region,
        QuickOutputMode::Save);
    editor->setSuppressSnapshots(true);
    editor->setForceOverlayToastForTest(true);
    editor->resize(960, 640);
    editor->show();
    if (!QTest::qWaitForWindowExposed(editor.get())) {
      error = QStringLiteral("Detached-launch toast test editor was never exposed");
      return false;
    }
    application.processEvents();
    QTest::mousePress(editor.get(), Qt::LeftButton, Qt::NoModifier,
                      QPoint(120, 120));
    QTest::mouseMove(editor.get(), QPoint(360, 300), 10);
    QTest::mouseRelease(editor.get(), Qt::LeftButton, Qt::NoModifier,
                        QPoint(360, 300));
    if (!waitUntil(application,
                   [&] { return editor->toastPanelActiveForTest(); }, 2500)) {
      error = QStringLiteral("Detached-launch toast test did not show toast");
      return false;
    }
    editor->waitForExport();
    OverlayToastPanel *toast = editor->toastPanelForTest();
    QTest::mouseClick(toast, Qt::LeftButton, Qt::NoModifier,
                      toast->openButtonRectForTest().center().toPoint());
    // Destroy CaptureEditor immediately before returning to the event loop;
    // ~OverlayToastPanel() must drain the detached launch future cleanly.
    editor.reset();
    if (!waitUntil(application,
                   [&] { return QFileInfo::exists(openedMarker); }, 2500)) {
      error = QStringLiteral("Detached Open launch was dropped during immediate teardown");
      return false;
    }
    if (readTextFile(openedMarker).isEmpty()) {
      error = QStringLiteral("Fake xdg-open wrote empty path");
      return false;
    }
  }

  // 7. Localized omarchy-i18n labels, narrow 320x240 clamping, Copy-only with
  //    --notify (no toast), CopyAndPreview with autosave=false vs true,
  //    Edit without recentId, and real triggerEdit() detached launch.
  {
    const QByteArray fakeI18n = QByteArrayLiteral(
        "#!/bin/sh\n"
        "case \"$1\" in\n"
        "  capture.screenshotSaved) echo 'Bildschirmfoto gespeichert' ;;\n"
        "  capture.screenshotSavedCopied) echo 'Bildschirmfoto gespeichert und kopiert' ;;\n"
        "  capture.screenshotOpen) echo 'Öffnen_Lang' ;;\n"
        "  capture.screenshotEdit) echo 'Bearbeiten_Lang' ;;\n"
        "  *) echo \"$1\" ;;\n"
        "esac\n");
    if (!writeExecutable(QDir(binDir).filePath(QStringLiteral("omarchy-i18n")),
                         fakeI18n)) {
      error = QStringLiteral("Could not create fake omarchy-i18n for toast");
      return false;
    }

    // 7a. Localized labels + narrow 320x240 monitor.
    {
      CaptureEditor editor(makeSolidCapture(captureGreen, {320, 240}),
                           CaptureEditor::CaptureMode::Region,
                           QuickOutputMode::Both);
      editor.setSuppressSnapshots(true);
      editor.setForceOverlayToastForTest(true);
      editor.setProcessLauncherForTest(
          [](const QString &, const QStringList &) { return true; });
      editor.resize(320, 240);
      editor.show();
      if (!QTest::qWaitForWindowExposed(&editor)) {
        error = QStringLiteral("Narrow localized toast editor never exposed");
        return false;
      }
      application.processEvents();
      QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(40, 80));
      QTest::mouseMove(&editor, QPoint(260, 200), 10);
      QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                          QPoint(260, 200));
      if (!waitUntil(application,
                     [&] { return editor.toastPanelActiveForTest(); }, 2500)) {
        error = QStringLiteral("Narrow localized toast did not appear");
        return false;
      }
      editor.waitForExport();
      OverlayToastPanel *toast = editor.toastPanelForTest();
      if (toast->titleForTest() !=
              QStringLiteral("Bildschirmfoto gespeichert und kopiert") ||
          toast->openLabelForTest() != QStringLiteral("Öffnen_Lang") ||
          toast->editLabelForTest() != QStringLiteral("Bearbeiten_Lang")) {
        error = QStringLiteral("Toast did not localize title/buttons: '%1' / '%2' / '%3'")
                    .arg(toast->titleForTest(), toast->openLabelForTest(),
                         toast->editLabelForTest());
        return false;
      }
      const QRectF card = toast->cardRectForTest();
      const QRectF openR = toast->openButtonRectForTest();
      const QRectF editR = toast->editButtonRectForTest();
      const QRectF closeR = toast->closeButtonRectForTest();
      if (!QRectF(editor.rect()).contains(card) || !card.contains(openR) ||
          !card.contains(editR) || !card.contains(closeR) ||
          openR.intersects(editR) || openR.intersects(closeR) ||
          editR.intersects(closeR)) {
        error = QStringLiteral("Narrow 320x240 localized toast rects escaped or overlapped");
        return false;
      }
      const bool closedInExec = runExpectingLastWindowClosed(application, [&] {
        QTest::mouseClick(toast, Qt::LeftButton, Qt::NoModifier,
                          closeR.center().toPoint());
      });
      if (editor.isVisible() || !closedInExec) {
        error = QStringLiteral("Narrow localized toast close failed");
        return false;
      }
    }

    // 7b. OutputMode::Copy with --notify does NOT show OverlayToastPanel.
    {
      CaptureEditor editor(makeSolidCapture(captureGreen),
                           CaptureEditor::CaptureMode::Region,
                           QuickOutputMode::Copy);
      editor.setSuppressSnapshots(true);
      editor.setForceOverlayToastForTest(true);
      editor.setProcessLauncherForTest(
          [](const QString &, const QStringList &) { return true; });
      editor.resize(960, 640);
      editor.show();
      if (!QTest::qWaitForWindowExposed(&editor)) {
        error = QStringLiteral("Copy+--notify toast check editor never exposed");
        return false;
      }
      application.processEvents();
      QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(100, 100));
      QTest::mouseMove(&editor, QPoint(300, 260), 10);
      QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                          QPoint(300, 260));
      if (!waitUntil(application, [&] { return !editor.isVisible(); }, 2500)) {
        error = QStringLiteral("Copy+--notify did not close cleanly");
        return false;
      }
      editor.waitForExport();
      if (editor.toastPanelActiveForTest()) {
        error = QStringLiteral("Copy+--notify unexpectedly showed OverlayToastPanel");
        return false;
      }
    }

    // 7c. CopyAndPreview with autosave=false (preview pin) vs autosave=true (toast).
    {
      QDir().mkpath(QFileInfo(defaultConfigPath()).absolutePath());
      for (const bool autosave : {false, true}) {
        QFile cfg(defaultConfigPath());
        if (!cfg.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
            cfg.write(autosave ? "[output]\nautosave = true\n"
                               : "[output]\nautosave = false\n") < 0) {
          error = QStringLiteral("Could not write autosave test config");
          return false;
        }
        cfg.close();

        QString previewPin;
        CaptureEditor editor(makeSolidCapture(captureGreen),
                             CaptureEditor::CaptureMode::Region,
                             QuickOutputMode::CopyAndPreview);
        editor.setSuppressSnapshots(true);
        editor.setForceOverlayToastForTest(true);
        editor.setProcessLauncherForTest(
            [&](const QString &, const QStringList &args) {
              if (args.size() == 2 &&
                  args.first() == QStringLiteral("--preview")) {
                previewPin = args.last();
              }
              return true;
            });
        const auto cleanupPin = qScopeGuard([&] {
          if (!previewPin.isEmpty()) {
            QFile::remove(previewPin);
            QFile::remove(operationLogPath(previewPin));
            QFile::remove(PinSnapshotFile::thumbnailPath(previewPin));
          }
        });
        editor.resize(960, 640);
        editor.show();
        application.processEvents();
        QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                          QPoint(100, 100));
        QTest::mouseMove(&editor, QPoint(320, 260), 10);
        QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                            QPoint(320, 260));
        if (autosave) {
          if (!waitUntil(application,
                         [&] { return editor.toastPanelActiveForTest(); },
                         2500)) {
            error = QStringLiteral("autosave=true CopyAndPreview did not show toast");
            return false;
          }
          editor.waitForExport();
          editor.toastPanelForTest()->dismiss();
          application.processEvents();
        } else {
          if (!waitUntil(application, [&] { return !editor.isVisible(); },
                         2500)) {
            error = QStringLiteral("autosave=false CopyAndPreview did not close");
            return false;
          }
          editor.waitForExport();
          if (editor.toastPanelActiveForTest() || previewPin.isEmpty()) {
            error = QStringLiteral(
                "autosave=false CopyAndPreview showed toast or skipped preview");
            return false;
          }
        }
      }
    }

    // 7d. OverlayToastPanel Edit without recentId omits --recent.
    {
      QString launchedProg;
      QStringList launchedArgs;
      OverlayToastPanel::Data data;
      data.title = QStringLiteral("Saved");
      data.savedPath = tempRoot.filePath(QStringLiteral("plain.png"));
      data.launcher = [&](const QString &prog, const QStringList &args) {
        launchedProg = prog;
        launchedArgs = args;
        return true;
      };
      OverlayToastPanel panel(std::move(data), nullptr);
      panel.resize(960, 640);
      panel.present();
      QTest::mouseClick(&panel, Qt::LeftButton, Qt::NoModifier,
                        panel.editButtonRectForTest().center().toPoint());
      application.processEvents();
      if (!launchedProg.endsWith(QStringLiteral("omasnap")) ||
          launchedArgs.contains(QStringLiteral("--recent")) ||
          launchedArgs != QStringList{tempRoot.filePath(QStringLiteral("plain.png"))}) {
        error = QStringLiteral("Edit without recentId passed unexpected args");
        return false;
      }
    }

    // 7e. Real detached triggerEdit() spawns omasnap which binds overlay-close.sock
    //     and exits cleanly when dismissed via dismissActiveOverlay().
    {
      auto editor = std::make_unique<CaptureEditor>(
          makeSolidCapture(captureGreen), CaptureEditor::CaptureMode::Region,
          QuickOutputMode::Save);
      editor->setSuppressSnapshots(true);
      editor->setForceOverlayToastForTest(true);
      editor->resize(960, 640);
      editor->show();
      if (!QTest::qWaitForWindowExposed(editor.get())) {
        error = QStringLiteral("Real Edit launch toast editor never exposed");
        return false;
      }
      application.processEvents();
      QTest::mousePress(editor.get(), Qt::LeftButton, Qt::NoModifier,
                        QPoint(120, 120));
      QTest::mouseMove(editor.get(), QPoint(360, 300), 10);
      QTest::mouseRelease(editor.get(), Qt::LeftButton, Qt::NoModifier,
                          QPoint(360, 300));
      if (!waitUntil(application,
                     [&] { return editor->toastPanelActiveForTest(); }, 2500)) {
        error = QStringLiteral("Real Edit launch toast did not appear");
        return false;
      }
      editor->waitForExport();
      OverlayToastPanel *toast = editor->toastPanelForTest();
      QTest::mouseClick(toast, Qt::LeftButton, Qt::NoModifier,
                        toast->editButtonRectForTest().center().toPoint());
      editor.reset();
      if (!waitUntil(application,
                     [&] { return QFileInfo::exists(overlaySockPath); }, 5000)) {
        error = QStringLiteral(
            "Real detached Edit launch did not open omasnap overlay");
        return false;
      }
      if (!dismissActiveOverlay() ||
          !waitUntil(application,
                     [&] { return !QFileInfo::exists(overlaySockPath); },
                     4000)) {
        error = QStringLiteral(
            "Spawned Edit omasnap overlay did not exit on dismissActiveOverlay()");
        return false;
      }
    }
  }

  return true;
}

bool runQuickOutputLastRegionChecks(QApplication &application, QString &error) {
  QTemporaryDir tempRoot;
  if (!tempRoot.isValid()) {
    error = QStringLiteral("Could not create quick-output Last runtime dir");
    return false;
  }
  const QString runtimeDir = tempRoot.filePath(QStringLiteral("runtime"));
  const QString configDir = tempRoot.filePath(QStringLiteral("config"));
  const QString stateDir = tempRoot.filePath(QStringLiteral("state"));
  const QString binDir = tempRoot.filePath(QStringLiteral("bin"));
  const QString savedDir = tempRoot.filePath(QStringLiteral("saved"));
  const QString clipboardFile =
      tempRoot.filePath(QStringLiteral("quick-clipboard.png"));
  QDir().mkpath(runtimeDir);
  QDir().mkpath(configDir);
  QDir().mkpath(stateDir);
  QDir().mkpath(binDir);
  QDir().mkpath(savedDir);
  QFile::setPermissions(runtimeDir, QFileDevice::ReadOwner |
                                        QFileDevice::WriteOwner |
                                        QFileDevice::ExeOwner);
  if (!writeExecutable(
          QDir(binDir).filePath(QStringLiteral("wl-copy")),
          QByteArrayLiteral("#!/bin/sh\ncat > \"$OMASNAP_TEST_CLIPBOARD\"\n")) ||
      !writeExecutable(
          QDir(binDir).filePath(QStringLiteral("wl-paste")),
          QByteArrayLiteral("#!/bin/sh\ncat \"$OMASNAP_TEST_CLIPBOARD\"\n")) ||
      !writeExecutable(
          QDir(binDir).filePath(QStringLiteral("omarchy-notification-send")),
          QByteArrayLiteral("#!/bin/sh\nexit 0\n"))) {
    error = QStringLiteral("Could not create quick-output Last mock tools");
    return false;
  }

  const QByteArray oldRuntime = qgetenv("XDG_RUNTIME_DIR");
  const QByteArray oldConfig = qgetenv("XDG_CONFIG_HOME");
  const QByteArray oldState = qgetenv("XDG_STATE_HOME");
  const QByteArray oldSaveDir = qgetenv("OMASNAP_SCREENSHOT_DIR");
  const QByteArray oldPath = qgetenv("PATH");
  const QByteArray oldClip = qgetenv("OMASNAP_TEST_CLIPBOARD");
  const auto restoreEnv = qScopeGuard([&] {
    oldRuntime.isNull() ? qunsetenv("XDG_RUNTIME_DIR")
                        : qputenv("XDG_RUNTIME_DIR", oldRuntime);
    oldConfig.isNull() ? qunsetenv("XDG_CONFIG_HOME")
                       : qputenv("XDG_CONFIG_HOME", oldConfig);
    oldState.isNull() ? qunsetenv("XDG_STATE_HOME")
                      : qputenv("XDG_STATE_HOME", oldState);
    oldSaveDir.isNull() ? qunsetenv("OMASNAP_SCREENSHOT_DIR")
                        : qputenv("OMASNAP_SCREENSHOT_DIR", oldSaveDir);
    qputenv("PATH", oldPath);
    oldClip.isNull() ? qunsetenv("OMASNAP_TEST_CLIPBOARD")
                     : qputenv("OMASNAP_TEST_CLIPBOARD", oldClip);
  });
  qputenv("XDG_RUNTIME_DIR", QFile::encodeName(runtimeDir));
  qputenv("XDG_CONFIG_HOME", QFile::encodeName(configDir));
  qputenv("XDG_STATE_HOME", QFile::encodeName(stateDir));
  qputenv("OMASNAP_SCREENSHOT_DIR", QFile::encodeName(savedDir));
  qputenv("PATH", QFile::encodeName(binDir) + ':' + oldPath);
  qputenv("OMASNAP_TEST_CLIPBOARD", QFile::encodeName(clipboardFile));

  const QColor initialGreen(QStringLiteral("#228844"));
  const QRect targetRegion(100, 110, 220, 160);
  if (!writeStoredRegionFile(QStringLiteral("eDP-1"), {960, 640},
                             targetRegion)) {
    error = QStringLiteral("Could not seed quick-output capture-region file");
    return false;
  }

  struct ModeCase {
    QuickOutputMode mode;
    bool immediatePending;
    bool expectsClipboard;
    bool expectsSavedNotification;
    QString label;
  };
  const QList<ModeCase> cases = {
      {QuickOutputMode::Copy, false, true, false,
       QStringLiteral("QuickOutputMode::Copy (loaded)")},
      {QuickOutputMode::Save, true, false, true,
       QStringLiteral("QuickOutputMode::Save (pending)")},
      {QuickOutputMode::Both, false, true, true,
       QStringLiteral("QuickOutputMode::Both (loaded)")},
  };

  for (const ModeCase &tc : cases) {
    QFile::remove(clipboardFile);
    std::mutex launcherMutex;
    bool notified = false;
    QString savedPath;
    CaptureEditor editor(makeSolidCapture(initialGreen),
                         CaptureEditor::CaptureMode::Region, tc.mode);
    editor.setSuppressSnapshots(true);
    editor.setProcessLauncherForTest(
        [&](const QString &program, const QStringList &args) {
          if (program == QLatin1String("omarchy-notification-send") &&
              !args.isEmpty()) {
            const std::lock_guard lock(launcherMutex);
            notified = true;
            const qsizetype imageIdx = args.indexOf(QStringLiteral("--image"));
            if (imageIdx >= 0 && imageIdx + 1 < args.size())
              savedPath = args.at(imageIdx + 1);
          }
          return true;
        });
    editor.resize(960, 640);
    editor.show();
    if (!QTest::qWaitForWindowExposed(&editor)) {
      error = QStringLiteral("%1 editor was never exposed").arg(tc.label);
      return false;
    }

    if (!tc.immediatePending) {
      if (!waitUntil(
              application,
              [&] {
                return !editor
                            .selectToolbarButtonRectForTest(
                                QStringLiteral("select-last"))
                            .isEmpty();
              },
              1500)) {
        error = QStringLiteral("%1 did not load select-last button").arg(tc.label);
        return false;
      }
      const QPoint lastCenter =
          editor.selectToolbarButtonRectForTest(QStringLiteral("select-last"))
              .center()
              .toPoint();
      QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, lastCenter);
    } else {
      QTest::keyClick(&editor, Qt::Key_R);
    }

    if (!waitUntil(
            application,
            [&] {
              if (tc.expectsSavedNotification) {
                const std::lock_guard lock(launcherMutex);
                return notified;
              }
              return !editor.isVisible() && QFileInfo::exists(clipboardFile);
            },
            2500)) {
      error = QStringLiteral("%1 did not restore Last region and output")
                  .arg(tc.label);
      return false;
    }
    editor.waitForExport();
    QString recordedSavedPath;
    {
      const std::lock_guard lock(launcherMutex);
      recordedSavedPath = savedPath;
    }
    if (editor.currentSelection().toRect() != targetRegion) {
      error = QStringLiteral("%1 restored wrong selection %2,%3 %4x%5")
                  .arg(tc.label)
                  .arg(editor.currentSelection().x())
                  .arg(editor.currentSelection().y())
                  .arg(editor.currentSelection().width())
                  .arg(editor.currentSelection().height());
      return false;
    }
    if (tc.expectsClipboard &&
        QImage(clipboardFile).size() != targetRegion.size()) {
      error = QStringLiteral("%1 did not copy restored region size")
                  .arg(tc.label);
      return false;
    }
    if (tc.expectsSavedNotification &&
        (recordedSavedPath.isEmpty() || !QFileInfo::exists(recordedSavedPath))) {
      error = QStringLiteral("%1 did not save restored region PNG")
                  .arg(tc.label);
      return false;
    }
    editor.close();
  }

  return true;
}

bool runNullSourceRetryOverlayTransparencyAndSettleChecks(
    QApplication &application, QString &error) {
  QTemporaryDir tempRoot;
  if (!tempRoot.isValid()) {
    error = QStringLiteral("Could not create retry-overlay smoke temp dir");
    return false;
  }
  const QString binDir = tempRoot.filePath(QStringLiteral("bin"));
  const QString stateDir = tempRoot.filePath(QStringLiteral("state"));
  QDir().mkpath(binDir);
  QDir().mkpath(stateDir);

  const QString livePng = tempRoot.filePath(QStringLiteral("live.png"));
  const QString hyprctlLog = tempRoot.filePath(QStringLiteral("hyprctl.log"));
  const QColor freshGreen(QStringLiteral("#22aa44"));
  QImage liveImg(960, 640, QImage::Format_ARGB32_Premultiplied);
  liveImg.fill(freshGreen);

  const QByteArray fakeHyprctl = QByteArrayLiteral(
      "#!/bin/sh\n"
      "if [ \"$1 $2\" = \"-j clients\" ] || [ \"$1 $2\" = \"clients -j\" ]; then\n"
      "  printf 'clients\\n' >> \"$OMASNAP_TEST_HYPRCTL_LOG\"\n"
      "  printf '%s\\n' '[{\"mapped\":true,\"hidden\":false,\"workspace\":{\"id\":1},"
      "\"at\":[100,100],\"size\":[400,300],\"class\":\"kitty\",\"title\":\"Term\"}]'\n"
      "  exit 0\n"
      "fi\n"
      "printf '[]\\n'\n");
  if (!writeExecutable(QDir(binDir).filePath(QStringLiteral("hyprctl")),
                       fakeHyprctl)) {
    error = QStringLiteral("Could not create mock hyprctl for retry-overlay test");
    return false;
  }

  const QByteArray oldPath = qgetenv("PATH");
  const QByteArray oldCapture = qgetenv("OMASNAP_TEST_CAPTURE");
  const QByteArray oldState = qgetenv("XDG_STATE_HOME");
  const QByteArray oldLog = qgetenv("OMASNAP_TEST_HYPRCTL_LOG");
  const auto restore = qScopeGuard([&] {
    qputenv("PATH", oldPath);
    oldCapture.isNull() ? qunsetenv("OMASNAP_TEST_CAPTURE")
                        : qputenv("OMASNAP_TEST_CAPTURE", oldCapture);
    oldState.isNull() ? qunsetenv("XDG_STATE_HOME")
                      : qputenv("XDG_STATE_HOME", oldState);
    oldLog.isNull() ? qunsetenv("OMASNAP_TEST_HYPRCTL_LOG")
                    : qputenv("OMASNAP_TEST_HYPRCTL_LOG", oldLog);
  });
  qputenv("PATH", QFile::encodeName(binDir) + ':' + oldPath);
  qputenv("OMASNAP_TEST_CAPTURE", QFile::encodeName(livePng));
  qputenv("XDG_STATE_HOME", QFile::encodeName(stateDir));
  qputenv("OMASNAP_TEST_HYPRCTL_LOG", QFile::encodeName(hyprctlLog));

  // Pre-expand the shortcut guide via its persisted state marker so we verify
  // it stays hidden across the delayed panel -> retry transition.
  const QString appStateDir =
      QStandardPaths::writableLocation(QStandardPaths::StateLocation);
  QDir().mkpath(appStateDir);
  {
    QFile marker(QDir(appStateDir).filePath(QStringLiteral("shortcuts-shown")));
    if (!marker.open(QIODevice::WriteOnly)) {
      error = QStringLiteral("Could not write shortcuts-shown marker");
      return false;
    }
  }

  auto makeSkippedInitial = [] {
    CaptureData skipped;
    skipped.monitor.name = QStringLiteral("eDP-1");
    skipped.monitor.workspaceId = 1;
    skipped.monitor.geometry = QRect(0, 0, 960, 640);
    skipped.monitor.pixelSize = QSize(960, 640);
    skipped.previewSize = QSize(960, 640);
    return skipped;
  };

  auto countHyprctlCalls = [&hyprctlLog] {
    QFile file(hyprctlLog);
    if (!file.open(QIODevice::ReadOnly))
      return 0;
    int lines = 0;
    while (!file.atEnd()) {
      if (!file.readLine().trimmed().isEmpty())
        ++lines;
    }
    return lines;
  };

  auto checkRetryTransparentAndHiddenGuide =
      [&](CaptureEditor &editor, ShortcutGuide *guide, const QString &label) {
        if (editor.delayedPanelActiveForTest() ||
            !editor.capturePendingForTest()) {
          error = QStringLiteral(
                      "%1: expected capturePending_ active after panel ended "
                      "(delayed=%2 pending=%3)")
                      .arg(label)
                      .arg(editor.delayedPanelActiveForTest())
                      .arg(editor.capturePendingForTest());
          return false;
        }
        if (!guide || !guide->expanded() || guide->isVisible()) {
          error = QStringLiteral(
                      "%1: shortcutGuide_ became visible while capturePending_ "
                      "was active")
                      .arg(label);
          return false;
        }
        if (QPaintDevice *device = editor.backingStore()->paintDevice();
            device && device->devType() == QInternal::Image) {
          if (!checkAllTransparent(*static_cast<QImage *>(device),
                                   label + QStringLiteral(" backing store"),
                                   error)) {
            return false;
          }
        }
        if (!checkAllTransparent(editor.grab().toImage(),
                                 label + QStringLiteral(" editor.grab()"),
                                 error)) {
          return false;
        }
        return true;
      };

  // 1. Cancelled --capture-fullscreen --delay with null source:
  //    must clear surface + hide shortcutGuide_ + settle >= 200ms before
  //    launching captureMonitorPixels(), then land clean Select pixels.
  {
    QFile::remove(hyprctlLog);
    if (!liveImg.save(livePng, "PNG")) {
      error = QStringLiteral("Could not save live PNG for cancel retry test");
      return false;
    }
    CaptureEditor editor(makeSkippedInitial(),
                         CaptureEditor::CaptureMode::Fullscreen,
                         QuickOutputMode::None, {}, nullptr, false, 10);
    editor.setSuppressSnapshots(true);
    editor.setDelayedTickIntervalForTest(5000);
    editor.setDelayedSettleDelayForTest(250);
    editor.resize(960, 640);
    editor.show();
    if (!QTest::qWaitForWindowExposed(&editor) ||
        !waitUntil(application,
                   [&] { return editor.delayedPanelActiveForTest(); }, 1500)) {
      error = QStringLiteral("Cancel retry test panel did not become active");
      return false;
    }
    auto *guide = editor.findChild<ShortcutGuide *>();
    if (!guide || !guide->expanded() || guide->isVisible()) {
      error = QStringLiteral(
          "ShortcutGuide was not expanded+hidden during delayed panel");
      return false;
    }
    DelayedCapturePanel *panel = editor.delayedPanelForTest();
    QElapsedTimer retryClock;
    retryClock.start();
    QTest::mouseClick(panel, Qt::LeftButton, Qt::NoModifier,
                      panel->cancelButtonRectForTest().center().toPoint());
    if (!checkRetryTransparentAndHiddenGuide(
            editor, guide, QStringLiteral("Cancelled fullscreen retry"))) {
      return false;
    }
    QTest::qWait(15);
    application.processEvents();
    if (retryClock.elapsed() < 200 &&
        (countHyprctlCalls() != 0 || !editor.capturePendingForTest() ||
         !editor.captureData().source.isNull())) {
      error = QStringLiteral(
          "Cancelled retry launched captureMonitorPixels() before 200ms settle "
          "(calls=%1 elapsed=%2ms)")
                  .arg(countHyprctlCalls())
                  .arg(retryClock.elapsed());
      return false;
    }
    if (!waitUntil(application,
                   [&] {
                     return !editor.capturePendingForTest() &&
                            !editor.captureData().source.isNull() &&
                            editor.selectingForTest();
                   },
                   2500)) {
      error = QStringLiteral("Cancelled retry did not finish into Select");
      return false;
    }
    if (retryClock.elapsed() < 200 || countHyprctlCalls() != 1 ||
        editor.captureData().source.pixelColor(20, 20) != freshGreen ||
        editor.selectToolbarButtonRectForTest(QStringLiteral("select-screen"))
            .isEmpty() ||
        !guide->isVisible() ||
        (editor.windowHandle() && !editor.windowHandle()->mask().isEmpty())) {
      error = QStringLiteral(
          "Cancelled retry post-capture state mismatch (elapsed=%1ms calls=%2 "
          "guideVisible=%3)")
                  .arg(retryClock.elapsed())
                  .arg(countHyprctlCalls())
                  .arg(guide->isVisible());
      return false;
    }
    editor.close();
  }

  // 2. Failed --capture-fullscreen --delay with null source:
  //    must stay transparent + keep shortcutGuide_ hidden + wait >= 200ms
  //    before retry captureMonitorPixels(), then recover into clean Select.
  {
    QFile::remove(hyprctlLog);
    QFile::remove(livePng);
    CaptureEditor editor(makeSkippedInitial(),
                         CaptureEditor::CaptureMode::Fullscreen,
                         QuickOutputMode::None, {}, nullptr, false, 10);
    editor.setSuppressSnapshots(true);
    editor.setDelayedTickIntervalForTest(5000);
    editor.setDelayedSettleDelayForTest(250);
    editor.resize(960, 640);
    editor.show();
    if (!QTest::qWaitForWindowExposed(&editor) ||
        !waitUntil(application,
                   [&] { return editor.delayedPanelActiveForTest(); }, 1500)) {
      error = QStringLiteral("Failed retry test panel did not become active");
      return false;
    }
    auto *guide = editor.findChild<ShortcutGuide *>();
    DelayedCapturePanel *panel = editor.delayedPanelForTest();
    QElapsedTimer retryClock;
    QObject::connect(panel, &DelayedCapturePanel::failed, &editor,
                     [&] { retryClock.start(); });
    const QSignalSpy failedSpy(panel, &DelayedCapturePanel::failed);
    QTest::mouseClick(panel, Qt::LeftButton, Qt::NoModifier,
                      panel->nowButtonRectForTest().center().toPoint());
    QElapsedTimer waitFail;
    waitFail.start();
    while (failedSpy.count() == 0 && waitFail.elapsed() < 2000) {
      application.processEvents(QEventLoop::AllEvents, 5);
      if (failedSpy.count() == 0)
        QTest::qWait(1);
    }
    if (failedSpy.count() != 1 || !retryClock.isValid()) {
      error = QStringLiteral("Delayed panel did not emit failed");
      return false;
    }
    if (!liveImg.save(livePng, "PNG")) {
      error = QStringLiteral("Could not save live PNG for failed retry recovery");
      return false;
    }
    if (!checkRetryTransparentAndHiddenGuide(
            editor, guide, QStringLiteral("Failed fullscreen retry"))) {
      return false;
    }
    QTest::qWait(15);
    application.processEvents();
    if (retryClock.elapsed() < 200 &&
        (countHyprctlCalls() != 1 || !editor.capturePendingForTest() ||
         !editor.captureData().source.isNull())) {
      error = QStringLiteral(
          "Failed retry launched captureMonitorPixels() before 200ms settle "
          "(calls=%1 elapsed=%2ms)")
                  .arg(countHyprctlCalls())
                  .arg(retryClock.elapsed());
      return false;
    }
    if (!waitUntil(application,
                   [&] {
                     return !editor.capturePendingForTest() &&
                            !editor.captureData().source.isNull() &&
                            editor.selectingForTest();
                   },
                   2500)) {
      error = QStringLiteral("Failed retry did not finish into Select");
      return false;
    }
    if (retryClock.elapsed() < 200 || countHyprctlCalls() != 2 ||
        editor.captureData().source.pixelColor(20, 20) != freshGreen ||
        editor.selectToolbarButtonRectForTest(QStringLiteral("select-screen"))
            .isEmpty() ||
        !guide->isVisible() ||
        (editor.windowHandle() && !editor.windowHandle()->mask().isEmpty())) {
      error = QStringLiteral(
          "Failed retry post-capture state mismatch (elapsed=%1ms calls=%2 "
          "guideVisible=%3)")
                  .arg(retryClock.elapsed())
                  .arg(countHyprctlCalls())
                  .arg(guide->isVisible());
      return false;
    }
    editor.close();
  }

  // 3. Failed --capture-fullscreen --delay where fallback retry also fails:
  //    stays transparent during grab, then restores mask & shows error after.
  {
    QFile::remove(hyprctlLog);
    QFile::remove(livePng);
    CaptureEditor editor(makeSkippedInitial(),
                         CaptureEditor::CaptureMode::Fullscreen,
                         QuickOutputMode::None, {}, nullptr, false, 10);
    editor.setSuppressSnapshots(true);
    editor.setDelayedTickIntervalForTest(5000);
    editor.setDelayedSettleDelayForTest(40);
    editor.resize(960, 640);
    editor.show();
    if (!QTest::qWaitForWindowExposed(&editor) ||
        !waitUntil(application,
                   [&] { return editor.delayedPanelActiveForTest(); }, 1500)) {
      error = QStringLiteral("Double-fail test panel did not become active");
      return false;
    }
    DelayedCapturePanel *panel = editor.delayedPanelForTest();
    QTest::mouseClick(panel, Qt::LeftButton, Qt::NoModifier,
                      panel->nowButtonRectForTest().center().toPoint());
    if (!waitUntil(application,
                   [&] {
                     return !editor.delayedPanelActiveForTest() &&
                            !editor.capturePendingForTest();
                   },
                   2500)) {
      error = QStringLiteral("Double-fail retry did not finish");
      return false;
    }
    if (editor.statusForTest() != QStringLiteral("Screen capture failed") ||
        !editor.selectingForTest() || !editor.captureData().source.isNull() ||
        (editor.windowHandle() && !editor.windowHandle()->mask().isEmpty())) {
      error = QStringLiteral("Double-fail post-capture status/mask mismatch: %1")
                  .arg(editor.statusForTest());
      return false;
    }
    const bool closedInExec = runExpectingLastWindowClosed(
        application, [&] { QTest::keyClick(&editor, Qt::Key_Escape); });
    if (editor.isVisible() || !closedInExec) {
      error = QStringLiteral("Esc after double-fail did not close editor");
      return false;
    }
  }

  // 4. Closing/destroying editor mid-settle before retry captureWatcher_
  //    starts: never launches a late captureMonitorPixels() and exits cleanly.
  {
    QFile::remove(hyprctlLog);
    if (!liveImg.save(livePng, "PNG")) {
      error = QStringLiteral("Could not save live PNG for mid-settle close");
      return false;
    }
    auto editor = std::make_unique<CaptureEditor>(
        makeSkippedInitial(), CaptureEditor::CaptureMode::Fullscreen,
        QuickOutputMode::None, OperationLog{}, nullptr, false, 10);
    editor->setSuppressSnapshots(true);
    editor->setDelayedTickIntervalForTest(5000);
    editor->setDelayedSettleDelayForTest(120);
    editor->resize(960, 640);
    editor->show();
    if (!QTest::qWaitForWindowExposed(editor.get()) ||
        !waitUntil(application,
                   [&] { return editor->delayedPanelActiveForTest(); }, 1500)) {
      error = QStringLiteral("Mid-settle close test panel did not become active");
      return false;
    }
    DelayedCapturePanel *panel = editor->delayedPanelForTest();
    QTest::mouseClick(panel, Qt::LeftButton, Qt::NoModifier,
                      panel->cancelButtonRectForTest().center().toPoint());
    if (!editor->capturePendingForTest() || countHyprctlCalls() != 0) {
      error = QStringLiteral("Mid-settle close test did not enter pending settle");
      return false;
    }
    QTest::qWait(15);
    application.processEvents();
    if (countHyprctlCalls() != 0) {
      error = QStringLiteral("Mid-settle close launched capture early");
      return false;
    }
    QTest::keyClick(editor.get(), Qt::Key_Escape);
    application.processEvents();
    if (editor->isVisible() || editor->capturePendingForTest()) {
      error = QStringLiteral("Esc mid-settle did not close/cancel pending capture");
      return false;
    }
    editor.reset();
    QTest::qWait(180);
    application.processEvents();
    if (countHyprctlCalls() != 0) {
      error = QStringLiteral(
          "Closed/destroyed editor launched late captureWatcher_ after settle "
          "(calls=%1)")
                  .arg(countHyprctlCalls());
      return false;
    }
  }

  // 5. Clicking scrollPillRect() on a handedImage_ calls returnToSelect()
  //    (scheduling startCapture()) followed immediately by startScrollCapture():
  //    must cancel capturePending_ and never launch captureMonitorPixels()
  //    behind ScrollCapturePanel. Dismissing ScrollCapturePanel (or receiving
  //    an empty stitched result) while capture_.source is still null must stay
  //    transparent while settling, recover live capture_.source in scroll
  //    mode, and accept a new selection.
  {
    QFile::remove(hyprctlLog);
    if (!liveImg.save(livePng, "PNG")) {
      error = QStringLiteral("Could not save live PNG for scroll handoff test");
      return false;
    }
    CaptureEditor editor(makeSolidCapture(freshGreen),
                         CaptureEditor::CaptureMode::Region);
    editor.setSuppressSnapshots(true);
    editor.setDelayedSettleDelayForTest(20);
    editor.resize(960, 640);
    editor.show();
    if (!QTest::qWaitForWindowExposed(&editor)) {
      error = QStringLiteral("Scroll handoff test editor did not expose");
      return false;
    }
    auto *guide = editor.findChild<ShortcutGuide *>();
    if (!guide || !guide->expanded()) {
      error = QStringLiteral("Scroll handoff test missing expanded ShortcutGuide");
      return false;
    }
    QImage tall(960, 1280, QImage::Format_ARGB32_Premultiplied);
    tall.fill(freshGreen);
    editor.adoptStitchedForTest(tall);
    application.processEvents();
    const QRectF scrollPill = editor.scrollPillRectForTest();
    if (scrollPill.isNull()) {
      error = QStringLiteral("Scroll handoff test missing scrollPillRect");
      return false;
    }
    QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                      scrollPill.center().toPoint());
    application.processEvents();
    if (!editor.scrollPanelActiveForTest() || editor.capturePendingForTest()) {
      error = QStringLiteral(
          "startScrollCapture() did not cancel pending capture "
          "(scrollPanel=%1 capturePending=%2)")
                  .arg(editor.scrollPanelActiveForTest())
                  .arg(editor.capturePendingForTest());
      return false;
    }
    QTest::qWait(80);
    application.processEvents();
    if (countHyprctlCalls() != 0 || editor.capturePendingForTest()) {
      error = QStringLiteral(
          "Pending capture launched behind ScrollCapturePanel (calls=%1)")
                  .arg(countHyprctlCalls());
      return false;
    }

    auto *panel = editor.findChild<ScrollCapturePanel *>();
    if (!panel) {
      error = QStringLiteral("Scroll handoff test missing ScrollCapturePanel");
      return false;
    }
    editor.setDelayedSettleDelayForTest(250);
    QElapsedTimer retryClock;
    retryClock.start();
    QTest::keyClick(panel, Qt::Key_Escape);
    application.processEvents();
    if (editor.scrollPanelActiveForTest()) {
      error = QStringLiteral(
          "Esc did not dismiss ScrollCapturePanel during scroll handoff");
      return false;
    }
    if (!checkRetryTransparentAndHiddenGuide(
            editor, guide, QStringLiteral("Dismissed scroll retry"))) {
      return false;
    }
    QTest::qWait(15);
    application.processEvents();
    if (retryClock.elapsed() < 200 &&
        (countHyprctlCalls() != 0 || !editor.capturePendingForTest() ||
         !editor.captureData().source.isNull())) {
      error = QStringLiteral(
          "Dismissed scroll retry launched captureMonitorPixels() before "
          "200ms settle (calls=%1 elapsed=%2ms)")
                  .arg(countHyprctlCalls())
                  .arg(retryClock.elapsed());
      return false;
    }
    if (!waitUntil(application,
                   [&] {
                     return !editor.capturePendingForTest() &&
                            !editor.captureData().source.isNull() &&
                            editor.selectingForTest() &&
                            editor.scrollModeForTest();
                   },
                   2500)) {
      error = QStringLiteral(
          "Dismissed scroll retry did not recover live source in scroll mode");
      return false;
    }
    if (retryClock.elapsed() < 200 || countHyprctlCalls() != 1 ||
        editor.captureData().source.pixelColor(20, 20) != freshGreen ||
        !editor.scrollModeForTest() || !guide->isVisible() ||
        (editor.windowHandle() && !editor.windowHandle()->mask().isEmpty())) {
      error = QStringLiteral(
          "Dismissed scroll retry post-capture state mismatch (elapsed=%1ms "
          "calls=%2 scrollMode=%3 guideVisible=%4)")
                  .arg(retryClock.elapsed())
                  .arg(countHyprctlCalls())
                  .arg(editor.scrollModeForTest())
                  .arg(guide->isVisible());
      return false;
    }
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(120, 120));
    QTest::mouseMove(&editor, QPoint(360, 280), 10);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(360, 280));
    application.processEvents();
    if (!editor.scrollPanelActiveForTest()) {
      error = QStringLiteral(
          "Recovered scroll select did not accept a new scroll selection");
      return false;
    }
    editor.close();
  }

  // Empty stitched result on null-source handedImage_ scroll handoff also
  // recovers live capture_.source in scroll mode.
  {
    QFile::remove(hyprctlLog);
    CaptureEditor editor(makeSolidCapture(freshGreen),
                         CaptureEditor::CaptureMode::Region);
    editor.setSuppressSnapshots(true);
    editor.setDelayedSettleDelayForTest(20);
    editor.resize(960, 640);
    editor.show();
    if (!QTest::qWaitForWindowExposed(&editor)) {
      error = QStringLiteral("Empty-stitch scroll handoff editor did not expose");
      return false;
    }
    QImage tall(960, 1280, QImage::Format_ARGB32_Premultiplied);
    tall.fill(freshGreen);
    editor.adoptStitchedForTest(tall);
    application.processEvents();
    const QRectF scrollPill = editor.scrollPillRectForTest();
    if (scrollPill.isNull()) {
      error = QStringLiteral("Empty-stitch scroll handoff missing scrollPillRect");
      return false;
    }
    QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                      scrollPill.center().toPoint());
    application.processEvents();
    auto *panel = editor.findChild<ScrollCapturePanel *>();
    if (!panel) {
      error = QStringLiteral(
          "Empty-stitch scroll handoff missing ScrollCapturePanel");
      return false;
    }
    emit panel->stitched(QImage());
    application.processEvents();
    if (!waitUntil(application,
                   [&] {
                     return !editor.capturePendingForTest() &&
                            !editor.captureData().source.isNull() &&
                            editor.selectingForTest() &&
                            editor.scrollModeForTest();
                   },
                   2500)) {
      error = QStringLiteral(
          "Empty stitched result did not recover live source in scroll mode");
      return false;
    }
    if (countHyprctlCalls() != 1 ||
        editor.captureData().source.pixelColor(20, 20) != freshGreen) {
      error = QStringLiteral(
          "Empty stitched recovery state mismatch (calls=%1)")
                  .arg(countHyprctlCalls());
      return false;
    }
    editor.close();
  }

  return true;
}
} // namespace

bool runDelayedCaptureSmoke(QApplication &application, QString &error) {
  if (!runSelectBarControlsAndLayoutChecks(application, error))
    return false;
  if (!runBasicDelayedFlowChecks(application, error))
    return false;
  if (!runHiDpiOffsetAndTransformCheck(application, error))
    return false;
  if (!runWindowSmartFullscreenAndQuickOutputCheck(application, error))
    return false;
  if (!runLastRegionPreservedOnCancelCheck(application, error))
    return false;
  if (!runDelayedPanelBackingStoreAndBleedCheck(application, error))
    return false;
  if (!runNonBlockingReleaseCheck(application, error))
    return false;
  if (!runOffMonitorPointerIsolationCheck(application, error))
    return false;
  if (!runSelectBarHoverOffWindowParityCheck(application, error))
    return false;
  if (!runAsyncPendingRestoreLastRegionCheck(application, error))
    return false;
  if (!runDelayedPanelEnterLeaveHoverCheck(application, error))
    return false;
  if (!runSettleFloorAndCompactPillCheck(application, error))
    return false;
  if (!runNotificationLayerOcclusionChecks(error))
    return false;
  if (!runDelayedPanelOpenLayerRaiseChecks(application, error))
    return false;
  if (!runDelayedPanelLayerShellAndRecoveryChecks(application, error))
    return false;
  if (!runOccludedNotifyToastFlowChecks(application, error))
    return false;
  if (!runQuickOutputLastRegionChecks(application, error))
    return false;
  if (!runNullSourceRetryOverlayTransparencyAndSettleChecks(application, error))
    return false;
  return true;
}

bool runDelayedCaptureCliSmoke(QString &error) {
  const QString omasnapBin =
      QDir(QCoreApplication::applicationDirPath())
          .filePath(QStringLiteral("omasnap"));
  if (!QFileInfo::exists(omasnapBin)) {
    error = QStringLiteral("Built omasnap binary not found at %1")
                .arg(omasnapBin);
    return false;
  }

  QTemporaryDir tempRoot;
  if (!tempRoot.isValid()) {
    error = QStringLiteral("Could not create CLI smoke temp dir");
    return false;
  }
  const QString runtimeDir = tempRoot.filePath(QStringLiteral("runtime"));
  const QString configDir = tempRoot.filePath(QStringLiteral("config"));
  const QString stateDir = tempRoot.filePath(QStringLiteral("state"));
  const QString recentDir = tempRoot.filePath(QStringLiteral("recents"));
  const QString binDir = tempRoot.filePath(QStringLiteral("bin"));
  const QString savedDir = tempRoot.filePath(QStringLiteral("saved"));
  QDir().mkpath(runtimeDir);
  QDir().mkpath(configDir);
  QDir().mkpath(stateDir);
  QDir().mkpath(recentDir);
  QDir().mkpath(binDir);
  QDir().mkpath(savedDir);
  QFile::setPermissions(runtimeDir, QFileDevice::ReadOwner |
                                        QFileDevice::WriteOwner |
                                        QFileDevice::ExeOwner);

  const QString dummyPng = tempRoot.filePath(QStringLiteral("dummy.png"));
  QImage dummyImage(32, 24, QImage::Format_ARGB32_Premultiplied);
  dummyImage.fill(QColor(QStringLiteral("#339955")));
  if (!dummyImage.save(dummyPng, "PNG")) {
    error = QStringLiteral("Could not write dummy PNG for CLI smoke");
    return false;
  }

  const QString markerFile =
      tempRoot.filePath(QStringLiteral("hyprctl-probed"));
  const QString clipboardFile =
      tempRoot.filePath(QStringLiteral("cli-clipboard.png"));
  const QByteArray fakeHyprctl = QByteArrayLiteral(
      "#!/usr/bin/env bash\n"
      "if [[ \"$1 $2\" == \"monitors -j\" ]]; then\n"
      "  touch \"$OMASNAP_TEST_HYPRCTL_MARKER\"\n"
      "  printf '%s\\n' "
      "'[{\"focused\":true,\"scale\":1,\"width\":32,"
      "\"height\":24,\"transform\":0,\"name\":\"TEST\","
      "\"x\":0,\"y\":0,\"activeWorkspace\":{\"id\":1}}]'\n"
      "  exit 0\n"
      "fi\n"
      "if [[ \"$1 $2\" == \"-j layers\" ]] && [[ \"$OMASNAP_TEST_OCCLUDE\" == \"1\" ]]; then\n"
      "  printf '%s\\n' "
      "'{\"TEST\":{\"levels\":{\"3\":["
      "{\"namespace\":\"omarchy-notifications\",\"w\":320,\"h\":200,\"alpha\":1},"
      "{\"namespace\":\"omarchy-keyboard-panel\",\"w\":320,\"h\":200,\"alpha\":1}"
      "]}}}'\n"
      "  exit 0\n"
      "fi\n"
      "printf '[]\\n'\n");
  if (!writeExecutable(QDir(binDir).filePath(QStringLiteral("hyprctl")),
                       fakeHyprctl) ||
      !writeExecutable(
          QDir(binDir).filePath(QStringLiteral("wl-copy")),
          QByteArrayLiteral("#!/bin/sh\ncat > \"$OMASNAP_TEST_CLIPBOARD\"\n")) ||
      !writeExecutable(
          QDir(binDir).filePath(QStringLiteral("wl-paste")),
          QByteArrayLiteral("#!/bin/sh\ncat \"$OMASNAP_TEST_CLIPBOARD\"\n")) ||
      !writeExecutable(
          QDir(binDir).filePath(QStringLiteral("omarchy-notification-send")),
          QByteArrayLiteral("#!/bin/sh\nexit 0\n"))) {
    error = QStringLiteral("Could not create CLI mock executables");
    return false;
  }

  QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
  env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
  env.insert(QStringLiteral("XDG_RUNTIME_DIR"), runtimeDir);
  env.insert(QStringLiteral("XDG_CONFIG_HOME"), configDir);
  env.insert(QStringLiteral("XDG_STATE_HOME"), stateDir);
  env.insert(QStringLiteral("OMASNAP_SCREENSHOT_DIR"), savedDir);
  env.insert(QStringLiteral("OMASNAP_RECENT_DIR"), recentDir);
  env.insert(QStringLiteral("OMASNAP_TEST_CAPTURE"), dummyPng);
  env.insert(QStringLiteral("OMASNAP_TEST_CLIPBOARD"), clipboardFile);
  env.insert(QStringLiteral("OMASNAP_TEST_HYPRCTL_MARKER"), markerFile);
  env.remove(QStringLiteral("HYPRLAND_INSTANCE_SIGNATURE"));
  env.remove(QStringLiteral("WAYLAND_DISPLAY"));
  env.remove(QStringLiteral("OMASNAP_NOTIFY"));
  env.insert(QStringLiteral("PATH"),
             binDir + QLatin1Char(':') + env.value(QStringLiteral("PATH")));

  const auto runCli = [&](const QStringList &args, int expectedExit,
                          const QString &label) -> bool {
    QProcess proc;
    proc.setProcessEnvironment(env);
    proc.start(omasnapBin, args);
    if (!proc.waitForFinished(5000)) {
      proc.kill();
      proc.waitForFinished(1000);
      error = QStringLiteral("CLI timed out for %1").arg(label);
      return false;
    }
    if (proc.exitStatus() != QProcess::NormalExit ||
        proc.exitCode() != expectedExit) {
      error = QStringLiteral(
                  "CLI %1 exited with %2 (expected %3): %4")
                  .arg(label)
                  .arg(proc.exitCode())
                  .arg(expectedExit)
                  .arg(QString::fromUtf8(proc.readAllStandardError()).trimmed());
      return false;
    }
    return true;
  };

  // Invalid / incompatible CLI combinations -> exit 2.
  const QList<QPair<QStringList, QString>> exitTwoCases = {
      {{QStringLiteral("--delay"), QStringLiteral("-1")},
       QStringLiteral("--delay -1")},
      {{QStringLiteral("--delay"), QStringLiteral("61")},
       QStringLiteral("--delay 61")},
      {{QStringLiteral("--delay"), QStringLiteral("abc")},
       QStringLiteral("--delay abc")},
      {{QStringLiteral("--delay"), QStringLiteral("5"),
        QStringLiteral("--scroll")},
       QStringLiteral("--delay + --scroll")},
      {{QStringLiteral("--delay"), QStringLiteral("5"),
        QStringLiteral("scroll")},
       QStringLiteral("--delay + scroll")},
      {{QStringLiteral("--delay"), QStringLiteral("5"), QStringLiteral("--file"),
        dummyPng},
       QStringLiteral("--delay + --file")},
      {{QStringLiteral("--delay"), QStringLiteral("5"),
        QStringLiteral("--clipboard")},
       QStringLiteral("--delay + --clipboard")},
      {{QStringLiteral("--delay"), QStringLiteral("5"), QStringLiteral("--pin"),
        dummyPng},
       QStringLiteral("--delay + --pin")},
      {{QStringLiteral("--delay"), QStringLiteral("5"),
        QStringLiteral("--preview"), dummyPng},
       QStringLiteral("--delay + --preview")},
      {{QStringLiteral("--editor"), QStringLiteral("window"),
        QStringLiteral("--copy")},
       QStringLiteral("--editor window --copy")},
      {{QStringLiteral("--editor"), QStringLiteral("window"),
        QStringLiteral("--save")},
       QStringLiteral("--editor window --save")},
      {{QStringLiteral("--editor"), QStringLiteral("bogus")},
       QStringLiteral("--editor bogus")},
  };
  for (const auto &[args, label] : exitTwoCases) {
    if (!runCli(args, 2, label))
      return false;
  }

  // Missing standalone --recent -> exit 1.
  if (!runCli({QStringLiteral("--recent"), QStringLiteral("nonexistent-id")}, 1,
              QStringLiteral("--recent nonexistent-id"))) {
    return false;
  }

  // Valid --delay 0 with --capture-fullscreen --copy -> exit 0.
  if (!runCli({QStringLiteral("--delay"), QStringLiteral("0"),
               QStringLiteral("--capture-fullscreen"),
               QStringLiteral("--copy")},
              0, QStringLiteral("--delay 0 --capture-fullscreen --copy"))) {
    return false;
  }
  if (QImage(clipboardFile).size() != QSize(32, 24)) {
    error = QStringLiteral("--delay 0 fullscreen copy did not write clipboard");
    return false;
  }

  // Valid --delay 60 enters delay loop cleanly and exits 0 on SIGTERM.
  {
    QFile::remove(markerFile);
    QProcess proc;
    proc.setProcessEnvironment(env);
    proc.start(omasnapBin,
               {QStringLiteral("--delay"), QStringLiteral("60"),
                QStringLiteral("--capture-fullscreen"),
                QStringLiteral("--copy")});
    if (!proc.waitForStarted(3000)) {
      error = QStringLiteral("Could not start omasnap --delay 60");
      return false;
    }
    QElapsedTimer waitMarker;
    waitMarker.start();
    while (!QFileInfo::exists(markerFile) && waitMarker.elapsed() < 3000)
      QTest::qWait(10);
    if (!QFileInfo::exists(markerFile)) {
      proc.kill();
      proc.waitForFinished(1000);
      error = QStringLiteral("--delay 60 did not reach monitor probe");
      return false;
    }
    QTest::qWait(40);
    proc.terminate();
    if (!proc.waitForFinished(3000)) {
      proc.kill();
      proc.waitForFinished(1000);
      error = QStringLiteral("--delay 60 did not exit promptly on SIGTERM");
      return false;
    }
    if (proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0) {
      error = QStringLiteral(
                  "--delay 60 SIGTERM exited with status=%1 code=%2")
                  .arg(static_cast<int>(proc.exitStatus()))
                  .arg(proc.exitCode());
      return false;
    }
  }

  // Valid --editor window --delay 5 reaches monitor probe and exits 0 on SIGTERM.
  {
    QFile::remove(markerFile);
    QProcess proc;
    proc.setProcessEnvironment(env);
    proc.start(omasnapBin,
               {QStringLiteral("--editor"), QStringLiteral("window"),
                QStringLiteral("--delay"), QStringLiteral("5")});
    if (!proc.waitForStarted(3000)) {
      error = QStringLiteral("Could not start omasnap --editor window --delay 5");
      return false;
    }
    QElapsedTimer waitMarker;
    waitMarker.start();
    while (!QFileInfo::exists(markerFile) && waitMarker.elapsed() < 3000)
      QTest::qWait(10);
    if (!QFileInfo::exists(markerFile)) {
      proc.kill();
      proc.waitForFinished(1000);
      error = QStringLiteral("--editor window --delay 5 did not reach monitor probe");
      return false;
    }
    QTest::qWait(40);
    proc.terminate();
    if (!proc.waitForFinished(3000)) {
      proc.kill();
      proc.waitForFinished(1000);
      error = QStringLiteral("--editor window --delay 5 did not exit on SIGTERM");
      return false;
    }
    if (proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0) {
      error = QStringLiteral("--editor window --delay 5 exited with %1")
                  .arg(proc.exitCode());
      return false;
    }
  }

  // Real subprocess OverlayToastPanel exit checks:
  // (a) dismissActiveToast() exits 0 cleanly (catches hide()-before-close() hang),
  // (b) natural 5s expiry exits 0 cleanly,
  // (c) second rapid omasnap capture hands over lock & dismisses toast cleanly.
  {
    const QByteArray oldRuntime = qgetenv("XDG_RUNTIME_DIR");
    const auto restoreRuntime = qScopeGuard([&] {
      oldRuntime.isNull() ? qunsetenv("XDG_RUNTIME_DIR")
                          : qputenv("XDG_RUNTIME_DIR", oldRuntime);
    });
    qputenv("XDG_RUNTIME_DIR", QFile::encodeName(runtimeDir));

    QDir().mkpath(QDir(configDir).filePath(QStringLiteral("omasnap")));
    {
      QFile cfg(QDir(configDir).filePath(QStringLiteral("omasnap/omasnap.conf")));
      if (!cfg.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
          cfg.write("[output]\nautosave = true\n") < 0) {
        error = QStringLiteral("Could not write CLI toast autosave config");
        return false;
      }
      cfg.close();
    }

    QProcessEnvironment occludedEnv = env;
    occludedEnv.insert(QStringLiteral("OMASNAP_TEST_OCCLUDE"),
                       QStringLiteral("1"));
    const QString toastSock =
        QDir(runtimeDir).filePath(QStringLiteral("omasnap/toast-close.sock"));

    const auto startOccludedToastProc = [&](QProcess &proc,
                                            const QString &label) -> bool {
      QFile::remove(toastSock);
      proc.setProcessEnvironment(occludedEnv);
      proc.start(omasnapBin, {QStringLiteral("--notify"),
                              QStringLiteral("--capture-fullscreen")});
      if (!proc.waitForStarted(3000)) {
        error = QStringLiteral("Could not start %1").arg(label);
        return false;
      }
      QElapsedTimer waitSock;
      waitSock.start();
      while (!QFileInfo::exists(toastSock) && waitSock.elapsed() < 4000) {
        if (proc.state() == QProcess::NotRunning)
          break;
        QTest::qWait(15);
      }
      if (!QFileInfo::exists(toastSock)) {
        proc.kill();
        proc.waitForFinished(1000);
        error = QStringLiteral("%1 did not bind toast-close.sock (exit=%2 err=%3)")
                    .arg(label)
                    .arg(proc.exitCode())
                    .arg(QString::fromUtf8(proc.readAllStandardError()).trimmed());
        return false;
      }
      return true;
    };

    // (a) dismissActiveToast() -> clean exitCode == 0.
    {
      QProcess proc;
      if (!startOccludedToastProc(proc, QStringLiteral("toast dismissActiveToast")))
        return false;
      if (!dismissActiveToast(500)) {
        proc.kill();
        proc.waitForFinished(1000);
        error = QStringLiteral("dismissActiveToast() failed against live omasnap");
        return false;
      }
      if (!proc.waitForFinished(3000) ||
          proc.exitStatus() != QProcess::NormalExit ||
          proc.exitCode() != 0) {
        proc.kill();
        proc.waitForFinished(1000);
        error = QStringLiteral(
                    "Live omasnap toast did not exit 0 on dismissActiveToast (status=%1 code=%2)")
                    .arg(static_cast<int>(proc.exitStatus()))
                    .arg(proc.exitCode());
        return false;
      }
    }

    // (b) Natural 5s expiry -> clean exitCode == 0.
    {
      QProcess proc;
      if (!startOccludedToastProc(proc, QStringLiteral("toast natural expiry")))
        return false;
      if (!proc.waitForFinished(8000) ||
          proc.exitStatus() != QProcess::NormalExit ||
          proc.exitCode() != 0) {
        proc.kill();
        proc.waitForFinished(1000);
        error = QStringLiteral(
                    "Live omasnap toast did not exit 0 on natural expiry (status=%1 code=%2)")
                    .arg(static_cast<int>(proc.exitStatus()))
                    .arg(proc.exitCode());
        return false;
      }
    }

    // (c) Second rapid omasnap capture while toast is open -> lock handover +
    //     toast dismissal without deadlock/SIGKILL, both exiting 0.
    {
      QFile::remove(clipboardFile);
      QProcess proc1;
      if (!startOccludedToastProc(proc1, QStringLiteral("toast rapid handover")))
        return false;
      QProcess proc2;
      proc2.setProcessEnvironment(env);
      proc2.start(omasnapBin, {QStringLiteral("--capture-fullscreen"),
                               QStringLiteral("--copy")});
      if (!proc2.waitForFinished(5000) ||
          proc2.exitStatus() != QProcess::NormalExit ||
          proc2.exitCode() != 0) {
        proc1.kill();
        proc1.waitForFinished(1000);
        proc2.kill();
        proc2.waitForFinished(1000);
        error = QStringLiteral(
                    "Second rapid omasnap capture failed during toast (status=%1 code=%2)")
                    .arg(static_cast<int>(proc2.exitStatus()))
                    .arg(proc2.exitCode());
        return false;
      }
      if (!proc1.waitForFinished(3000) ||
          proc1.exitStatus() != QProcess::NormalExit ||
          proc1.exitCode() != 0) {
        proc1.kill();
        proc1.waitForFinished(1000);
        error = QStringLiteral(
                    "First omasnap toast did not exit 0 after second capture (status=%1 code=%2)")
                    .arg(static_cast<int>(proc1.exitStatus()))
                    .arg(proc1.exitCode());
        return false;
      }
      if (QImage(clipboardFile).size() != QSize(32, 24)) {
        error = QStringLiteral("Second rapid capture did not write clipboard");
        return false;
      }
    }
  }

  return true;
}
