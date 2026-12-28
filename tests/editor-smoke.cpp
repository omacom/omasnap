#include <QCommandLineParser>
#include <QPromise>
/** @fileoverview Exercises capture editor behavior without a live compositor.
 */
#include "capture.hpp"
#include "scroll-focus-smoke.hpp"
#include "output-config.hpp"
#include "overlay-chrome.hpp"
#include "cli-path.hpp"
#include "clipboard-smoke.hpp"
#include "png-smoke.hpp"
#include "chrome-theme-smoke.hpp"
#include "cut-mapping-smoke.hpp"
#include "cut-smoke.hpp"
#include "editor.hpp"
#include "shortcut-guide.hpp"
#include "windowed-shortcut-guide-smoke.hpp"
#include "selection-repaint-smoke.hpp"
#include "overlay-chrome.hpp"
#include "recent-snaps.hpp"
#include "state-marker.hpp"
#include "recent-persistence-smoke.hpp"
#include "instance-lock-smoke.hpp"
#include "palette-config-smoke.hpp"
#include "pin-layout-smoke.hpp"
#include "stitch-smoke.hpp"
#include "scroll-startup-smoke.hpp"
#include "save-as-smoke.hpp"
#include "stitch.hpp"
#include "stroke-smoothing-smoke.hpp"
#include "pin-lifecycle-smoke.hpp"
#include "pin-interaction-smoke.hpp"
#include "pin-file.hpp"
#include "png.hpp"
#include "overlay-dismissal.hpp"
#include "overlay-layer.hpp"
#include "monitor-span.hpp"
#include "text-band.hpp"
#include "transform-smoke.hpp"
#include "eyedropper.hpp"
#include "icons.hpp"

#include <QApplication>
#include <LayerShellQt/Window>
#include <QPointer>
#include <QBackingStore>
#include <QTextBlock>
#include <QTextLayout>
#include <QBuffer>
#include <QCloseEvent>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QEnterEvent>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QThread>
#include <QFile>
#include <QSaveFile>
#include <QFileInfo>
#include <QFontInfo>
#include <QFontMetricsF>
#include <QInputMethod>
#include <QKeyEvent>
#include <QLockFile>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPixmap>
#include <QScrollBar>
#include <QLocale>
#include <QTemporaryDir>
#include <QUrl>
#include <QWheelEvent>
#include <QWindow>
#include <Qt>
#include <QtTest/QTest>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <array>
#include <cmath>
#include <csignal>
#include <limits>
#include <numbers>
#include <optional>
#include <sys/resource.h>

namespace {
/**
 * The current output is a memory-only composite until an explicit save/copy.
 */
template <typename Editor>
QImage flushedSnapshot(Editor &editor, const QString &) {
  return editor.renderCurrentOutput();
}
/** Cached select-phase painting preserves bright and dimmed capture pixels. */
bool runBackdropCacheRenderingCheck(QString &error) {
  CaptureData capture;
  capture.monitor.geometry = QRect(0, 0, 800, 600);
  capture.monitor.pixelSize = QSize(800, 600);
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#6480a0")));
  capture.previewSize = capture.source.size();

  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  QApplication::processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(150, 120));
  QTest::mouseMove(&editor, QPoint(600, 430), 20);
  QApplication::processEvents();
  const QImage ui = editor.grab().toImage();

  for (const QPoint inside : {QPoint(300, 250), QPoint(500, 400)}) {
    if (ui.pixelColor(inside) != capture.source.pixelColor(inside)) {
      error = QStringLiteral("Cached selection backdrop changed source pixels");
      return false;
    }
  }
  for (const QPoint outside : {QPoint(40, 200), QPoint(720, 200)}) {
    const QColor source = capture.source.pixelColor(outside);
    const QColor dimmed = ui.pixelColor(outside);
    const auto matches = [](int actual, int expected) {
      return std::abs(actual - expected) <= 2;
    };
    if (!matches(dimmed.red(), source.red() * (255 - 143) / 255) ||
        !matches(dimmed.green(), source.green() * (255 - 143) / 255) ||
        !matches(dimmed.blue(), source.blue() * (255 - 143) / 255)) {
      error = QStringLiteral("Cached selection backdrop changed dimming");
      return false;
    }
  }
  return true;
}

constexpr int kSelectUndim = 143;
const QColor kSelectHoleMarker(QStringLiteral("#ff40c0"));
const QColor kSelectBackdropFill(QStringLiteral("#1a4a7a"));

QColor dimmedSelectColor(const QColor &source) {
  return QColor(source.red() * (255 - kSelectUndim) / 255,
                source.green() * (255 - kSelectUndim) / 255,
                source.blue() * (255 - kSelectUndim) / 255);
}

bool colorNear(const QColor &actual, const QColor &wanted, int slop = 20) {
  return std::abs(actual.red() - wanted.red()) <= slop &&
         std::abs(actual.green() - wanted.green()) <= slop &&
         std::abs(actual.blue() - wanted.blue()) <= slop;
}

QRectF mappedRect(const QRectF &rect, const QSize &from, const QSize &to) {
  if (from.isEmpty() || to.isEmpty() || from == to)
    return rect;
  return {rect.x() * to.width() / static_cast<qreal>(from.width()),
          rect.y() * to.height() / static_cast<qreal>(from.height()),
          rect.width() * to.width() / static_cast<qreal>(from.width()),
          rect.height() * to.height() / static_cast<qreal>(from.height())};
}

QRectF nativeSourceRect(const QSize &source, const QSize &preview,
                        const QRectF &logical) {
  if (preview.isEmpty())
    return {};
  return {logical.x() * source.width() / static_cast<qreal>(preview.width()),
          logical.y() * source.height() / static_cast<qreal>(preview.height()),
          logical.width() * source.width() / static_cast<qreal>(preview.width()),
          logical.height() * source.height() /
              static_cast<qreal>(preview.height())};
}

CaptureData selectHoleCapture(const QSize &preview, const QSize &sourceSize,
                              qreal scale, const QRectF &previewHole,
                              const QVector<WindowTarget> &windows = {}) {
  CaptureData capture;
  capture.monitor.geometry = QRect(QPoint(), preview);
  capture.monitor.pixelSize = sourceSize;
  capture.monitor.scale = scale;
  capture.source = QImage(sourceSize, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(kSelectBackdropFill);
  capture.previewSize = preview;
  capture.windows = windows;
  QPainter painter(&capture.source);
  painter.setCompositionMode(QPainter::CompositionMode_Source);
  painter.fillRect(nativeSourceRect(sourceSize, preview, previewHole),
                   kSelectHoleMarker);
  return capture;
}

void prepareSelectEditor(CaptureEditor &editor, const QSize &widget) {
  editor.setSuppressSnapshots(true);
  editor.resize(widget);
  editor.show();
  QApplication::processEvents();
}

QColor grabLogicalPixel(const QImage &ui, const QWidget &editor,
                        const QPointF &logical) {
  const qreal scaleX = ui.width() / static_cast<qreal>(std::max(1, editor.width()));
  const qreal scaleY =
      ui.height() / static_cast<qreal>(std::max(1, editor.height()));
  const int x = std::clamp(qRound(logical.x() * scaleX), 0, ui.width() - 1);
  const int y = std::clamp(qRound(logical.y() * scaleY), 0, ui.height() - 1);
  return ui.pixelColor(x, y);
}

/**
 * Reconstructs the old clip + full-widget backdrop blit. The clip is in the
 * unmapped space the previous punch used (widget selection, or preview
 * window.rect). Sampling destHole on this image is how the suite proves a
 * case actually fails on that path.
 */
QImage renderOldClipBlit(const QImage &source, const QSize &widget, qreal dpr,
                         const QRectF &oldClip) {
  const QSize deviceSize = (QSizeF(widget) * dpr).toSize();
  QPixmap backdrop(deviceSize);
  backdrop.setDevicePixelRatio(dpr);
  backdrop.fill(Qt::transparent);
  {
    QPainter cache(&backdrop);
    cache.setRenderHint(QPainter::SmoothPixmapTransform, true);
    cache.drawImage(QRectF(QPointF(), QSizeF(deviceSize) / dpr), source);
  }
  QPixmap dimmed = backdrop.copy();
  {
    QPainter cache(&dimmed);
    cache.fillRect(QRectF(QPointF(), QSizeF(deviceSize) / dpr),
                   QColor(0, 0, 0, kSelectUndim));
  }
  QImage out(deviceSize, QImage::Format_ARGB32_Premultiplied);
  out.setDevicePixelRatio(dpr);
  out.fill(Qt::transparent);
  QPainter painter(&out);
  painter.setRenderHints(QPainter::Antialiasing |
                         QPainter::SmoothPixmapTransform);
  // Device canvas, logical clip/dest: the space mix that left the hole dim.
  painter.drawPixmap(QRect(QPoint(), widget), dimmed);
  painter.save();
  painter.setClipRect(oldClip);
  painter.drawPixmap(QRect(QPoint(), widget), backdrop);
  painter.restore();
  return out;
}

QColor oldClipBlitPixel(const QImage &source, const QSize &widget, qreal dpr,
                        const QRectF &oldClip, const QPointF &logical) {
  const QImage ui = renderOldClipBlit(source, widget, dpr, oldClip);
  const qreal scaleX = ui.width() / static_cast<qreal>(std::max(1, widget.width()));
  const qreal scaleY =
      ui.height() / static_cast<qreal>(std::max(1, widget.height()));
  const int x = std::clamp(qRound(logical.x() * scaleX), 0, ui.width() - 1);
  const int y = std::clamp(qRound(logical.y() * scaleY), 0, ui.height() - 1);
  return ui.pixelColor(x, y);
}

bool expectUndimmedHole(const QImage &ui, const CaptureEditor &editor,
                        const QImage &source, const QSize &widget, qreal dpr,
                        const QRectF &oldClip, const QPointF &inside,
                        const QPointF &outside, const QString &what,
                        QString &error) {
  const QColor hole = grabLogicalPixel(ui, editor, inside);
  const QColor chrome = grabLogicalPixel(ui, editor, outside);
  const QColor oldHole = oldClipBlitPixel(source, widget, dpr, oldClip, inside);
  if (!colorNear(hole, kSelectHoleMarker)) {
    error = QStringLiteral("%1 hole at %2,%3 was %4, expected undimmed sourceRect")
                .arg(what)
                .arg(inside.x(), 0, 'f', 1)
                .arg(inside.y(), 0, 'f', 1)
                .arg(hole.name());
    return false;
  }
  // When the old clip lives in a different space than destHole, the mapped
  // interior stays dim (or shows the wrong source). Identity clips can match.
  if (!oldClip.contains(inside) && colorNear(oldHole, kSelectHoleMarker)) {
    error = QStringLiteral("%1 old clip+blit at %2,%3 already matched the hole")
                .arg(what)
                .arg(inside.x(), 0, 'f', 1)
                .arg(inside.y(), 0, 'f', 1);
    return false;
  }
  if (colorNear(chrome, kSelectHoleMarker) ||
      !colorNear(chrome, dimmedSelectColor(kSelectBackdropFill), 24)) {
    error = QStringLiteral("%1 chrome at %2,%3 was %4, expected dimmed backdrop")
                .arg(what)
                .arg(outside.x(), 0, 'f', 1)
                .arg(outside.y(), 0, 'f', 1)
                .arg(chrome.name());
    return false;
  }
  return true;
}

/**
 * The select-phase undim hole must be a destHole/sourceRect blit, not clip +
 * full-widget cache. 1x widget==preview cannot catch fractional scale, 90/270
 * transform, or window.rect preview space.
 */
bool runSelectUndimHoleCheck(QString &error) {
  const auto dragRegion = [](CaptureEditor &editor, const QPoint &a,
                             const QPoint &b) {
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, a);
    QTest::mouseMove(&editor, b, 20);
    QApplication::processEvents();
  };

  // Scale 2.0 grab, widget == preview. Native sourceRect is 2x the drag.
  {
    const QSize preview(800, 600);
    const QSize sourceSize(1600, 1200);
    const QSize widget(800, 600);
    const QRectF selection(160, 200, 280, 200);
    CaptureData capture = selectHoleCapture(preview, sourceSize, 2.0, selection);
    CaptureEditor editor(capture);
    prepareSelectEditor(editor, widget);
    dragRegion(editor, QPoint(160, 200), QPoint(440, 400));
    const QImage ui = editor.grab().toImage();
    if (!expectUndimmedHole(ui, editor, capture.source, widget, 2.0, selection,
                            QPointF(280, 300), QPointF(40, 300),
                            QStringLiteral("Scale 2.0 region"), error))
      return false;
  }

  // Region drag when widget != preview: dest is the drag, source is the mapped
  // preview hole. Old clip+blit using the preview-space rect punches elsewhere.
  {
    const QSize preview(800, 600);
    const QSize sourceSize(1600, 1200);
    const QSize widget(400, 300);
    const QRectF selection(60, 140, 140, 100);
    const QRectF previewHole = mappedRect(selection, widget, preview);
    CaptureData capture =
        selectHoleCapture(preview, sourceSize, 2.0, previewHole);
    CaptureEditor editor(capture);
    prepareSelectEditor(editor, widget);
    dragRegion(editor, QPoint(60, 140), QPoint(200, 240));
    const QImage ui = editor.grab().toImage();
    if (!expectUndimmedHole(ui, editor, capture.source, widget, 1.0, previewHole,
                            QPointF(100, 180), QPointF(20, 200),
                            QStringLiteral("Mismatched region"), error))
      return false;
  }

  // Window hover: window.rect is preview space. destHole is mapped to widget.
  // Old clip uses window.rect on the widget, so the mapped interior stays dim.
  {
    const QSize preview(800, 600);
    const QSize sourceSize(800, 600);
    const QSize widget(400, 300);
    const QRect windowRect(160, 120, 400, 320);
    CaptureData capture = selectHoleCapture(
        preview, sourceSize, 1.0, QRectF(windowRect),
        {{{windowRect}, QStringLiteral("w1"), QStringLiteral("one"), {}}});
    CaptureEditor editor(capture, CaptureEditor::CaptureMode::Window);
    prepareSelectEditor(editor, widget);
    QTest::mouseMove(&editor, QPoint(100, 90), 20);
    QApplication::processEvents();
    const QImage ui = editor.grab().toImage();
    if (!expectUndimmedHole(ui, editor, capture.source, widget, 1.0,
                            QRectF(windowRect), QPointF(100, 90), QPointF(20, 200),
                            QStringLiteral("Mismatched window"), error))
      return false;
  }

  // 90/270-style aspect swap: widget landscape, preview portrait.
  {
    const QSize preview(600, 800);
    const QSize sourceSize(600, 800);
    const QSize widget(800, 600);
    const QRect windowRect(80, 200, 200, 280);
    CaptureData capture = selectHoleCapture(
        preview, sourceSize, 1.0, QRectF(windowRect),
        {{{windowRect}, QStringLiteral("w1"), QStringLiteral("rotated"), {}}});
    CaptureEditor editor(capture, CaptureEditor::CaptureMode::Window);
    prepareSelectEditor(editor, widget);
    QTest::mouseMove(&editor, QPoint(320, 180), 20);
    QApplication::processEvents();
    const QImage ui = editor.grab().toImage();
    if (!expectUndimmedHole(ui, editor, capture.source, widget, 1.0,
                            QRectF(windowRect), QPointF(320, 180),
                            QPointF(40, 400),
                            QStringLiteral("Transform window"), error))
      return false;
  }

  {
    const QSize preview(600, 800);
    const QSize sourceSize(600, 800);
    const QSize widget(800, 600);
    const QRectF selection(80, 200, 200, 160);
    const QRectF previewHole = mappedRect(selection, widget, preview);
    CaptureData capture = selectHoleCapture(preview, sourceSize, 1.0, previewHole);
    CaptureEditor editor(capture);
    prepareSelectEditor(editor, widget);
    dragRegion(editor, QPoint(80, 200), QPoint(280, 360));
    const QImage ui = editor.grab().toImage();
    if (!expectUndimmedHole(ui, editor, capture.source, widget, 1.0, previewHole,
                            QPointF(120, 220), QPointF(30, 400),
                            QStringLiteral("Transform region"), error))
      return false;
  }

  // Combined mandatory grab: scale 2.0 and widget != preview, window + region.
  {
    const QSize preview(800, 600);
    const QSize sourceSize(1600, 1200);
    const QSize widget(400, 300);
    const QRectF selection(60, 140, 140, 100);
    const QRectF previewHole = mappedRect(selection, widget, preview);
    CaptureData capture =
        selectHoleCapture(preview, sourceSize, 2.0, previewHole);
    CaptureEditor editor(capture);
    prepareSelectEditor(editor, widget);
    dragRegion(editor, QPoint(60, 140), QPoint(200, 240));
    const QImage ui = editor.grab().toImage();
    if (!expectUndimmedHole(ui, editor, capture.source, widget, 2.0, previewHole,
                            QPointF(100, 180), QPointF(20, 200),
                            QStringLiteral("Scale 2.0 mismatched region"), error))
      return false;
  }

  {
    const QSize preview(800, 600);
    const QSize sourceSize(1600, 1200);
    const QSize widget(400, 300);
    const QRect windowRect(160, 120, 400, 320);
    CaptureData capture = selectHoleCapture(
        preview, sourceSize, 2.0, QRectF(windowRect),
        {{{windowRect}, QStringLiteral("w1"), QStringLiteral("hidpi"), {}}});
    CaptureEditor editor(capture, CaptureEditor::CaptureMode::Window);
    prepareSelectEditor(editor, widget);
    QTest::mouseMove(&editor, QPoint(100, 90), 20);
    QApplication::processEvents();
    const QImage ui = editor.grab().toImage();
    if (!expectUndimmedHole(ui, editor, capture.source, widget, 2.0,
                            QRectF(windowRect), QPointF(100, 90), QPointF(20, 200),
                            QStringLiteral("Scale 2.0 mismatched window"),
                            error))
      return false;
  }

  return true;
}

/**
 * The pointer readout reports native export pixels, not the logical units the
 * pointer travels through. On a 2x monitor a 450x310 drag exports 900x620, and
 * quoting the logical number would make the overlay useless as a ruler.
 */
bool runMeasurementReadoutCheck(QString &error) {
  CaptureData capture;
  capture.monitor.geometry = QRect(0, 0, 800, 600);
  capture.monitor.pixelSize = QSize(1600, 1200);
  capture.monitor.scale = 2.0;
  capture.source = QImage(1600, 1200, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#6480a0")));
  capture.previewSize = QSize(800, 600);
  capture.windows = {
      {{80, 80, 300, 220}, QStringLiteral("1"), QStringLiteral("first"), {}}};

  CaptureEditor editor(capture);
  // The readout is overlay-only, so this check never needs the working
  // snapshot. Writing one would race the shared runtime path with the checks
  // that follow.
  editor.setSuppressSnapshots(true);
  editor.resize(800, 600);
  editor.show();
  QApplication::processEvents();

  const auto expect = [&editor, &error](const QString &wanted,
                                        const QString &what) {
    const QString actual = editor.measurementText();
    if (actual == wanted)
      return true;
    error = QStringLiteral("%1 readout was \"%2\", expected \"%3\"")
                .arg(what, actual, wanted);
    return false;
  };

  // Wayland supplies the pointer position when the overlay gains pointer
  // focus, even if the mouse has not moved since the capture shortcut.
  QEnterEvent enter({150, 120}, {150, 120},
                    editor.mapToGlobal(QPoint(150, 120)));
  QApplication::sendEvent(&editor, &enter);
  QApplication::processEvents();
  if (!expect(QStringLiteral("300, 240"), QStringLiteral("Initial pointer")))
    return false;
  const QImage initialUi = editor.grab().toImage();
  const auto pixel = [&](const QPoint &point) {
    return initialUi.pixelColor(point * initialUi.devicePixelRatio());
  };
  if (colorNear(pixel({150, 50}), pixel({155, 50}), 3) ||
      colorNear(pixel({40, 120}), pixel({40, 125}), 3)) {
    error = QStringLiteral("Capture crosshair guides waited for mouse movement");
    return false;
  }

  for (const auto mode : {CaptureEditor::CaptureMode::Window,
                          CaptureEditor::CaptureMode::Smart,
                          CaptureEditor::CaptureMode::Scroll}) {
    CaptureEditor windowEditor(capture, mode);
    windowEditor.setSuppressSnapshots(true);
    windowEditor.resize(800, 600);
    windowEditor.show();
    QApplication::processEvents();
    QEnterEvent windowEnter({200, 150}, {200, 150},
                            windowEditor.mapToGlobal(QPoint(200, 150)));
    QApplication::sendEvent(&windowEditor, &windowEnter);
    QApplication::processEvents();
    const QString wanted = mode == CaptureEditor::CaptureMode::Scroll
                               ? QStringLiteral("400, 300")
                               : QStringLiteral("600 × 440");
    if (windowEditor.measurementText() != wanted) {
      error = QStringLiteral("Pointer entry readout was \"%1\", expected \"%2\"")
                  .arg(windowEditor.measurementText(), wanted);
      return false;
    }
    windowEditor.close();
  }

  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(150, 120));
  QApplication::processEvents();
  if (!expect(QStringLiteral("0 × 0"), QStringLiteral("Fresh drag")))
    return false;
  QTest::mouseMove(&editor, QPoint(600, 430), 20);
  QApplication::processEvents();
  if (!expect(QStringLiteral("900 × 620"), QStringLiteral("Live drag")))
    return false;

  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(600, 430));
  QApplication::processEvents();
  // QTest carries one pointer position across every check in this binary and
  // drops a move that repeats it, so this check parks the pointer somewhere no
  // later check moves to first.
  QTest::mouseMove(&editor, QPoint(512, 337), 20);
  QApplication::processEvents();
  // Annotating is not measuring: the badge must not shadow the canvas once the
  // frame is settled.
  if (!expect(QString(), QStringLiteral("Settled edit phase")))
    return false;
  editor.close();
  return true;
}

/** Tab locks a dragged area to 1:1, 3:4, or 16:9, and back to free. */
bool runRegionAspectCheck(QString &error) {
  CaptureData capture;
  capture.monitor.geometry = QRect(0, 0, 800, 600);
  capture.monitor.pixelSize = QSize(800, 600);
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#6480a0")));
  capture.previewSize = QSize(800, 600);

  const auto drag = [](CaptureEditor &editor, QPoint from, QPoint to,
                       bool tabMidDrag) {
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, from);
    QTest::mouseMove(&editor, to, 20);
    if (tabMidDrag)
      QTest::keyClick(&editor, Qt::Key_Tab);
    const QRectF selection = editor.currentSelection();
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, to);
    return selection;
  };
  struct Case {
    int tabs;
    QString label;
    QPoint from;
    QPoint to;
    QRectF expected;
  };
  const QVector<Case> cases = {
      {0, QStringLiteral("Free"), {100, 100}, {300, 150}, {100, 100, 200, 50}},
      {1, QStringLiteral("1:1"), {100, 100}, {300, 150}, {100, 100, 200, 200}},
      {2, QStringLiteral("3:4"), {400, 300}, {340, 100}, {250, 100, 150, 200}},
      {3, QStringLiteral("16:9"), {100, 100}, {260, 110}, {100, 100, 160, 90}},
      // Clamped at the screen's bottom edge rather than leaving it.
      {3, QStringLiteral("16:9"), {0, 510}, {400, 520}, {0, 510, 160, 90}},
  };
  for (const Case &test : cases) {
    CaptureEditor editor(capture, CaptureEditor::CaptureMode::Region);
    editor.setSuppressSnapshots(true);
    editor.resize(800, 600);
    editor.show();
    QApplication::processEvents();
    for (int tab = 0; tab < test.tabs; ++tab)
      QTest::keyClick(&editor, Qt::Key_Tab);
    if (editor.regionAspectLabelForTest() != test.label) {
      error = QStringLiteral("%1 Tab presses gave aspect %2, expected %3")
                  .arg(test.tabs)
                  .arg(editor.regionAspectLabelForTest(), test.label);
      return false;
    }
    const QRectF selection = drag(editor, test.from, test.to, false);
    if (selection != test.expected) {
      error = QStringLiteral("%1 drag selected %2,%3 %4x%5")
                  .arg(test.label)
                  .arg(selection.x())
                  .arg(selection.y())
                  .arg(selection.width())
                  .arg(selection.height());
      return false;
    }
    editor.close();
  }

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::Region);
  editor.setSuppressSnapshots(true);
  editor.resize(800, 600);
  editor.show();
  QApplication::processEvents();
  QTest::keyClick(&editor, Qt::Key_Tab, Qt::ShiftModifier);
  if (editor.regionAspectLabelForTest() != QStringLiteral("16:9")) {
    error = QStringLiteral("Shift+Tab did not cycle back to 16:9");
    return false;
  }
  // Tab mid-drag wraps to free and reshapes the live frame at once.
  if (drag(editor, {100, 100}, {300, 150}, true) != QRectF(100, 100, 200, 50)) {
    error = QStringLiteral("Tab mid-drag did not reshape the live selection");
    return false;
  }
  editor.close();
  return true;
}

/** Smart selection infers a click target but keeps a real drag freeform. */
bool runSmartSelectionSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = QRect(0, 0, 800, 600);
  capture.monitor.pixelSize = QSize(800, 600);
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#406080")));
  capture.previewSize = capture.source.size();
  const QRect windowRect(80, 80, 300, 220);
  capture.windows = {{windowRect, QStringLiteral("w1"), QStringLiteral("first"),
                      QStringLiteral("test-app")}};

  const auto prepare = [&application](CaptureEditor &editor) {
    editor.setSuppressSnapshots(true);
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
  };

  CaptureEditor windowEditor(capture, CaptureEditor::CaptureMode::Smart);
  prepare(windowEditor);
  if (!windowEditor.smartModeForTest()) {
    error = QStringLiteral("Smart capture did not enter inference mode");
    return false;
  }
  if (!windowEditor.statusForTest().isEmpty()) {
    error = QStringLiteral("Smart capture still showed an instruction pill");
    return false;
  }
  QTest::mouseMove(&windowEditor, QPoint(200, 160), 20);
  application.processEvents();
  const QImage windowUi = windowEditor.grab().toImage();
  const QColor sourceColor(QStringLiteral("#406080"));
  if (!colorNear(grabLogicalPixel(windowUi, windowEditor, QPointF(300, 250)),
                 sourceColor, 2) ||
      !colorNear(grabLogicalPixel(windowUi, windowEditor, QPointF(700, 350)),
                 dimmedSelectColor(sourceColor), 2)) {
    error = QStringLiteral(
        "Smart window target was not the only lit part of the monitor");
    return false;
  }
  // A few pixels of pointer jitter still count as the old picker's bare click
  // (area below 20 px²), rather than producing an accidental tiny crop.
  QTest::mousePress(&windowEditor, Qt::LeftButton, Qt::NoModifier,
                    QPoint(200, 160));
  QTest::mouseMove(&windowEditor, QPoint(203, 163), 20);
  QTest::mouseRelease(&windowEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(203, 163));
  application.processEvents();
  if (!windowEditor.editingForTest() ||
      windowEditor.currentSelection() != QRectF(windowRect)) {
    error = QStringLiteral("Smart click did not select the window underneath");
    return false;
  }
  windowEditor.close();

  CaptureEditor fullscreenEditor(capture, CaptureEditor::CaptureMode::Smart);
  prepare(fullscreenEditor);
  QTest::mouseMove(&fullscreenEditor, QPoint(700, 500), 20);
  application.processEvents();
  const QImage fullscreenUi = fullscreenEditor.grab().toImage();
  if (!colorNear(
          grabLogicalPixel(fullscreenUi, fullscreenEditor, QPointF(300, 250)),
          sourceColor, 2) ||
      !colorNear(
          grabLogicalPixel(fullscreenUi, fullscreenEditor, QPointF(600, 350)),
          sourceColor, 2)) {
    error = QStringLiteral("Smart fullscreen target did not light the monitor");
    return false;
  }
  QTest::mouseClick(&fullscreenEditor, Qt::LeftButton, Qt::NoModifier,
                    QPoint(700, 500));
  application.processEvents();
  if (!fullscreenEditor.editingForTest() ||
      fullscreenEditor.currentSelection() !=
          QRectF(QPointF(), capture.previewSize)) {
    error = QStringLiteral(
        "Smart click outside a window did not select the full monitor");
    return false;
  }
  fullscreenEditor.close();

  CaptureEditor regionEditor(capture, CaptureEditor::CaptureMode::Smart);
  prepare(regionEditor);
  QTest::mousePress(&regionEditor, Qt::LeftButton, Qt::NoModifier,
                    QPoint(100, 100));
  QTest::mouseMove(&regionEditor, QPoint(500, 400), 20);
  QTest::mouseRelease(&regionEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(500, 400));
  application.processEvents();
  if (!regionEditor.editingForTest() ||
      regionEditor.currentSelection() != QRectF(100, 100, 400, 300)) {
    error = QStringLiteral("Smart drag snapped instead of staying freeform");
    return false;
  }
  regionEditor.close();

  CaptureEditor explicitRegion(capture, CaptureEditor::CaptureMode::Region);
  prepare(explicitRegion);
  QTest::mouseClick(&explicitRegion, Qt::LeftButton, Qt::NoModifier,
                    QPoint(200, 160));
  application.processEvents();
  if (!explicitRegion.selectingForTest() ||
      !explicitRegion.currentSelection().isEmpty()) {
    error = QStringLiteral("Explicit region mode treated a click as smart");
    return false;
  }
  explicitRegion.close();
  return true;
}

CaptureData monitorMoveFixture(const QString &name, QRect geometry, QColor fill) {
  CaptureData capture;
  capture.monitor.name = name;
  capture.monitor.geometry = geometry;
  capture.monitor.pixelSize = geometry.size();
  capture.source = QImage(geometry.size(), QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(fill);
  capture.previewSize = capture.source.size();
  return capture;
}

/** Checks that the select overlay takes over another monitor's frozen frame
 *  when the pointer moves there, as its veil hands it over. */
bool runMonitorMoveSmoke(QApplication &application, QString &error) {
  CaptureData first = monitorMoveFixture(
      QStringLiteral("TEST"), QRect(0, 0, 800, 600), QColor(64, 96, 128));
  first.windows = {{QRect(80, 80, 300, 220), QStringLiteral("w1"),
                    QStringLiteral("first"), QStringLiteral("test-app")}};

  CaptureData second = monitorMoveFixture(
      QStringLiteral("TEST-2"), QRect(800, 0, 400, 300), QColor(128, 96, 64));
  const QRect secondWindow(40, 30, 200, 150);
  second.windows = {{secondWindow, QStringLiteral("w2"),
                     QStringLiteral("second"), QStringLiteral("test-app")}};

  CaptureEditor editor(first, CaptureEditor::CaptureMode::Smart);
  editor.setSuppressSnapshots(true);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  editor.moveToMonitorForTest(second);
  editor.resize(400, 300);
  application.processEvents();
  if (editor.captureData().monitor.name != second.monitor.name ||
      !editor.selectingForTest() || !editor.smartModeForTest() ||
      !editor.currentSelection().isEmpty()) {
    error = QStringLiteral(
        "Moving monitors did not offer the new frozen frame for selection");
    return false;
  }
  // Hyprland reports a click on another monitor to this surface, past its
  // edge; it must not select anything here.
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(520, 100));
  application.processEvents();
  if (!editor.selectingForTest() || !editor.currentSelection().isEmpty()) {
    error = QStringLiteral("A click past the overlay edge made a selection");
    return false;
  }
  QTest::mouseMove(&editor, QPoint(100, 100), 20);
  application.processEvents();
  const QImage ui = editor.grab().toImage();
  if (!colorNear(grabLogicalPixel(ui, editor, QPointF(120, 90)),
                 QColor(QStringLiteral("#806040")), 2)) {
    error = QStringLiteral("The moved overlay did not show the new monitor");
    return false;
  }
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  application.processEvents();
  if (!editor.editingForTest() ||
      editor.currentSelection() != QRectF(secondWindow)) {
    error = QStringLiteral(
        "Smart click after moving monitors missed the new monitor's window");
    return false;
  }
  editor.close();
  return true;
}

/** Checks the move that waits for the monitor being left to paint its veil:
 *  once it has, the overlay must still go where the pointer went. */
bool runDeferredMonitorMoveSmoke(QApplication &application, QString &error) {
  const CaptureData first = monitorMoveFixture(
      QStringLiteral("TEST"), QRect(0, 0, 800, 600), QColor(64, 96, 128));
  const CaptureData second = monitorMoveFixture(
      QStringLiteral("TEST-2"), QRect(800, 0, 400, 300), QColor(128, 96, 64));

  CaptureEditor editor(first, CaptureEditor::CaptureMode::Region);
  editor.setSuppressSnapshots(true);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  MonitorVeil *left = editor.addMonitorVeilForTest(first);
  editor.addMonitorVeilForTest(second);
  // The pointer crosses onto TEST-2 before TEST's veil has painted.
  QMouseEvent crossing(QEvent::MouseMove, QPointF(900, 100), QPointF(900, 100),
                       Qt::NoButton, Qt::NoButton, Qt::NoModifier);
  QApplication::sendEvent(&editor, &crossing);
  application.processEvents();
  if (editor.captureData().monitor.name != first.monitor.name) {
    error = QStringLiteral(
        "The overlay left its monitor before that monitor's veil painted");
    return false;
  }
  left->show();
  if (!QTest::qWaitFor([&] { return left->painted(); }, 2000)) {
    error = QStringLiteral("The veil of the monitor being left never painted");
    return false;
  }
  QTest::qWait(50);
  if (editor.captureData().monitor.name != second.monitor.name ||
      !editor.selectingForTest()) {
    error = QStringLiteral("Once the monitor being left painted its veil, the "
                           "overlay stayed there instead of following the "
                           "pointer to %1")
                .arg(second.monitor.name);
    return false;
  }
  editor.close();
  return true;
}

/** Checks a crossing made before the other monitor's veil existed: when that
 *  veil paints, the overlay must follow the pointer without further motion. */
bool runEarlyMonitorCrossingSmoke(QApplication &application, QString &error) {
  const CaptureData first = monitorMoveFixture(
      QStringLiteral("TEST"), QRect(0, 0, 800, 600), QColor(64, 96, 128));
  const CaptureData second = monitorMoveFixture(
      QStringLiteral("TEST-2"), QRect(800, 0, 400, 300), QColor(128, 96, 64));
  CaptureEditor editor(first, CaptureEditor::CaptureMode::Region);
  editor.setSuppressSnapshots(true);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  MonitorVeil *left = editor.addMonitorVeilForTest(first);
  left->show();
  if (!QTest::qWaitFor([&] { return left->painted(); }, 2000)) {
    error = QStringLiteral("The veil of the monitor being left never painted");
    return false;
  }
  // TEST-2 is still being grabbed when the pointer gets there.
  QMouseEvent crossing(QEvent::MouseMove, QPointF(900, 100), QPointF(900, 100),
                       Qt::NoButton, Qt::NoButton, Qt::NoModifier);
  QApplication::sendEvent(&editor, &crossing);
  application.processEvents();
  MonitorVeil *right = editor.addMonitorVeilForTest(second);
  right->show();
  if (!QTest::qWaitFor([&] { return right->painted(); }, 2000)) {
    error = QStringLiteral("The veil of the monitor crossed to never painted");
    return false;
  }
  QTest::qWait(50);
  if (editor.captureData().monitor.name != second.monitor.name) {
    error = QStringLiteral("The pointer reached %1 before its veil was ready, "
                           "and the overlay never followed it there")
                .arg(second.monitor.name);
    return false;
  }
  // A later veil re-checks the same, unmoved pointer: still on TEST-2, not
  // the monitor its old position would name in TEST-2's coordinates.
  MonitorVeil *third = editor.addMonitorVeilForTest(monitorMoveFixture(
      QStringLiteral("TEST-3"), QRect(1200, 0, 800, 600), QColor(96, 64, 128)));
  third->show();
  if (!QTest::qWaitFor([&] { return third->painted(); }, 2000)) {
    error = QStringLiteral("The third monitor's veil never painted");
    return false;
  }
  QTest::qWait(50);
  if (editor.captureData().monitor.name != second.monitor.name) {
    error = QStringLiteral("A later veil moved the overlay to %1, where the "
                           "pointer is not")
                .arg(editor.captureData().monitor.name);
    return false;
  }
  editor.close();
  return true;
}

/** Checks a crossing onto a monitor whose veil is already up: once there,
 *  a veil that paints later must not send the overlay back where it was. */
bool runCrossingThenLateVeilSmoke(QApplication &application, QString &error) {
  const CaptureData first = monitorMoveFixture(
      QStringLiteral("TEST"), QRect(0, 0, 800, 600), QColor(64, 96, 128));
  const CaptureData second = monitorMoveFixture(
      QStringLiteral("TEST-2"), QRect(800, 0, 400, 300), QColor(128, 96, 64));
  CaptureEditor editor(first, CaptureEditor::CaptureMode::Region);
  editor.setSuppressSnapshots(true);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  MonitorVeil *left = editor.addMonitorVeilForTest(first);
  MonitorVeil *right = editor.addMonitorVeilForTest(second);
  right->show();
  if (!QTest::qWaitFor([&] { return right->painted(); }, 2000)) {
    error = QStringLiteral("The veil of the monitor crossed to never painted");
    return false;
  }
  QTest::mouseMove(&editor, QPoint(50, 50));
  QMouseEvent crossing(QEvent::MouseMove, QPointF(900, 100), QPointF(900, 100),
                       Qt::NoButton, Qt::NoButton, Qt::NoModifier);
  QApplication::sendEvent(&editor, &crossing);
  left->show();
  if (!QTest::qWaitFor([&] { return left->painted(); }, 2000)) {
    error = QStringLiteral("The veil of the monitor being left never painted");
    return false;
  }
  QTest::qWait(50);
  MonitorVeil *third = editor.addMonitorVeilForTest(monitorMoveFixture(
      QStringLiteral("TEST-3"), QRect(1200, 0, 800, 600), QColor(96, 64, 128)));
  third->show();
  if (!QTest::qWaitFor([&] { return third->painted(); }, 2000)) {
    error = QStringLiteral("The third monitor's veil never painted");
    return false;
  }
  QTest::qWait(50);
  if (editor.captureData().monitor.name != second.monitor.name) {
    error = QStringLiteral("After crossing to %1, a later veil moved the "
                           "overlay to %2, where the pointer is not")
                .arg(second.monitor.name, editor.captureData().monitor.name);
    return false;
  }
  editor.close();
  return true;
}

/** Checks a remap back onto this monitor that a drag held up. Cancelled
 *  by Escape, a right click or a release too small to select, the overlay
 *  must come back above the veil now covering it; released as a region still
 *  waiting on its backdrop, the region must survive, and the remap still
 *  happen if that region is dropped before output. */
bool runDragHeldMonitorMoveSmoke(QApplication &application, QString &error) {
  const CaptureData first = monitorMoveFixture(
      QStringLiteral("TEST"), QRect(0, 0, 800, 600), QColor(64, 96, 128));
  // The left veil carries its own green frame so that remapping onto it
  // shows, dimmed or not.
  const QColor veiled(32, 160, 96);
  const CaptureData leftFrame =
      monitorMoveFixture(first.monitor.name, first.monitor.geometry, veiled);
  const CaptureData second = monitorMoveFixture(
      QStringLiteral("TEST-2"), QRect(800, 0, 400, 300), QColor(128, 96, 64));
  enum class End { Escape, RightClick, TinyRelease, CommitAwaitingBackdrop };
  for (const End end : {End::Escape, End::RightClick, End::TinyRelease,
                        End::CommitAwaitingBackdrop}) {
    QPromise<QImage> backdrop;
    CaptureEditor editor(first, CaptureEditor::CaptureMode::Region,
                         end == End::CommitAwaitingBackdrop
                             ? QuickOutputMode::Save
                             : QuickOutputMode::None);
    editor.setSuppressSnapshots(true);
    if (end == End::CommitAwaitingBackdrop) {
      backdrop.start();
      editor.setBackdropFutureForTest(backdrop.future());
    }
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
    MonitorVeil *left = editor.addMonitorVeilForTest(leftFrame);
    MonitorVeil *right = editor.addMonitorVeilForTest(second);
    right->show();
    if (!QTest::qWaitFor([&] { return right->painted(); }, 2000)) {
      error = QStringLiteral("The veil of the monitor crossed to never painted");
      return false;
    }
    // Cross before TEST's veil has painted, come back, and start a drag.
    QMouseEvent crossing(QEvent::MouseMove, QPointF(900, 100), QPointF(900, 100),
                         Qt::NoButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(&editor, &crossing);
    QTest::mouseMove(&editor, QPoint(100, 100));
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
    QTest::mouseMove(&editor, QPoint(300, 300));
    application.processEvents();
    left->show();
    if (!QTest::qWaitFor([&] { return left->painted(); }, 2000)) {
      error = QStringLiteral("The veil of the monitor being left never painted");
      return false;
    }
    QTest::qWait(50);
    if (end == End::CommitAwaitingBackdrop) {
      QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(300, 300));
      QTest::qWait(50);
      if (editor.currentSelection() != QRectF(100, 100, 200, 200)) {
        error = QStringLiteral("A region released while its backdrop loaded was "
                               "cleared by the remap the drag held up");
        return false;
      }
      // Dropped before the backdrop lands, the region leaves nothing to
      // output: back to selecting, the held remap must still happen.
      QTest::keyClick(&editor, Qt::Key_S);
      backdrop.addResult(QImage());
      backdrop.finish();
    } else if (end == End::Escape) {
      QTest::keyClick(&editor, Qt::Key_Escape);
    } else if (end == End::RightClick) {
      QTest::mouseClick(&editor, Qt::RightButton, Qt::NoModifier, QPoint(300, 300));
    } else {
      QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(101, 101));
    }
    QTest::qWait(50);
    const QColor shown =
        grabLogicalPixel(editor.grab().toImage(), editor, QPointF(120, 90));
    if (editor.captureData().monitor.name != first.monitor.name ||
        !editor.selectingForTest() || shown.green() <= shown.blue()) {
      error = QStringLiteral("A drag started before the veil painted and ended by "
                             "%1 dropped the remap, leaving the overlay under "
                             "that veil")
                  .arg(end == End::Escape       ? QStringLiteral("Escape")
                       : end == End::RightClick ? QStringLiteral("a right click")
                       : end == End::TinyRelease
                           ? QStringLiteral("a tiny release")
                           : QStringLiteral("dropping a region awaiting its backdrop"));
      return false;
    }
    editor.close();
  }
  return true;
}

/** Hyprland can deliver pointer arrival to the veil instead of the picker. */
bool runVeilPointerMoveSmoke(QApplication &application, QString &error) {
  for (const bool enter : {false, true}) {
    const CaptureData first = monitorMoveFixture(
        QStringLiteral("TEST"), QRect(0, 0, 800, 600), QColor(64, 96, 128));
    const CaptureData second = monitorMoveFixture(
        QStringLiteral("TEST-2"), QRect(800, 0, 800, 600), QColor(128, 96, 64));
    CaptureEditor editor(first, CaptureEditor::CaptureMode::Region);
    editor.setSuppressSnapshots(true);
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
    MonitorVeil *left = editor.addMonitorVeilForTest(first);
    MonitorVeil *right = editor.addMonitorVeilForTest(second);
    left->show();
    if (!QTest::qWaitFor([&] { return left->painted(); }, 2000)) {
      error = QStringLiteral("Outgoing veil never painted for pointer forwarding");
      return false;
    }
    if (enter) {
      QEnterEvent event(QPointF(100, 100), QPointF(100, 100), QPointF(900, 100));
      QApplication::sendEvent(right, &event);
    } else {
      QMouseEvent event(QEvent::MouseMove, QPointF(100, 100), QPointF(900, 100),
                        Qt::NoButton, Qt::NoButton, Qt::NoModifier);
      QApplication::sendEvent(right, &event);
    }
    if (editor.captureData().monitor.name != second.monitor.name) {
      error = QStringLiteral("Pointer arrival on a veil did not move the picker");
      return false;
    }
    right->show();
    if (!QTest::qWaitFor([&] { return right->painted(); }, 2000)) {
      error = QStringLiteral("Destination veil never painted before repeated input");
      return false;
    }
    // Repeated events from the veil now underneath this picker must not
    // reload its old frozen frame or remap the same monitor again.
    CaptureData refreshed = second;
    refreshed.source.fill(QColor(32, 160, 96));
    editor.moveToMonitorForTest(refreshed);
    QMouseEvent repeated(QEvent::MouseMove, QPointF(100, 100), QPointF(900, 100),
                         Qt::NoButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(right, &repeated);
    const QColor shown = grabLogicalPixel(editor.grab().toImage(), editor, QPointF(300, 300));
    if (shown.green() <= shown.red()) {
      error = QStringLiteral("A same-monitor veil event reloaded the capture");
      return false;
    }
    editor.close();
  }
  return true;
}

/** A real LayerShellQt handle must reject a frame with no matching QScreen.
 *  Synthetic offscreen monitor moves remain supported without that handle. */
bool runDisconnectedMonitorMoveSmoke(QApplication &application, QString &error) {
  const CaptureData first = monitorMoveFixture(
      QStringLiteral("TEST"), QRect(0, 0, 800, 600), QColor(64, 96, 128));
  const CaptureData gone = monitorMoveFixture(
      QStringLiteral("DISCONNECTED"), QRect(800, 0, 800, 600), QColor(200, 32, 16));
  for (const bool viaVeil : {false, true}) {
    CaptureEditor editor(first, CaptureEditor::CaptureMode::Region);
    editor.setSuppressSnapshots(true);
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
    auto *layer = LayerShellQt::Window::get(editor.windowHandle());
    if (!layer) {
      error = QStringLiteral("Could not create a layer handle for disconnect check");
      return false;
    }
    editor.setLayerWindow(layer);
    QPointer<MonitorVeil> left = editor.addMonitorVeilForTest(first);
    QPointer<MonitorVeil> right = editor.addMonitorVeilForTest(gone);
    QMouseEvent crossing(QEvent::MouseMove, QPointF(900, 100), QPointF(900, 100),
                         Qt::NoButton, Qt::NoButton, Qt::NoModifier);
    if (viaVeil) {
      left->show();
      if (!QTest::qWaitFor([&] { return left->painted(); }, 2000)) {
        error = QStringLiteral("Outgoing veil never painted for event-lifetime check");
        return false;
      }
      QMouseEvent arrival(QEvent::MouseMove, QPointF(100, 100), QPointF(900, 100),
                          Qt::NoButton, Qt::NoButton, Qt::NoModifier);
      QApplication::sendEvent(right, &arrival);
      if (!right) {
        error = QStringLiteral("Disconnect deleted the veil inside its own pointer event");
        return false;
      }
    } else {
      QApplication::sendEvent(&editor, &crossing);
      // The destination has disappeared by the time the departing veil paints.
      left->show();
    }
    if (!QTest::qWaitFor([&] { return left.isNull(); }, 2000)) {
      error = QStringLiteral("Disconnected move left a veil covering the picker");
      return false;
    }
    if (right || editor.captureData().monitor.name != first.monitor.name) {
      error = QStringLiteral("Disconnected move adopted the wrong capture or kept its veil");
      return false;
    }
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
    QTest::mouseMove(&editor, QPoint(300, 300));
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(300, 300));
    application.processEvents();
    const QImage output = editor.renderCurrentOutput();
    if (!editor.editingForTest() || output.size() != QSize(200, 200) ||
        output.pixelColor(50, 50) != first.source.pixelColor(150, 150)) {
      error = QStringLiteral("Selection after a disconnected move used the wrong pixels");
      return false;
    }
    editor.close();
  }
  return true;
}

/** A held move must follow a later crossing even if its veil arrived last. */
bool runLatestHeldMonitorMoveSmoke(QApplication &application, QString &error) {
  for (const bool thirdPaintsFirst : {false, true}) {
    const CaptureData first = monitorMoveFixture(
        QStringLiteral("TEST"), QRect(0, 0, 800, 600), QColor(64, 96, 128));
    const CaptureData second = monitorMoveFixture(
        QStringLiteral("TEST-2"), QRect(800, 0, 800, 600), QColor(128, 96, 64));
    const CaptureData third = monitorMoveFixture(
        QStringLiteral("TEST-3"), QRect(1600, 0, 800, 600), QColor(96, 64, 128));
    QPromise<QImage> backdrop;
    backdrop.start();
    CaptureEditor editor(first, CaptureEditor::CaptureMode::Region, QuickOutputMode::Save);
    editor.setSuppressSnapshots(true);
    editor.setBackdropFutureForTest(backdrop.future());
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
    MonitorVeil *left = editor.addMonitorVeilForTest(first);
    editor.addMonitorVeilForTest(second);
    QMouseEvent crossing(QEvent::MouseMove, QPointF(900, 100), QPointF(900, 100),
                         Qt::NoButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(&editor, &crossing);
    // Commit a region while the outgoing veil and custom backdrop are pending.
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
    QTest::mouseMove(&editor, QPoint(300, 300));
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(300, 300));
    QApplication::sendEvent(&editor, &crossing);
    QMouseEvent onward(QEvent::MouseMove, QPointF(1700, 100), QPointF(1700, 100),
                       Qt::NoButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(&editor, &onward);
    MonitorVeil *last = nullptr;
    if (thirdPaintsFirst) {
      last = editor.addMonitorVeilForTest(third);
      last->show();
      if (!QTest::qWaitFor([&] { return last->painted(); }, 2000)) {
        error = QStringLiteral("Third monitor's veil never painted during held move");
        return false;
      }
    }
    left->show();
    if (!QTest::qWaitFor([&] { return left->painted(); }, 2000)) {
      error = QStringLiteral("Outgoing veil never painted during held move");
      return false;
    }
    QTest::qWait(30);
    if (editor.currentSelection() != QRectF(100, 100, 200, 200)) {
      error = QStringLiteral("A held switch cleared the committed region");
      return false;
    }
    QTest::keyClick(&editor, Qt::Key_S);
    backdrop.addResult(QImage());
    backdrop.finish();
    QTest::qWait(50);
    if (!thirdPaintsFirst) {
      last = editor.addMonitorVeilForTest(third);
      last->show();
    }
    if (!QTest::qWaitFor([&] { return editor.captureData().monitor.name == third.monitor.name; }, 2000)) {
      error = QStringLiteral("A held switch chose an old target over the latest pointer position");
      return false;
    }
    editor.close();
  }
  return true;
}

/** Read the backing store before grab() repaints: no old crosshair may remain. */
bool runDeferredCrosshairRepaintSmoke(QApplication &application, QString &error) {
  const CaptureData first = monitorMoveFixture(
      QStringLiteral("TEST"), QRect(0, 0, 800, 600), QColor(64, 96, 128));
  const CaptureData second = monitorMoveFixture(
      QStringLiteral("TEST-2"), QRect(800, 0, 800, 600), QColor(128, 96, 64));
  CaptureEditor editor(first, CaptureEditor::CaptureMode::Region);
  editor.setSuppressSnapshots(true);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  editor.addMonitorVeilForTest(first);
  editor.addMonitorVeilForTest(second);
  QTest::mouseMove(&editor, QPoint(250, 200));
  QTest::qWait(30);
  QMouseEvent crossing(QEvent::MouseMove, QPointF(900, 100), QPointF(900, 100),
                       Qt::NoButton, Qt::NoButton, Qt::NoModifier);
  QApplication::sendEvent(&editor, &crossing);
  QTest::mouseMove(&editor, QPoint(100, 100));
  QTest::qWait(30);
  QPaintDevice *device = editor.backingStore()->paintDevice();
  if (!device || device->devType() != QInternal::Image) {
    error = QStringLiteral("Cannot read backing store for deferred crosshair check");
    return false;
  }
  const QImage shown = static_cast<QImage *>(device)->copy();
  const QImage fresh = editor.grab().toImage();
  if (!colorNear(grabLogicalPixel(shown, editor, QPointF(250, 350)),
                 grabLogicalPixel(fresh, editor, QPointF(250, 350)), 2)) {
    error = QStringLiteral("A deferred crossing left the old crosshair in the backing store");
    return false;
  }
  editor.close();
  return true;
}

/** Verifies pure virtual-desktop geometry and pixel compositing across same-
 *  scale, mixed-DPI, negative-offset, and non-rectangular monitor layouts. */
bool runCrossMonitorCompositeSmoke(QApplication &application, QString &error) {
  Q_UNUSED(application);
  // 1. Horizontal seam, mixed 1x + 2x HiDPI scaling, and window merging.
  CaptureData left = monitorMoveFixture(
      QStringLiteral("LEFT"), QRect(0, 0, 400, 300), QColor(20, 80, 200));
  left.windows = {{QRect(100, 40, 300, 200), QStringLiteral("w-left"),
                   QStringLiteral("Left"), QStringLiteral("left-app")}};

  CaptureData right;
  right.monitor.name = QStringLiteral("RIGHT");
  right.monitor.geometry = QRect(400, 0, 400, 300);
  right.monitor.pixelSize = QSize(800, 600);
  right.monitor.scale = 2.0;
  right.previewSize = QSize(400, 300);
  right.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  right.source.fill(QColor(220, 90, 30));
  right.windows = {{QRect(0, 40, 200, 200), QStringLiteral("w-right"),
                    QStringLiteral("Right"), QStringLiteral("right-app")}};

  const QVector<CaptureData> pair{left, right};
  if (capturedDesktopBounds(pair) != QRectF(0, 0, 800, 300)) {
    error = QStringLiteral("capturedDesktopBounds returned the wrong union");
    return false;
  }
  const QRectF mixedRegion(250, 50, 300, 100);
  if (monitorSpanPixelSize(pair, mixedRegion) != QSize(600, 200)) {
    error = QStringLiteral(
        "Mixed 1x/2x span size was not scaled to the highest monitor scale");
    return false;
  }
  const MonitorSpanComposite mixed = compositeMonitorSpan(pair, mixedRegion);
  if (mixed.image.size() != QSize(600, 200) ||
      mixed.previewSize != QSize(300, 100)) {
    error = QStringLiteral(
        "Mixed 1x/2x composite returned unexpected pixel or logical dimensions");
    return false;
  }
  if (!colorNear(mixed.image.pixelColor(299, 100), QColor(20, 80, 200), 2) ||
      !colorNear(mixed.image.pixelColor(300, 100), QColor(220, 90, 30), 2)) {
    error = QStringLiteral(
        "Mixed 1x/2x composite seam pixels did not align across monitor boundary");
    return false;
  }
  if (dominantAppClass(mixed.windows, QRectF(QPointF(), mixed.previewSize)) !=
      QStringLiteral("left-app")) {
    // Both windows cover 150x100; left appears first so tie-breaking favors it.
    // Verify with a right-heavy crop below as well.
    error = QStringLiteral("Composite did not preserve intersecting window metadata");
    return false;
  }
  const MonitorSpanComposite rightHeavy =
      compositeMonitorSpan(pair, QRectF(350, 50, 250, 100));
  if (dominantAppClass(rightHeavy.windows,
                       QRectF(QPointF(), rightHeavy.previewSize)) !=
      QStringLiteral("right-app")) {
    error = QStringLiteral(
        "Composite dominant app class did not pick the larger overlapping window");
    return false;
  }

  // 2. Negative offset + vertical offset with non-rectangular transparent gap.
  const CaptureData negLeft = monitorMoveFixture(
      QStringLiteral("NEG"), QRect(-400, 0, 400, 300), QColor(30, 170, 80));
  const CaptureData tallRight = monitorMoveFixture(
      QStringLiteral("TALL"), QRect(0, -100, 300, 500), QColor(180, 40, 160));
  const QVector<CaptureData> staggered{negLeft, tallRight};
  const MonitorSpanComposite gap =
      compositeMonitorSpan(staggered, QRectF(-100, -50, 200, 150));
  if (gap.image.size() != QSize(200, 150)) {
    error = QStringLiteral("Staggered composite had unexpected dimensions");
    return false;
  }
  // Top-left (-100..-1, -50..-1) sits in dead space above NEG: transparent.
  if (gap.image.pixelColor(20, 20).alpha() != 0) {
    error = QStringLiteral("Uncovered dead space in staggered composite was not transparent");
    return false;
  }
  if (!colorNear(gap.image.pixelColor(20, 100), QColor(30, 170, 80), 2) ||
      !colorNear(gap.image.pixelColor(150, 20), QColor(180, 40, 160), 2)) {
    error = QStringLiteral("Staggered composite misplaced monitor pixels");
    return false;
  }
  // Selection entirely in dead space yields a null composite cleanly.
  if (!compositeMonitorSpan(staggered, QRectF(-300, -80, 100, 50))
           .image.isNull()) {
    error = QStringLiteral("Pure dead-space selection produced a non-null composite");
    return false;
  }
  return true;
}

/** Dragging a region box across monitor boundaries projects the bright hole
 *  onto sibling veils and composites both monitors off the UI thread. */
bool runCrossMonitorDragSmoke(QApplication &application, QString &error) {
  CaptureData first = monitorMoveFixture(
      QStringLiteral("TEST"), QRect(0, 0, 800, 600), QColor(40, 100, 200));
  CaptureData second = monitorMoveFixture(
      QStringLiteral("TEST-2"), QRect(800, 0, 400, 300), QColor(200, 110, 40));

  CaptureEditor editor(first, CaptureEditor::CaptureMode::Region);
  editor.setSuppressSnapshots(true);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  MonitorVeil *right = editor.addMonitorVeilForTest(second);
  right->show();
  if (!QTest::qWaitFor([&] { return right->painted(); }, 2000)) {
    error = QStringLiteral("Sibling veil never painted before cross-monitor drag");
    return false;
  }

  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(600, 100));
  QMouseEvent drag(QEvent::MouseMove, QPointF(1000, 250), QPointF(1000, 250),
                   Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
  QApplication::sendEvent(&editor, &drag);
  QTest::qWait(30);

  if (right->projectedSelectionForTest() != QRectF(-200, 100, 400, 150)) {
    error = QStringLiteral(
        "Cross-monitor drag did not project the expected selection onto the sibling veil");
    return false;
  }
  const QImage veilUi = right->grab().toImage();
  const QColor insideVeil = grabLogicalPixel(veilUi, *right, QPointF(100, 175));
  const QColor outsideVeil = grabLogicalPixel(veilUi, *right, QPointF(300, 175));
  if (!colorNear(insideVeil, QColor(200, 110, 40), 2) ||
      outsideVeil.red() >= insideVeil.red() - 20) {
    error = QStringLiteral(
        "Sibling veil did not light the selected hole while dimming the rest");
    return false;
  }
  const QImage editorUi = editor.grab().toImage();
  if (!colorNear(grabLogicalPixel(editorUi, editor, QPointF(700, 175)),
                 QColor(40, 100, 200), 2)) {
    error = QStringLiteral(
        "Origin overlay did not keep its visible half of a spanning selection bright");
    return false;
  }

  QMouseEvent release(QEvent::MouseButtonRelease, QPointF(1000, 250),
                      QPointF(1000, 250), Qt::LeftButton, Qt::NoButton,
                      Qt::NoModifier);
  QApplication::sendEvent(&editor, &release);
  if (!QTest::qWaitFor([&] { return editor.editingForTest(); }, 3000)) {
    error = QStringLiteral(
        "Releasing a cross-monitor drag never completed compositing into the editor");
    return false;
  }
  const QImage output = editor.renderCurrentOutput();
  if (output.size() != QSize(400, 150)) {
    error = QStringLiteral("Cross-monitor drag output had size %1x%2, expected 400x150")
                .arg(output.width())
                .arg(output.height());
    return false;
  }
  if (!colorNear(output.pixelColor(100, 75), QColor(40, 100, 200), 2) ||
      !colorNear(output.pixelColor(300, 75), QColor(200, 110, 40), 2)) {
    error = QStringLiteral(
        "Cross-monitor drag composite did not contain both monitors' pixels");
    return false;
  }
  editor.close();
  return true;
}

/** Dragging left onto a negative-offset monitor supports right-click cancel
 *  (clearing projected veil chrome) and compositing on release. */
bool runCrossMonitorDragNegativeAndCancelSmoke(QApplication &application,
                                               QString &error) {
  const CaptureData center = monitorMoveFixture(
      QStringLiteral("CENTER"), QRect(0, 0, 800, 600), QColor(50, 90, 180));
  const CaptureData leftMon = monitorMoveFixture(
      QStringLiteral("LEFT"), QRect(-400, 0, 400, 300), QColor(60, 180, 90));

  CaptureEditor editor(center, CaptureEditor::CaptureMode::Region);
  editor.setSuppressSnapshots(true);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  MonitorVeil *leftVeil = editor.addMonitorVeilForTest(leftMon);
  leftVeil->show();
  if (!QTest::qWaitFor([&] { return leftVeil->painted(); }, 2000)) {
    error = QStringLiteral("Left veil never painted before leftward drag");
    return false;
  }

  // First drag leftward, then cancel with right-click.
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(150, 50));
  QMouseEvent drag(QEvent::MouseMove, QPointF(-150, 200), QPointF(-150, 200),
                   Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
  QApplication::sendEvent(&editor, &drag);
  QTest::qWait(20);
  if (leftVeil->projectedSelectionForTest() != QRectF(250, 50, 300, 150)) {
    error = QStringLiteral("Leftward drag did not project onto the negative-offset veil");
    return false;
  }
  QTest::mouseClick(&editor, Qt::RightButton, Qt::NoModifier, QPoint(150, 50));
  application.processEvents();
  if (!leftVeil->projectedSelectionForTest().isEmpty() ||
      !editor.selectingForTest()) {
    error = QStringLiteral("Right-click cancel left projected selection on the veil");
    return false;
  }

  // Second drag leftward and release to composite.
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(150, 50));
  QApplication::sendEvent(&editor, &drag);
  QMouseEvent release(QEvent::MouseButtonRelease, QPointF(-150, 200),
                      QPointF(-150, 200), Qt::LeftButton, Qt::NoButton,
                      Qt::NoModifier);
  QApplication::sendEvent(&editor, &release);
  if (!QTest::qWaitFor([&] { return editor.editingForTest(); }, 3000)) {
    error = QStringLiteral("Leftward cross-monitor drag did not finish compositing");
    return false;
  }
  const QImage output = editor.renderCurrentOutput();
  if (output.size() != QSize(300, 150) ||
      !colorNear(output.pixelColor(75, 75), QColor(60, 180, 90), 2) ||
      !colorNear(output.pixelColor(225, 75), QColor(50, 90, 180), 2)) {
    error = QStringLiteral("Leftward cross-monitor composite pixels did not match");
    return false;
  }
  editor.close();
  return true;
}

/** Scrolling capture only records one live output, so its region drag must stay
 *  clamped to the active monitor even when sibling veils exist. */
bool runCrossMonitorScrollClampedSmoke(QApplication &application,
                                       QString &error) {
  const CaptureData first = monitorMoveFixture(
      QStringLiteral("TEST"), QRect(0, 0, 800, 600), QColor(64, 96, 128));
  const CaptureData second = monitorMoveFixture(
      QStringLiteral("TEST-2"), QRect(800, 0, 400, 300), QColor(128, 96, 64));

  CaptureEditor editor(first, CaptureEditor::CaptureMode::Scroll);
  editor.setSuppressSnapshots(true);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  MonitorVeil *right = editor.addMonitorVeilForTest(second);
  right->show();
  if (!QTest::qWaitFor([&] { return right->painted(); }, 2000)) {
    error = QStringLiteral("Sibling veil never painted for scroll clamp check");
    return false;
  }

  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(600, 100));
  QMouseEvent drag(QEvent::MouseMove, QPointF(1000, 250), QPointF(1000, 250),
                   Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
  QApplication::sendEvent(&editor, &drag);
  QTest::qWait(20);
  if (editor.currentSelection() != QRectF(600, 100, 200, 150)) {
    error = QStringLiteral("Scroll-mode drag was not clamped to the active monitor");
    return false;
  }
  if (!right->projectedSelectionForTest().isEmpty() &&
      !right->projectedSelectionForTest()
           .intersected(QRectF(right->rect()))
           .isEmpty()) {
    error = QStringLiteral("Scroll-mode drag projected a visible hole onto a sibling veil");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Escape);
  editor.close();
  return true;
}

int runMonitorChecks(QApplication &application, bool reportAll) {
  struct Check {
    const char *name;
    bool (*run)(QApplication &, QString &);
    int exitCode;
  };
  constexpr Check checks[] = {
      {"MonitorMove", runMonitorMoveSmoke, 238},
      {"DeferredMonitorMove", runDeferredMonitorMoveSmoke, 239},
      {"EarlyMonitorCrossing", runEarlyMonitorCrossingSmoke, 240},
      {"DragHeldMonitorMove", runDragHeldMonitorMoveSmoke, 241},
      {"CrossingThenLateVeil", runCrossingThenLateVeilSmoke, 242},
      {"DisconnectedMonitorMove", runDisconnectedMonitorMoveSmoke, 243},
      {"LatestHeldMonitorMove", runLatestHeldMonitorMoveSmoke, 244},
      {"DeferredCrosshairRepaint", runDeferredCrosshairRepaintSmoke, 245},
      {"VeilPointerMove", runVeilPointerMoveSmoke, 246},
      {"CrossMonitorComposite", runCrossMonitorCompositeSmoke, 247},
      {"CrossMonitorDrag", runCrossMonitorDragSmoke, 248},
      {"CrossMonitorDragNegativeAndCancel",
       runCrossMonitorDragNegativeAndCancelSmoke, 249},
      {"CrossMonitorScrollClamped", runCrossMonitorScrollClampedSmoke, 250},
  };
  int status = 0;
  for (const auto &check : checks) {
    QString error;
    if (check.run(application, error))
      continue;
    if (!reportAll) {
      qWarning().noquote() << error;
      return check.exitCode;
    }
    qWarning().noquote().nospace() << check.name << ": " << error;
    status = 1;
  }
  return status;
}

/** Checks that positional local image targets are recognized. */
bool runPositionalImageTargetCheck(QString &error) {
  QTemporaryDir directory;
  if (!directory.isValid()) {
    error = QStringLiteral("Could not create positional target directory");
    return false;
  }
  const QString path = QDir(directory.path())
                           .filePath(QStringLiteral("image with # marker.png"));
  QImage image(8, 8, QImage::Format_ARGB32_Premultiplied);
  image.fill(Qt::white);
  const QString url = QUrl::fromLocalFile(path).toString();
  const QString previousDirectory = QDir::currentPath();
  const QString colonName = QStringLiteral("image:one.png");
  const QString colonPath = QDir(directory.path()).filePath(colonName);
  const QString remoteLookalikeName =
      QStringLiteral("https:/example.com/image.png");
  const bool savedColonImage = image.save(colonPath, "PNG");
  const bool changedDirectory = QDir::setCurrent(directory.path());
  const QString resolvedColonPath = resolveLocalImagePath(colonName);
  const bool createdRemoteLookalike =
      changedDirectory && QDir().mkpath(QStringLiteral("https:/example.com")) &&
      image.save(remoteLookalikeName, "PNG");
  const QString resolvedRemoteUrl = createdRemoteLookalike
                                        ? resolveLocalImagePath(QStringLiteral(
                                              "https://example.com/image.png"))
                                        : QStringLiteral("setup failed");
  QDir::setCurrent(previousDirectory);
  if (!image.save(path, "PNG") || resolveLocalImagePath(path) != path ||
      resolveLocalImagePath(url) != path || !changedDirectory ||
      resolvedColonPath != colonPath || !savedColonImage ||
      !createdRemoteLookalike || !resolvedRemoteUrl.isEmpty() ||
      !resolveLocalImagePath(
           QDir(directory.path()).filePath(QStringLiteral("missing.png")))
           .isEmpty()) {
    error =
        QStringLiteral("Local file URL was not recognized as an image target");
    return false;
  }
  return true;
}

/** Guards the working-snapshot lifecycle: create and overwrite in place. */
bool runTemporarySnapshotChecks(QString &error) {
  const QString path = temporarySnapshotPath();
  QImage firstImage(64, 64, QImage::Format_ARGB32_Premultiplied);
  firstImage.fill(QColor(QStringLiteral("#123456")));
  // PNG loading yields straight-alpha ARGB32; compare in our paint format so
  // pixel equality alone decides the outcome.
  const auto reload = [](const QString &file) {
    return QImage(file).convertToFormat(QImage::Format_ARGB32_Premultiplied);
  };
  if (!saveTemporarySnapshot(firstImage, path, error) ||
      reload(path) != firstImage || reload(path).isNull()) {
    if (error.isEmpty())
      error = QStringLiteral("Snapshot reload did not match the saved image");
    return false;
  }

  QImage secondImage(64, 64, QImage::Format_ARGB32_Premultiplied);
  secondImage.fill(QColor(QStringLiteral("#654321")));
  if (!saveTemporarySnapshot(secondImage, path, error))
    return false; // O_EXCL used to fail on the second call.
  if (reload(path) != secondImage) {
    error = QStringLiteral("Overwritten snapshot did not replace the first");
    return false;
  }

  QFile baselineFile(path);
  if (!baselineFile.open(QIODevice::ReadOnly)) {
    error = QStringLiteral("Could not read the valid snapshot baseline");
    return false;
  }
  const QByteArray baseline = baselineFile.readAll();
  baselineFile.close();

  QImage largeImage(512, 512, QImage::Format_ARGB32_Premultiplied);
  quint32 noise = 0x12345678U;
  for (int y = 0; y < largeImage.height(); ++y) {
    for (int x = 0; x < largeImage.width(); ++x) {
      noise ^= noise << 13;
      noise ^= noise >> 17;
      noise ^= noise << 5;
      largeImage.setPixel(x, y, 0xff000000U | (noise & 0x00ffffffU));
    }
  }

  struct rlimit originalLimit{};
  struct sigaction originalSignal{};
  struct sigaction ignoredSignal{};
  ignoredSignal.sa_handler = SIG_IGN;
  sigemptyset(&ignoredSignal.sa_mask);
  if (::getrlimit(RLIMIT_FSIZE, &originalLimit) != 0 ||
      ::sigaction(SIGXFSZ, &ignoredSignal, &originalSignal) != 0) {
    error = QStringLiteral("Could not prepare the interrupted-write check");
    return false;
  }
  struct rlimit limited = originalLimit;
  limited.rlim_cur = std::min<rlim_t>(originalLimit.rlim_cur, 1024);
  const bool limitSet = ::setrlimit(RLIMIT_FSIZE, &limited) == 0;
  QString writeError;
  const bool interruptedSave =
      limitSet && saveTemporarySnapshot(largeImage, path, writeError);
  const bool limitRestored = ::setrlimit(RLIMIT_FSIZE, &originalLimit) == 0;
  const bool signalRestored =
      ::sigaction(SIGXFSZ, &originalSignal, nullptr) == 0;

  QFile preservedFile(path);
  const bool preservedOpened = preservedFile.open(QIODevice::ReadOnly);
  const QByteArray preserved = preservedFile.readAll();
  if (!limitSet || interruptedSave || !limitRestored || !signalRestored ||
      !preservedOpened || preserved != baseline) {
    error = QStringLiteral(
        "A failed snapshot write did not preserve the previous PNG");
    return false;
  }

  const QFileInfo fileInfo(path);
  // The runtime directory must stay private and the snapshot must not be
  // readable by group or other.
  const QFileInfo dirInfo = QFileInfo(fileInfo.absolutePath());
  const QFileDevice::Permissions owner =
      QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner;
  const QFileDevice::Permissions shared =
      QFileDevice::ReadGroup | QFileDevice::WriteGroup | QFileDevice::ExeGroup |
      QFileDevice::ReadOther | QFileDevice::WriteOther | QFileDevice::ExeOther;
  if ((dirInfo.permissions() & owner) != owner ||
      (dirInfo.permissions() & shared) != 0 ||
      (fileInfo.permissions() & shared) != 0)
    return false;
  QTemporaryDir securityRoot;
  const QString repairPath =
      QDir(securityRoot.path()).filePath(QStringLiteral("repair-me"));
  if (!securityRoot.isValid() || !QDir().mkdir(repairPath) ||
      !QFile::setPermissions(repairPath, owner | shared) ||
      !ensurePrivateDirectory(repairPath) ||
      (QFileInfo(repairPath).permissions() & shared) != 0) {
    error = QStringLiteral("Private directory permissions were not repaired");
    return false;
  }
  const QString symlinkPath =
      QDir(securityRoot.path()).filePath(QStringLiteral("directory-link"));
  if (!QFile::link(repairPath, symlinkPath) ||
      ensurePrivateDirectory(symlinkPath)) {
    error = QStringLiteral("Private directory accepted a symbolic link");
    return false;
  }
  const QString outsideDirectory =
      QDir(securityRoot.path()).filePath(QStringLiteral("outside"));
  const QFileDevice::Permissions visibleToGroup =
      QFileDevice::ReadGroup | QFileDevice::ExeGroup;
  if (!QDir().mkdir(outsideDirectory) ||
      !QFile::setPermissions(outsideDirectory, owner | visibleToGroup)) {
    error = QStringLiteral("Could not prepare snapshot boundary check");
    return false;
  }
  error.clear();
  const QString outsideSnapshot =
      QDir(outsideDirectory).filePath(QStringLiteral("snapshot.png"));
  if (saveTemporarySnapshot(secondImage, outsideSnapshot, error) ||
      QFile::exists(outsideSnapshot) ||
      (QFileInfo(outsideDirectory).permissions() & visibleToGroup) !=
          visibleToGroup) {
    error = QStringLiteral("Temporary snapshot escaped its private directory");
    return false;
  }
  QFile::remove(path);
  return true;
}

bool runHighlighterRenderingCheck(QString &error) {
  error = QStringLiteral("Highlighter rendering check failed");
  CaptureData capture;
  capture.monitor.scale = 1.0;
  capture.monitor.pixelSize = {200, 100};
  // Transparent canvas: the selected capture is composited underneath, so a
  // white source would make every alpha check read 255.
  capture.source = QImage(200, 100, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(Qt::transparent);
  capture.previewSize = capture.source.size();

  Annotation highlight;
  highlight.kind = Annotation::Kind::Highlighter;
  highlight.color = QColor(QStringLiteral("#ffd60a"));
  highlight.size = 4;
  highlight.points = {{50, 50}, {90, 50}, {130, 50}, {170, 50}};
  const QImage rendered = renderCapture(capture, QRectF(0, 0, 200, 100),
                                        {highlight}, BackgroundStyle::None);
  if (rendered.isNull())
    return false;

  int midAlpha = 0;
  bool ok = true;
  for (const int x : {60, 90, 120, 150}) {
    const int a = rendered.pixelColor(x, 50).alpha();
    midAlpha = std::max(midAlpha, a);
    if (a < 96 || a > 160)
      ok = false; // translucent middle of the stroke
  }
  for (const int offset : {-5, 5}) {
    if (rendered.pixelColor(100, 50 + offset).alpha() <= 0)
      ok = false; // width ~= size*3 keeps the band opaque enough
  }
  if (rendered.pixelColor(10, 50).alpha() != 0)
    ok = false; // untouched area stays transparent
  if (midAlpha == 255)
    ok = false; // highlight must blend, not paint solid
  if (!ok) {
    error = QStringLiteral("Highlighter stroke was not translucent/wide");
    return false;
  }
  return true;
}

void paintTextLikeBand(QImage &image, const QRectF &logicalBand, qreal scale,
                       const QColor &ink) {
  QPainter painter(&image);
  painter.setRenderHint(QPainter::Antialiasing, false);
  painter.setPen(Qt::NoPen);
  painter.setBrush(ink);
  for (int glyph = 0; glyph < 11; ++glyph) {
    const qreal topInset = glyph % 4 == 0 ? 0.0 : 2.0;
    const qreal bottomInset = glyph % 3 == 0 ? 0.0 : 1.0;
    const QRectF stem(logicalBand.left() + glyph * 13.0,
                      logicalBand.top() + topInset, 6.0,
                      logicalBand.height() - topInset - bottomInset);
    painter.drawRect(QRectF(stem.topLeft() * scale, stem.size() * scale));
  }
}

/** Local edge scan finds text height across themes and native image scales. */
// The chrome font is pinned in code (the platform theme is disabled at
// startup); the general face must resolve to a real family and the mono face
// to a fixed-pitch one.
bool runChromeFontCheck(QString &error) {
  const QFont general = chromeFont(11, true);
  if (general.pixelSize() != 11 || !general.bold() ||
      QFontInfo(general).family().isEmpty()) {
    error = QStringLiteral("chromeFont(11, true) did not resolve: %1")
                .arg(general.toString());
    return false;
  }
  const QFont mono = chromeMonoFont(12);
  const QFont appFont = QApplication::font();
  if (appFont.pointSize() != 11 || QFontInfo(appFont).family().isEmpty() ||
      appFont.families() != chromeDefaultFont().families()) {
    error = QStringLiteral("application default font is %1, expected "
                           "chromeDefaultFont()")
                .arg(appFont.toString());
    return false;
  }
  const QFontInfo monoInfo(mono);
  if (mono.pixelSize() != 12 || mono.bold() || monoInfo.family().isEmpty() ||
      !monoInfo.fixedPitch()) {
    error = QStringLiteral("chromeMonoFont(12) resolved to %1, expected a "
                           "fixed-pitch family")
                .arg(monoInfo.family());
    return false;
  }
  return true;
}

bool runShortcutGuideSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 1200, 800};
  capture.monitor.pixelSize = {1200, 800};
  capture.monitor.scale = 1.0;
  capture.source = QImage(1100, 650, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#d8dde6")));
  capture.previewSize = capture.source.size();

  for (const auto mode : {CaptureEditor::CaptureMode::Region,
                          CaptureEditor::CaptureMode::File}) {
    CaptureEditor editor(capture, mode);
    editor.setSuppressSnapshots(true);
    editor.resize(1200, 800);
    editor.show();
    editor.activateWindow();
    editor.setFocus();
    if (!QTest::qWaitForWindowExposed(&editor)) {
      error = QStringLiteral("Shortcut guide window was not exposed");
      return false;
    }
    auto *guide = editor.findChild<ShortcutGuide *>();
    if (!guide || guide->isVisible() || guide->expanded()) {
      error = QStringLiteral("Shortcut guide opened without being asked for");
      return false;
    }
    const QString shownMarker =
        QDir(QStandardPaths::writableLocation(QStandardPaths::StateLocation))
            .filePath(QStringLiteral("shortcuts-shown"));
    QTest::keyClick(&editor, Qt::Key_Question, Qt::ShiftModifier);
    if (!guide->expanded() || !QTest::qWaitFor([&] { return guide->isVisible(); }) ||
        !QTest::qWaitFor([&] { return QFile::exists(shownMarker); })) {
      error = QStringLiteral("Question mark did not open the shortcut card");
      return false;
    }
    {
      CaptureEditor next(capture, mode);
      next.setSuppressSnapshots(true);
      next.resize(1200, 800);
      next.show();
      if (!QTest::qWaitForWindowExposed(&next)) {
        error = QStringLiteral("Second shortcut guide window was not exposed");
        return false;
      }
      auto *nextGuide = next.findChild<ShortcutGuide *>();
      if (!nextGuide || !nextGuide->expanded() || !nextGuide->isVisible()) {
        error = QStringLiteral("An opened shortcut card was not remembered");
        return false;
      }
      next.close();
    }
    const QPoint local(5, 18);
    const QImage card = guide->grab().toImage();
    const QImage shown = editor.grab().toImage();
    const QColor surface =
        card.pixelColor((QPointF(local) * card.devicePixelRatio()).toPoint());
    if (surface.alpha() != 255 ||
        shown.pixelColor((QPointF(guide->mapTo(&editor, local)) *
                          shown.devicePixelRatio()).toPoint()) != surface) {
      error = QStringLiteral("Shortcut card was translucent or behind the image");
      return false;
    }
    const int operations = editor.operationIndex();
    QTest::mouseClick(guide, Qt::LeftButton, Qt::NoModifier, QPoint(20, 30));
    if (editor.operationIndex() != operations ||
        editor.annotationCountForTest() != 0) {
      error = QStringLiteral("Reading the shortcut card changed the capture");
      return false;
    }
    QTest::keyClick(&editor, Qt::Key_Question, Qt::ShiftModifier);
    application.processEvents();
    if (guide->expanded() || guide->isVisible()) {
      error = QStringLiteral("Question mark did not hide the shortcut card");
      return false;
    }
    const QImage collapsed = editor.grab().toImage();
    const QRect toolbar(0, 0, shown.width(), qRound(90 * shown.devicePixelRatio()));
    if (shown.copy(toolbar) != collapsed.copy(toolbar)) {
      error = QStringLiteral("Hiding the shortcut card changed the toolbar");
      return false;
    }
    if (!QTest::qWaitFor([&] { return !QFile::exists(shownMarker); })) {
      error = QStringLiteral("Closing the shortcut card was not remembered");
      return false;
    }
    QTest::keyClick(&editor, Qt::Key_Question, Qt::ShiftModifier);
    if (!guide->expanded() || !QTest::qWaitFor([&] { return guide->isVisible(); }) ||
        !QTest::qWaitFor([&] { return QFile::exists(shownMarker); })) {
      error = QStringLiteral("Question mark did not bring the shortcut card back");
      return false;
    }
    QTest::mouseClick(guide, Qt::LeftButton, Qt::NoModifier,
                      QPoint(guide->width() / 2, guide->height() - 18));
    if (guide->expanded() || guide->isVisible()) {
      error = QStringLiteral("Closing the Shortcuts header did not hide the card");
      return false;
    }
    QTest::keyClick(&editor, Qt::Key_Question, Qt::ShiftModifier);
    if (!QTest::qWaitFor([&] { return guide->isVisible(); }) ||
        !QTest::qWaitFor([&] { return QFile::exists(shownMarker); })) {
      error = QStringLiteral("Question mark did not reopen a card closed from its header");
      return false;
    }
    if (mode == CaptureEditor::CaptureMode::File) {
      editor.resize(800, 420);
      application.processEvents();
      const QImage firstRows = guide->grab().toImage();
      const QPointF position = guide->rect().center();
      QWheelEvent wheel(position, guide->mapToGlobal(position.toPoint()),
                         {}, {0, -120}, Qt::NoButton, Qt::NoModifier,
                         Qt::NoScrollPhase, false);
      QApplication::sendEvent(guide, &wheel);
      if (!editor.rect().contains(guide->geometry()) ||
          guide->grab().toImage() == firstRows) {
        error = QStringLiteral("Short-screen shortcut card did not fit and scroll");
        return false;
      }
      editor.resize(1200, 800);
      application.processEvents();
      QTest::keyClick(&editor, Qt::Key_T);
      QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(800, 300));
      auto *draft = editor.findChild<QPlainTextEdit *>();
      if (!draft || !draft->isVisible()) {
        error = QStringLiteral("Shortcut test could not start a text annotation");
        return false;
      }
      QTest::keyClicks(draft, QStringLiteral("?"));
      if (draft->toPlainText() != QStringLiteral("?") || !guide->expanded()) {
        error = QStringLiteral("Shortcut toggle stole a typed question mark");
        return false;
      }
      QTest::keyClick(draft, Qt::Key_Backspace);
      QTest::keyClick(draft, Qt::Key_Return);
      if (editor.renderCurrentOutput() != capture.source) {
        error = QStringLiteral("Shortcut card appeared in the exported capture");
        return false;
      }
    }
    // Leave the card closed, as it starts, for the next mode and later tests.
    guide->setExpanded(false);
    editor.close();
    finishSavingStateMarkers();
  }
  return true;
}

bool runTextBandDetectionCheck(QString &error) {
  for (const qreal scale : {1.0, 2.0}) {
    const QSize logicalSize(360, 180);
    QImage image((QSizeF(logicalSize) * scale).toSize(), QImage::Format_RGB32);
    image.fill(QColor(QStringLiteral("#515862")));
    {
      // Two surfaces in the same scan row exercise the edge-density approach:
      // there is deliberately no single row-wide background color.
      QPainter painter(&image);
      painter.fillRect(
          QRectF(QPointF(180 * scale, 0), QSizeF(180, 180) * scale),
          QColor(QStringLiteral("#606772")));
    }
    const QRectF expected(82, 66, 149, 16);
    paintTextLikeBand(image, expected, scale,
                      QColor(QStringLiteral("#737b86")));

    // The pointer may sit just under the glyphs: a highlighter should still
    // choose the nearby row, but report its native-pixel extent.
    const auto band =
        detectTextBand(image, QPointF(130, 89) * scale, QSizeF(scale, scale));
    if (!band ||
        std::abs(band->center() / scale - expected.center().y()) > 3.0 ||
        band->height() / scale < 10.0 || band->height() / scale > 20.0) {
      error = QStringLiteral("Text-band detector missed a %1x mixed-background "
                             "text row")
                  .arg(scale);
      return false;
    }

    // Bowl-shaped glyphs can produce distinct upper/lower edge runs with a
    // quiet five-row middle. They are one text line, not two undersized bands.
    QImage split((QSizeF(logicalSize) * scale).toSize(), QImage::Format_RGB32);
    split.fill(QColor(QStringLiteral("#252a31")));
    {
      QPainter painter(&split);
      painter.setRenderHint(QPainter::Antialiasing, false);
      painter.setPen(Qt::NoPen);
      painter.setBrush(QColor(QStringLiteral("#d8dbe2")));
      for (int glyph = 0; glyph < 11; ++glyph) {
        const qreal x = (82.0 + glyph * 13.0) * scale;
        painter.drawRect(QRectF(x, 60.0 * scale, 6.0 * scale, 4.0 * scale));
        painter.drawRect(QRectF(x, 69.0 * scale, 6.0 * scale, 5.0 * scale));
      }
    }
    const auto splitBand =
        detectTextBand(split, QPointF(130, 72) * scale, QSizeF(scale, scale));
    if (!splitBand || splitBand->height() / scale < 12.0 ||
        std::abs(splitBand->center() / scale - 67.0) > 3.0) {
      error = QStringLiteral(
                  "Text-band detector fragmented split glyphs at %1x")
                  .arg(scale);
      return false;
    }
  }

  QImage flat(320, 160, QImage::Format_RGB32);
  flat.fill(QColor(QStringLiteral("#e6e4dd")));
  if (detectTextBand(flat, QPointF(120, 80)) ||
      detectTextBand(flat, QPointF(319.9, 159.9))) {
    error = QStringLiteral("Text-band detector snapped on a flat background");
    return false;
  }
  return true;
}

/** The editor locks a detected text highlight and preserves freehand fallback. */
bool runTextAwareHighlighterEditorCheck(QApplication &application,
                                        QString &error) {
  constexpr qreal sourceScale = 2.0;
  const QSize logicalSize(400, 240);
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = QRect(QPoint(), logicalSize);
  capture.monitor.pixelSize = (QSizeF(logicalSize) * sourceScale).toSize();
  capture.monitor.scale = sourceScale;
  capture.previewSize = logicalSize;
  capture.source = QImage(capture.monitor.pixelSize, QImage::Format_RGB32);
  capture.source.fill(QColor(QStringLiteral("#20242c")));
  const QRectF textBand(80, 96, 149, 16);
  paintTextLikeBand(capture.source, textBand, sourceScale,
                    QColor(QStringLiteral("#d8dbe2")));

  {
    CaptureData edgeCapture = capture;
    edgeCapture.source = capture.source.copy();
    paintTextLikeBand(edgeCapture.source, QRectF(2, 96, 149, 16), sourceScale,
                      QColor(QStringLiteral("#d8dbe2")));
    CaptureEditor edge(edgeCapture, CaptureEditor::CaptureMode::Fullscreen);
    edge.setSuppressSnapshots(true);
    edge.resize(700, 500);
    edge.show();
    application.processEvents();
    QTest::keyClick(&edge, Qt::Key_H);
    const auto move = [&](const QPointF &point) {
      const QPointF at = edge.annotationPointToWidgetForTest(point);
      QMouseEvent event(QEvent::MouseMove, at, edge.mapToGlobal(at.toPoint()),
                         Qt::NoButton, Qt::NoButton, Qt::NoModifier);
      QApplication::sendEvent(&edge, &event);
    };
    move({5, 104});
    for (int attempt = 0; attempt < 200 && edge.highlighterPreviewRectForTest().isEmpty(); ++attempt)
      QTest::qWait(5);
    if (edge.highlighterPreviewRectForTest().isEmpty()) {
      error = QStringLiteral("Edge highlighter fixture did not find its text band");
      return false;
    }
    // Queue a source probe, then leave before its finished signal can apply.
    move({6, 105});
    move({-5, 110});
    if (!edge.highlighterPreviewRectForTest().isEmpty() ||
        edge.cursor().shape() != Qt::CrossCursor) {
      error = QStringLiteral("Off-canvas highlighter retained a source preview");
      return false;
    }
    QTest::qWait(30);
    if (!edge.highlighterPreviewRectForTest().isEmpty()) {
      error = QStringLiteral("An old probe restored the off-canvas preview");
      return false;
    }
    const QPoint from = edge.annotationPointToWidgetForTest({-5, 110}).toPoint();
    const QPoint to = edge.annotationPointToWidgetForTest({50, 140}).toPoint();
    QTest::mousePress(&edge, Qt::LeftButton, Qt::NoModifier, from);
    QTest::mouseMove(&edge, to, 10);
    QTest::mouseRelease(&edge, Qt::LeftButton, Qt::NoModifier, to);
    if (edge.currentAnnotationsForTest().isEmpty() ||
        std::abs(edge.currentAnnotationsForTest().constFirst().points.first().y() - 110) > 1 ||
        std::abs(edge.currentAnnotationsForTest().constFirst().points.last().y() - 140) > 1) {
      error = QStringLiteral("Off-canvas highlighter locked to a stale text row");
      return false;
    }
  }

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::Fullscreen);
  editor.setSuppressSnapshots(true);
  // baseImageRect is exactly 400x240 at (30,135), making test gestures map
  // 1:1 to annotation coordinates while leaving the toolbar clear. The
  // source itself remains 2x HiDPI.
  editor.resize(460, 500);
  editor.show();
  application.processEvents();
  const auto widgetPoint = [&editor](qreal x, qreal y) {
    return editor.toScreenPointForTest(QPointF(x, y)).toPoint();
  };
  const auto waitForPreview = [&](bool present) {
    QElapsedTimer timeout;
    timeout.start();
    while (editor.highlighterPreviewRectForTest().isEmpty() == present &&
           timeout.elapsed() < 2000) {
      application.processEvents(QEventLoop::ExcludeUserInputEvents);
      QThread::yieldCurrentThread();
    }
    return editor.highlighterPreviewRectForTest().isEmpty() != present;
  };

  QTest::keyClick(&editor, Qt::Key_H);
  application.processEvents();
  if (!editor.highlighterSnapModeForTest() ||
      !editor.statusForTest().contains(QStringLiteral("Snap")) ||
      !editor.statusForTest().contains(QStringLiteral("automatic"))) {
    error = QStringLiteral("Highlighter did not start in disclosed Snap mode");
    return false;
  }
  // Hovering a detected row replaces the fixed crosshair with a measured
  // I-beam. The detected row supplies only its height: the beam itself follows
  // the pointer fluidly until mouse-down commits to a row.
  QTest::mouseMove(&editor, widgetPoint(105, 114), 10);
  application.processEvents();
  if (!waitForPreview(true)) {
    error = QStringLiteral("Highlighter text probe did not finish");
    return false;
  }
  const QRectF firstBeam = editor.highlighterPreviewRectForTest();
  QTest::mouseMove(&editor, widgetPoint(105, 120), 10);
  application.processEvents();
  const QRectF beam = editor.highlighterPreviewRectForTest();
  const QImage hovered = editor.grab().toImage();
  const QPoint beamCenter = widgetPoint(beam.center().x(), beam.center().y());
  if (firstBeam.isEmpty() || beam.isEmpty() ||
      editor.cursor().shape() != Qt::BlankCursor ||
      std::abs(firstBeam.center().y() - 114.0) > 0.6 ||
      std::abs(beam.center().y() - 120.0) > 0.6 ||
      std::abs(beam.height() - firstBeam.height()) > 0.01 ||
      beam.height() < 12.0 || beam.height() > 22.0 ||
      !hovered.rect().contains(beamCenter) ||
      hovered.pixelColor(beamCenter).lightness() < 180) {
    error = QStringLiteral(
        "Snap highlighter preview did not follow the mouse at detected height");
    return false;
  }
  QTest::mouseMove(&editor, widgetPoint(70, 180), 10);
  application.processEvents();
  if (!waitForPreview(false) ||
      !editor.highlighterPreviewRectForTest().isEmpty() ||
      editor.cursor().shape() != Qt::CrossCursor) {
    error = QStringLiteral("Highlighter I-beam did not fall back off text");
    return false;
  }
  QTest::mouseMove(&editor, widgetPoint(105, 118), 10);
  application.processEvents();
  if (!waitForPreview(true)) {
    error = QStringLiteral("Highlighter text probe did not return before drag");
    return false;
  }

  // Start just below the glyph box, then deliberately wobble far above and
  // below it. Every recorded point should remain on the detected centerline.
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                    widgetPoint(105, 118));
  QTest::mouseMove(&editor, widgetPoint(190, 145), 10);
  QTest::mouseMove(&editor, widgetPoint(270, 75), 10);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      widgetPoint(325, 135));
  application.processEvents();
  if (editor.operationLog().isEmpty() ||
      editor.operationLog().constLast().annotations.size() != 1) {
    error = QStringLiteral("Text-aware highlighter did not commit a layer");
    return false;
  }
  const Annotation locked =
      editor.operationLog().constLast().annotations.constFirst();
  qreal minimumY = std::numeric_limits<qreal>::max();
  qreal maximumY = std::numeric_limits<qreal>::lowest();
  for (const QPointF &point : locked.points) {
    minimumY = std::min(minimumY, point.y());
    maximumY = std::max(maximumY, point.y());
  }
  const qreal lockedWidth = std::max<qreal>(6.0, locked.size * 3.0);
  if (locked.kind != Annotation::Kind::Highlighter ||
      locked.points.size() < 3 || maximumY - minimumY > 0.01 ||
      std::abs(minimumY - textBand.center().y()) > 3.0 || lockedWidth < 12.0 ||
      lockedWidth > 22.0) {
    error = QStringLiteral("Detected highlight did not stay straight at the "
                           "text height");
    return false;
  }

  // The same geometry must reach the native-resolution renderer: ink covers
  // the measured row, but not background several pixels beyond its edge.
  const QImage rendered = editor.renderCurrentOutput();
  const int nativeX = qRound(260 * sourceScale);
  const int nativeCenter = qRound(minimumY * sourceScale);
  const int nativeOutside =
      qRound((minimumY + lockedWidth / 2.0 + 4.0) * sourceScale);
  if (rendered.isNull() ||
      rendered.pixelColor(nativeX, nativeCenter) ==
          capture.source.pixelColor(nativeX, nativeCenter) ||
      rendered.pixelColor(nativeX, nativeOutside) !=
          capture.source.pixelColor(nativeX, nativeOutside)) {
    error = QStringLiteral("Text-height highlight did not render at its locked "
                           "native-pixel width");
    return false;
  }

  // Repeating H switches the active tool to Normal: text scanning and its
  // I-beam are both gone, and Alt+wheel changes the freehand thickness.
  QTest::keyClick(&editor, Qt::Key_H);
  QTest::mouseMove(&editor, widgetPoint(105, 118), 10);
  application.processEvents();
  if (editor.highlighterSnapModeForTest() ||
      !editor.statusForTest().contains(QStringLiteral("Normal")) ||
      !editor.statusForTest().contains(QStringLiteral("Alt+wheel")) ||
      !editor.highlighterPreviewRectForTest().isEmpty() ||
      editor.cursor().shape() != Qt::CrossCursor) {
    error = QStringLiteral("Repeated H did not arm disclosed Normal mode");
    return false;
  }
  {
    const QPointF wheelPoint(widgetPoint(105, 118));
    QWheelEvent wheel(wheelPoint, wheelPoint, {}, {0, 120}, Qt::NoButton,
                      Qt::AltModifier, Qt::NoScrollPhase, false);
    QApplication::sendEvent(&editor, &wheel);
    application.processEvents();
  }
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                    widgetPoint(45, 118));
  QTest::mouseMove(&editor, widgetPoint(55, 145), 10);
  QTest::mouseMove(&editor, widgetPoint(65, 75), 10);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      widgetPoint(75, 135));
  application.processEvents();
  const Annotation normal =
      editor.operationLog().constLast().annotations.constFirst();
  minimumY = std::numeric_limits<qreal>::max();
  maximumY = std::numeric_limits<qreal>::lowest();
  for (const QPointF &point : normal.points) {
    minimumY = std::min(minimumY, point.y());
    maximumY = std::max(maximumY, point.y());
  }
  if (normal.kind != Annotation::Kind::Highlighter ||
      maximumY - minimumY < 40.0 || !qFuzzyCompare(normal.size, 5.0) ||
      !editor.statusForTest().contains(QStringLiteral("Normal"))) {
    error = QStringLiteral(
        "Normal highlighter detected a row or ignored Alt+wheel thickness");
    return false;
  }

  // Clicking the already-active toolbar tool follows the same repeated-tool
  // convention and returns to Snap.
  const QRectF highlighterButton = editor.highlighterToolbarRectForTest();
  if (highlighterButton.isEmpty()) {
    error = QStringLiteral("Highlighter toolbar button was unavailable");
    return false;
  }
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                    highlighterButton.center().toPoint());
  application.processEvents();
  if (!editor.highlighterSnapModeForTest() ||
      !editor.statusForTest().contains(QStringLiteral("Snap"))) {
    error = QStringLiteral("Active toolbar click did not return H to Snap");
    return false;
  }

  // Snap still preserves its freehand fallback away from detected text. The
  // manual size changed in Normal is retained for such an off-text stroke.
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                    widgetPoint(70, 180));
  QTest::mouseMove(&editor, widgetPoint(140, 211), 10);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      widgetPoint(205, 170));
  application.processEvents();
  const Annotation fallback =
      editor.operationLog().constLast().annotations.constFirst();
  minimumY = std::numeric_limits<qreal>::max();
  maximumY = std::numeric_limits<qreal>::lowest();
  for (const QPointF &point : fallback.points) {
    minimumY = std::min(minimumY, point.y());
    maximumY = std::max(maximumY, point.y());
  }
  if (fallback.kind != Annotation::Kind::Highlighter ||
      maximumY - minimumY < 20.0 || !qFuzzyCompare(fallback.size, 5.0)) {
    error = QStringLiteral("Highlighter lost its freehand no-text fallback");
    return false;
  }
  editor.close();
  return true;
}

bool runSecureRedactionChecks(QString &error) {
  error = QStringLiteral("Secure redaction rendering check failed");
  CaptureData capture;
  capture.monitor.scale = 1.0;
  capture.monitor.pixelSize = {96, 72};
  capture.source = QImage(96, 72, QImage::Format_RGB32);
  for (int y = 0; y < capture.source.height(); ++y) {
    for (int x = 0; x < capture.source.width(); ++x) {
      capture.source.setPixelColor(
          x, y, QColor((x * 3) % 256, (y * 5) % 256, ((x + y) * 7) % 256));
    }
  }
  capture.previewSize = capture.source.size();

  Annotation pixelate;
  pixelate.kind = Annotation::Kind::Redaction;
  pixelate.start = {12, 12};
  pixelate.end = {84, 60};
  pixelate.redactionStyle = RedactionStyle::Pixelate;
  pixelate.redactionSeed = 0x1234abcdU;
  const QRect redactionBounds(12, 12, 72, 48);
  const QImage first = renderCapture(capture, QRectF(0, 0, 96, 72), {pixelate},
                                     BackgroundStyle::None);
  const QImage repeated = renderCapture(capture, QRectF(0, 0, 96, 72),
                                        {pixelate}, BackgroundStyle::None);
  if (first.isNull() || first != repeated ||
      first.pixelColor(2, 2) != capture.source.pixelColor(2, 2))
    return false;

  // Every exported mosaic cell is a flat synthetic color. No fine-grained
  // source pixels survive inside a cell.
  constexpr int blockSize = 12;
  for (int top = redactionBounds.top(); top <= redactionBounds.bottom();
       top += blockSize) {
    for (int left = redactionBounds.left(); left <= redactionBounds.right();
         left += blockSize) {
      const QColor cell = first.pixelColor(left, top);
      if (cell.alpha() != 255)
        return false;
      const int bottom =
          std::min(top + blockSize - 1, redactionBounds.bottom());
      const int right = std::min(left + blockSize - 1, redactionBounds.right());
      for (int y = top; y <= bottom; ++y) {
        for (int x = left; x <= right; ++x) {
          if (first.pixelColor(x, y) != cell)
            return false;
        }
      }
    }
  }

  // Mirroring the source preserves the region's aggregate palette but changes
  // every spatial relationship. Identical redaction output proves the mosaic
  // does not retain source-block positions.
  CaptureData mirroredCapture = capture;
  for (int y = 0; y < capture.source.height(); ++y) {
    for (int x = 0; x < capture.source.width(); ++x) {
      mirroredCapture.source.setPixelColor(
          x, y, capture.source.pixelColor(capture.source.width() - x - 1, y));
    }
  }
  mirroredCapture.previewSize = mirroredCapture.source.size();
  const QImage mirrored = renderCapture(mirroredCapture, QRectF(0, 0, 96, 72),
                                        {pixelate}, BackgroundStyle::None);
  if (first.copy(redactionBounds) != mirrored.copy(redactionBounds))
    return false;

  Annotation differentSeed = pixelate;
  ++differentSeed.redactionSeed;
  const QImage reseeded = renderCapture(capture, QRectF(0, 0, 96, 72),
                                        {differentSeed}, BackgroundStyle::None);
  if (first.copy(redactionBounds) == reseeded.copy(redactionBounds))
    return false;

  Annotation solid = pixelate;
  solid.redactionStyle = RedactionStyle::Solid;
  const QImage solidOutput = renderCapture(capture, QRectF(0, 0, 96, 72),
                                           {solid}, BackgroundStyle::None);
  const QColor solidColor(QStringLiteral("#121216"));
  for (int y = redactionBounds.top(); y <= redactionBounds.bottom(); ++y) {
    for (int x = redactionBounds.left(); x <= redactionBounds.right(); ++x) {
      if (solidOutput.pixelColor(x, y) != solidColor)
        return false;
    }
  }

  Annotation line;
  line.kind = Annotation::Kind::Line;
  line.start = {12, 36};
  line.end = {83, 36};
  line.color = Qt::white;
  line.size = 4;
  const QImage annotated = renderCapture(capture, QRectF(0, 0, 96, 72),
                                         {solid, line}, BackgroundStyle::None);
  if (annotated.pixelColor(48, 36) != QColor(Qt::white))
    return false;

  Annotation clipped = solid;
  clipped.start = {-10, -10};
  clipped.end = {20, 20};
  const QImage clippedOutput = renderCapture(capture, QRectF(0, 0, 96, 72),
                                             {clipped}, BackgroundStyle::None);
  if (clippedOutput.pixelColor(0, 0) != solidColor ||
      clippedOutput.pixelColor(21, 21) != capture.source.pixelColor(21, 21))
    return false;

  CaptureData highDpi = capture;
  highDpi.monitor.scale = 2.0;
  highDpi.monitor.pixelSize = {192, 144};
  highDpi.source = capture.source.scaled(192, 144, Qt::IgnoreAspectRatio,
                                         Qt::SmoothTransformation);
  highDpi.previewSize = capture.source.size();
  Annotation highDpiSolid = solid;
  highDpiSolid.start = {10, 10};
  highDpiSolid.end = {30, 30};
  const QImage highDpiOutput = renderCapture(
      highDpi, QRectF(0, 0, 96, 72), {highDpiSolid}, BackgroundStyle::None);
  if (highDpiOutput.size() != QSize(192, 144) ||
      highDpiOutput.pixelColor(20, 20) != solidColor ||
      highDpiOutput.pixelColor(59, 59) != solidColor ||
      highDpiOutput.pixelColor(61, 61) == solidColor)
    return false;

  // Fractional crop rounding can force a one-pixel smooth resize. Redact the
  // native source first so protected colors cannot bleed just outside the
  // final mask through the resampling kernel.
  CaptureData fractional;
  fractional.monitor.scale = 1.25;
  fractional.previewSize = QSize(100, 100);
  fractional.source = QImage(125, 125, QImage::Format_RGB32);
  fractional.source.fill(Qt::white);
  for (int y = 13; y <= 38; ++y) {
    for (int x = 13; x <= 38; ++x)
      fractional.source.setPixelColor(x, y, Qt::red);
  }
  Annotation fractionalSolid;
  fractionalSolid.kind = Annotation::Kind::Redaction;
  fractionalSolid.redactionStyle = RedactionStyle::Solid;
  fractionalSolid.start = {10, 10};
  fractionalSolid.end = {30, 30};
  const QImage fractionalOutput =
      renderCapture(fractional, QRectF(1, 1, 81, 81), {fractionalSolid},
                    BackgroundStyle::None);
  const QColor outsideHorizontal = fractionalOutput.pixelColor(12, 11);
  const QColor outsideVertical = fractionalOutput.pixelColor(11, 12);
  if (fractionalOutput.size() != QSize(101, 101) ||
      outsideHorizontal.red() != outsideHorizontal.green() ||
      outsideHorizontal.green() != outsideHorizontal.blue() ||
      outsideVertical.red() != outsideVertical.green() ||
      outsideVertical.green() != outsideVertical.blue() ||
      fractionalOutput.pixelColor(12, 12) != solidColor)
    return false;

  CaptureData matchingFractional;
  matchingFractional.monitor.scale = 1.25;
  matchingFractional.previewSize = QSize(160, 160);
  matchingFractional.source = QImage(200, 200, QImage::Format_RGB32);
  matchingFractional.source.fill(Qt::white);
  for (int y = 13; y <= 26; ++y) {
    for (int x = 13; x <= 26; ++x)
      matchingFractional.source.setPixelColor(x, y, Qt::red);
  }
  Annotation matchingSolid;
  matchingSolid.kind = Annotation::Kind::Redaction;
  matchingSolid.redactionStyle = RedactionStyle::Solid;
  matchingSolid.start = {10.75, 10.75};
  matchingSolid.end = {20.75, 20.75};
  const QImage matchingOutput =
      renderCapture(matchingFractional, QRectF(0.08, 0.08, 79.68, 79.68),
                    {matchingSolid}, BackgroundStyle::None);
  if (matchingOutput.size() != QSize(100, 100) ||
      matchingOutput.pixelColor(26, 26) != solidColor)
    return false;

  CaptureData nonIntegralSourceScale;
  nonIntegralSourceScale.monitor.scale = 1.5;
  nonIntegralSourceScale.previewSize = QSize(1707, 100);
  nonIntegralSourceScale.source = QImage(2561, 150, QImage::Format_RGB32);
  nonIntegralSourceScale.source.fill(Qt::white);
  for (int y = 0; y < nonIntegralSourceScale.source.height(); ++y)
    nonIntegralSourceScale.source.setPixelColor(1500, y, Qt::red);
  Annotation sourceScaleSolid;
  sourceScaleSolid.kind = Annotation::Kind::Redaction;
  sourceScaleSolid.redactionStyle = RedactionStyle::Solid;
  sourceScaleSolid.start = {0, 0};
  sourceScaleSolid.end = {1000, 100};
  const QImage sourceScaleOutput =
      renderCapture(nonIntegralSourceScale, QRectF(0, 0, 1707, 100),
                    {sourceScaleSolid}, BackgroundStyle::None);
  if (sourceScaleOutput.pixelColor(1500, 50) != solidColor)
    return false;
  return true;
}

bool runCreationConstraintCheck(QString &error) {
  const QPointF start(10, 10);
  const QPointF square = constrainedCreationEndpoint(
      CaptureEditor::Tool::Rectangle, start, QPointF(40, 30));
  if (square != QPointF(40, 40)) {
    error = QStringLiteral(
        "Rectangle creation constraint did not preserve a 1:1 bounding box");
    return false;
  }

  for (const CaptureEditor::Tool tool :
       {CaptureEditor::Tool::Line, CaptureEditor::Tool::Arrow}) {
    const QPointF rawEnd(40, 22);
    const QPointF snapped = constrainedCreationEndpoint(tool, start, rawEnd);
    const QPointF delta = snapped - start;
    const qreal snappedAngle = std::atan2(delta.y(), delta.x());
    constexpr qreal angleStep = std::numbers::pi_v<qreal> / 4.0;
    const qreal steps = snappedAngle / angleStep;
    if (std::abs(steps - std::round(steps)) > 0.0001 ||
        std::abs(QLineF(start, snapped).length() -
                 QLineF(start, rawEnd).length()) > 0.0001) {
      error = QStringLiteral(
          "Line creation constraint did not snap to 45 degrees");
      return false;
    }
  }

  const QPointF unchanged = constrainedCreationEndpoint(
      CaptureEditor::Tool::Freehand, start, QPointF(33, 52));
  if (unchanged != QPointF(33, 52)) {
    error = QStringLiteral("Creation constraint changed an unrelated tool");
    return false;
  }


  // Alt mirrors the end point through the press point so the shape is
  // centered there; composed with Shift it yields a centered square/circle.
  for (const CaptureEditor::Tool tool :
       {CaptureEditor::Tool::Rectangle, CaptureEditor::Tool::Ellipse,
        CaptureEditor::Tool::Spotlight}) {
    if (centeredCreationStart(tool, start, QPointF(40, 30)) !=
        QPointF(-20, -10)) {
      error = QStringLiteral("Centered creation did not mirror the start");
      return false;
    }
    if (centeredCreationStart(tool, start, square) != QPointF(-20, -20)) {
      error = QStringLiteral(
          "Centered creation did not compose with the 1:1 constraint");
      return false;
    }
  }
  for (const CaptureEditor::Tool tool :
       {CaptureEditor::Tool::Arrow, CaptureEditor::Tool::Line,
        CaptureEditor::Tool::Redact, CaptureEditor::Tool::Freehand}) {
    if (centeredCreationStart(tool, start, QPointF(40, 30)) != start) {
      error = QStringLiteral("Centered creation changed an unrelated tool");
      return false;
    }
  }
  return true;
}

/** Pointer-only chrome damages narrow strips/local badges, never a full 6K
 *  overlay. QWidget's backing store preserves every pixel outside this region. */
bool runPointerDamageRegionCheck(QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 6016, 3384};
  capture.monitor.pixelSize = {6016, 3384};
  capture.monitor.scale = 1.0;
  capture.previewSize = capture.monitor.pixelSize;
  capture.source = QImage(32, 18, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.windows = {
      {QRect(1000, 700, 800, 600), QStringLiteral("w1"),
       QStringLiteral("one"), QStringLiteral("test-app")},
      {QRect(3000, 1600, 900, 700), QStringLiteral("w2"),
       QStringLiteral("two"), QStringLiteral("test-app")}};

  CaptureEditor editor(capture);
  editor.resize(capture.previewSize);
  const QRegion motion =
      editor.pointerMotionRegionForTest(QPointF(1000, 900)) |
      editor.pointerMotionRegionForTest(QPointF(5000, 2600));
  qint64 damagedPixels = 0;
  for (const QRect &rect : motion)
    damagedPixels += static_cast<qint64>(rect.width()) * rect.height();
  const qint64 screenPixels =
      static_cast<qint64>(capture.previewSize.width()) *
      capture.previewSize.height();
  if (motion.isEmpty() || damagedPixels >= screenPixels / 20) {
    error = QStringLiteral(
        "Pointer chrome damaged %1 of %2 6K pixels instead of narrow regions")
                .arg(damagedPixels)
                .arg(screenPixels);
    return false;
  }

  CaptureEditor smart(capture, CaptureEditor::CaptureMode::Smart);
  smart.resize(capture.previewSize);
  const QRegion betweenWindows = smart.windowHoverDamageForTest(0, 1);
  if (!betweenWindows.contains(QPoint(998, 1000)) ||
      !betweenWindows.contains(QPoint(2998, 1900)) ||
      betweenWindows == QRegion(smart.rect())) {
    error = QStringLiteral(
        "Smart window damage did not cover both antialiased outlines locally");
    return false;
  }
  if (smart.windowHoverDamageForTest(0, -1) != QRegion(smart.rect())) {
    error = QStringLiteral(
        "Smart window/fullscreen transition did not repaint the monitor");
    return false;
  }
  return true;
}

/** Pointer damage must cover every pixel a carried layer changes. grab()
 *  repaints the whole widget, so it cannot see a pixel a partial repaint
 *  missed; this compares it against what the backing store really holds. */
bool runPointerDamageRepaintSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 1000, 700};
  capture.monitor.pixelSize = {1000, 700};
  capture.monitor.scale = 1.0;
  capture.source = QImage(600, 400, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#d8dde6")));
  capture.previewSize = capture.source.size();

  const auto layer = [](Annotation::Kind kind, QPointF start, QPointF end,
                        quint64 id) {
    Annotation annotation;
    annotation.kind = kind;
    annotation.start = start;
    annotation.end = end;
    annotation.color = QColor(QStringLiteral("#ff375f"));
    annotation.size = 4.0;
    annotation.id = id;
    return annotation;
  };
  Annotation wave =
      layer(Annotation::Kind::Highlighter, {120, 200}, {340, 200}, 1);
  for (int index = 0; index <= 22; ++index) {
    const qreal along = index / 22.0;
    wave.points.push_back(QPointF(120 + 220 * along,
                                  200 + 30 * std::sin(along * 6.283)));
  }
  wave.rawPoints = wave.points;
  const Annotation arrow =
      layer(Annotation::Kind::Arrow, {360, 150}, {520, 230}, 2);

  struct Case {
    QString name;
    BackgroundStyle background;
    CanvasBoundaryMode boundary;
    QVector<Annotation> annotations;
    QPointF grab;
    QPointF travel;
    Qt::Key tool = Qt::Key_V; // Select carries a layer; a tool draws one
  };
  const QVector<Case> cases{
      // An ellipse leaves its bounding rectangle everywhere but four points.
      {QStringLiteral("hollow ellipse"), BackgroundStyle::None,
       CanvasBoundaryMode::Framed,
       {layer(Annotation::Kind::Ellipse, {120, 100}, {330, 260}, 1)},
       {120, 180},
       {150, 90}},
      // A stroke's dashed bounds and handles sit well away from its ink.
      {QStringLiteral("selected stroke"), BackgroundStyle::None,
       CanvasBoundaryMode::Framed, {wave}, {120, 200}, {150, 90}},
      // Overflow lays its backdrop out against the canvas being previewed.
      {QStringLiteral("overflow backdrop"), BackgroundStyle::Aurora,
       CanvasBoundaryMode::Overflow, {arrow}, {440, 190}, {260, 20}},
      // A spotlight dims the canvas its layers would settle to.
      {QStringLiteral("spotlight"), BackgroundStyle::None,
       CanvasBoundaryMode::Framed,
       {layer(Annotation::Kind::Spotlight, {80, 220}, {260, 360}, 1), arrow},
       {440, 190},
       {260, 20}},
      // A canvas that has already grown gives its mat back as the layer
      // that grew it is carried home.
      {QStringLiteral("framed shrink"), BackgroundStyle::None,
       CanvasBoundaryMode::Framed,
       {layer(Annotation::Kind::Arrow, {560, 150}, {700, 230}, 1)},
       {630, 190},
       {-260, 20}},
      // The first pixel of a lens being dragged out dims the whole canvas,
      // and it arrives on a pointer move rather than on the press.
      {QStringLiteral("spotlight drawn"), BackgroundStyle::None,
       CanvasBoundaryMode::Framed, {}, {150, 120}, {240, 160}, Qt::Key_S},
  };

  // -1 when this platform's backing store cannot be read back.
  const auto stalePixels = [](QWidget &widget) -> qint64 {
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
        // Resampling may differ by a level or two between a span that starts
        // at the image edge and one that starts at a damage rectangle.
        constexpr int slop = 16;
        if (std::abs(qRed(was[x]) - qRed(want[x])) > slop ||
            std::abs(qGreen(was[x]) - qGreen(want[x])) > slop ||
            std::abs(qBlue(was[x]) - qBlue(want[x])) > slop ||
            std::abs(qAlpha(was[x]) - qAlpha(want[x])) > slop)
          ++stale;
      }
    }
    return stale;
  };

  for (const Case &test : cases) {
    Operation background;
    background.type = Operation::Type::Background;
    background.background = test.background;
    Operation boundary;
    boundary.type = Operation::Type::CanvasBoundary;
    boundary.canvasBoundary = test.boundary;
    Operation annotate;
    annotate.type = Operation::Type::Annotate;
    annotate.annotations = test.annotations;
    OperationLog log;
    log.ops = {background, boundary, annotate};
    log.index = 3;
    log.nextId = test.annotations.size() + 1;
    log.previewSize = capture.previewSize;

    CaptureEditor editor(capture, CaptureEditor::CaptureMode::File,
                         QuickOutputMode::None, log);
    editor.resize(1000, 700);
    editor.show();
    if (!QTest::qWaitForWindowExposed(&editor)) {
      error = QStringLiteral("Damage smoke window was never exposed");
      return false;
    }
    QTest::keyClick(&editor, test.tool);
    QTest::qWait(40);
    const qint64 atRest = stalePixels(editor);
    if (atRest < 0) {
      editor.close();
      return true; // nothing to read back here; the offscreen run covers it
    }
    if (atRest != 0) {
      error = QStringLiteral("%1: %2 backing-store pixels were stale at rest")
                  .arg(test.name)
                  .arg(atRest);
      return false;
    }

    const QPointF from = editor.annotationPointToWidgetForTest(test.grab);
    QTest::mouseMove(&editor, from.toPoint());
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, from.toPoint());
    // Let the press's own full repaint land first, as a real pointer would:
    // the moves after it are the ones that repaint only their damage.
    QTest::qWait(40);
    constexpr int steps = 8;
    for (int step = 1; step <= steps; ++step) {
      QTest::mouseMove(&editor,
                       (from + test.travel * (step / qreal(steps))).toPoint());
      QTest::qWait(30); // one coalesced pointer repaint
      application.processEvents();
      // Checked while the layer is still carried: release repaints everything.
      // A repaint that is merely late on a busy machine lands within a pause;
      // a pixel the damage missed stays missed.
      qint64 stale = stalePixels(editor);
      if (stale != 0) {
        QTest::qWait(80);
        stale = stalePixels(editor);
      }
      if (stale != 0) {
        error = QStringLiteral("%1: carrying the layer left %2 pixels a full "
                               "repaint would have changed (step %3)")
                    .arg(test.name)
                    .arg(stale)
                    .arg(step);
        return false;
      }
    }
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        (from + test.travel).toPoint());
    editor.close();
  }
  return true;
}

/** Framed growth shows its window-gray mat while the layer is still being
 *  carried, not only once it is released. */
bool runFramedLiveGrowthSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 1000, 700};
  capture.monitor.pixelSize = {1000, 700};
  capture.monitor.scale = 1.0;
  capture.source = QImage(600, 400, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#d8dde6")));
  capture.previewSize = capture.source.size();

  Annotation arrow;
  arrow.kind = Annotation::Kind::Arrow;
  arrow.start = {360, 250};
  arrow.end = {520, 330};
  arrow.color = QColor(QStringLiteral("#ff375f"));
  arrow.id = 1;
  Operation annotate;
  annotate.type = Operation::Type::Annotate;
  annotate.annotations = {arrow};
  OperationLog log;
  log.ops = {annotate};
  log.index = 1;
  log.nextId = 2;
  log.previewSize = capture.previewSize;

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::File,
                       QuickOutputMode::None, log);
  editor.resize(1000, 700);
  editor.show();
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_V);

  // Just past the image's right edge and well above the arrow: surround at
  // rest, mat once the arrow's canvas frames the image.
  const QRectF frame = editor.sourceFrameWidgetRectForTest();
  const QPoint probe(qRound(frame.right()) + 30, qRound(frame.top()) + 20);
  const auto matAt = [&editor](const QPoint &point) {
    const QColor color = editor.grab().toImage().pixelColor(point);
    return color.alpha() == 255 && colorNear(color, QColor(0x24, 0x24, 0x24));
  };
  if (matAt(probe)) {
    error = QStringLiteral("Framed canvas showed a mat before anything grew it");
    return false;
  }
  const QPoint from = editor.annotationPointToWidgetForTest({440, 290}).toPoint();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, from);
  QTest::mouseMove(&editor, from + QPoint(60, 0));
  if (matAt(probe)) {
    error = QStringLiteral("Framed canvas grew for a layer still inside it");
    return false;
  }
  QTest::mouseMove(&editor, from + QPoint(200, 0));
  if (!matAt(probe)) {
    error = QStringLiteral(
        "Framed canvas did not grow its mat while the layer was carried");
    return false;
  }
  // The dashed image boundary goes with that canvas rather than staying
  // behind inside the mat: somewhere along the live right edge there is a
  // dash, which is neither mat nor the dimmed surround beyond it.
  {
    const QImage carried = editor.grab().toImage();
    const int edge = qRound(frame.left() + editor.liveCanvasForTest().right() *
                                               editor.editScaleForTest());
    bool outlined = false;
    for (int y = qRound(frame.top()); y < qRound(frame.top()) + 60; ++y) {
      for (int x = edge - 1; x <= edge + 2; ++x) {
        // A one-pixel dash at part opacity straddles two pixels, so it is
        // told from the mat and the black surround by having any colour.
        const QColor color = carried.pixelColor(x, y);
        outlined = outlined ||
                   std::max({color.red(), color.green(), color.blue()}) > 60;
      }
    }
    if (!outlined) {
      error = QStringLiteral(
          "Image boundary did not follow the canvas a carried layer previews");
      return false;
    }
  }
  // Carried back inside, the preview goes with it.
  QTest::mouseMove(&editor, from + QPoint(60, 0));
  if (matAt(probe)) {
    error = QStringLiteral("Framed preview mat outlived the layer leaving it");
    return false;
  }
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      from + QPoint(60, 0));

  // The same holds once the canvas has settled grown: carrying the layer that
  // grew it back inside gives the mat up at once, not only on release. Each
  // release re-fits the view, so geometry is read again after it.
  const auto arrowGrip = [&editor] {
    const Annotation &carried = editor.currentAnnotationsForTest().constFirst();
    return editor
        .annotationPointToWidgetForTest((carried.start + carried.end) / 2.0)
        .toPoint();
  };
  const auto matProbe = [&editor] {
    const QRectF settled = editor.sourceFrameWidgetRectForTest();
    return QPoint(qRound(settled.right()) + 30, qRound(settled.top()) + 20);
  };
  QPoint grip = arrowGrip();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, grip);
  QTest::mouseMove(&editor, grip + QPoint(200, 0));
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      grip + QPoint(200, 0));
  application.processEvents();
  if (!editor.currentCanvasForTest().contains(
          QRectF(QPointF(), QSizeF(capture.previewSize)).adjusted(-1, -1, 1, 1)) ||
      !matAt(matProbe())) {
    error = QStringLiteral("Released outside, the Framed canvas did not settle "
                           "grown with its mat");
    return false;
  }
  grip = arrowGrip();
  const QPoint probeGrown = matProbe();
  // Hard against the image, where a mat's card shadow and Framed's narrow
  // backing at rest would both show: with the layer home, neither belongs.
  const QRectF grownFrame = editor.sourceFrameWidgetRectForTest();
  const QPoint besideImage(qRound(grownFrame.right()) + 12,
                           qRound(grownFrame.top()) + 20);
  const QPoint belowImage(qRound(grownFrame.center().x()),
                          qRound(grownFrame.bottom()) + 20);
  const auto bareSurroundAt = [&editor](const QPoint &point) {
    const QColor color = editor.grab().toImage().pixelColor(point);
    return color.red() < 8 && color.green() < 8 && color.blue() < 8 &&
           std::abs(color.alpha() - 160) <= 4;
  };
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, grip);
  QTest::mouseMove(&editor, grip - QPoint(120, 0));
  QTest::mouseMove(&editor, grip - QPoint(260, 0));
  if (matAt(probeGrown)) {
    error = QStringLiteral("Framed mat stayed behind a layer carried back "
                           "inside until release");
    return false;
  }
  if (!bareSurroundAt(besideImage) || !bareSurroundAt(belowImage)) {
    error = QStringLiteral("A layer carried all the way home left the grown "
                           "canvas's backing or card shadow around the image");
    return false;
  }
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      grip - QPoint(260, 0));
  application.processEvents();
  if (matAt(matProbe())) {
    error = QStringLiteral("Framed canvas kept its mat after the layer settled "
                           "back inside");
    return false;
  }
  editor.close();
  return true;
}

/** A label typed outside the image grows the canvas from the moment its
 *  caret lands there and keeps pace with the text, instead of waiting for
 *  the commit (and flashing away when the placing click ends). */
bool runTextDraftGrowsCanvasSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 1400, 700};
  capture.monitor.pixelSize = {1400, 700};
  capture.monitor.scale = 1.0;
  capture.source = QImage(600, 400, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#d8dde6")));
  capture.previewSize = capture.source.size();

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::File);
  editor.resize(1400, 700);
  editor.show();
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_T);

  const QRectF source(QPointF(), QSizeF(capture.previewSize));
  const QRectF frame = editor.sourceFrameWidgetRectForTest();
  const QPoint caret(qRound(frame.right()) + 40, qRound(frame.center().y()));
  const auto matAt = [&editor](const QPointF &point) {
    const QColor color = editor.grab().toImage().pixelColor(point.toPoint());
    return color.alpha() == 255 && colorNear(color, QColor(0x24, 0x24, 0x24));
  };
  // Widget position just inside the live canvas's right edge, level with
  // the top of the image so no pill or glyph is in the way.
  const auto insideRightEdge = [&editor, &frame] {
    return QPointF(frame.left() + (editor.liveCanvasForTest().right() - 5.0) *
                                      editor.editScaleForTest(),
                   frame.top() + 20.0);
  };
  if (editor.liveCanvasForTest() != source) {
    error = QStringLiteral("Canvas was grown before any text was placed");
    return false;
  }

  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, caret);
  application.processEvents();
  auto *draft = editor.findChild<QPlainTextEdit *>();
  if (!draft || !draft->isVisible()) {
    error = QStringLiteral("Text tool did not open an editor outside the image");
    return false;
  }
  const QRectF placed = editor.liveCanvasForTest();
  if (placed.right() < source.right() + 64.0 || !matAt(insideRightEdge())) {
    error = QStringLiteral("Placing the text caret outside the image did not "
                           "grow the canvas at once");
    return false;
  }

  QTest::keyClicks(draft, QStringLiteral("well past the frame"));
  application.processEvents();
  const QRectF typed = editor.liveCanvasForTest();
  if (typed.right() < placed.right() + 50.0 || !matAt(insideRightEdge())) {
    error = QStringLiteral("Canvas did not keep growing with the text being "
                           "typed (%1 then %2)")
                .arg(placed.right())
                .arg(typed.right());
    return false;
  }
  for (int index = 0; index < 19; ++index)
    QTest::keyClick(draft, Qt::Key_Backspace);
  application.processEvents();
  if (editor.liveCanvasForTest() != placed) {
    error = QStringLiteral("Canvas did not shrink back with the deleted text");
    return false;
  }

  // An empty caret clicked back inside the image takes its growth with it,
  // and brings it back when it is placed outside again.
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                    frame.center().toPoint());
  application.processEvents();
  if (!draft->isVisible() || editor.liveCanvasForTest() != source ||
      matAt(QPointF(frame.right() + 30, frame.top() + 20))) {
    error = QStringLiteral("A caret moved back inside the image left its "
                           "canvas growth behind");
    return false;
  }
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, caret);
  application.processEvents();
  if (!draft->isVisible() || editor.liveCanvasForTest() != placed) {
    error = QStringLiteral("Placing the caret outside again did not grow the "
                           "canvas as before");
    return false;
  }

  // Committed, the canvas settles exactly where the draft had already put
  // it, with Framed's margin of mat beyond the label rather than flush.
  QTest::keyClicks(draft, QStringLiteral("well past the frame"));
  application.processEvents();
  const QRectF beforeCommit = editor.liveCanvasForTest();
  QTest::keyClick(draft, Qt::Key_Return);
  application.processEvents();
  if (editor.currentAnnotationsForTest().size() != 1 ||
      editor.currentCanvasForTest() != beforeCommit) {
    const QRectF settled = editor.currentCanvasForTest();
    error = QStringLiteral("Committing the text moved the canvas the draft had "
                           "been showing: %1 wide while typing, %2 settled")
                .arg(beforeCommit.width())
                .arg(settled.width());
    return false;
  }
  const qreal labelRight =
      annotationTextBounds(editor.currentAnnotationsForTest().constFirst())
          .right();
  if (beforeCommit.right() < labelRight + 15.0 ||
      beforeCommit.right() > labelRight + 18.0) {
    error = QStringLiteral("Typed text was not given its 15 px margin of mat");
    return false;
  }
  editor.close();
  return true;
}

/** A spotlight dims newly exposed mat while text is still a draft, including
 *  text placed beyond a canvas that the spotlight has already expanded. */
bool runSpotlightTextDraftCanvasSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 1600, 1000};
  capture.monitor.pixelSize = {1600, 1000};
  capture.monitor.scale = 1.0;
  capture.source = QImage(600, 400, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#d8dde6")));
  capture.previewSize = capture.source.size();

  for (const auto boundaryMode : {CanvasBoundaryMode::Framed,
                                  CanvasBoundaryMode::Overflow}) {
    for (const bool alreadyGrown : {false, true}) {
      for (const auto edge : {Qt::LeftEdge, Qt::TopEdge, Qt::RightEdge,
                             Qt::BottomEdge}) {
        Annotation spotlight;
        spotlight.id = 1;
        spotlight.kind = Annotation::Kind::Spotlight;
        spotlight.start = {120, 120};
        spotlight.end = {alreadyGrown ? 680.0 : 320.0, 260};
        spotlight.magnification = 2.0;
        Operation background;
        background.type = Operation::Type::Background;
        background.background = boundaryMode == CanvasBoundaryMode::Framed
                                    ? BackgroundStyle::None
                                    : BackgroundStyle::Slate;
        background.imageShadow = false;
        Operation boundary;
        boundary.type = Operation::Type::CanvasBoundary;
        boundary.canvasBoundary = boundaryMode;
        Operation annotate;
        annotate.type = Operation::Type::Annotate;
        annotate.annotations = {spotlight};
        OperationLog log;
        log.ops = {background, boundary, annotate};
        log.index = 3;
        log.nextId = 2;
        log.previewSize = capture.previewSize;
        CaptureEditor editor(capture, CaptureEditor::CaptureMode::File,
                             QuickOutputMode::None, log);
        editor.setSuppressSnapshots(true);
        editor.resize(1600, 1000);
        editor.show();
        application.processEvents();
        const QRectF settled = editor.currentCanvasForTest();
        QPointF caret(220, 180);
        if (edge == Qt::LeftEdge)
          caret.setX(settled.left() - 80);
        else if (edge == Qt::TopEdge)
          caret.setY(settled.top() - 80);
        else if (edge == Qt::RightEdge)
          caret.setX(settled.right() + 40);
        else
          caret.setY(settled.bottom() + 40);
        QTest::keyClick(&editor, Qt::Key_T);
        QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                         editor.annotationPointToWidgetForTest(caret).toPoint());
        auto *draft = editor.findChild<QPlainTextEdit *>();
        if (!draft || !draft->isVisible()) {
          error = QStringLiteral("Spotlight text draft did not open");
          return false;
        }

        // Sample the new strip clear of the pill, glyphs, lens and outline.
        // The flat mat must be dimmed exactly as it is after commit/export.
        const auto dimmedMat = [&](const QString &stage) {
          application.processEvents();
          const QRectF canvas = editor.liveCanvasForTest();
          QPointF probe(576, 24);
          if (edge == Qt::LeftEdge)
            probe.setX((settled.left() + canvas.left()) / 2.0);
          else if (edge == Qt::TopEdge)
            probe.setY((settled.top() + canvas.top()) / 2.0);
          else if (edge == Qt::RightEdge)
            probe.setX((settled.right() + canvas.right()) / 2.0);
          else
            probe.setY((settled.bottom() + canvas.bottom()) / 2.0);
          if (settled.contains(probe) || !canvas.contains(probe)) {
            error = QStringLiteral("Text draft did not expand the tested edge");
            return false;
          }
          const QImage preview = editor.grab().toImage();
          const QPoint pixel =
              (editor.annotationPointToWidgetForTest(probe) *
               preview.devicePixelRatio()).toPoint();
          const QColor color = preview.pixelColor(pixel);
          if (color.alpha() != 255 || !colorNear(color, QColor(14, 14, 14), 2)) {
            error = QStringLiteral("Spotlight did not dim the text draft's mat "
                                   "while %1 (%2, grown %3, edge %4): %5")
                        .arg(stage)
                        .arg(static_cast<int>(boundaryMode))
                        .arg(alreadyGrown)
                        .arg(static_cast<int>(edge))
                        .arg(color.name(QColor::HexArgb));
            return false;
          }
          return true;
        };
        if (!dimmedMat(QStringLiteral("placing the caret")))
          return false;
        QTest::keyClicks(draft, QStringLiteral("outside note"));
        if (!dimmedMat(QStringLiteral("typing")))
          return false;
        QTest::keyClick(draft, Qt::Key_A, Qt::ControlModifier);
        QTest::keyClicks(draft, QStringLiteral("note"));
        if (!dimmedMat(QStringLiteral("shortening the text")))
          return false;
        const QRectF live = editor.liveCanvasForTest();
        if (editor.currentAnnotationsForTest().size() != 1 ||
            editor.currentCanvasForTest() != settled) {
          error = QStringLiteral("Text draft changed the committed document");
          return false;
        }
        QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                         editor.annotationPointToWidgetForTest({40, 40}).toPoint());
        if (draft->isVisible() ||
            editor.currentAnnotationsForTest().size() != 2 ||
            editor.currentCanvasForTest() != live ||
            !dimmedMat(QStringLiteral("committed"))) {
          if (error.isEmpty())
            error = QStringLiteral("Committing spotlight text changed its canvas");
          return false;
        }
        QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
        if (editor.currentCanvasForTest() != settled ||
            editor.currentAnnotationsForTest().size() != 1) {
          error = QStringLiteral("Undo did not restore the spotlight canvas");
          return false;
        }
        editor.close();
      }
    }
  }
  return true;
}

/** The inline editor is always sized to its text, so it has nothing to
 *  scroll to: a long wrapped draft must never end up shifted sideways with
 *  the start of every line cut off, whatever is typed or deleted. */
bool runTextDraftNeverScrollsSmoke(QApplication &application, QString &error) {
  // Larger than the window, so the editor shows it scaled: display-font line
  // widths then round differently from the logical wrap, and the end of a
  // full line can sit a pixel past the editor's right edge. Qt answers that
  // by centring the caret, which shifts the whole draft by half its width.
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 1400, 700};
  capture.monitor.pixelSize = {1400, 700};
  capture.monitor.scale = 1.0;
  capture.source = QImage(1500, 900, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#d8dde6")));
  capture.previewSize = capture.source.size();

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::File);
  editor.resize(1400, 700);
  editor.show();
  application.processEvents();
  if (qFuzzyCompare(editor.editScaleForTest(), 1.0)) {
    error = QStringLiteral("Draft scroll check needs a scaled editor");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_T);
  const QRectF frame = editor.sourceFrameWidgetRectForTest();
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                    QPoint(qRound(frame.left()) + 40, qRound(frame.top()) + 40));
  application.processEvents();
  auto *draft = editor.findChild<QPlainTextEdit *>();
  if (!draft || !draft->isVisible()) {
    error = QStringLiteral("Text tool did not open its editor");
    return false;
  }
  const auto shifted = [draft](const QString &when, QString &problem) {
    if (draft->horizontalScrollBar()->value() == 0 &&
        draft->verticalScrollBar()->value() == 0)
      return false;
    problem = QStringLiteral("Inline text editor scrolled to %1,%2 %3")
                  .arg(draft->horizontalScrollBar()->value())
                  .arg(draft->verticalScrollBar()->value())
                  .arg(when);
    return true;
  };
  // Every prefix of a long paragraph, grown and then taken back again one
  // character at a time, so the caret visits the end of every wrapped line.
  // Words of every length from one to nine letters, so that some line ends
  // up full to the last pixel with its trailing space hanging past the wrap.
  QString paragraph;
  for (int word = 0; word < 110; ++word)
    paragraph += QString(1 + (word * 7) % 9, QLatin1Char('a' + word % 26)) +
                 QLatin1Char(' ');
  int typed = 0;
  for (const QChar character : std::as_const(paragraph)) {
    QTest::keyClick(draft, character.toLatin1());
    ++typed;
    if (shifted(QStringLiteral("while typing (%1 characters)").arg(typed),
                error))
      return false;
  }
  if (draft->document()->firstBlock().layout()->lineCount() < 3) {
    error = QStringLiteral("Long draft did not wrap, so nothing was tested");
    return false;
  }
  // Qt takes the draft to be as wide as its longest paragraph unwrapped, so
  // the hidden horizontal bar has somewhere to go. Centring the caret does
  // that, and so does a sideways swipe on a touchpad over the box.
  if (draft->horizontalScrollBar()->maximum() <= 0) {
    error = QStringLiteral("Draft had no sideways range, so nothing was tested");
    return false;
  }
  const QPointF over = draft->viewport()->rect().center();
  QWheelEvent swipe(over, draft->viewport()->mapToGlobal(over), QPoint(-180, 0),
                    QPoint(-360, 0), Qt::NoButton, Qt::NoModifier,
                    Qt::ScrollUpdate, false);
  QApplication::sendEvent(draft->viewport(), &swipe);
  if (shifted(QStringLiteral("after a sideways swipe"), error))
    return false;
  draft->horizontalScrollBar()->setValue(
      draft->horizontalScrollBar()->maximum() / 2); // as centring the caret does
  if (shifted(QStringLiteral("after Qt centred the caret"), error))
    return false;
  for (int index = 0; index < typed - 10; ++index) {
    QTest::keyClick(draft, Qt::Key_Backspace);
    if (shifted(QStringLiteral("after Backspace %1").arg(index + 1), error))
      return false;
  }
  QTest::qWait(30); // deferred scrollbar resets have had their turn
  if (shifted(QStringLiteral("once settled"), error))
    return false;
  editor.close();
  return true;
}

bool runScrollScaleChecks(QString &error) {
  const QTemporaryDir directory;
  if (!directory.isValid())
    return false;
  const QSize logicalSize(300, 500);
  for (const qreal scale : {1.0, 1.25, 1.5, 2.0}) {
    CaptureData capture;
    capture.monitor.geometry = {0, 0, 800, 600};
    capture.monitor.pixelSize = (QSizeF(800, 600) * scale).toSize();
    capture.monitor.scale = scale;
    capture.previewSize = {800, 600};
    capture.source = QImage(capture.monitor.pixelSize, QImage::Format_ARGB32_Premultiplied);
    capture.source.fill(Qt::white);
    // Stitch offsets can leave a native row that is not a whole logical
    // pixel. Reopening and saving must retain that row without resampling.
    for (const QSize extra : {QSize(0, 0), QSize(0, 1), QSize(1, 1)}) {
      QImage stitched((QSizeF(logicalSize) * scale).toSize() + extra,
                      QImage::Format_ARGB32_Premultiplied);
      stitched.fill(Qt::white);
      for (int x = 0; x < stitched.width(); ++x)
        stitched.setPixelColor(x, stitched.height() - 1, Qt::red);
      const QSize expectedLogical = logicalSize + extra;
      CaptureEditor editor(capture, CaptureEditor::CaptureMode::Scroll);
      editor.setSuppressSnapshots(true);
      editor.resize(1200, 1200);
      editor.adoptStitchedForTest(stitched);
      if (editor.captureData().previewSize != expectedLogical ||
          editor.captureData().source != stitched || editor.renderCurrentOutput() != stitched) {
        error = QStringLiteral("Stitched capture lost its logical size or native pixels at scale %1")
                    .arg(scale);
        return false;
      }

      OperationLog log;
      log.previewSize = expectedLogical;
      CaptureData reopened;
      describeFileCapture(reopened, stitched, log);
      CaptureEditor fromPin(reopened, CaptureEditor::CaptureMode::File);
      fromPin.setSuppressSnapshots(true);
      fromPin.resize(1200, 1200);
      // An external browser passes only the exported PNG, with no private
      // operation log. Reopening must retain its size and every native row.
      const QString exported = directory.filePath(QStringLiteral("renamed.png"));
      if (!savePngFile(editor.renderCurrentOutput(), exported, error))
        return false;
      CaptureData fromPng;
      describeFileCapture(fromPng, QImage(exported), {});
      CaptureEditor fromFile(fromPng, CaptureEditor::CaptureMode::File);
      fromFile.setSuppressSnapshots(true);
      fromFile.resize(1200, 1200);
      for (const bool windowed : {false, true}) {
        editor.setWindowedPresentation(windowed);
        fromPin.setWindowedPresentation(windowed);
        fromFile.setWindowedPresentation(windowed);
        if (editor.sourceFrameWidgetRectForTest().size() != QSizeF(expectedLogical) ||
            fromPin.sourceFrameWidgetRectForTest() != editor.sourceFrameWidgetRectForTest() ||
            fromPin.renderCurrentOutput() != stitched ||
            fromPng.previewSize != expectedLogical ||
            fromFile.sourceFrameWidgetRectForTest() != editor.sourceFrameWidgetRectForTest() ||
            fromFile.renderCurrentOutput() != stitched) {
          error = QStringLiteral("A reopened scrolling pin changed size or pixels at scale %1")
                      .arg(scale);
          return false;
        }
      }
      OperationLog overrideLog;
      overrideLog.previewSize = stitched.size();
      describeFileCapture(fromPng, QImage(exported), overrideLog);
      if (fromPng.previewSize != stitched.size()) {
        error = QStringLiteral("PNG metadata overrode the editable document's coordinates");
        return false;
      }
    }
  }
  return true;
}

bool runPostCaptureChecks(QString &error, bool autosave) {
  if (!runScrollScaleChecks(error))
    return false;
  QTemporaryDir directory;
  if (!directory.isValid())
    return false;
  const QString clipboard = directory.filePath(QStringLiteral("clipboard.png"));
  const auto executable = [&](const QString &name, const QByteArray &script) {
    QFile file(directory.filePath(name));
    if (!file.open(QIODevice::WriteOnly) || file.write(script) != script.size())
      return false;
    file.close();
    return file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                QFileDevice::ExeOwner);
  };
  if (!executable(QStringLiteral("wl-copy"), QByteArrayLiteral(
          "#!/bin/sh\n"
          "if [ -n \"$OMASNAP_TEST_COPY_FAIL\" ]; then echo unavailable >&2; exit 1; fi\n"
          "cat > \"$OMASNAP_TEST_PIN_CLIPBOARD\"\n")) ||
      !executable(QStringLiteral("wl-paste"), QByteArrayLiteral(
          "#!/bin/sh\ncat \"$OMASNAP_TEST_PIN_CLIPBOARD\"\n")))
    return false;
  const QByteArray oldPath = qgetenv("PATH");
  const QByteArray oldClipboard = qgetenv("OMASNAP_TEST_PIN_CLIPBOARD");
  const QByteArray oldFailure = qgetenv("OMASNAP_TEST_COPY_FAIL");
  const auto restore = qScopeGuard([&] {
    qputenv("PATH", oldPath);
    oldClipboard.isNull() ? qunsetenv("OMASNAP_TEST_PIN_CLIPBOARD")
                          : qputenv("OMASNAP_TEST_PIN_CLIPBOARD", oldClipboard);
    oldFailure.isNull() ? qunsetenv("OMASNAP_TEST_COPY_FAIL")
                        : qputenv("OMASNAP_TEST_COPY_FAIL", oldFailure);
  });
  qputenv("PATH", directory.path().toUtf8() + ':' + oldPath);
  qputenv("OMASNAP_TEST_PIN_CLIPBOARD", clipboard.toUtf8());
  qunsetenv("OMASNAP_TEST_COPY_FAIL");

  CaptureData capture;
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {1600, 1200};
  capture.monitor.scale = 2;
  capture.source = QImage(1600, 1200, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#345678")));
  capture.previewSize = {800, 600};
  capture.windows = {{QRect(100, 100, 300, 200), QStringLiteral("window"),
                       QStringLiteral("fixture"), QStringLiteral("test")}};

  const QByteArray oldConfigHome = qgetenv("XDG_CONFIG_HOME");
  const QByteArray oldSaveDir = qgetenv("OMASNAP_SCREENSHOT_DIR");
  const auto restoreAutosave = qScopeGuard([&] {
    oldConfigHome.isNull() ? qunsetenv("XDG_CONFIG_HOME") : qputenv("XDG_CONFIG_HOME", oldConfigHome);
    oldSaveDir.isNull() ? qunsetenv("OMASNAP_SCREENSHOT_DIR") : qputenv("OMASNAP_SCREENSHOT_DIR", oldSaveDir);
  });
  qputenv("OMASNAP_SCREENSHOT_DIR", directory.filePath(QStringLiteral("saved")).toUtf8());
  using Mode = CaptureEditor::CaptureMode;
  qputenv("XDG_CONFIG_HOME", directory.path().toUtf8());
  // The enabled case has no config: verify the actual built-in default.
  if (!autosave) {
    QDir().mkpath(QFileInfo(defaultConfigPath()).absolutePath());
    QFile config(defaultConfigPath());
    if (!config.open(QIODevice::WriteOnly) ||
        config.write("[output]\nautosave = false\n") < 0)
      return false;
  }
  for (const Mode mode : {Mode::Region, Mode::Smart, Mode::Window,
                          Mode::Fullscreen, Mode::Scroll}) {
    CaptureEditor editor(capture, mode, QuickOutputMode::CopyAndPreview);
    // Hold publication independently of machine/PNG speed. Preview completion
    // must not wait on history, while an immediate Edit must wait for its source.
    QLockFile slowHistory(QDir(recentSnapsDirectory()).filePath(QStringLiteral(".record.lock")));
    if (mode == Mode::Region && !slowHistory.tryLock(0))
      return false;
    const auto releaseHistory = qScopeGuard([&] { slowHistory.unlock(); });
    QString pin;
    bool launchedOnWorker = false;
    editor.setProcessLauncherForTest([&](const QString &, const QStringList &args) {
      launchedOnWorker = QThread::currentThread() != qApp->thread();
      if (args.size() != 2 || args.first() != QStringLiteral("--preview"))
        return false;
      pin = args.last();
      return true;
    });
    editor.resize(800, 600);
    editor.show();
    if (mode == Mode::Region) {
      QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, {100, 100});
      QTest::mouseMove(&editor, {400, 300});
      QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, {400, 300});
    } else if (mode == Mode::Smart || mode == Mode::Window) {
      QTest::mouseMove(&editor, {200, 180});
      QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, {200, 180});
    } else if (mode == Mode::Scroll) {
      QImage stitched(800, 2400, QImage::Format_ARGB32_Premultiplied);
      stitched.fill(Qt::cyan);
      editor.adoptStitchedForTest(stitched);
    }
    const QSize logicalSize = mode == Mode::Fullscreen ? QSize(800, 600)
                              : mode == Mode::Scroll ? QSize(400, 1200)
                                                     : QSize(300, 200);
    if (editor.currentSelection().size().toSize() != logicalSize) {
      error = QStringLiteral("Post-capture output lost the monitor's logical size (mode %1)")
                  .arg(static_cast<int>(mode));
      return false;
    }
    const QImage expected = editor.renderCurrentOutput();
    if (!editor.exportingForTest() || editor.editingForTest()) {
      error = QStringLiteral("Fresh capture opened the editor instead of outputting");
      return false;
    }
    if (mode == Mode::Region) {
      if (!QTest::qWaitFor([&] { return !editor.isVisible(); }, 2000) || pin.isEmpty()) {
        error = QStringLiteral("History persistence held up the corner preview or overlay dismissal");
        return false;
      }
      auto reopening = QtConcurrent::run([pin] {
        QString openError;
        auto document = copyPinDocument(pin, openError);
        return std::make_pair(document, openError);
      });
      const bool openedBeforeHistory = QTest::qWaitFor([&] { return reopening.isFinished(); }, 50);
      slowHistory.unlock();
      editor.waitForExport();
      const auto [document, openError] = reopening.result();
      OperationLog restored;
      if (openedBeforeHistory || !document || !openError.isEmpty() ||
          QImage(document->path()).convertToFormat(capture.source.format()) != capture.source ||
          !loadOperationLog(operationLogPath(document->path()), restored, error) ||
          restored.ops.isEmpty() || restored.ops.constLast().crop != editor.currentSelection()) {
        error = QStringLiteral("Immediate preview editing raced history and lost the pristine source or crop");
        return false;
      }
    } else {
      editor.waitForExport();
    }
    const auto cleanup = qScopeGuard([&] {
      QFile::remove(pin);
      QFile::remove(operationLogPath(pin));
      QFile::remove(PinSnapshotFile::thumbnailPath(pin));
    });
    OperationLog log;
    if (editor.isVisible() || pin.isEmpty() || !launchedOnWorker ||
        QImage(pin).convertToFormat(expected.format()) != expected ||
        QImage(PinSnapshotFile::thumbnailPath(pin)).isNull() ||
        QImage(clipboard).convertToFormat(expected.format()) != expected ||
        !loadOperationLog(operationLogPath(pin), log, error) ||
        log.previewSize != logicalSize) {
      error = QStringLiteral("Post-capture output lost pixels, scale, or async pin launch (mode %1)")
                  .arg(static_cast<int>(mode));
      return false;
    }
    if (log.savedPath.isEmpty() == autosave ||
        (autosave && QImage(log.savedPath).convertToFormat(expected.format()) != expected)) {
      error = QStringLiteral("Autosave did not preserve the capture and preview's saved path");
      return false;
    }
    const auto recent = findRecentSnap(log.recentId);
    const auto listed = listRecentSnaps(false);
    if (!recent || listed.isEmpty() ||
        listed.constFirst().sourcePath != recent->sourcePath) {
      error = QStringLiteral("An untouched capture was not the newest recent shot");
      return false;
    }
    // The temporary preview's last owner deletes it on close or expiry.
    // Its independent recent entry must still reopen the exact native crop.
    {
      PinSnapshotFile preview(pin);
      if (!preview.isLocked())
        return false;
    }
    if (QFile::exists(pin) || !QFile::exists(recent->sourcePath) ||
        (autosave && !QFile::exists(log.savedPath))) {
      error = QStringLiteral("Preview expiry removed its recent capture");
      return false;
    }
    CaptureEditor next(capture, Mode::Region, QuickOutputMode::CopyAndPreview);
    next.resize(800, 600);
    next.show();
    if (!next.waitForRecents()) {
      error = QStringLiteral("The normal capture overlay did not offer recent shots");
      return false;
    }
    // Move off the stack first: Qt's offscreen backend can otherwise elide
    // the move when successive overlays put a card at the same global point.
    QTest::mouseMove(&next, QPoint(100, 100), 20);
    QCoreApplication::processEvents();
    QTest::mouseMove(&next, next.recentCardRectForTest(0).center().toPoint(), 20);
    if (!QTest::qWaitFor([&] { return next.recentsOpenForTest(); }, 1000)) {
      error = QStringLiteral("The recent shots did not fan out on hover (mode %1)").arg(static_cast<int>(mode));
      return false;
    }
    QTest::mouseClick(&next, Qt::LeftButton, Qt::NoModifier,
                      next.recentCardRectForTest(0).center().toPoint());
    next.waitForReopen();
    if (!next.editingForTest() || next.exportingForTest() ||
        next.renderCurrentOutput().convertToFormat(expected.format()) != expected) {
      error = QStringLiteral("The newest card did not reopen the expired preview for annotation: mode %1, edit %2, export %3, actual %4x%5, expected %6x%7, cards %8")
                  .arg(static_cast<int>(mode)).arg(next.editingForTest()).arg(next.exportingForTest())
                  .arg(next.renderCurrentOutput().width()).arg(next.renderCurrentOutput().height())
                  .arg(expected.width()).arg(expected.height()).arg(next.recentCountForTest());
      return false;
    }
    const qsizetype count = listed.size();
    const QImage clipboardBefore(clipboard);
    QTest::keyClick(&next, Qt::Key_A);
    const QRectF frame = next.sourceFrameWidgetRectForTest();
    QTest::mousePress(&next, Qt::LeftButton, Qt::NoModifier,
                      (frame.topLeft() + QPointF(frame.width() * .2, frame.height() * .2)).toPoint());
    QTest::mouseRelease(&next, Qt::LeftButton, Qt::NoModifier,
                        (frame.topLeft() + QPointF(frame.width() * .7, frame.height() * .7)).toPoint());
    QTest::keyClick(&next, Qt::Key_Escape);
    if (!QTest::qWaitFor([&] { return !next.isVisible(); }, 5000)) {
      error = QStringLiteral("Esc did not remember the capture without copying or saving");
      return false;
    }
    OperationLog editedLog;
    const auto edited = findRecentSnap(log.recentId);
    if (!edited || listRecentSnaps(false).size() != count ||
        !loadOperationLog(edited->logPath, editedLog, error) ||
        QImage(clipboard) != clipboardBefore ||
        next.annotationCountForTest() != 1) {
      error = QStringLiteral("Editing a recent shot duplicated it, lost its layer, or copied on Esc");
      return false;
    }
    CaptureData restored;
    describeFileCapture(restored, QImage(edited->sourcePath), editedLog);
    CaptureEditor reopened(restored, Mode::File, QuickOutputMode::None, editedLog);
    if (reopened.annotationCountForTest() != 1 ||
        reopened.renderCurrentOutput() != next.renderCurrentOutput()) {
      error = QStringLiteral("The recent capture did not retain its editable annotation");
      return false;
    }
  }
  // Under --notify, a saved capture is announced with Open and Edit
  // buttons for the saved PNG instead of a timed preview, both fresh and
  // when saved from the editor.
  if (autosave) {
    qputenv("OMASNAP_NOTIFY", "1");
    const auto restoreNotify = qScopeGuard([] { qunsetenv("OMASNAP_NOTIFY"); });
    // Keep the wording English whatever this desktop's language is.
    if (!executable(QStringLiteral("omarchy-i18n"),
                    QByteArrayLiteral("#!/bin/sh\nprintf '%s' \"$1\"\n")))
      return false;
    for (const bool fresh : {true, false}) {
      CaptureEditor editor(capture, fresh ? Mode::Region : Mode::File,
                           fresh ? QuickOutputMode::CopyAndPreview
                                 : QuickOutputMode::None);
      QString pin;
      QStringList toast;
      editor.setProcessLauncherForTest([&](const QString &program,
                                           const QStringList &args) {
        if (program == QStringLiteral("omarchy-notification-send"))
          toast = args;
        else
          pin = args.last();
        return true;
      });
      editor.resize(800, 600);
      editor.show();
      if (fresh) {
        QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, {100, 100});
        QTest::mouseMove(&editor, {400, 300});
        QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, {400, 300});
      }
      const QImage expected = editor.renderCurrentOutput();
      if (!fresh)
        QTest::keyClick(&editor, Qt::Key_S, Qt::ControlModifier);
      editor.waitForExport();
      const QString saved = toast.isEmpty() ? QString() : toast.last();
      const auto removeSaved = qScopeGuard([&] { QFile::remove(saved); });
      // Edit reopens the capture's layers from the recent shelf.
      const qsizetype recent = toast.indexOf(QStringLiteral("--recent"));
      if (editor.isVisible() || !pin.isEmpty() ||
          !toast.contains(QStringLiteral("Open")) || recent < 0 ||
          !findRecentSnap(toast.value(recent + 1)) ||
          QImage(saved).convertToFormat(expected.format()) != expected) {
        error = QStringLiteral("--notify did not announce the saved %1 capture: %2")
                    .arg(fresh ? QStringLiteral("fresh") : QStringLiteral("edited"),
                         toast.join(QStringLiteral(" | ")));
        return false;
      }
    }
  }
  // Both picker shortcuts keep every capture kind in the editor without
  // copying or launching a preview. Holding the key must not toggle it off.
  for (const Qt::Key key : {Qt::Key_E, Qt::Key_A}) {
    for (const Mode mode : {Mode::Region, Mode::Smart, Mode::Window,
                            Mode::Fullscreen, Mode::Scroll}) {
      const QImage clipboardBefore(clipboard);
      CaptureEditor editor(capture, mode == Mode::Fullscreen ? Mode::Smart : mode,
                           QuickOutputMode::CopyAndPreview);
      editor.setSuppressSnapshots(true);
      bool launched = false;
      editor.setProcessLauncherForTest([&](const QString &, const QStringList &) {
        launched = true;
        return false;
      });
      editor.resize(800, 600);
      editor.show();
      QTest::keyClick(&editor, key);
      QKeyEvent repeat(QEvent::KeyPress, key, Qt::NoModifier, {}, true);
      QApplication::sendEvent(&editor, &repeat);
      if (mode == Mode::Region) {
        QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, {100, 100});
        QTest::mouseMove(&editor, {400, 300});
        QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, {400, 300});
      } else if (mode == Mode::Smart || mode == Mode::Window) {
        QTest::mouseMove(&editor, {200, 180});
        QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, {200, 180});
      } else if (mode == Mode::Fullscreen) {
        QTest::keyClick(&editor, Qt::Key_A, Qt::ControlModifier);
      } else {
        QTest::keyClick(&editor, Qt::Key_S);
        QTest::keyClick(&editor, Qt::Key_S);
        QImage stitched(800, 2400, QImage::Format_ARGB32_Premultiplied);
        stitched.fill(Qt::cyan);
        editor.adoptStitchedForTest(stitched);
      }
      QApplication::processEvents();
      editor.waitForExport();
      if (!editor.isVisible() || !editor.editingForTest() ||
          editor.exportingForTest() || launched ||
          QImage(clipboard) != clipboardBefore ||
          editor.armedToolForTest() != CaptureEditor::Tool::Select) {
        error = QStringLiteral("Annotate shortcut %1 did not keep capture mode %2 editable")
                    .arg(static_cast<int>(key)).arg(static_cast<int>(mode));
        return false;
      }
      QTest::keyClick(&editor, Qt::Key_A);
      if (editor.armedToolForTest() != CaptureEditor::Tool::Arrow) {
        error = QStringLiteral("Picker shortcut replaced the Arrow shortcut in the editor");
        return false;
      }
      QTest::keyClick(&editor, Qt::Key_E);
      if (editor.armedToolForTest() != CaptureEditor::Tool::Ellipse) {
        error = QStringLiteral("Picker shortcut replaced the Ellipse shortcut in the editor");
        return false;
      }
    }
  }

  // The two aliases share one toggle and restore the requested destination,
  // including explicit copy/save modes that do not create a preview.
  for (const QuickOutputMode output : {QuickOutputMode::Copy, QuickOutputMode::Save,
                                      QuickOutputMode::Both,
                                      QuickOutputMode::CopyAndPreview}) {
    QTemporaryDir savedDirectory;
    if (!savedDirectory.isValid())
      return false;
    const QByteArray oldOutputDir = qgetenv("OMASNAP_SCREENSHOT_DIR");
    const auto restoreOutput = qScopeGuard([&] {
      oldOutputDir.isNull() ? qunsetenv("OMASNAP_SCREENSHOT_DIR")
                           : qputenv("OMASNAP_SCREENSHOT_DIR", oldOutputDir);
    });
    qputenv("OMASNAP_SCREENSHOT_DIR", savedDirectory.path().toUtf8());
    QImage clipboardBefore(3, 2, QImage::Format_ARGB32_Premultiplied);
    clipboardBefore.fill(Qt::yellow);
    if (!clipboardBefore.save(clipboard))
      return false;
    CaptureEditor editor(capture, Mode::Region, output);
    QString pin;
    editor.setProcessLauncherForTest([&](const QString &, const QStringList &args) {
      if (args.size() != 2 || args.first() != QStringLiteral("--preview"))
        return false;
      pin = args.last();
      return true;
    });
    const auto cleanup = qScopeGuard([&] {
      if (!pin.isEmpty()) {
        QFile::remove(pin);
        QFile::remove(operationLogPath(pin));
        QFile::remove(PinSnapshotFile::thumbnailPath(pin));
      }
    });
    editor.resize(800, 600);
    editor.show();
    QTest::keyClick(&editor, Qt::Key_E);
    QTest::keyClick(&editor, Qt::Key_A);
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, {150, 150});
    QTest::mouseMove(&editor, {350, 250});
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, {350, 250});
    const QImage expected = editor.renderCurrentOutput();
    editor.waitForExport();
    const QStringList saved = QDir(savedDirectory.path()).entryList(
        {QStringLiteral("*.png")}, QDir::Files);
    const bool shouldSave =
        output == QuickOutputMode::Save || output == QuickOutputMode::Both ||
        (output == QuickOutputMode::CopyAndPreview && autosave);
    const QImage expectedClipboard =
        output == QuickOutputMode::Save ? clipboardBefore : expected;
    if (editor.isVisible() || editor.editingForTest() ||
        pin.isEmpty() != (output != QuickOutputMode::CopyAndPreview) ||
        saved.size() != (shouldSave ? 1 : 0) ||
        (shouldSave && QImage(savedDirectory.filePath(saved.first()))
                           .convertToFormat(expected.format()) != expected) ||
        QImage(clipboard).convertToFormat(expectedClipboard.format()) != expectedClipboard) {
      error = QStringLiteral("Disabling annotation changed output destination %1")
                  .arg(static_cast<int>(output));
      return false;
    }
  }

  // Explicit editor Save and Copy + Save close into an unpinned preview that
  // points Reveal at the saved PNG. Only Copy + Save changes the clipboard.
  for (const auto key : {Qt::Key_S, Qt::Key_Return}) {
    const QTemporaryDir savedDirectory;
    const QByteArray oldOutputDir = qgetenv("OMASNAP_SCREENSHOT_DIR");
    const auto restoreOutput = qScopeGuard([&] {
      oldOutputDir.isNull() ? qunsetenv("OMASNAP_SCREENSHOT_DIR")
                           : qputenv("OMASNAP_SCREENSHOT_DIR", oldOutputDir);
    });
    qputenv("OMASNAP_SCREENSHOT_DIR", savedDirectory.path().toUtf8());
    const QImage previousClipboard(clipboard);
    QString preview;
    const auto cleanup = qScopeGuard([&] {
      if (!preview.isEmpty()) {
        const PinSnapshotFile owned(preview);
      }
    });
    CaptureEditor editor(capture, Mode::File);
    bool launchedOnWorker = false;
    editor.setProcessLauncherForTest([&](const QString &, const QStringList &args) {
      launchedOnWorker = QThread::currentThread() != qApp->thread();
      if (args.size() != 2 || args.first() != QStringLiteral("--preview"))
        return false;
      preview = args.last();
      return true;
    });
    editor.show();
    const QImage expected = editor.renderCurrentOutput();
    QTest::keyClick(&editor, key, key == Qt::Key_S ? Qt::ControlModifier : Qt::NoModifier);
    editor.waitForExport();
    OperationLog metadata;
    const QImage expectedClipboard = key == Qt::Key_S ? previousClipboard : expected;
    if (editor.isVisible() || !launchedOnWorker || preview.isEmpty() ||
        !loadOperationLog(operationLogPath(preview), metadata, error) ||
        QFileInfo(metadata.savedPath).absolutePath() != savedDirectory.path() ||
        QImage(metadata.savedPath).convertToFormat(expected.format()) != expected ||
        QImage(preview).convertToFormat(expected.format()) != expected ||
        QImage(clipboard).convertToFormat(expectedClipboard.format()) != expectedClipboard) {
      error = QStringLiteral("Saving from the editor did not return the correct unpinned preview");
      return false;
    }
  }

  // A flattened pin includes the backdrop and any canvas growth. Reopen it
  // at that complete size, not the original selection's aspect ratio.
  enum class PinOutput { Preview, Pin, Return };
  for (const qreal scale : {1.0, 1.5, 2.0}) {
    for (int layout = 0; layout < 4; ++layout) {
      CaptureData framed;
      framed.previewSize = {160, 120};
      framed.monitor.geometry = {QPoint(), framed.previewSize};
      framed.monitor.scale = scale;
      framed.monitor.pixelSize = (QSizeF(framed.previewSize) * scale).toSize();
      framed.source = QImage(framed.monitor.pixelSize,
                              QImage::Format_ARGB32_Premultiplied);
      framed.source.fill(Qt::white);
      {
        QPainter painter(&framed.source);
        painter.scale(scale, scale);
        painter.fillRect(QRectF(40, 30, 40, 40), Qt::blue);
      }
      OperationLog edits;
      edits.previewSize = framed.previewSize;
      Operation background;
      background.type = Operation::Type::Background;
      background.background = layout == 0 ? BackgroundStyle::Off
                                           : BackgroundStyle::Aurora;
      edits.ops.push_back(background);
      if (layout >= 2) {
        Annotation arrow;
        arrow.id = 1;
        arrow.kind = Annotation::Kind::Arrow;
        arrow.start = layout == 2 ? QPointF(-100, 60) : QPointF(80, -100);
        arrow.end = layout == 2 ? QPointF(260, 60) : QPointF(80, 220);
        Operation layer;
        layer.type = Operation::Type::Annotate;
        layer.annotations = {arrow};
        edits.ops.push_back(layer);
        edits.nextId = 2;
      }
      edits.index = static_cast<int>(edits.ops.size());
      for (const PinOutput output : {PinOutput::Preview, PinOutput::Pin,
                                     PinOutput::Return}) {
        QString pin;
        std::shared_ptr<PinSnapshotFile> document;
        if (output == PinOutput::Return) {
          const QString sourcePath = pinnedSnapshotPath(1);
          if (!savePinnedSnapshot(framed.source, sourcePath,
                                    framed.previewSize, error))
            return false;
          document = std::make_shared<PinSnapshotFile>(sourcePath);
          pin = document->previewPath();
        }
        const auto cleanup = qScopeGuard([&] {
          if (!pin.isEmpty()) {
            QFile::remove(pin);
            QFile::remove(operationLogPath(pin));
            QFile::remove(PinSnapshotFile::thumbnailPath(pin));
          }
        });
        CaptureEditor editor(framed, output == PinOutput::Preview
                                         ? Mode::Fullscreen : Mode::File,
                               output == PinOutput::Preview
                                   ? QuickOutputMode::CopyAndPreview
                                   : QuickOutputMode::None,
                               edits);
        editor.setSuppressSnapshots(true);
        editor.setPinDocument(document);
        editor.setProcessLauncherForTest(
            [&](const QString &, const QStringList &args) {
              pin = args.last();
              return true;
            });
        editor.resize(800, 600);
        editor.show();
        const QImage expected = editor.renderCurrentOutput();
        if (output == PinOutput::Preview)
          editor.waitForExport();
        else {
          QTest::keyClick(&editor, output == PinOutput::Pin
                                      ? Qt::Key_P : Qt::Key_Escape);
          for (int attempt = 0; attempt < 500 && editor.isVisible(); ++attempt)
            QTest::qWait(10);
        }
        OperationLog sidecar;
        if (editor.isVisible() || pin.isEmpty() ||
            !loadOperationLog(operationLogPath(pin), sidecar, error) ||
            sidecar.previewSize != (QSizeF(expected.size()) / scale).toSize()) {
          error = QStringLiteral("Pin output %1 reopened layout %2 at the wrong size at scale %3: %4x%5 for %6x%7 pixels")
                      .arg(static_cast<int>(output)).arg(layout).arg(scale)
                      .arg(sidecar.previewSize.width()).arg(sidecar.previewSize.height())
                      .arg(expected.width()).arg(expected.height());
          return false;
        }
        CaptureData reopened;
        describeFileCapture(reopened, QImage(pin), {});
        if (reopened.previewSize != sidecar.previewSize) {
          error = QStringLiteral("A flattened PNG lost its backdrop or growing canvas dimensions");
          return false;
        }
        describeFileCapture(reopened, QImage(pin), sidecar);
        CaptureEditor restored(reopened, Mode::File, QuickOutputMode::None, sidecar);
        restored.setSuppressSnapshots(true);
        if (restored.renderCurrentOutput().convertToFormat(expected.format()) != expected) {
          error = QStringLiteral("Reopening a framed pin changed its exported pixels");
          return false;
        }
      }
    }
  }
  // Explicit pinning stays on screen, including a text draft committed by
  // Ctrl+P before the renderer takes its snapshot.
  for (const bool textDraft : {false, true}) {
    CaptureEditor editor(capture, Mode::File);
    editor.setSuppressSnapshots(true);
    QString pin;
    editor.setProcessLauncherForTest([&](const QString &, const QStringList &args) {
      if (args.size() != 2 || args.first() != QStringLiteral("--pin"))
        return false;
      pin = args.last();
      return true;
    });
    editor.resize(800, 600);
    editor.show();
    if (textDraft) {
      editor.activateWindow();
      QApplication::processEvents();
      QTest::keyClick(&editor, Qt::Key_T);
      QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                         editor.editImageRectForTest().center().toPoint());
      auto *draft = qobject_cast<QPlainTextEdit *>(QApplication::focusWidget());
      if (!draft) {
        error = QStringLiteral("Pin fixture could not open a text draft");
        return false;
      }
      QTest::keyClicks(draft, QStringLiteral("Keep this annotation"));
      QTest::keyClick(draft, Qt::Key_P, Qt::ControlModifier);
    } else {
      QTest::keyClick(&editor, Qt::Key_P, Qt::ControlModifier);
    }
    for (int attempt = 0; attempt < 500 && editor.isVisible(); ++attempt)
      QTest::qWait(10);
    const auto cleanup = qScopeGuard([&] {
      QFile::remove(pin);
      QFile::remove(operationLogPath(pin));
      QFile::remove(PinSnapshotFile::thumbnailPath(pin));
    });
    if (editor.isVisible() || pin.isEmpty() ||
        (textDraft && editor.annotationCountForTest() != 1)) {
      error = QStringLiteral("Ctrl+P did not keep the capture or lost its text draft");
      return false;
    }
    const auto document = copyPinDocument(pin, error);
    OperationLog log;
    if (!document || !loadOperationLog(operationLogPath(document->path()), log, error) ||
        !findRecentSnap(log.recentId)) {
      error = QStringLiteral("Explicit pinning did not retain a recent document");
      return false;
    }
    CaptureData restored;
    describeFileCapture(restored, QImage(document->path()), log);
    CaptureEditor pinnedEditor(restored, Mode::File, QuickOutputMode::None, log);
    pinnedEditor.setPinDocument(document);
    pinnedEditor.show();
    const qsizetype count = listRecentSnaps(false).size();
    QTest::keyClick(&pinnedEditor, Qt::Key_Escape);
    if (!QTest::qWaitFor([&] { return !pinnedEditor.isVisible(); }, 5000) ||
        pinnedEditor.annotationCountForTest() != editor.annotationCountForTest() ||
        pinnedEditor.renderCurrentOutput() != editor.renderCurrentOutput() ||
        listRecentSnaps(false).size() != count) {
      error = QStringLiteral("Editing a pin flattened its layers or duplicated its recent entry");
      return false;
    }
  }
  // Failures preserve the captured pixels in an editable recovery surface
  // and leave no abandoned pin document. Clipboard failure never launches.
  for (const bool clipboardFailure : {true, false}) {
    qputenv("OMASNAP_TEST_COPY_FAIL", clipboardFailure ? "1" : "");
    const QDir runtime(secureRuntimeDirectory());
    const auto before = runtime.entryList({QStringLiteral("pin-*")}, QDir::Files);
    CaptureEditor editor(capture, Mode::Fullscreen, QuickOutputMode::CopyAndPreview);
    bool launchCalled = false;
    editor.setProcessLauncherForTest([&](const QString &, const QStringList &) {
      launchCalled = true;
      return false;
    });
    editor.show();
    editor.waitForExport();
    if (!editor.isVisible() || !editor.editingForTest() ||
        launchCalled == clipboardFailure ||
        runtime.entryList({QStringLiteral("pin-*")}, QDir::Files) != before) {
      error = QStringLiteral("Post-capture failure lost recovery or leaked a pin");
      return false;
    }
    editor.close();
  }
  return true;
}

bool runQuickOutputChecks(QString &error) {
  QImage image(32, 24, QImage::Format_ARGB32_Premultiplied);
  image.fill(QColor(QStringLiteral("#345678")));
  QString outputError = QStringLiteral("unchanged");
  if (quickOutput({}, QuickOutputMode::Save, outputError) ||
      outputError == QStringLiteral("unchanged") ||
      quickOutput(image, QuickOutputMode::None, outputError)) {
    error = QStringLiteral("quickOutput accepted an invalid request");
    return false;
  }

  QTemporaryDir directory;
  if (!directory.isValid()) {
    error = QStringLiteral("Could not create quick-output directory");
    return false;
  }
  const QByteArray previousDir = qgetenv("OMASNAP_SCREENSHOT_DIR");
  qputenv("OMASNAP_SCREENSHOT_DIR", directory.path().toUtf8());
  outputError.clear();
  const bool saved = quickOutput(image, QuickOutputMode::Save, outputError, QSize(16, 12));
  const QStringList files =
      QDir(directory.path()).entryList({QStringLiteral("*.png")}, QDir::Files);
  if (previousDir.isEmpty())
    qunsetenv("OMASNAP_SCREENSHOT_DIR");
  else
    qputenv("OMASNAP_SCREENSHOT_DIR", previousDir);
  if (!saved || !outputError.isEmpty() || files.size() != 1 ||
      QImage(QDir(directory.path()).filePath(files.constFirst())).isNull() ||
      QFile::exists(temporarySnapshotPath())) {
    error = QStringLiteral("quickOutput did not save exactly one PNG");
    return false;
  }
  const auto recents = listRecentSnaps(false);
  CaptureData reopened;
  describeFileCapture(reopened,
                      QImage(QDir(directory.path()).filePath(files.constFirst())), {});
  OperationLog log;
  if (recents.isEmpty() ||
      reopened.previewSize != QSize(16, 12) ||
      reopened.source.convertToFormat(image.format()) != image ||
      !loadOperationLog(recents.constFirst().logPath, log, error) ||
      log.previewSize != QSize(16, 12) ||
      QImage(recents.constFirst().sourcePath).convertToFormat(image.format()) != image) {
    error = QStringLiteral("Instant fullscreen output was not remembered at its native scale");
    return false;
  }
  return true;
}

/**
 * Saved filenames lead with the date (so the folder sorts chronologically)
 * and end with the slug of the app under the selection when one is known.
 */
bool runScreenshotFilenameChecks(QString &error) {
  const struct {
    const char *appClass;
    const char *slug;
  } slugCases[] = {
      {"firefox", "firefox"},
      {"Alacritty", "alacritty"},
      {"org.gnome.Nautilus", "nautilus"},
      {"Code - OSS", "code-oss"},
      {"a.very.long.segment-name-that-keeps-going-on",
       "segment-name-that-keeps"},
      {"---", ""},
      {"", ""},
  };
  for (const auto &[appClass, slug] : slugCases) {
    const QString actual = appFilenameSlug(QString::fromUtf8(appClass));
    if (actual != QString::fromUtf8(slug)) {
      error = QStringLiteral("appFilenameSlug(%1) = %2, expected %3")
                  .arg(QString::fromUtf8(appClass), actual,
                       QString::fromUtf8(slug));
      return false;
    }
  }

  const QVector<WindowTarget> windows = {
      {QRect(0, 0, 400, 300), QStringLiteral("w1"), QStringLiteral("Browser"),
       QStringLiteral("firefox")},
      {QRect(400, 0, 400, 300), QStringLiteral("w2"), QStringLiteral("Shell"),
       QStringLiteral("Alacritty")},
  };
  if (dominantAppClass(windows, QRectF(250, 50, 200, 100)) !=
      QStringLiteral("firefox")) {
    error = QStringLiteral("dominantAppClass did not pick the larger overlap");
    return false;
  }
  if (dominantAppClass(windows, QRectF(350, 50, 200, 100)) !=
      QStringLiteral("Alacritty")) {
    error = QStringLiteral("dominantAppClass did not pick the larger overlap");
    return false;
  }
  if (!dominantAppClass(windows, QRectF(0, 400, 100, 100)).isEmpty()) {
    error = QStringLiteral("dominantAppClass named an app with no overlap");
    return false;
  }

  const QDateTime when(QDate(2026, 8, 23), QTime(14, 5, 9));
  const struct {
    const char *pattern;
    const char *app;
    const char *expected;
  } patternCases[] = {
      {"screenshot-{date}_{time}-{app}", "firefox",
       "screenshot-2026-08-23_14-05-09-firefox.png"},
      {"screenshot-{date}_{time}-{app}", "",
       "screenshot-2026-08-23_14-05-09.png"},
      {"{app}_{date}", "", "2026-08-23.png"},
      {"shot {date}.png", "", "shot 2026-08-23.png"},
      {"../{date}", "", "2026-08-23.png"},
      {"", "", "screenshot-2026-08-23_14-05-09.png"},
  };
  for (const auto &[pattern, app, expected] : patternCases) {
    const QString actual = formatScreenshotFilename(
        QString::fromUtf8(pattern), when, QString::fromUtf8(app));
    if (actual != QString::fromUtf8(expected)) {
      error = QStringLiteral("formatScreenshotFilename(%1, %2) = %3, expected %4")
                  .arg(QString::fromUtf8(pattern), QString::fromUtf8(app),
                       actual, QString::fromUtf8(expected));
      return false;
    }
  }

  QTemporaryDir directory;
  if (!directory.isValid()) {
    error = QStringLiteral("Could not create filename-check directory");
    return false;
  }
  {
    const QString configPath =
        QDir(directory.path()).filePath(QStringLiteral("omasnap.conf"));
    QFile configFile(configPath);
    if (!configFile.open(QIODevice::WriteOnly | QIODevice::Text) ||
        configFile.write("[output]\ndirectory = ~/Captures\n"
                         "filename = {date} {app}\nautosave = true\n") < 0) {
      error = QStringLiteral("Could not write filename-check config");
      return false;
    }
    configFile.close();
    const OutputConfig loaded = loadOutputConfig(configPath);
    if (loaded.directory != QDir::homePath() + QStringLiteral("/Captures") ||
        loaded.filename != QStringLiteral("{date} {app}") || !loaded.autosave) {
      error = QStringLiteral("loadOutputConfig read %1 / %2")
                  .arg(loaded.directory, loaded.filename);
      return false;
    }
    if (!configFile.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
        configFile.write("[output]\nautosave = false\n") < 0)
      return false;
    configFile.close();
    if (loadOutputConfig(configPath).autosave ||
        !loadOutputConfig(directory.filePath(QStringLiteral("missing.conf"))).autosave) {
      error = QStringLiteral("Autosave config did not override the built-in default");
      return false;
    }
    const OutputConfig defaults = loadOutputConfig(
        QDir(directory.path()).filePath(QStringLiteral("missing.conf")));
    if (!defaults.autosave || !defaults.directory.isEmpty() ||
        defaults.filename != QStringLiteral("screenshot-{date}_{time}-{app}")) {
      error = QStringLiteral("loadOutputConfig changed defaults for a missing file");
      return false;
    }
  }
  const QByteArray previousDir = qgetenv("OMASNAP_SCREENSHOT_DIR");
  qputenv("OMASNAP_SCREENSHOT_DIR", directory.path().toUtf8());
  const auto restoreDir = qScopeGuard([&previousDir] {
    if (previousDir.isEmpty())
      qunsetenv("OMASNAP_SCREENSHOT_DIR");
    else
      qputenv("OMASNAP_SCREENSHOT_DIR", previousDir);
  });
  QImage image(4, 4, QImage::Format_RGB32);
  image.fill(Qt::red);
  const QString source = QDir(directory.path()).filePath(
      QStringLiteral("source.png"));
  if (!image.save(source)) {
    error = QStringLiteral("Could not write filename-check source");
    return false;
  }
  // The move reads the real config path; keep the developer's own
  // [output] filename out of this check.
  QStandardPaths::setTestModeEnabled(true);
  const auto restoreTestMode =
      qScopeGuard([] { QStandardPaths::setTestModeEnabled(false); });
  QString moveError;
  const QString saved = moveSnapshotToScreenshots(
      source, moveError, appFilenameSlug(QStringLiteral("firefox")));
  const QString name = QFileInfo(saved).fileName();
  static const QRegularExpression pattern(QStringLiteral(
      "^screenshot-\\d{4}-\\d{2}-\\d{2}_\\d{2}-\\d{2}-\\d{2}-firefox\\.png$"));
  if (saved.isEmpty() || !moveError.isEmpty() || !pattern.match(name).hasMatch()) {
    error = QStringLiteral("Saved filename did not match <date>-<app>: %1 %2")
                .arg(name, moveError);
    return false;
  }
  return true;
}

/**
 * Crash recovery: the original source plus op-log JSON must reach disk while
 * editing, save still writes one flattened PNG, and quit removes the working
 * document.
 */
bool runCrashSnapshotChecks(const CaptureData &capture, QString &error) {
  QTemporaryDir directory;
  if (!directory.isValid()) {
    error = QStringLiteral("Could not create crash-snapshot directory");
    return false;
  }
  const QByteArray previousDir = qgetenv("OMASNAP_SCREENSHOT_DIR");
  qputenv("OMASNAP_SCREENSHOT_DIR", directory.path().toUtf8());
  const auto restoreDir = qScopeGuard(
      [&previousDir] { qputenv("OMASNAP_SCREENSHOT_DIR", previousDir); });
  const QString snapshotPath = temporarySnapshotPath();
  QFile::remove(snapshotPath);
  const auto settleUntilWritten = [&snapshotPath] {
    QElapsedTimer settle;
    settle.start();
    while (!QFile::exists(snapshotPath) && settle.elapsed() < 5000) {
      QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
      QThread::msleep(2);
    }
    return QFile::exists(snapshotPath);
  };
  const auto annotate = [](CaptureEditor &editor) {
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(100, 100));
    QTest::mouseMove(&editor, QPoint(650, 470), 20);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(650, 470));
    QTest::keyClick(&editor, Qt::Key_R);
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(300, 220));
    QTest::mouseMove(&editor, QPoint(420, 320), 20);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(420, 320));
    QCoreApplication::processEvents();
  };

  {
    CaptureEditor editor(capture);
    editor.resize(800, 600);
    editor.show();
    annotate(editor);
    if (!settleUntilWritten()) {
      error = QStringLiteral("No working snapshot was written while editing");
      return false;
    }
    editor.waitForSnapshot();
    const QImage current = editor.renderCurrentOutput();
    const QString logPath = operationLogPath(snapshotPath);
    OperationLog log;
    QString logError;
    if (QImage(snapshotPath).convertToFormat(QImage::Format_ARGB32) !=
            capture.source.convertToFormat(QImage::Format_ARGB32) ||
        !loadOperationLog(logPath, log, logError) || log.ops.isEmpty() ||
        log.index <= 0) {
      error = QStringLiteral(
          "Working document did not keep the source image and op log");
      return false;
    }
    editor.setProcessLauncherForTest([](const QString &, const QStringList &) { return true; });
    QTest::keyClick(&editor, Qt::Key_S, Qt::ControlModifier);
    editor.waitForExport();
    const QStringList files =
        QDir(directory.path())
            .entryList({QStringLiteral("*.png")}, QDir::Files);
    if (files.size() != 1) {
      error = QStringLiteral("Save left %1 screenshots instead of one")
                  .arg(files.size());
      return false;
    }
    if (QFile::exists(snapshotPath) || QFile::exists(logPath)) {
      error = QStringLiteral("Save did not remove the working document");
      return false;
    }
    // PNG sizes vary with the system compression library; verify the decoded
    // output instead of comparing it with another encoder's compressed size.
    const QImage saved(QDir(directory.path()).filePath(files.constFirst()), "PNG");
    if (saved.isNull()) {
      error = QStringLiteral("Saved screenshot could not be decoded as PNG");
      return false;
    }
    if (saved.size() != current.size() ||
        saved.convertToFormat(QImage::Format_ARGB32) !=
            current.convertToFormat(QImage::Format_ARGB32)) {
      error = QStringLiteral("Saved screenshot dimensions or pixels changed");
      return false;
    }
  }

  {
    CaptureEditor quitEditor(capture);
    quitEditor.resize(800, 600);
    quitEditor.show();
    annotate(quitEditor);
    QTest::keyClick(&quitEditor, Qt::Key_Escape);
    QCoreApplication::processEvents();
    if (!settleUntilWritten() ||
        !QTest::qWaitFor([&] { return !quitEditor.isVisible(); }, 5000)) {
      error = QStringLiteral("Editing before a quit left no snapshot to clean");
      return false;
    }
  }
  if (QFile::exists(snapshotPath)) {
    error = QStringLiteral("Quitting left the working snapshot behind");
    return false;
  }
  return true;
}

bool runSpotlightAndSampleChecks(QString &error) {
  CaptureData capture;
  capture.monitor.scale = 1.0;
  capture.monitor.pixelSize = {80, 40};
  capture.source = QImage(80, 40, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#204080")));
  capture.source.setPixelColor(10, 20, QColor(QStringLiteral("#ff0000")));
  capture.previewSize = capture.source.size();

  Annotation line;
  line.kind = Annotation::Kind::Line;
  line.start = {5, 20};
  line.end = {75, 20};
  line.color = QColor(QStringLiteral("#00ff00"));
  line.size = 4;
  Annotation lens;
  lens.kind = Annotation::Kind::Spotlight;
  lens.start = {0, 0};
  lens.end = {80, 40};
  lens.magnification = 2.0;
  lens.color = Qt::white;
  const QImage rendered =
      renderCapture(capture, QRectF(0, 0, 80, 40), {line, lens},
                    BackgroundStyle::None);
  if (rendered.isNull() || rendered.pixelColor(40, 2).alpha() < 100) {
    error = QStringLiteral("Spotlight did not dim the surrounding image");
    return false;
  }

  QImage checker(8, 4, QImage::Format_ARGB32);
  checker.fill(QColor(255, 0, 0));
  checker.setPixelColor(0, 0, QColor(0, 255, 0));
  checker.setPixelColor(7, 0, QColor(0, 0, 255));
  checker.setPixelColor(3, 1, QColor(10, 20, 30, 80));
  const QColor mid = sampleSourceColor(checker, QSizeF(8, 4), QRectF(0, 0, 8, 4),
                                       QRectF(0, 0, 80, 40), QPointF(35, 15));
  const QColor right =
      sampleSourceColor(checker, QSizeF(8, 4), QRectF(1.5, 0, 5, 4),
                        QRectF(0, 0, 80, 40), QPointF(79, 5));
  const QColor faded =
      sampleSourceColor(checker, QSizeF(8, 4), QRectF(0, 0, 8, 4),
                        QRectF(0, 0, 80, 40), QPointF(35, 15));
  if (!mid.isValid() || right == QColor(0, 0, 255) || faded.alpha() != 255) {
    error = QStringLiteral("Eyedropper sampled outside the crop or kept alpha");
    return false;
  }
  return true;
}

/** Ctrl+wheel down zooms out below fit, to a 10% floor, and Ctrl+0 comes
 *  back to fit. */
bool runZoomOutCheck(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(255, 220, 40));
  capture.previewSize = capture.source.size();

  CaptureEditor editor(capture);
  editor.setSuppressSnapshots(true);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(650, 470), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(650, 470));
  application.processEvents();

  const auto ctrlWheel = [&](int deltaY) {
    QWheelEvent wheel(QPointF(400, 300), QPointF(400, 300), {}, {0, deltaY},
                      Qt::NoButton, Qt::ControlModifier, Qt::NoScrollPhase,
                      false);
    QApplication::sendEvent(&editor, &wheel);
    application.processEvents();
  };
  // A point just inside the fitted image's corner is bright yellow at fit
  // and stops being image once the view zooms out. Probed at the fit rect
  // measured before any zoom, so the spot is geometry-independent.
  const QPoint fitCorner =
      (editor.editImageRectForTest().topLeft() + QPointF(5, 5)).toPoint();
  const auto cornerIsImage = [&] {
    const QColor color = editor.grab().toImage().pixelColor(fitCorner);
    return color.red() > 200 && color.green() > 150 && color.blue() < 120;
  };
  if (!cornerIsImage()) {
    error = QStringLiteral("Zoom fixture corner was not image at fit");
    return false;
  }
  ctrlWheel(-120);
  if (cornerIsImage()) {
    error = QStringLiteral("Ctrl+wheel down did not zoom out below fit");
    return false;
  }
  for (int step = 0; step < 30; ++step)
    ctrlWheel(-120);
  if (cornerIsImage()) {
    error = QStringLiteral("Deep zoom out lost the floor");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_0, Qt::ControlModifier);
  application.processEvents();
  if (!cornerIsImage()) {
    error = QStringLiteral("Ctrl+0 did not return to fit from a zoom out");
    return false;
  }
  return true;
}

/** Outlined text renders a white halo around colored glyphs and survives
 *  the op log; plain text renders no halo. */
bool runTextOutlineCheck(QString &error) {
  CaptureData capture;
  capture.monitor.scale = 1.0;
  capture.monitor.pixelSize = {400, 200};
  capture.source = QImage(400, 200, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();

  Annotation text;
  text.kind = Annotation::Kind::Text;
  text.start = {30, 50};
  text.color = QColor(QStringLiteral("#ff375f"));
  text.size = 5;
  text.text = QStringLiteral("Ok");
  text.textBackground = TextBackground::Outline;

  const QRect band =
      annotationTextBounds(text).toAlignedRect().adjusted(-6, -6, 6, 6);
  const auto count = [&band](const QImage &frame, auto match) {
    int hits = 0;
    for (int y = band.top(); y <= band.bottom(); ++y)
      for (int x = band.left(); x <= band.right(); ++x)
        if (frame.rect().contains(x, y) && match(frame.pixelColor(x, y)))
          ++hits;
    return hits;
  };
  const auto halo = [](const QColor &c) {
    return c.red() >= 225 && c.green() >= 225 && c.blue() >= 225;
  };
  const auto glyph = [](const QColor &c) {
    return c.red() > 200 && c.green() < 120 && c.blue() < 140;
  };

  const QImage outlined = renderCapture(capture, QRectF(0, 0, 400, 200), {text},
                                        BackgroundStyle::None);
  if (count(outlined, halo) < 20) {
    error = QStringLiteral("Outlined text drew no white halo");
    return false;
  }
  if (count(outlined, glyph) < 20) {
    error = QStringLiteral("Outlined text lost its glyph color");
    return false;
  }
  text.textBackground = TextBackground::Plain;
  const QImage plain = renderCapture(capture, QRectF(0, 0, 400, 200), {text},
                                     BackgroundStyle::None);
  if (count(plain, halo) != 0) {
    error = QStringLiteral("Plain text grew a halo");
    return false;
  }

  // The style survives a save and load of the op log, so reopening a capture
  // does not quietly turn outlined text back into a pill.
  text.textBackground = TextBackground::Outline;
  text.id = 1;
  OperationLog log;
  Operation annotate;
  annotate.type = Operation::Type::Annotate;
  annotate.annotations = {text};
  log.ops.push_back(std::move(annotate));
  log.index = log.ops.size();
  log.nextId = 2;
  const QString logPath =
      QDir(QDir::tempPath()).filePath(QStringLiteral("outline-oplog.json"));
  OperationLog loaded;
  QString logError;
  if (!saveOperationLog(logPath, log, logError) ||
      !loadOperationLog(logPath, loaded, logError)) {
    QFile::remove(logPath);
    error = QStringLiteral("Op log with outlined text failed to round-trip: %1")
                .arg(logError);
    return false;
  }
  QFile::remove(logPath);
  if (loaded.ops.size() != 1 || loaded.ops.constFirst().annotations.isEmpty() ||
      loaded.ops.constFirst().annotations.constFirst().textBackground !=
          TextBackground::Outline) {
    error = QStringLiteral("Outlined text came back as a different style");
    return false;
  }
  return true;
}

/** The editor window mode config key and the windowed editor's sizing. */
bool runEditorWindowConfigCheck(QString &error) {
  const QString path =
      QDir(QDir::tempPath()).filePath(QStringLiteral("omasnap-editor-mode.conf"));
  const QString floatRule = editorFloatRuleScript(true);
  const QString tiledRule = editorFloatRuleScript(false);
  if (!floatRule.contains(QStringLiteral("float = true")) ||
      !floatRule.contains(QStringLiteral("center = true")) ||
      tiledRule.contains(QStringLiteral("float = true")) ||
      !tiledRule.contains(QStringLiteral("enabled = false")) ||
      !floatRule.contains(QStringLiteral("omasnap-editor-float")) ||
      !tiledRule.contains(QStringLiteral("omasnap-editor-float"))) {
    error = QStringLiteral("Editor float rule script is wrong");
    return false;
  }
  const auto writeConf = [&path, &error](const QString &body) {
    QFile file(path);
    if (file.open(QIODevice::WriteOnly | QIODevice::Truncate) &&
        file.write(body.toUtf8()) == body.toUtf8().size())
      return true;
    error = QStringLiteral("Could not write %1").arg(path);
    return false;
  };
  if (!writeConf(QStringLiteral("[editor]\nmode = window\n")))
    return false;
  const bool window = loadEditorWindowMode(path);
  if (!writeConf(QStringLiteral("[editor]\nmode = overlay\n")))
    return false;
  const bool overlay = loadEditorWindowMode(path);
  if (!writeConf(QStringLiteral("[output]\ndirectory = /tmp\n")))
    return false;
  const bool absent = loadEditorWindowMode(path);
  QFile::remove(path);
  const bool missing =
      loadEditorWindowMode(QStringLiteral("/nonexistent/omasnap.conf"));
  if (!window || overlay || absent || missing) {
    error = QStringLiteral("[editor] mode was not read as window-or-default");
    return false;
  }

  if (!writeConf(QStringLiteral("[editor]\nwindow = tiled\n")))
    return false;
  const bool tiled = loadEditorWindowFloating(path);
  if (!writeConf(QStringLiteral("[editor]\nwindow = floating\n")))
    return false;
  const bool floating = loadEditorWindowFloating(path);
  QFile::remove(path);
  const bool floatDefault =
      loadEditorWindowFloating(QStringLiteral("/nonexistent/omasnap.conf"));
  if (tiled || !floating || !floatDefault) {
    error = QStringLiteral("[editor] window was not read as floating-or-tiled");
    return false;
  }

  if (!writeConf(QStringLiteral("[editor]\nbackdrop = translucent\n")))
    return false;
  const bool translucent = loadEditorWindowBackdropOpaque(path);
  QFile::remove(path);
  const bool opaqueDefault =
      loadEditorWindowBackdropOpaque(QStringLiteral("/nonexistent/omasnap.conf"));
  if (translucent || !opaqueDefault) {
    error = QStringLiteral("[editor] backdrop was not read as opaque-or-not");
    return false;
  }

  // The window hugs the capture at 100% plus the measured chrome; only a
  // capture too large for the screen scales down, and the guide band is
  // whatever the entries need at the window's width.
  if (editorWindowSize(QSize(800, 600), QSize(2560, 1600), 100) !=
          QSize(928, 910) ||
      editorWindowSize(QSize(4000, 2000), QSize(2000, 1000), 100) !=
          QSize(1608, 900) ||
      editorWindowSize(QSize(100, 50), QSize(2000, 1000), 214) !=
          QSize(640, 474) ||
      editorWindowSize(QSize(5000, 5000), QSize(), 100) != QSize(1042, 1080)) {
    error = QStringLiteral("The windowed editor sized itself wrong");
    return false;
  }
  const QSize wide = hotkeyLegendAnchoredSize(editorHotkeyEntries(), 1300);
  const QSize narrow = hotkeyLegendAnchoredSize(editorHotkeyEntries(), 500);
  if (wide.height() != 100 || wide.width() > 1300 ||
      narrow.height() <= wide.height() || narrow.width() > 500) {
    error = QStringLiteral("The windowed editor sized itself wrong");
    return false;
  }
  return true;
}

/** The draft's native caret is hidden; QPlainTextEdit actually reads cursorWidth. */
bool runNativeCaretHiddenCheck(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(300, 200, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(Qt::white);
  capture.previewSize = capture.source.size();

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::File);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_T);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                    editor.toScreenPointForTest(QPointF(80, 80)).toPoint());
  application.processEvents();
  auto *draft = qobject_cast<QPlainTextEdit *>(QApplication::focusWidget());
  if (!draft) {
    error = QStringLiteral("Text draft did not open for the caret check");
    return false;
  }
  if (draft->cursorWidth() != 0) {
    error = QStringLiteral("Native caret width is %1, expected 0")
                .arg(draft->cursorWidth());
    return false;
  }
  editor.close();
  return true;
}

/** Input methods still get the draft's caret while the native one is hidden. */
bool runInputMethodCaretCheck(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(300, 200, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(Qt::white);
  capture.previewSize = capture.source.size();

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::File);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_T);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                    editor.toScreenPointForTest(QPointF(80, 80)).toPoint());
  application.processEvents();
  auto *draft = qobject_cast<QPlainTextEdit *>(QApplication::focusWidget());
  if (!draft) {
    error = QStringLiteral(
        "Text draft did not open for the input method caret check");
    return false;
  }
  // fcitx5's Qt plugin places its candidate window from this rectangle, and
  // QInputMethod leaves an invalid (zero-width) one in the draft's own
  // coordinates.
  const QRectF caret = QApplication::inputMethod()->cursorRectangle();
  const QRectF box(QPointF(draft->mapTo(&editor, QPoint(0, 0))),
                   QSizeF(draft->size()));
  if (!caret.isValid() || !box.intersects(caret)) {
    error = QStringLiteral(
                "Input method caret rectangle %1,%2 %3x%4 is not on the "
                "draft at %5,%6 %7x%8")
                .arg(caret.x())
                .arg(caret.y())
                .arg(caret.width())
                .arg(caret.height())
                .arg(box.x())
                .arg(box.y())
                .arg(box.width())
                .arg(box.height());
    return false;
  }
  editor.close();
  return true;
}

/** The draft's cream pill sits exactly where the committed pill lands. */
bool runDraftPillStaysPutCheck(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(Qt::white);
  capture.previewSize = capture.source.size();

  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(650, 470), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(650, 470));
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_T);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(180, 300));
  application.processEvents();
  auto *draft = qobject_cast<QPlainTextEdit *>(QApplication::focusWidget());
  if (!draft) {
    error = QStringLiteral("Text draft did not open for the pill check");
    return false;
  }
  QTest::keyClicks(draft, QStringLiteral("hug"));
  application.processEvents();

  // The pill is the only cream ink over a white capture, so its bounding box
  // before and after the committing click is the whole contract: any drift
  // means the background jumps when typing ends.
  const auto creamBounds = [](const QImage &frame, const QRect &region) {
    QRect bounds;
    for (int y = region.top(); y <= region.bottom(); ++y)
      for (int x = region.left(); x <= region.right(); ++x) {
        if (!frame.rect().contains(x, y))
          continue;
        const QColor color = frame.pixelColor(x, y);
        if (std::abs(color.red() - 248) <= 3 &&
            std::abs(color.green() - 245) <= 3 &&
            std::abs(color.blue() - 235) <= 3)
          bounds |= QRect(x, y, 1, 1);
      }
    return bounds;
  };
  const QRect wholeCanvas(0, 0, 800, 600);
  const QRect draftPill = creamBounds(editor.grab().toImage(), wholeCanvas);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(550, 200));
  application.processEvents();
  const QRect committedPill =
      creamBounds(editor.grab().toImage(), wholeCanvas);
  if (draftPill.isNull() || committedPill.isNull()) {
    error = QStringLiteral("Could not find the cream pill in a frame");
    return false;
  }
  if (std::abs(draftPill.left() - committedPill.left()) > 1 ||
      std::abs(draftPill.top() - committedPill.top()) > 1 ||
      std::abs(draftPill.right() - committedPill.right()) > 1 ||
      std::abs(draftPill.bottom() - committedPill.bottom()) > 1) {
    error = QStringLiteral("Pill moved on commit: draft %1,%2 %3x%4 vs %5,%6 %7x%8")
                .arg(draftPill.x()).arg(draftPill.y())
                .arg(draftPill.width()).arg(draftPill.height())
                .arg(committedPill.x()).arg(committedPill.y())
                .arg(committedPill.width()).arg(committedPill.height());
    return false;
  }

  // A draft typed toward the right edge wraps there while typing, and the
  // committed pill lands exactly on the wrapped draft's pill. The scan region
  // keeps the first annotation's pill out of the comparison.
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(350, 355));
  application.processEvents();
  draft = qobject_cast<QPlainTextEdit *>(QApplication::focusWidget());
  if (!draft) {
    error = QStringLiteral("Second text draft did not open");
    return false;
  }
  QTest::keyClicks(
      draft, QStringLiteral("wrap wrap wrap wrap wrap wrap wrap wrap wrap"));
  application.processEvents();
  const QRect wrapRegion(300, 330, 500, 230);
  const QRect wrappedDraftPill =
      creamBounds(editor.grab().toImage(), wrapRegion);
  const QFontMetricsF wrapMetrics(draft->font());
  if (wrappedDraftPill.height() < wrapMetrics.lineSpacing() * 1.6) {
    error = QStringLiteral("Draft did not wrap at the canvas edge while typing");
    return false;
  }
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(550, 150));
  application.processEvents();
  const QRect wrappedCommittedPill =
      creamBounds(editor.grab().toImage(), wrapRegion);
  if (std::abs(wrappedDraftPill.left() - wrappedCommittedPill.left()) > 1 ||
      std::abs(wrappedDraftPill.top() - wrappedCommittedPill.top()) > 1 ||
      std::abs(wrappedDraftPill.right() - wrappedCommittedPill.right()) > 1 ||
      std::abs(wrappedDraftPill.bottom() - wrappedCommittedPill.bottom()) > 1) {
    error = QStringLiteral(
                "Wrapped pill moved on commit: draft %1,%2 %3x%4 vs %5,%6 %7x%8")
                .arg(wrappedDraftPill.x()).arg(wrappedDraftPill.y())
                .arg(wrappedDraftPill.width()).arg(wrappedDraftPill.height())
                .arg(wrappedCommittedPill.x()).arg(wrappedCommittedPill.y())
                .arg(wrappedCommittedPill.width())
                .arg(wrappedCommittedPill.height());
    return false;
  }
  return true;
}

/** A text layer may grow past the source edge, where its real wrap handle
 *  remains reachable and can be dragged farther into the expanded canvas. */
bool runTextOverrunHandleCheck(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();

  for (const int widgetWidth : {1000, 500}) {
    CaptureEditor draft(capture, CaptureEditor::CaptureMode::Fullscreen);
    draft.setSuppressSnapshots(true);
    draft.resize(widgetWidth, 900);
    draft.show();
    application.processEvents();
    QTest::keyClick(&draft, Qt::Key_T);
    const QPoint at = draft.annotationPointToWidgetForTest(QPointF(775, 180)).toPoint();
    QTest::mouseClick(&draft, Qt::LeftButton, Qt::NoModifier, at);
    auto *input = qobject_cast<QPlainTextEdit *>(QApplication::focusWidget());
    if (!input) {
      error = QStringLiteral("Near-edge text fixture did not start a draft");
      return false;
    }
    QTest::keyClicks(input, QStringLiteral("near the right edge"));
    application.processEvents();
    if (input->document()->size().height() > 1.0) {
      error = QStringLiteral("An unbounded near-edge draft wrapped at a screen-pixel floor");
      return false;
    }
    QTest::keyClick(input, Qt::Key_Return, Qt::ControlModifier);
    if (draft.currentAnnotationsForTest().size() != 1 ||
        draft.currentAnnotationsForTest().constFirst().textWidth != 0.0) {
      error = QStringLiteral("Near-edge text changed its wrap rule on commit");
      return false;
    }
  }

  const QRectF selection(100, 100, 550, 370);
  const qreal ascent = QFontMetricsF(annotationTextFont(5.0)).ascent();
  Annotation text;
  text.kind = Annotation::Kind::Text;
  text.start = QPointF(500, 145 + ascent);
  text.text = QStringLiteral("wrap wrap wrap wrap wrap wrap wrap wrap wrap wrap");
  text.color = QColor(QStringLiteral("#ff375f"));
  text.size = 5;
  text.textWidth = 180.0;
  text.textBackground = TextBackground::Plain;
  text.id = 1;
  OperationLog log;
  Operation cropOp;
  cropOp.type = Operation::Type::Crop;
  cropOp.crop = selection;
  log.ops.push_back(cropOp);
  Operation annotate;
  annotate.type = Operation::Type::Annotate;
  annotate.annotations = {text};
  log.ops.push_back(std::move(annotate));
  log.index = log.ops.size();
  log.nextId = 2;

  for (const int width : {570, 420}) {
    Annotation label = text;
    label.start = {30, 90 + ascent};
    label.text = QStringLiteral("the quick brown fox jumps over the lazy dog");
    label.textBackground = TextBackground::Pill;
    Operation op;
    op.type = Operation::Type::Annotate;
    op.annotations = {label};
    OperationLog fractionalLog{{op}, 1, 2, 1, capture.previewSize};
    CaptureEditor fractional(capture, CaptureEditor::CaptureMode::File,
                              QuickOutputMode::None, fractionalLog);
    fractional.setSuppressSnapshots(true);
    fractional.resize(width, 900);
    fractional.show();
    application.processEvents();
    QTest::mouseClick(&fractional, Qt::LeftButton, Qt::NoModifier,
                      fractional.annotationPointToWidgetForTest(
                          annotationTextBounds(label).center()).toPoint());
    QTest::keyClick(&fractional, Qt::Key_Return);
    auto *input = qobject_cast<QPlainTextEdit *>(QApplication::focusWidget());
    if (!input) {
      error = QStringLiteral("Fractional wrapped text did not reopen");
      return false;
    }
    application.processEvents();
    QStringList draftLines;
    for (QTextBlock block = input->document()->begin(); block.isValid(); block = block.next()) {
      QTextLayout *layout = block.layout();
      for (int line = 0; line < layout->lineCount(); ++line) {
        const QTextLine visual = layout->lineAt(line);
        draftLines.push_back(block.text().mid(visual.textStart(), visual.textLength()));
      }
    }
    if (draftLines != annotationTextLines(label) || input->toPlainText() != label.text) {
      error = QStringLiteral("Fractional draft wrapping diverged from the logical layout");
      return false;
    }
    const auto cream = [](const QImage &image) {
      QRect bounds;
      for (int y = 0; y < image.height(); ++y)
        for (int x = 0; x < image.width(); ++x)
          if (image.pixelColor(x, y) == QColor(248, 245, 235))
            bounds |= QRect(x, y, 1, 1);
      return bounds;
    };
    const QRect draftPill = cream(fractional.grab().toImage());
    QTest::keyClick(input, Qt::Key_Return, Qt::ControlModifier);
    application.processEvents();
    const QRect committedPill = cream(fractional.grab().toImage());
    if (draftPill.isEmpty() ||
        (draftPill.topLeft() - committedPill.topLeft()).manhattanLength() > 2 ||
        (draftPill.bottomRight() - committedPill.bottomRight()).manhattanLength() > 2) {
      error = QStringLiteral("Fractional text pill moved on commit");
      return false;
    }
  }

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::File,
                       QuickOutputMode::None, log);
  editor.setSuppressSnapshots(true);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();

  const QRectF sourceFrame(QPointF(), selection.size());
  if (editor.currentCanvasForTest().right() <= sourceFrame.right()) {
    error = QStringLiteral("Text past the source edge did not grow the canvas");
    return false;
  }

  QTest::keyClick(&editor, Qt::Key_V);
  QTest::mouseClick(
      &editor, Qt::LeftButton, Qt::NoModifier,
      editor.annotationPointToWidgetForTest(annotationTextBounds(text).center())
          .toPoint());
  application.processEvents();
  if (editor.selectedCountForTest() != 1) {
    error = QStringLiteral("Text on the grown canvas could not be selected");
    return false;
  }

  const QPoint handleSpot = editor
                                .annotationPointToWidgetForTest(
                                    annotationTextBounds(text).bottomRight())
                                .toPoint();
  QTest::mouseMove(&editor, handleSpot, 20);
  application.processEvents();
  if (editor.cursor().shape() != Qt::SizeHorCursor) {
    error =
        QStringLiteral("Expanded text's real wrap handle was not reachable");
    return false;
  }

  // A tiny drag adjusts the stored constraint, even when the widest line
  // is noticeably narrower than that constraint.
  const qreal scaleBefore = editor.editScaleForTest();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, handleSpot);
  QTest::mouseMove(&editor, handleSpot + QPoint(3, 0), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      handleSpot + QPoint(3, 0));
  const qreal resizedWidth = editor.currentAnnotationsForTest().constFirst().textWidth;
  if (std::abs(resizedWidth - (text.textWidth + 3.0 / scaleBefore)) > 0.5) {
    error = QStringLiteral("A small text handle drag snapped its wrap width");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  const int operationsBefore = editor.operationIndex();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, handleSpot);
  const QPoint wayRight(std::min(editor.width() - 2, handleSpot.x() + 70),
                        handleSpot.y());
  QTest::mouseMove(&editor, wayRight, 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, wayRight);
  application.processEvents();
  const QVector<Operation> &operations = editor.operationLog();
  if (editor.operationIndex() != operationsBefore + 1 ||
      operations.constLast().type != Operation::Type::Patch ||
      operations.constLast().annotations.size() != 1 ||
      operations.constLast().annotations.constFirst().textWidth <=
          text.textWidth ||
      editor.currentCanvasForTest().right() <= sourceFrame.right()) {
    error = QStringLiteral("Dragging the off-canvas handle did not widen text "
                           "on the grown canvas");
    return false;
  }
  return true;
}

/** A multiline text layer grows the canvas downward, keeping its real
 *  bottom-right wrap handle reachable there. */
bool runTextVerticalOverrunHandleCheck(QApplication &application,
                                       QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();

  const QRectF selection(100, 100, 550, 370);
  Annotation text;
  text.kind = Annotation::Kind::Text;
  text.start = {80, 330};
  text.text = QStringLiteral("first line\nsecond line\nthird line");
  text.color = QColor(QStringLiteral("#ff375f"));
  text.size = 5;
  text.textWidth = 180.0;
  text.textBackground = TextBackground::Plain;
  text.id = 1;
  OperationLog log;
  Operation cropOp;
  cropOp.type = Operation::Type::Crop;
  cropOp.crop = selection;
  log.ops.push_back(cropOp);
  Operation annotate;
  annotate.type = Operation::Type::Annotate;
  annotate.annotations = {text};
  log.ops.push_back(std::move(annotate));
  log.index = log.ops.size();
  log.nextId = 2;

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::File,
                       QuickOutputMode::None, log);
  editor.setSuppressSnapshots(true);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();

  if (editor.currentCanvasForTest().bottom() <= selection.height()) {
    error = QStringLiteral("Multiline text did not grow the canvas downward");
    return false;
  }

  QTest::keyClick(&editor, Qt::Key_V);
  QTest::mouseClick(
      &editor, Qt::LeftButton, Qt::NoModifier,
      editor.annotationPointToWidgetForTest(annotationTextBounds(text).center())
          .toPoint());
  application.processEvents();
  if (editor.selectedCountForTest() != 1) {
    error = QStringLiteral("Vertically overrun text could not be selected");
    return false;
  }

  const QPoint handleSpot = editor
                                .annotationPointToWidgetForTest(
                                    annotationTextBounds(text).bottomRight())
                                .toPoint();
  QTest::mouseMove(&editor, handleSpot, 20);
  application.processEvents();
  if (editor.cursor().shape() != Qt::SizeHorCursor) {
    error = QStringLiteral("Text below the source lost its real wrap handle");
    return false;
  }

  const int operationsBefore = editor.operationLog().size();
  const QPoint inward(std::max(0, handleSpot.x() - 70), handleSpot.y());
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, handleSpot);
  QTest::mouseMove(&editor, inward, 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, inward);
  application.processEvents();
  const QVector<Operation> &operations = editor.operationLog();
  if (operations.size() != operationsBefore + 1 ||
      operations.constLast().type != Operation::Type::Patch ||
      operations.constLast().annotations.size() != 1 ||
      operations.constLast().annotations.constFirst().textWidth >=
          text.textWidth) {
    error = QStringLiteral(
        "Dragging the rescued vertical handle did not resize text inward");
    return false;
  }
  return true;
}

/** The view holds still while a text draft is open. */
bool runDraftViewLockCheck(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  {
    QPainter painter(&capture.source);
    for (int y = 0; y < 600; y += 20)
      for (int x = 0; x < 800; x += 20)
        painter.fillRect(QRect(x, y, 20, 20), ((x + y) / 20) % 2 == 0
                                                  ? QColor(24, 32, 48)
                                                  : QColor(96, 128, 176));
  }
  capture.previewSize = capture.source.size();

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::File);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();

  const auto ctrlWheel = [&] {
    QWheelEvent wheel(QPointF(400, 300), QPointF(400, 300), {}, {0, 120},
                      Qt::NoButton, Qt::ControlModifier, Qt::NoScrollPhase,
                      false);
    QApplication::sendEvent(&editor, &wheel);
    application.processEvents();
  };
  const QRectF image = editor.editImageRectForTest();
  const QRect sample(qRound(image.left() + 20), qRound(image.bottom() - 80),
                     200, 40);
  const auto grab = [&] { return editor.grab().toImage().copy(sample); };

  ctrlWheel();
  ctrlWheel();
  ctrlWheel();
  QTest::keyClick(&editor, Qt::Key_T);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                    editor.toScreenPointForTest(QPointF(400, 200)).toPoint());
  application.processEvents();
  QWidget *draft = QApplication::focusWidget();
  if (!draft) {
    error = QStringLiteral("Text draft did not open for the view-lock check");
    return false;
  }
  QTest::keyClicks(draft, QStringLiteral("hold"));
  application.processEvents();

  const QImage before = grab();
  ctrlWheel();
  if (grab() != before) {
    error = QStringLiteral("Zooming during a text draft moved the view");
    return false;
  }
  QTest::mousePress(&editor, Qt::MiddleButton, Qt::NoModifier, QPoint(400, 300));
  QTest::mouseMove(&editor, QPoint(460, 350), 20);
  QTest::mouseRelease(&editor, Qt::MiddleButton, Qt::NoModifier,
                      QPoint(460, 350));
  application.processEvents();
  if (grab() != before) {
    error = QStringLiteral("Panning during a text draft moved the view");
    return false;
  }

  const QImage committed = grab();
  ctrlWheel();
  if (grab() == committed) {
    error = QStringLiteral("The view stayed locked after the text committed");
    return false;
  }
  editor.close();
  return true;
}

/** `--file` and `--pin` read a same-name .json beside the image as its
 *  operation log. Another program's report.json beside report.png is not
 *  one: the image must still open (plain), and so must editing its pin.
 *  omasnap's own log there is still restored, and a broken one still fails. */
bool runForeignSidecarChecks(QString &error) {
  const QTemporaryDir files;
  const QTemporaryDir runtime;
  if (!files.isValid() || !runtime.isValid()) {
    error = QStringLiteral("Could not create the sidecar fixture folders");
    return false;
  }
  const QByteArray previousRuntime = qgetenv("XDG_RUNTIME_DIR");
  qputenv("XDG_RUNTIME_DIR", QFile::encodeName(runtime.path()));
  const auto restoreRuntime = qScopeGuard([previousRuntime] {
    if (previousRuntime.isNull())
      qunsetenv("XDG_RUNTIME_DIR");
    else
      qputenv("XDG_RUNTIME_DIR", previousRuntime);
  });
  QImage image(400, 300, QImage::Format_RGB32);
  image.fill(QColor(30, 60, 90));
  const QDir folder(files.path());
  const auto writeBytes = [](const QString &path, const QByteArray &bytes) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
  };
  struct Foreign {
    const char *name;
    QByteArray json;
  };
  for (const Foreign &foreign : {
           Foreign{"report", "{\"title\":\"quarterly report\",\"rows\":3}\n"},
           Foreign{"list", "[1, 2, 3]\n"},
           Foreign{"delta", "{\"ops\":[{\"insert\":\"hello\\n\"}]}\n"}}) {
    const QString png =
        folder.filePath(QString::fromLatin1(foreign.name) + QStringLiteral(".png"));
    if (!image.save(png) || !writeBytes(operationLogPath(png), foreign.json)) {
      error = QStringLiteral("Could not write the foreign sidecar fixture");
      return false;
    }
    OperationLog log;
    QString loadError;
    if (!loadSidecarOperationLog(png, log, loadError) || !log.ops.isEmpty() ||
        log.previewSize.isValid()) {
      error = QStringLiteral("An unrelated %1.json stopped %1.png from opening: %2")
                  .arg(QString::fromLatin1(foreign.name), loadError);
      return false;
    }
    QString pinError;
    if (!copyPinDocument(png, pinError)) {
      error = QStringLiteral("An unrelated %1.json stopped editing a pin of "
                             "%1.png: %2")
                  .arg(QString::fromLatin1(foreign.name), pinError);
      return false;
    }
  }
  // omasnap's own log beside an image is still restored...
  const QString own = folder.filePath(QStringLiteral("own.png"));
  OperationLog ownLog;
  ownLog.previewSize = {200, 150};
  QString saveError;
  if (!image.save(own) ||
      !saveOperationLog(operationLogPath(own), ownLog, saveError)) {
    error = QStringLiteral("Could not write the omasnap sidecar fixture: %1")
                .arg(saveError);
    return false;
  }
  OperationLog restored;
  QString loadError;
  if (!loadSidecarOperationLog(own, restored, loadError) ||
      restored.previewSize != QSize(200, 150)) {
    error = QStringLiteral("omasnap's own sidecar log was not restored: %1")
                .arg(loadError);
    return false;
  }
  // ...and a broken one is still reported rather than silently dropped.
  const QString broken = folder.filePath(QStringLiteral("broken.png"));
  if (!image.save(broken) ||
      !writeBytes(operationLogPath(broken),
                  "{\"version\":1,\"index\":1,\"ops\":[{\"type\":\"background\","
                  "\"style\":\"no-such-style\"}]}\n")) {
    error = QStringLiteral("Could not write the broken sidecar fixture");
    return false;
  }
  OperationLog brokenLog;
  if (loadSidecarOperationLog(broken, brokenLog, loadError)) {
    error = QStringLiteral("A broken omasnap sidecar log was silently ignored");
    return false;
  }
  // So is one cut short or emptied, which no longer parses as JSON, and one
  // from another version of omasnap.
  for (const Foreign &damaged : {
           Foreign{"truncated",
                   "{\"version\":1,\"index\":1,\"ops\":[{\"type\":\"annot"},
           Foreign{"empty", ""},
           Foreign{"newer", "{\"version\":2,\"index\":0,\"ops\":[]}\n"}}) {
    const QString png =
        folder.filePath(QString::fromLatin1(damaged.name) + QStringLiteral(".png"));
    if (!image.save(png) || !writeBytes(operationLogPath(png), damaged.json)) {
      error = QStringLiteral("Could not write the damaged sidecar fixture");
      return false;
    }
    OperationLog damagedLog;
    QString damagedError;
    if (loadSidecarOperationLog(png, damagedLog, damagedError) ||
        damagedError.isEmpty()) {
      error = QStringLiteral("A %1 omasnap sidecar log was silently ignored")
                  .arg(QString::fromLatin1(damaged.name));
      return false;
    }
  }
  return true;
}

/** Handing a live edit to the other presentation keeps everything: the
 *  selection, the layers, and the undo history survive the round trip
 *  through the handoff document and file mode. */
bool runPinEditorReturnChecks(QApplication &application, QString &error) {
  QTemporaryDir files;
  const QByteArray previousRuntime = qgetenv("XDG_RUNTIME_DIR");
  qputenv("XDG_RUNTIME_DIR", QFile::encodeName(files.path()));
  const auto restoreRuntime = qScopeGuard([previousRuntime] {
    if (previousRuntime.isNull())
      qunsetenv("XDG_RUNTIME_DIR");
    else
      qputenv("XDG_RUNTIME_DIR", previousRuntime);
  });
  QImage source(1600, 1200, QImage::Format_ARGB32_Premultiplied);
  source.fill(QColor(QStringLiteral("#203040")));
  const QString original = files.filePath(QStringLiteral("capture.png"));
  OperationLog originalLog;
  originalLog.previewSize = {800, 600};
  if (!source.save(original) ||
      !saveOperationLog(operationLogPath(original), originalLog, error))
    return false;
  const auto settled = [](auto ready) {
    QElapsedTimer timer;
    timer.start();
    while (!ready() && timer.elapsed() < 5000)
      QTest::qWait(10);
    return ready();
  };
  const auto samePixels = [](const QImage &first, const QImage &second) {
    return first.convertToFormat(QImage::Format_ARGB32) ==
           second.convertToFormat(QImage::Format_ARGB32);
  };
  enum class Dismissal { Escape, SuperW, Compositor, Forwarded };
  struct DismissalCase { bool windowed; Dismissal dismissal; };
  for (const auto &[windowed, dismissal] : {
           DismissalCase{false, Dismissal::Escape}, {true, Dismissal::Escape},
           {false, Dismissal::SuperW}, {true, Dismissal::SuperW},
           {false, Dismissal::Compositor}, {true, Dismissal::Compositor},
           {false, Dismissal::Forwarded}}) {
    const auto dismiss = [&](CaptureEditor &editor, QWidget *input = nullptr) {
      if (dismissal == Dismissal::Compositor) {
        // A Close sent to QWindow (outside QWindow::close()) becomes a
        // spontaneous QWidget close, exactly like the compositor's request.
        QCloseEvent close;
        QCoreApplication::sendEvent(editor.windowHandle(), &close);
        return !close.isAccepted();
      }
      if (dismissal == Dismissal::Forwarded)
        return dismissActiveOverlay();
      QTest::keyClick(input ? input : &editor,
                      dismissal == Dismissal::Escape ? Qt::Key_Escape : Qt::Key_W,
                      dismissal == Dismissal::Escape ? Qt::NoModifier : Qt::MetaModifier);
      return true;
    };
    auto pin = copyPinDocument(original, error);
    if (!pin)
      return false;
    const QString documentPath = pin->path();
    const QString previewPath = pin->previewPath();
    QImage expected;
    CaptureData capture;
    describeFileCapture(capture, source, originalLog);
    {
      CaptureEditor editor(capture, CaptureEditor::CaptureMode::File,
                            QuickOutputMode::None, originalLog);
      editor.setPinDocument(std::make_shared<PinSnapshotFile>(documentPath));
      editor.setWindowedPresentation(windowed);
      std::unique_ptr<OverlayDismissal> overlayDismissal;
      if (dismissal == Dismissal::Forwarded)
        overlayDismissal = std::make_unique<OverlayDismissal>(editor);
      editor.resize(1000, 800);
      editor.show();
      application.processEvents();
      QTest::keyClick(&editor, Qt::Key_R);
      const QPoint start = editor.annotationPointToWidgetForTest({70, 80}).toPoint();
      const QPoint end = editor.annotationPointToWidgetForTest({240, 190}).toPoint();
      QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, start);
      QTest::mouseMove(&editor, end, 10);
      QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, end);
      if (editor.annotationCountForTest() != 1) {
        error = QStringLiteral("Pin return fixture did not draw its rectangle");
        return false;
      }
      expected = editor.renderCurrentOutput();
      if (!dismiss(editor) || !settled([&] { return !editor.isVisible(); }) ||
          !samePixels(QImage(previewPath), expected) ||
          !samePixels(QImage(documentPath), source)) {
        error = QStringLiteral("Editor dismissal %1 did not return an edited preview with an intact source")
                    .arg(static_cast<int>(dismissal));
        return false;
      }
      if (dismissActiveOverlay()) {
        error = QStringLiteral("The closed overlay still intercepted pin close requests");
        return false;
      }
    }
    OperationLog edited;
    if (!loadOperationLog(operationLogPath(documentPath), edited, error))
      return false;
    {
      CaptureEditor reopened(capture, CaptureEditor::CaptureMode::File,
                              QuickOutputMode::None, edited);
      reopened.setPinDocument(std::make_shared<PinSnapshotFile>(documentPath));
      reopened.setWindowedPresentation(windowed);
      std::unique_ptr<OverlayDismissal> overlayDismissal;
      if (dismissal == Dismissal::Forwarded)
        overlayDismissal = std::make_unique<OverlayDismissal>(reopened);
      reopened.resize(1000, 800);
      reopened.show();
      application.processEvents();
      if (reopened.annotationCountForTest() != 1 ||
          !samePixels(reopened.renderCurrentOutput(), expected) ||
          reopened.captureData().previewSize != QSize(800, 600)) {
        error = QStringLiteral("Reopening a pin lost its edits or Retina scale");
        return false;
      }
      QTest::keyClick(&reopened, Qt::Key_Z, Qt::ControlModifier);
      if (reopened.annotationCountForTest() != 0 ||
          !samePixels(reopened.renderCurrentOutput(), source)) {
        error = QStringLiteral("A returned pin's annotation was baked into its source");
        return false;
      }
      QTest::keyClick(&reopened, Qt::Key_Z, Qt::ControlModifier | Qt::ShiftModifier);
      if (!samePixels(reopened.renderCurrentOutput(), expected)) {
        error = QStringLiteral("A returned pin lost redo history");
        return false;
      }
      QTest::keyClick(&reopened, Qt::Key_T);
      QTest::mouseClick(&reopened, Qt::LeftButton, Qt::NoModifier,
                        reopened.annotationPointToWidgetForTest({320, 250}).toPoint());
      auto *input = qobject_cast<QPlainTextEdit *>(QApplication::focusWidget());
      if (!input) {
        error = QStringLiteral("Pin return fixture did not open its text draft");
        return false;
      }
      QTest::keyClicks(input, QStringLiteral("Keep this label"));
      if (!dismiss(reopened, input) || !settled([&] { return !reopened.isVisible(); }) ||
          reopened.annotationCountForTest() != 2 ||
          !samePixels(QImage(previewPath), reopened.renderCurrentOutput())) {
        error = QStringLiteral("Editor dismissal %1 while typing lost the label or left the editor open")
                    .arg(static_cast<int>(dismissal));
        return false;
      }
    }
    if (!loadOperationLog(operationLogPath(documentPath), edited, error))
      return false;
    QStringList handoff;
    {
      CaptureEditor editor(capture, CaptureEditor::CaptureMode::File,
                            QuickOutputMode::None, edited);
      editor.setPinDocument(std::make_shared<PinSnapshotFile>(documentPath));
      editor.setWindowedPresentation(windowed);
      editor.resize(1000, 800);
      editor.show();
      editor.setProcessLauncherForTest([&](const QString &, const QStringList &arguments) {
        handoff = arguments;
        return true;
      });
      QTest::keyClick(&editor, Qt::Key_W);
      if (!settled([&] { return !editor.isVisible(); }) ||
          handoff.value(handoff.indexOf(QStringLiteral("--pin-document")) + 1) != documentPath) {
        error = QStringLiteral("Changing editor presentation lost the originating pin");
        return false;
      }
    }
    QCommandLineParser parser;
    configureCaptureCommandLine(parser, true);
    if (!parser.parse(QStringList{QStringLiteral("omasnap")} + handoff)) {
      error = parser.errorText();
      return false;
    }
    const QString handoffPath = parser.value(QStringLiteral("file"));
    QImage handedSource(handoffPath);
    if (!loadOperationLog(operationLogPath(handoffPath), edited, error) ||
        !removeEditorHandoff(handoffPath, parser.value(QStringLiteral("handoff-token"))))
      return false;
    describeFileCapture(capture, handedSource, edited);
    {
      CaptureEditor editor(capture, CaptureEditor::CaptureMode::File,
                            QuickOutputMode::None, edited);
      editor.setPinDocument(std::make_shared<PinSnapshotFile>(documentPath));
      editor.setWindowedPresentation(!windowed);
      editor.resize(1000, 800);
      editor.show();
      QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
      QTest::keyClick(&editor, Qt::Key_Escape);
      if (!settled([&] { return !editor.isVisible(); }) ||
          !samePixels(QImage(previewPath), expected)) {
        error = QStringLiteral("Returning from the other presentation lost the edit history");
        return false;
      }
    }
    pin.reset();
    if (QFile::exists(documentPath) || QFile::exists(operationLogPath(documentPath)) ||
        QFile::exists(previewPath) || QFile::exists(operationLogPath(previewPath))) {
      error = QStringLiteral("Closing a pin left its edited document behind");
      return false;
    }
  }
  // A failed return must leave the editor available to retry. Closing the
  // originating pin meanwhile must not remove the editor's source underneath it.
  auto pin = copyPinDocument(original, error);
  if (!pin)
    return false;
  const QString documentPath = pin->path();
  const QString previewPath = pin->previewPath();
  {
    CaptureData capture;
    describeFileCapture(capture, source, originalLog);
    CaptureEditor editor(capture, CaptureEditor::CaptureMode::File,
                          QuickOutputMode::None, originalLog);
    editor.setPinDocument(std::make_shared<PinSnapshotFile>(documentPath));
    editor.resize(1000, 800);
    editor.show();
    QDir().mkdir(previewPath);
    QTest::keyClick(&editor, Qt::Key_Escape);
    if (!settled([&] { return editor.isEnabled(); }) || !editor.isVisible()) {
      error = QStringLiteral("A failed pin return dismissed the editor instead of allowing retry");
      return false;
    }
    QDir().rmdir(previewPath);
    pin.reset();
    if (!QFile::exists(documentPath)) {
      error = QStringLiteral("Closing a pin removed the annotator's source");
      return false;
    }
    QTest::keyClick(&editor, Qt::Key_Escape);
    if (!settled([&] { return !editor.isVisible(); })) {
      error = QStringLiteral("Pin return did not recover after a failed save");
      return false;
    }
  }
  OperationLog unchanged;
  if (QFile::exists(documentPath) || QFile::exists(previewPath) ||
      !samePixels(QImage(original), source) ||
      !loadOperationLog(operationLogPath(original), unchanged, error) ||
      !unchanged.ops.isEmpty() || unchanged.previewSize != originalLog.previewSize) {
    error = QStringLiteral("Pin editing changed the user's original file or leaked its working copy");
    return false;
  }
  return true;
}

bool runEditorHandoffRoundTrip(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {1600, 1200};
  capture.monitor.scale = 2.0;
  capture.source = QImage(1600, 1200, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(Qt::white);
  capture.previewSize = QSize(800, 600);

  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(650, 470), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(650, 470));
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_R);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(200, 200));
  QTest::mouseMove(&editor, QPoint(300, 260), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(300, 260));
  application.processEvents();
  if (editor.annotationCountForTest() != 1) {
    error = QStringLiteral("Handoff fixture did not draw its rectangle");
    return false;
  }

  if (!editor.waitForSnapshot())
    return false;
  QPromise<bool> slowSnapshot;
  slowSnapshot.start();
  editor.setSnapshotFutureForTest(slowSnapshot.future());
  QTest::keyClick(&editor, Qt::Key_V);
  const Annotation beforeNudge = editor.currentAnnotationsForTest().constFirst();
  const QPoint hit = editor.annotationPointToWidgetForTest(beforeNudge.start).toPoint();
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, hit);
  QTest::keyClick(&editor, Qt::Key_Right);
  const Annotation nudged = editor.currentAnnotationsForTest().constFirst();
  if (nudged.start == beforeNudge.start) {
    error = QStringLiteral("Handoff fixture did not nudge its rectangle");
    return false;
  }
  QString path;
  QStringList launchArguments;
  editor.setProcessLauncherForTest([&](const QString &, const QStringList &arguments) {
    launchArguments = arguments;
    path = arguments.at(1);
    return true;
  });
  QTest::keyClick(&editor, Qt::Key_W);
  QTest::qWait(30);
  if (!path.isEmpty()) {
    slowSnapshot.addResult(true);
    slowSnapshot.finish();
    error = QStringLiteral("Handoff launched before pending persistence completed");
    return false;
  }
  slowSnapshot.addResult(true);
  slowSnapshot.finish();
  for (int attempt = 0; attempt < 500 && editor.isVisible(); ++attempt)
    QTest::qWait(10);
  const QString token = launchArguments.value(7);
  if (editor.isVisible() || path.isEmpty() || token.size() != 32 ||
      launchArguments != QStringList{QStringLiteral("--file"), path,
                                      QStringLiteral("--editor"), QStringLiteral("window"),
                                      QStringLiteral("--handoff-monitor"), QStringLiteral("TEST"),
                                      QStringLiteral("--handoff-token"), token}) {
    error = QStringLiteral("W did not launch the window presentation asynchronously");
    return false;
  }
  // The same parser chooses the shell before QApplication and validates it
  // afterward, including equals syntax, normalization, and last-value wins.
  const QList<QStringList> windowArguments{
      launchArguments,
      launchArguments + QStringList{QStringLiteral("-platformtheme"), QStringLiteral("gtk3")},
      launchArguments + QStringList{QStringLiteral("-platform"), QStringLiteral("offscreen")},
      {QStringLiteral("--file=") + path, QStringLiteral("--editor=WINDOW")},
      {path, QStringLiteral("--editor=overlay"), QStringLiteral("--editor"), QStringLiteral(" window ")}};
  for (const QStringList &arguments : windowArguments) {
    QCommandLineParser parser;
    configureCaptureCommandLine(parser, true);
    if (!parser.parse(QStringList{QStringLiteral("omasnap")} + arguments) ||
        !windowedEditorRequested(parser, false)) {
      error = QStringLiteral("Handoff argv selected the wrong Wayland shell");
      return false;
    }
  }
  QCommandLineParser overlayParser;
  configureCaptureCommandLine(overlayParser);
  if (!overlayParser.parse({QStringLiteral("omasnap"), path,
                            QStringLiteral("--editor=window"), QStringLiteral("--editor=OVERLAY")}) ||
      windowedEditorRequested(overlayParser, true)) {
    error = QStringLiteral("Repeated editor options did not use the final value");
    return false;
  }
  const QString logPath = operationLogPath(path);
  const auto cleanup = [&] {
    QFile::remove(path);
    QFile::remove(logPath);
  };
  if (!path.contains(QStringLiteral("edit-"))) {
    cleanup();
    error = QStringLiteral("Handoff document has no private edit- name");
    return false;
  }

  QImage image(path);
  OperationLog log;
  if (image.isNull() || !loadOperationLog(logPath, log, error)) {
    cleanup();
    return false;
  }
  if (removeEditorHandoff(path, QString(32, QLatin1Char('0'))) ||
      !QFile::exists(path) || !QFile::exists(logPath)) {
    error = QStringLiteral("An incorrect handoff token removed the working document");
    return false;
  }
  if (!removeEditorHandoff(path, token) || QFile::exists(path) || QFile::exists(logPath) ||
      QFile::exists(path + QStringLiteral(".handoff"))) {
    error = QStringLiteral("Consumed handoff files were not removed");
    return false;
  }
  QTemporaryDir ordinary;
  const QString ordinaryPath = ordinary.filePath(QStringLiteral("edit-123-0123456789abcdef.png"));
  image.save(ordinaryPath);
  if (removeEditorHandoff(ordinaryPath, token) || !QFile::exists(ordinaryPath)) {
    error = QStringLiteral("Handoff cleanup removed an ordinary image");
    return false;
  }
  // Matching the runtime directory and generated name is not ownership.
  const QString lookalike = editorHandoffPath();
  if (!image.save(lookalike) || !saveOperationLog(operationLogPath(lookalike), log, error))
    return false;
  const bool kept = !removeEditorHandoff(lookalike, token) && QFile::exists(lookalike) &&
                    QFile::exists(operationLogPath(lookalike));
  QFile::remove(lookalike);
  QFile::remove(operationLogPath(lookalike));
  if (!kept) {
    error = QStringLiteral("Handoff cleanup removed an ordinary runtime image");
    return false;
  }
  CaptureData reopened;
  describeFileCapture(reopened, std::move(image), log);
  CaptureEditor window(reopened, CaptureEditor::CaptureMode::File,
                       QuickOutputMode::None, log);
  window.setWindowedPresentation(true);
  window.setSuppressSnapshots(true);
  window.resize(800, 600);
  window.show();
  application.processEvents();
  if (window.currentSelection() != QRectF(100, 100, 550, 370)) {
    cleanup();
    error = QStringLiteral("The selection did not survive the handoff");
    return false;
  }
  if (window.annotationCountForTest() != 1) {
    cleanup();
    error = QStringLiteral("The annotation did not survive the handoff");
    return false;
  }
  if (window.currentAnnotationsForTest().constFirst().start != nudged.start) {
    cleanup();
    error = QStringLiteral("Handoff lost the pending keyboard nudge");
    return false;
  }
  QTest::keyClick(&window, Qt::Key_Z, Qt::ControlModifier);
  if (window.currentAnnotationsForTest().constFirst().start != beforeNudge.start) {
    cleanup();
    error = QStringLiteral("Handoff nudge did not remain undoable");
    return false;
  }
  QTest::keyClick(&window, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (window.annotationCountForTest() != 0) {
    cleanup();
    error = QStringLiteral("The undo history did not survive the handoff");
    return false;
  }
  for (const auto mode : {CaptureEditor::CaptureMode::Fullscreen,
                          CaptureEditor::CaptureMode::Scroll,
                          CaptureEditor::CaptureMode::Smart}) {
    const bool pickerShortcut = mode == CaptureEditor::CaptureMode::Smart;
    CaptureEditor automatic(capture, mode,
                            pickerShortcut ? QuickOutputMode::CopyAndPreview
                                           : QuickOutputMode::None,
                            {}, nullptr, true);
    QString automaticPath;
    automatic.setProcessLauncherForTest([&](const QString &, const QStringList &arguments) {
      if (arguments.size() < 4 || arguments.at(0) != QStringLiteral("--file") ||
          arguments.at(2) != QStringLiteral("--editor") ||
          arguments.at(3) != QStringLiteral("window"))
        return false;
      automaticPath = arguments.at(1);
      return true;
    });
    automatic.resize(800, 600);
    automatic.show();
    if (pickerShortcut) {
      QTest::keyClick(&automatic, Qt::Key_E);
      QTest::keyClick(&automatic, Qt::Key_A, Qt::ControlModifier);
    }
    if (mode == CaptureEditor::CaptureMode::Scroll) {
      application.processEvents();
      if (!automaticPath.isEmpty()) {
        error = QStringLiteral("Scroll handed off before stitching completed");
        return false;
      }
      automatic.adoptStitchedForTest(capture.source);
    }
    for (int attempt = 0; attempt < 500 && automatic.isVisible(); ++attempt)
      QTest::qWait(10);
    if (automatic.isVisible() || automaticPath.isEmpty()) {
      error = QStringLiteral("Configured window handoff missed a capture or annotation shortcut");
      return false;
    }
    QFile::remove(automaticPath);
    QFile::remove(operationLogPath(automaticPath));
    QFile::remove(automaticPath + QStringLiteral(".handoff"));
  }
  cleanup();
  return true;
}

/** Checks that clicking away commits in-progress text instead of losing it. */
bool runTextClickAwayCommitCheck(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();

  const QString snapshotPath = temporarySnapshotPath();
  const QRectF selection(100, 100, 550, 370);
  const qreal ascent = QFontMetricsF(annotationTextFont(5.0)).ascent();
  const auto textAnnotation = [&ascent](const QPointF &origin,
                                        const QString &value) {
    Annotation text;
    text.kind = Annotation::Kind::Text;
    text.start = origin + QPointF(0, ascent);
    text.text = value;
    text.color = QColor(QStringLiteral("#ff375f"));
    text.size = 5.0;
    return text;
  };
  CaptureEditor editor(capture);
  const auto snapshotMatches = [&editor, &snapshotPath](const QImage &expected) {
    return !expected.isNull() &&
           flushedSnapshot(editor, snapshotPath)
                   .convertToFormat(expected.format()) == expected;
  };
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(650, 470), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(650, 470));
  application.processEvents();
  // Screen points computed from the real image geometry, not hand-picked
  // literals: robust to the toolbar's own layout, which this click has to
  // land through regardless of how tall it currently is.
  const QPointF imageOrigin = editor.editImageRectForTest().topLeft();
  const qreal editScale = editor.editScaleForTest();
  const auto toScreen = [&](const QPointF &annotationPoint) {
    return (imageOrigin + annotationPoint * editScale).toPoint();
  };

  QTest::keyClick(&editor, Qt::Key_T);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, toScreen({175, 100}));
  application.processEvents();
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, toScreen({125, 280}));
  application.processEvents();
  if (!snapshotMatches(
          renderCapture(capture, selection, {}, BackgroundStyle::None))) {
    error = QStringLiteral("Clicking away from empty text added an annotation");
    return false;
  }

  const Annotation clicked =
      textAnnotation({125, 280}, QStringLiteral("Clicked\naway"));
  QWidget *inlineEditor = QApplication::focusWidget();
  QTest::keyClicks(inlineEditor, QStringLiteral("Clicked"));
  QTest::keyClick(inlineEditor, Qt::Key_Return, Qt::ShiftModifier);
  application.processEvents();
  if (QApplication::focusWidget() != inlineEditor ||
      editor.annotationCountForTest() != 0) {
    error = QStringLiteral(
        "Shift+Enter committed text instead of starting a new line");
    return false;
  }
  const auto *multilineEditor = qobject_cast<QPlainTextEdit *>(inlineEditor);
  if (!multilineEditor ||
      multilineEditor->toPlainText() != QStringLiteral("Clicked\n") ||
      multilineEditor->verticalScrollBar()->value() != 0 ||
      multilineEditor->viewport()->height() <
          multilineEditor->fontMetrics().lineSpacing() * 2) {
    error = QStringLiteral("First Enter hid the existing line or clipped the editor");
    return false;
  }
  QTest::keyClicks(inlineEditor, QStringLiteral("away"));
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, toScreen({325, 180}));
  application.processEvents();
  if (!snapshotMatches(
          renderCapture(capture, selection, {clicked}, BackgroundStyle::None))) {
    error = QStringLiteral("Clicking the canvas discarded multiline text");
    return false;
  }

  const Annotation toolbar =
      textAnnotation({325, 180}, QStringLiteral("Toolbar"));
  // The committing click above did only that; a second click opens the next
  // editor, with the text tool still armed.
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                    toScreen({325, 180}));
  application.processEvents();
  // The arrow button sits in the spaced toolbar above the capture.
  QTest::keyClicks(QApplication::focusWidget(), toolbar.text);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                    editor.toolbarButtonCenterForTest(QStringLiteral("tool-arrow")));
  QTest::mouseMove(&editor, toScreen({275, 120}), 10);
  application.processEvents();
  if (!snapshotMatches(renderCapture(capture, selection, {clicked, toolbar},
                                     BackgroundStyle::None)) ||
      editor.cursor().shape() != Qt::CrossCursor) {
    error = QStringLiteral("Clicking the toolbar discarded in-progress text");
    return false;
  }
  editor.close();
  return true;
}

/**
 * Enter commits a one-line label, reopens a selected one, and walks the lines
 * of a dragged box before committing on its last; Esc commits but keeps the
 * label selected so Backspace removes it.
 */
bool runTextEnterSemanticsCheck(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();

  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(650, 470), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(650, 470));
  application.processEvents();

  const auto inlineEditor = [] {
    return qobject_cast<QPlainTextEdit *>(QApplication::focusWidget());
  };

  // A click places a one-line label: Enter commits it and the tool stays.
  QTest::keyClick(&editor, Qt::Key_T);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(300, 220));
  application.processEvents();
  if (!inlineEditor()) {
    error = QStringLiteral("Text click did not open the inline editor");
    return false;
  }
  QTest::keyClicks(inlineEditor(), QStringLiteral("One"));
  QTest::keyClick(inlineEditor(), Qt::Key_Return);
  application.processEvents();
  if (inlineEditor() || editor.annotationCountForTest() != 1 ||
      editor.armedToolForTest() != CaptureEditor::Tool::Text ||
      editor.selectedCountForTest() != 0) {
    error = QStringLiteral("Enter did not commit a one-line label");
    return false;
  }

  // Esc commits too, but leaves the label selected so Backspace removes it.
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(300, 320));
  application.processEvents();
  if (!inlineEditor()) {
    error = QStringLiteral("Second text click did not open the inline editor");
    return false;
  }
  QTest::keyClicks(inlineEditor(), QStringLiteral("Stray"));
  QTest::keyClick(inlineEditor(), Qt::Key_Escape);
  application.processEvents();
  if (inlineEditor() || editor.annotationCountForTest() != 2 ||
      editor.selectedCountForTest() != 1 ||
      editor.armedToolForTest() != CaptureEditor::Tool::Select) {
    error = QStringLiteral("Esc did not commit the label and keep it selected");
    return false;
  }
  if (!QTest::qWaitFor([&] { return !editor.isVisible(); }, 5000)) {
    error = QStringLiteral("Esc while typing did not dismiss the annotator");
    return false;
  }
  editor.show();
  application.processEvents();
  // Enter on the selected label reopens it rather than finishing the capture.
  QTest::keyClick(&editor, Qt::Key_Return);
  application.processEvents();
  if (!inlineEditor() ||
      inlineEditor()->toPlainText() != QStringLiteral("Stray")) {
    error = QStringLiteral("Enter on a selected label did not reopen it");
    return false;
  }
  QTest::keyClick(inlineEditor(), Qt::Key_Escape);
  if (!QTest::qWaitFor([&] { return !editor.isVisible(); }, 5000)) {
    error = QStringLiteral("Esc did not finish remembering the edited label");
    return false;
  }
  editor.show();
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_Backspace);
  application.processEvents();
  if (editor.annotationCountForTest() != 1 ||
      editor.selectedCountForTest() != 0) {
    error = QStringLiteral("Backspace did not remove the Esc-kept label");
    return false;
  }

  // A dragged box holds as many lines as fit: Enter walks them and commits
  // on the last; Shift+Enter adds one more.
  const qreal lineHeight = QFontMetricsF(annotationTextFont(5.0)).lineSpacing();
  const int boxHeight = qRound(lineHeight * 3 + 2);
  QTest::keyClick(&editor, Qt::Key_T);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(200, 250));
  QTest::mouseMove(&editor, QPoint(400, 250 + boxHeight), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(400, 250 + boxHeight));
  application.processEvents();
  if (!inlineEditor()) {
    error = QStringLiteral("Text drag did not open the inline editor");
    return false;
  }
  QTest::keyClicks(inlineEditor(), QStringLiteral("a"));
  QTest::keyClick(inlineEditor(), Qt::Key_Return);
  QTest::keyClicks(inlineEditor(), QStringLiteral("b"));
  QTest::keyClick(inlineEditor(), Qt::Key_Return);
  application.processEvents();
  if (!inlineEditor() ||
      inlineEditor()->toPlainText() != QStringLiteral("a\nb\n")) {
    error = QStringLiteral("Enter did not walk the lines of a dragged text box");
    return false;
  }
  QTest::keyClicks(inlineEditor(), QStringLiteral("c"));
  QTest::keyClick(inlineEditor(), Qt::Key_Return, Qt::ShiftModifier);
  QTest::keyClicks(inlineEditor(), QStringLiteral("d"));
  application.processEvents();
  if (!inlineEditor() ||
      inlineEditor()->toPlainText() != QStringLiteral("a\nb\nc\nd")) {
    error = QStringLiteral("Shift+Enter did not add a line past the box");
    return false;
  }
  QTest::keyClick(inlineEditor(), Qt::Key_Return);
  application.processEvents();
  if (inlineEditor() || editor.annotationCountForTest() != 2) {
    error = QStringLiteral("Enter on the last line did not commit the box");
    return false;
  }
  editor.close();
  return true;
}

bool showsSecretRed(const QColor &color) {
  return color.red() > 180 && color.green() < 70 && color.blue() < 70;
}

/** Redaction sits under every other tool in both preview and export. */
bool runAnnotationLayerChecks(QApplication &application, QString &error) {
  const QColor solid(QStringLiteral("#121216"));
  const QColor secret(QStringLiteral("#ff0000"));
  const QColor backdrop(QStringLiteral("#182030"));

  if (annotationLayer(Annotation::Kind::Redaction) !=
          AnnotationLayer::Redaction ||
      annotationLayer(Annotation::Kind::Arrow) != AnnotationLayer::Default ||
      annotationLayer(Annotation::Kind::Spotlight) !=
          AnnotationLayer::Default ||
      annotationLayer(Annotation::Kind::Text) != AnnotationLayer::Default) {
    error = QStringLiteral("Annotation kinds did not map onto two layers");
    return false;
  }

  // Selection-relative redactions must stay put when the crop is not at the
  // origin. The old applyRedactionsScaled offset subtracted selection.topLeft()
  // and slid the block off the secret.
  QImage scaledBase(100, 80, QImage::Format_ARGB32_Premultiplied);
  scaledBase.fill(secret);
  Annotation scaledRedaction;
  scaledRedaction.kind = Annotation::Kind::Redaction;
  scaledRedaction.start = {10, 10};
  scaledRedaction.end = {40, 40};
  scaledRedaction.redactionStyle = RedactionStyle::Solid;
  const QImage scaled = applyRedactionsScaled(
      scaledBase, {scaledRedaction}, QRectF(200, 150, 100, 80), QSizeF(100, 80));
  if (scaled.pixelColor(20, 20) != solid ||
      scaled.pixelColor(2, 2) != secret) {
    error = QStringLiteral(
        "Scaled redaction layer used capture coordinates instead of "
        "selection-relative ones");
    return false;
  }

  CaptureData capture;
  capture.monitor.scale = 1.0;
  capture.monitor.pixelSize = {80, 40};
  capture.source = QImage(80, 40, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(backdrop);
  for (int y = 10; y < 30; ++y) {
    for (int x = 20; x < 40; ++x)
      capture.source.setPixelColor(x, y, secret);
  }
  capture.previewSize = capture.source.size();

  Annotation redaction;
  redaction.kind = Annotation::Kind::Redaction;
  redaction.start = {20, 10};
  redaction.end = {40, 30};
  redaction.redactionStyle = RedactionStyle::Solid;

  Annotation lens;
  lens.kind = Annotation::Kind::Spotlight;
  lens.start = {16, 6};
  lens.end = {44, 34};
  lens.magnification = 2.0;
  lens.color = Qt::white;
  lens.size = 2;

  const QImage spotlightExport =
      renderCapture(capture, QRectF(0, 0, 80, 40), {redaction, lens},
                    BackgroundStyle::None);
  if (spotlightExport.isNull() ||
      showsSecretRed(spotlightExport.pixelColor(30, 20)) ||
      spotlightExport.pixelColor(30, 20) != solid) {
    error = QStringLiteral("Export spotlight sampled un-redacted source pixels");
    return false;
  }

  Annotation arrow;
  arrow.kind = Annotation::Kind::Arrow;
  arrow.start = {22, 20};
  arrow.end = {38, 20};
  arrow.color = QColor(QStringLiteral("#0a84ff"));
  arrow.size = 4;
  Annotation label;
  label.kind = Annotation::Kind::Text;
  label.start = {24, 26};
  label.text = QStringLiteral("X");
  label.color = Qt::white;
  label.size = 8;
  // Plain, so this stays a layer-order check: a readability pill would cover
  // the arrow beneath it by design, which runTextPillSmoke covers instead.
  label.textBackground = TextBackground::Plain;
  const QImage redactionOnly =
      renderCapture(capture, QRectF(0, 0, 80, 40), {redaction},
                    BackgroundStyle::None);
  const QImage overlayExport =
      renderCapture(capture, QRectF(0, 0, 80, 40), {redaction, arrow, label},
                    BackgroundStyle::None);
  const QRectF overlayCanvas =
      captureCanvasRect(QSizeF(80, 40), {redaction, arrow, label});
  const QPoint overlayOrigin = (-overlayCanvas.topLeft()).toPoint();
  const QColor overlayFill =
      overlayExport.pixelColor(overlayOrigin + QPoint(22, 12));
  const QColor overlayStroke =
      overlayExport.pixelColor(overlayOrigin + QPoint(26, 20));
  if (overlayExport.isNull() || redactionOnly.isNull() ||
      redactionOnly.pixelColor(22, 12) != solid || showsSecretRed(overlayFill) ||
      overlayStroke.blue() <= overlayStroke.red() + 20) {
    error = QStringLiteral(
        "Export did not keep redaction under arrow and text");
    return false;
  }

  CaptureData editorCapture;
  editorCapture.monitor.name = QStringLiteral("TEST");
  editorCapture.monitor.geometry = {0, 0, 800, 600};
  editorCapture.monitor.pixelSize = {800, 600};
  editorCapture.monitor.scale = 1.0;
  editorCapture.source =
      QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  editorCapture.source.fill(backdrop);
  {
    QPainter painter(&editorCapture.source);
    painter.fillRect(QRect(200, 200, 100, 60), secret);
  }
  editorCapture.previewSize = editorCapture.source.size();

  // Fullscreen draws the 800x600 capture scaled to fit under the toolbar; the
  // secret sits at annotation (200,200)-(300,260), centered on (250,230). A
  // loupe smaller than the redaction can only show redacted pixels if it
  // samples the redaction layer. Screen points are computed from the live
  // image geometry (toScreen), not hand-picked, since the toolbar chrome
  // above the image changes that geometry.
  const auto spotlightPreviewColor = [&](bool redact) {
    CaptureEditor editor(editorCapture, CaptureEditor::CaptureMode::Fullscreen);
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
    const QPointF origin = editor.editImageRectForTest().topLeft();
    const qreal scale = editor.editScaleForTest();
    const auto toScreen = [&](const QPointF &point) {
      return (origin + point * scale).toPoint();
    };
    if (redact) {
      QTest::keyClick(&editor, Qt::Key_D);
      QTest::keyClick(&editor, Qt::Key_D);
      QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                        toScreen({180, 180}));
      QTest::mouseMove(&editor, toScreen({320, 280}), 20);
      QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                          toScreen({320, 280}));
      application.processEvents();
    }
    QTest::keyClick(&editor, Qt::Key_S);
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                      toScreen({210, 205}));
    QTest::mouseMove(&editor, toScreen({290, 255}), 20);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        toScreen({290, 255}));
    application.processEvents();
    const QColor color =
        editor.grab().toImage().pixelColor(toScreen({250, 230}));
    editor.close();
    return color;
  };
  if (!showsSecretRed(spotlightPreviewColor(false))) {
    error = QStringLiteral("Spotlight preview did not magnify the capture");
    return false;
  }
  if (showsSecretRed(spotlightPreviewColor(true))) {
    error = QStringLiteral("Spotlight preview magnified un-redacted pixels");
    return false;
  }

  {
    CaptureEditor editor(editorCapture, CaptureEditor::CaptureMode::Fullscreen);
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
    const QPointF origin = editor.editImageRectForTest().topLeft();
    const qreal scale = editor.editScaleForTest();
    const auto toScreen = [&](const QPointF &point) {
      return (origin + point * scale).toPoint();
    };
    QTest::keyClick(&editor, Qt::Key_D);
    QTest::keyClick(&editor, Qt::Key_D);
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                      toScreen({180, 180}));
    QTest::mouseMove(&editor, toScreen({320, 280}), 20);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        toScreen({320, 280}));
    QTest::keyClick(&editor, Qt::Key_5);
    QTest::keyClick(&editor, Qt::Key_A);
    // A horizontal arrow across the secret's vertical center (230).
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                      toScreen({210, 230}));
    QTest::mouseMove(&editor, toScreen({289, 230}), 20);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        toScreen({289, 230}));
    // Park the pointer well below the key guide before sampling: the card
    // sizes itself to its text now, and a pointer left at the arrow's end
    // flips it left, over the pixels this check reads.
    QTest::mouseMove(&editor, QPoint(400, 550), 20);
    application.processEvents();
    const QImage preview = editor.grab().toImage();
    const QImage exported = editor.renderCurrentOutput();
    editor.close();
    const QColor arrowColor(QStringLiteral("#0a84ff"));
    const QPoint cornerScreen = toScreen({210, 202});
    const QPoint onArrowScreen = toScreen({220, 230});
    if (preview.pixelColor(cornerScreen) != solid ||
        showsSecretRed(preview.pixelColor(cornerScreen)) ||
        preview.pixelColor(onArrowScreen) != arrowColor) {
      error = QStringLiteral("Preview did not keep redaction under the arrow");
      return false;
    }
    if (exported.pixelColor(210, 202) != solid ||
        showsSecretRed(exported.pixelColor(210, 202)) ||
        exported.pixelColor(220, 230) != arrowColor) {
      error = QStringLiteral("Export did not keep redaction under the arrow");
      return false;
    }
  }

  {
    CaptureData offsetCapture = editorCapture;
    {
      QPainter painter(&offsetCapture.source);
      painter.fillRect(QRect(450, 350, 80, 60), secret);
    }
    offsetCapture.previewSize = offsetCapture.source.size();
    CaptureEditor editor(offsetCapture);
    editor.resize(800, 600);
    editor.show();
    application.processEvents();

    // Region 200,150 400x300 draws at 200,155 with edit scale 1. The secret
    // is then at 450,355 to 530,415. A preview that subtracts the selection
    // origin lands the block around 250,205 instead.
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(200, 150));
    QTest::mouseMove(&editor, QPoint(600, 450), 20);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(600, 450));
    application.processEvents();
    const QPoint secretCenter(490, 385);
    const QPoint displacedCenter(250, 205);
    if (!showsSecretRed(editor.grab().toImage().pixelColor(secretCenter))) {
      error = QStringLiteral("Editor did not show the secret before redacting");
      return false;
    }

    QTest::keyClick(&editor, Qt::Key_D);
    QTest::keyClick(&editor, Qt::Key_D);
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(450, 355));
    QTest::mouseMove(&editor, QPoint(530, 415), 20);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(530, 415));
    application.processEvents();
    const QImage preview = editor.grab().toImage();
    const QImage exported = editor.renderCurrentOutput();
    editor.close();
    if (showsSecretRed(preview.pixelColor(secretCenter)) ||
        preview.pixelColor(secretCenter) != solid) {
      error = QStringLiteral("Redaction preview left the secret visible");
      return false;
    }
    if (preview.pixelColor(displacedCenter) == solid) {
      error = QStringLiteral(
          "Redaction preview drew the block at the selection offset");
      return false;
    }
    if (exported.size() != QSize(400, 300) ||
        exported.pixelColor(290, 230) != solid ||
        showsSecretRed(exported.pixelColor(290, 230)) ||
        exported.pixelColor(10, 10) != backdrop) {
      error = QStringLiteral(
          "Export redaction did not stay on the off-origin secret");
      return false;
    }
  }
  return true;
}

std::optional<QPointF> changedCenter(const QImage &before, const QImage &after,
                                     const QRect &search) {
  if (before.size() != after.size())
    return std::nullopt;
  const QRect area = search.intersected(before.rect());
  QRect changed;
  for (int y = area.top(); y <= area.bottom(); ++y) {
    for (int x = area.left(); x <= area.right(); ++x) {
      const QColor first = before.pixelColor(x, y);
      const QColor second = after.pixelColor(x, y);
      const int delta = std::max({std::abs(first.red() - second.red()),
                                  std::abs(first.green() - second.green()),
                                  std::abs(first.blue() - second.blue())});
      if (delta > 12)
        changed |= QRect(x, y, 1, 1);
    }
  }
  if (changed.isEmpty())
    return std::nullopt;
  return QRectF(changed).center();
}

/** The counter preview and committed counter share a nine-pixel up-left
 *  pointer lead at every zoom. */
bool runMarkerPointerOffsetSmoke(QApplication &application, QString &error) {
  const auto exercise = [&](bool zoomed) {
    CaptureData capture;
    capture.monitor.name = QStringLiteral("TEST");
    capture.monitor.geometry = {0, 0, 800, 600};
    capture.monitor.pixelSize = {800, 600};
    capture.monitor.scale = 1.0;
    capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
    capture.source.fill(QColor(QStringLiteral("#182030")));
    capture.previewSize = capture.source.size();

    CaptureEditor editor(capture, CaptureEditor::CaptureMode::Fullscreen);
    editor.resize(800, 600);
    editor.show();
    application.processEvents();

    if (zoomed) {
      QWheelEvent wheel(QPointF(400, 300), QPointF(400, 300), {}, {0, 120},
                        Qt::NoButton, Qt::ControlModifier, Qt::NoScrollPhase,
                        false);
      QApplication::sendEvent(&editor, &wheel);
      application.processEvents();
    }

    const QPoint pointer = zoomed ? QPoint(510, 350) : QPoint(350, 280);
    QTest::mouseMove(&editor, pointer, 10);
    application.processEvents();
    const QImage withoutMarker = editor.grab().toImage();

    QTest::keyClick(&editor, Qt::Key_C);
    QTest::mouseMove(&editor, QPoint(0, 0), 10);
    application.processEvents();
    const QImage markerToolAtRest = editor.grab().toImage();
    QTest::mouseMove(&editor, pointer, 10);
    application.processEvents();
    const QImage ghost = editor.grab().toImage();
    const qreal dpr = ghost.devicePixelRatio();
    const QRect search(qFloor((pointer.x() - 36) * dpr),
                       qFloor((pointer.y() - 36) * dpr), qCeil(72 * dpr),
                       qCeil(72 * dpr));
    const std::optional<QPointF> ghostCenter =
        changedCenter(withoutMarker, ghost, search);
    const QPointF expectedCenter = (QPointF(pointer) - QPointF(9, 9)) * dpr;
    if (!ghostCenter || QLineF(*ghostCenter, expectedCenter).length() >
                            std::max<qreal>(1.5, dpr * 1.5)) {
      error = QStringLiteral("Counter ghost did not stay 9 px ahead of the "
                             "pointer at %1")
                  .arg(zoomed ? QStringLiteral("zoom") : QStringLiteral("fit"));
      return false;
    }

    QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, pointer);
    application.processEvents();
    const QVector<Operation> &ops = editor.operationLog();
    if (ops.isEmpty() || ops.constLast().type != Operation::Type::Annotate ||
        ops.constLast().annotations.size() != 1 ||
        ops.constLast().annotations.constFirst().kind !=
            Annotation::Kind::Marker) {
      error = QStringLiteral("Counter pointer-offset click did not commit a "
                             "marker at %1")
                  .arg(zoomed ? QStringLiteral("zoom") : QStringLiteral("fit"));
      return false;
    }

    // Move the still-armed tool away so the next-number ghost cannot cover
    // the marker we just committed.
    QTest::mouseMove(&editor, QPoint(0, 0), 10);
    application.processEvents();
    const QImage committed = editor.grab().toImage();
    const std::optional<QPointF> committedCenter =
        changedCenter(markerToolAtRest, committed, search);
    if (!committedCenter || QLineF(*committedCenter, *ghostCenter).length() >
                                std::max<qreal>(1.0, dpr)) {
      error = QStringLiteral(
                  "Counter jumped from its ghost on click at %1 (%2,%3 -> "
                  "%4,%5)")
                  .arg(zoomed ? QStringLiteral("zoom") : QStringLiteral("fit"))
                  .arg(ghostCenter ? ghostCenter->x() : -1)
                  .arg(ghostCenter ? ghostCenter->y() : -1)
                  .arg(committedCenter ? committedCenter->x() : -1)
                  .arg(committedCenter ? committedCenter->y() : -1);
      return false;
    }
    editor.close();
    application.processEvents();
    return true;
  };

  return exercise(false) && exercise(true);
}

bool runContinuousAnnotationToolsSmoke(QApplication &application,
                                       QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();

  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();

  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(700, 500), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(700, 500));
  application.processEvents();

  QTest::keyClick(&editor, Qt::Key_A);
  if (editor.cursor().shape() != Qt::CrossCursor) {
    error = QStringLiteral("Arrow tool did not set cross cursor");
    return false;
  }

  for (const auto &[startX, startY, endX, endY] : {
           std::tuple{150, 150, 250, 200},
           std::tuple{300, 150, 400, 200},
           std::tuple{450, 150, 550, 200},
       }) {
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(startX, startY));
    QTest::mouseMove(&editor, QPoint(endX, endY), 10);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(endX, endY));
    application.processEvents();
    if (editor.armedToolForTest() != CaptureEditor::Tool::Arrow) {
      error = QStringLiteral("Arrow tool did not remain active after drawing");
      return false;
    }
  }

  QTest::mouseClick(&editor, Qt::RightButton, Qt::NoModifier, QPoint(100, 100));
  application.processEvents();
  if (editor.cursor().shape() != Qt::ArrowCursor) {
    error = QStringLiteral("Right-click did not return to Select tool");
    return false;
  }

  QTest::keyClick(&editor, Qt::Key_V);
  const QImage beforeMarquee = editor.grab().toImage();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(120, 120));
  QTest::mouseMove(&editor, QPoint(560, 260), 20);
  application.processEvents();
  const QImage activeMarquee = editor.grab().toImage();
  bool foundBlueMarqueeEdge = false;
  // Sampled on the left half of the marquee's top edge: the key guide sizes
  // itself to its rows and reaches this far down on the right since it
  // gained a row.
  for (int y = 117; y <= 123 && !foundBlueMarqueeEdge; ++y) {
    for (int x = 150; x <= 170; ++x) {
      const QColor pixel = activeMarquee.pixelColor(x, y);
      if (pixel.blue() > 180 && pixel.green() > 80 && pixel.red() < 80) {
        foundBlueMarqueeEdge = true;
        break;
      }
    }
  }
  if (!foundBlueMarqueeEdge ||
      activeMarquee.pixelColor(160, 130) ==
          beforeMarquee.pixelColor(160, 130)) {
    error = QStringLiteral("Select drag did not paint a visible marquee box");
    return false;
  }
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(560, 260));
  QTest::keyClick(&editor, Qt::Key_Delete);
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_M);
  application.processEvents();
  if (editor.cursor().shape() != Qt::PointingHandCursor) {
    error = QStringLiteral("Marker tool did not set pointing hand cursor");
    return false;
  }

  for (const auto &[x, y] :
       {std::pair{200, 300}, std::pair{250, 300}, std::pair{300, 300}}) {
    QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(x, y));
    application.processEvents();
    if (editor.armedToolForTest() != CaptureEditor::Tool::Marker) {
      error = QStringLiteral("Marker tool did not remain active after click");
      return false;
    }
  }

  QTest::keyClick(&editor, Qt::Key_V);
  application.processEvents();
  if (editor.armedToolForTest() != CaptureEditor::Tool::Select) {
    error = QStringLiteral("V did not return to Select tool");
    return false;
  }

  QTest::keyClick(&editor, Qt::Key_R);
  // Over empty canvas: a drawing tool draws, so it shows the crosshair. (Over
  // a layer's edge it shows the move cursor, checked separately below.)
  QTest::mouseMove(&editor, QPoint(680, 480), 10);
  application.processEvents();
  if (editor.cursor().shape() != Qt::CrossCursor) {
    error = QStringLiteral("Rectangle tool did not set cross cursor");
    return false;
  }

  for (const auto &[startX, startY, endX, endY] : {
           std::tuple{150, 350, 250, 420},
           std::tuple{300, 350, 400, 420},
       }) {
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(startX, startY));
    QTest::mouseMove(&editor, QPoint(endX, endY), 10);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(endX, endY));
    application.processEvents();
    if (editor.armedToolForTest() != CaptureEditor::Tool::Rectangle) {
      error =
          QStringLiteral("Rectangle tool did not remain active after drawing");
      return false;
    }
  }

  QTest::keyClick(&editor, Qt::Key_V);
  application.processEvents();
  if (editor.cursor().shape() != Qt::ArrowCursor) {
    error = QStringLiteral("V key did not return to Select tool");
    return false;
  }

  QTest::keyClick(&editor, Qt::Key_T);
  application.processEvents();
  if (editor.armedToolForTest() != CaptureEditor::Tool::Text) {
    error = QStringLiteral("Text tool did not set IBeam cursor");
    return false;
  }

  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(200, 450));
  application.processEvents();
  QTest::keyClicks(QApplication::focusWidget(), QStringLiteral("Text 1"));
  QTest::keyClick(QApplication::focusWidget(), Qt::Key_Return, Qt::ControlModifier);
  application.processEvents();
  if (editor.armedToolForTest() != CaptureEditor::Tool::Text) {
    error = QStringLiteral(
        "Text tool did not remain active after submitting new text");
    return false;
  }

  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(350, 450));
  application.processEvents();
  QTest::keyClicks(QApplication::focusWidget(), QStringLiteral("Text 2"));
  QTest::keyClick(QApplication::focusWidget(), Qt::Key_Return, Qt::ControlModifier);
  application.processEvents();
  if (editor.armedToolForTest() != CaptureEditor::Tool::Text) {
    error = QStringLiteral(
        "Text tool did not remain active after second text commit");
    return false;
  }

  QTest::mouseClick(&editor, Qt::RightButton, Qt::NoModifier, QPoint(100, 100));
  application.processEvents();
  if (editor.armedToolForTest() != CaptureEditor::Tool::Select) {
    error = QStringLiteral(
        "Right-click did not return from Text tool to Select tool");
    return false;
  }

  editor.close();
  return true;
}

/**
 * Exercises the cut tool end to end: tool selection/cursor, a plain click
 * being a no-op, a vertical drag removing a horizontal band (height
 * shrinks), a horizontal drag removing a vertical band (width shrinks), and
 * undo/redo restoring/reapplying both cuts. The synthetic capture is 1:1
 * (source size == previewSize), so annotation-space, logical, and native
 * source px all coincide and the editor's display scale is exactly 1.0 for
 * every selection size used here (see editImageRect()'s available-rect math:
 * a 600-wide, <=400-tall selection always fits under scale 1.0 in an 800x600
 * widget), which keeps the expected band sizes exact integers.
 */
bool runCutToolSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();

  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();

  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(700, 500), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(700, 500));
  application.processEvents();

  const QImage originalOutput = editor.renderCurrentOutput();
  if (originalOutput.isNull()) {
    error = QStringLiteral("Cut smoke: initial selection produced no output");
    return false;
  }
  const int originalWidth = originalOutput.width();
  const int originalHeight = originalOutput.height();

  QTest::keyClick(&editor, Qt::Key_X);
  application.processEvents();
  if (editor.cursor().shape() != Qt::CrossCursor) {
    error = QStringLiteral("Cut tool did not set cross cursor");
    return false;
  }

  // A plain click never crosses the drag-activation threshold, so it must
  // be a no-op.
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(300, 200));
  application.processEvents();
  if (editor.renderCurrentOutput() != originalOutput) {
    error = QStringLiteral("Plain click with the cut tool changed the output");
    return false;
  }

  // Dominant-vertical delta locks a horizontal band (rows removed): the
  // image collapses vertically, so height shrinks by the band size.
  constexpr int band1 = 60;
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(150, 200));
  QTest::mouseMove(&editor, QPoint(150, 200 + band1), 10);
  application.processEvents();
  if (editor.renderCurrentOutput() != originalOutput) {
    error = QStringLiteral("Cut preview changed the image before release");
    return false;
  }
  const QImage horizontalPreview = editor.grab().toImage();
  const QColor horizontalBand = horizontalPreview.pixelColor(450, 230);
  const QColor horizontalOutside = horizontalPreview.pixelColor(450, 180);
  if (horizontalBand == horizontalOutside ||
      horizontalBand.red() <= horizontalOutside.red()) {
    error = QStringLiteral("Horizontal cut preview did not shade its removal band");
    return false;
  }
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(150, 200 + band1));
  application.processEvents();

  const QImage afterCut1 = editor.renderCurrentOutput();
  if (afterCut1.width() != originalWidth ||
      afterCut1.height() != originalHeight - band1) {
    error = QStringLiteral(
                "Vertical drag did not shrink height by the band size: "
                "expected %1x%2, got %3x%4")
                .arg(originalWidth)
                .arg(originalHeight - band1)
                .arg(afterCut1.width())
                .arg(afterCut1.height());
    return false;
  }

  // Dominant-horizontal delta locks a vertical band (columns removed):
  // width shrinks by the band size, height stays as cut1 left it.
  constexpr int band2 = 80;
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(300, 200));
  QTest::mouseMove(&editor, QPoint(300 + band2, 200), 10);
  application.processEvents();
  if (editor.renderCurrentOutput() != afterCut1) {
    error = QStringLiteral("Second cut preview changed the image before release");
    return false;
  }
  const QImage verticalPreview = editor.grab().toImage();
  const QColor verticalBand = verticalPreview.pixelColor(340, 300);
  const QColor verticalOutside = verticalPreview.pixelColor(420, 300);
  if (verticalBand == verticalOutside ||
      verticalBand.red() <= verticalOutside.red()) {
    error = QStringLiteral("Vertical cut preview did not shade its removal band");
    return false;
  }
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(300 + band2, 200));
  application.processEvents();

  const QImage afterCut2 = editor.renderCurrentOutput();
  if (afterCut2.width() != originalWidth - band2 ||
      afterCut2.height() != originalHeight - band1) {
    error = QStringLiteral(
                "Horizontal drag did not shrink width by the band size: "
                "expected %1x%2, got %3x%4")
                .arg(originalWidth - band2)
                .arg(originalHeight - band1)
                .arg(afterCut2.width())
                .arg(afterCut2.height());
    return false;
  }

  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  const QImage afterUndo = editor.renderCurrentOutput();
  if (afterUndo.width() != originalWidth || afterUndo.height() != originalHeight) {
    error = QStringLiteral(
                "Two undoEdit calls did not restore the original size: got %1x%2")
                .arg(afterUndo.width())
                .arg(afterUndo.height());
    return false;
  }

  QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
  application.processEvents();
  const QImage afterRedo = editor.renderCurrentOutput();
  if (afterRedo.width() != afterCut2.width() ||
      afterRedo.height() != afterCut2.height()) {
    error = QStringLiteral(
                "Two redoEdit calls did not reapply both cuts: got %1x%2")
                .arg(afterRedo.width())
                .arg(afterRedo.height());
    return false;
  }

  editor.close();
  return true;
}

bool runAsyncCaptureRegionSmoke(QApplication &application, QString &error) {
  QTemporaryDir commands;
  if (!commands.isValid()) {
    error = QStringLiteral("Could not create async capture command directory");
    return false;
  }

  const auto writeExecutable = [](const QString &path,
                                  const QByteArray &contents) {
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(contents) != contents.size())
      return false;
    file.close();
    return QFile::setPermissions(
        path, QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                  QFileDevice::ExeOwner);
  };
  const QString fakeHyprctl = QDir(commands.path()).filePath(QStringLiteral("hyprctl"));
  const QByteArray hyprctlScript =
      QByteArrayLiteral("#!/usr/bin/env bash\n"
                        "if [[ \"$1 $2\" == \"monitors -j\" ]]; then\n"
                        "  printf '%s\\n' "
                        "'[{\"focused\":true,\"scale\":1,\"width\":320,"
                        "\"height\":240,\"transform\":0,\"name\":\"TEST\","
                        "\"x\":0,\"y\":0,\"activeWorkspace\":{\"id\":7}}]'\n"
                        "else\n"
                        "  printf '[]\\n'\n"
                        "fi\n");
  if (!writeExecutable(fakeHyprctl, hyprctlScript)) {
    error = QStringLiteral("Could not create async capture commands");
    return false;
  }

  QImage source(320, 240, QImage::Format_RGB32);
  source.fill(QColor(QStringLiteral("#28405c")));
  const QString sourcePath =
      QDir(commands.path()).filePath(QStringLiteral("source.png"));
  if (!source.save(sourcePath, "PNG")) {
    error = QStringLiteral("Could not create async capture source");
    return false;
  }

  const QByteArray oldPath = qgetenv("PATH");
  const QByteArray oldCapture = qgetenv("OMASNAP_TEST_CAPTURE");
  qputenv("PATH", commands.path().toUtf8() + ':' + oldPath);
  qputenv("OMASNAP_TEST_CAPTURE", sourcePath.toUtf8());

  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 320, 240};
  capture.monitor.pixelSize = {320, 240};
  CaptureEditor editor(capture);
  editor.resize(320, 240);
  editor.show();
  application.processEvents();

  bool ready = false;
  QString captureError;
  QObject::connect(&editor, &CaptureEditor::captureReady, &editor,
                   [&ready, &captureError](bool ok, const QString &message) {
                     ready = ok;
                     captureError = message;
                   });
  editor.startCapture(CaptureEditor::CaptureMode::Region, true);

  QElapsedTimer timer;
  timer.start();
  while (!ready && timer.elapsed() < 5000) {
    application.processEvents();
    QThread::msleep(1);
  }
  if (!ready) {
    error = captureError.isEmpty()
                ? QStringLiteral("Async monitor capture did not complete")
                : captureError;
    editor.close();
    qputenv("PATH", oldPath);
    if (oldCapture.isEmpty())
      qunsetenv("OMASNAP_TEST_CAPTURE");
    else
      qputenv("OMASNAP_TEST_CAPTURE", oldCapture);
    return false;
  }

  // Start below the top edge so this remains a representative region drag on
  // the compact surface.
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(40, 60));
  QTest::mouseMove(&editor, QPoint(200, 180), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(200, 180));
  application.processEvents();
  const QImage selected = editor.renderCurrentOutput();
  editor.close();
  qputenv("PATH", oldPath);
  if (oldCapture.isEmpty())
    qunsetenv("OMASNAP_TEST_CAPTURE");
  else
    qputenv("OMASNAP_TEST_CAPTURE", oldCapture);

  if (selected.size() != QSize(160, 120)) {
    error = QStringLiteral("Async capture region selection produced %1x%2")
                .arg(selected.width())
                .arg(selected.height());
    return false;
  }
  return true;
}

/** Checks that the wheel retargets the spotlight under the cursor. */
bool runSpotlightWheelSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  // Fine banding so a magnification change moves the sampled loupe pixels.
  for (int y = 0; y < capture.source.height(); ++y) {
    for (int x = 0; x < capture.source.width(); ++x) {
      const int band = ((x / 3) + (y / 5)) % 3;
      capture.source.setPixelColor(
          x, y, QColor(40 + band * 70, 60 + band * 50, 90 + band * 40));
    }
  }
  capture.previewSize = capture.source.size();

  const QString snapshotPath = temporarySnapshotPath();
  QFile::remove(snapshotPath);

  const auto armSpotlightTool = [&application](CaptureEditor &editor) {
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
    QTest::mouseMove(&editor, QPoint(700, 500), 20);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(700, 500));
    QTest::keyClick(&editor, Qt::Key_S);
    application.processEvents();
  };
  const auto drawSpotlight = [&application](CaptureEditor &editor) {
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(300, 250));
    QTest::mouseMove(&editor, QPoint(500, 400), 20);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(500, 400));
    application.processEvents();
  };
  const auto sendWheel = [&application](CaptureEditor &editor,
                                        const QPointF &position, int notches) {
    for (int notch = 0; notch < notches; ++notch) {
      QWheelEvent wheel(position, position, {}, {0, 120}, Qt::NoButton,
                        Qt::NoModifier, Qt::NoScrollPhase, false);
      QApplication::sendEvent(&editor, &wheel);
    }
    application.processEvents();
  };
  // Widget center of the spotlight drawn above, and a point clear of it.
  const QPointF overSpotlight(400, 325);
  const QPointF awayFromSpotlight(160, 160);

  CaptureEditor editor(capture);
  armSpotlightTool(editor);
  drawSpotlight(editor);
  if (editor.cursor().shape() != Qt::CrossCursor) {
    error = QStringLiteral("Spotlight tool did not stay armed after placement");
    return false;
  }
  const QImage placed = flushedSnapshot(editor, snapshotPath);
  if (placed.isNull()) {
    error = QStringLiteral("Spotlight placement did not render a snapshot");
    return false;
  }

  sendWheel(editor, overSpotlight, 4);
  const QImage adjusted = flushedSnapshot(editor, snapshotPath);
  if (adjusted.isNull() || adjusted == placed) {
    error = QStringLiteral(
        "Wheel over a placed spotlight did not change its magnification");
    return false;
  }
  for (int notch = 0; notch < 4; ++notch)
    QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (flushedSnapshot(editor, snapshotPath) != placed) {
    error = QStringLiteral("Undo did not restore the spotlight magnification");
    return false;
  }
  for (int notch = 0; notch < 4; ++notch)
    QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
  application.processEvents();
  if (flushedSnapshot(editor, snapshotPath) != adjusted) {
    error = QStringLiteral("Redo did not restore the adjusted magnification");
    return false;
  }

  sendWheel(editor, awayFromSpotlight, 4);
  if (flushedSnapshot(editor, snapshotPath) != adjusted) {
    error = QStringLiteral(
        "Wheel away from a spotlight changed the placed spotlight");
    return false;
  }
  editor.close();

  // Away from any spotlight the wheel still moves the default that the next
  // spotlight inherits.
  CaptureEditor defaultEditor(capture);
  armSpotlightTool(defaultEditor);
  sendWheel(defaultEditor, awayFromSpotlight, 4);
  drawSpotlight(defaultEditor);
  const QImage inherited = flushedSnapshot(defaultEditor, snapshotPath);
  if (inherited.isNull() || inherited == placed) {
    error = QStringLiteral(
        "Wheel away from any spotlight did not move the default magnification");
    return false;
  }
  defaultEditor.close();
  QFile::remove(snapshotPath);
  return true;
}

/** Window crop, undo/redo replay, persist+reload, and redaction order. */
bool runOpLogSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  const QColor backdrop(QStringLiteral("#204060"));
  const QColor secret(QStringLiteral("#ff2040"));
  capture.source.fill(backdrop);
  {
    QPainter painter(&capture.source);
    painter.fillRect(QRect(200, 200, 100, 60), secret);
  }
  capture.previewSize = capture.source.size();
  capture.windows = {
      {{80, 80, 300, 220}, QStringLiteral("w1"), QStringLiteral("first"), {}}};

  {
    const QImage original = capture.source.copy();
    CaptureEditor editor(capture, CaptureEditor::CaptureMode::Window);
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
    QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(200, 160));
    application.processEvents();
    if (editor.captureData().source != original ||
        editor.currentSelection() != QRectF(80, 80, 300, 220) ||
        editor.operationIndex() < 1) {
      error = QStringLiteral("Window pick recaptured or did not crop the source");
      return false;
    }
    editor.close();
  }

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::Fullscreen);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  // Screen points computed from the live image geometry, not hand-picked:
  // Fullscreen scales the 800x600 capture to fit under the toolbar
  // chrome, and that scale depends on their current height.
  const QPointF origin = editor.editImageRectForTest().topLeft();
  const qreal scale = editor.editScaleForTest();
  const auto toScreen = [&](const QPointF &point) {
    return (origin + point * scale).toPoint();
  };
  QTest::keyClick(&editor, Qt::Key_D);
  QTest::keyClick(&editor, Qt::Key_D);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, toScreen({180, 180}));
  QTest::mouseMove(&editor, toScreen({320, 280}), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, toScreen({320, 280}));
  QTest::keyClick(&editor, Qt::Key_5);
  QTest::keyClick(&editor, Qt::Key_A);
  // A horizontal arrow across the secret's vertical center (230).
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, toScreen({210, 230}));
  QTest::mouseMove(&editor, toScreen({289, 230}), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, toScreen({289, 230}));
  application.processEvents();
  if (!editor.waitForSnapshot()) {
    error = QStringLiteral("Op-log working document did not persist");
    return false;
  }
  const QImage annotated = editor.renderCurrentOutput();
  const int annotatedIndex = editor.operationIndex();
  if (annotatedIndex < 2) {
    error = QStringLiteral("Annotation tools did not append to the op log");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  const QImage undone = editor.renderCurrentOutput();
  if (editor.operationIndex() != annotatedIndex - 1 || undone == annotated) {
    error = QStringLiteral("Undo did not replay the op log");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
  application.processEvents();
  if (editor.operationIndex() != annotatedIndex ||
      editor.renderCurrentOutput() != annotated) {
    error = QStringLiteral("Redo did not replay the op log");
    return false;
  }
  if (!editor.waitForSnapshot()) {
    error = QStringLiteral("Redone op-log working document did not persist");
    return false;
  }

  QTemporaryDir directory;
  if (!directory.isValid()) {
    error = QStringLiteral("Could not create op-log reload directory");
    return false;
  }
  const QString sourceCopy =
      QDir(directory.path()).filePath(QStringLiteral("working.png"));
  const QString logCopy = operationLogPath(sourceCopy);
  if (!QFile::copy(editor.workingSourcePath(), sourceCopy) ||
      !QFile::copy(editor.workingLogPath(), logCopy)) {
    error = QStringLiteral("Could not copy the working document");
    return false;
  }
  editor.close();

  QImage restoredSource;
  if (!restoredSource.load(sourceCopy)) {
    error = QStringLiteral("Could not reload the persisted source image");
    return false;
  }
  OperationLog log;
  if (!loadOperationLog(logCopy, log, error))
    return false;
  CaptureData restored;
  restored.source = restoredSource;
  restored.previewSize = restoredSource.size();
  restored.monitor.scale = 1.0;
  restored.monitor.pixelSize = restoredSource.size();
  restored.monitor.geometry = QRect(QPoint(), restoredSource.size());
  CaptureEditor reopened(restored, CaptureEditor::CaptureMode::File,
                         QuickOutputMode::None, log);
  reopened.resize(800, 600);
  reopened.show();
  application.processEvents();
  const QImage reloaded = reopened.renderCurrentOutput();
  if (reopened.operationIndex() != annotatedIndex ||
      reloaded.convertToFormat(QImage::Format_ARGB32) !=
          annotated.convertToFormat(QImage::Format_ARGB32)) {
    error = QStringLiteral("Reloading the op log did not restore the view");
    return false;
  }
  QTest::keyClick(&reopened, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (reopened.renderCurrentOutput().convertToFormat(QImage::Format_ARGB32) !=
      undone.convertToFormat(QImage::Format_ARGB32)) {
    error = QStringLiteral("Reloaded undo did not keep working");
    return false;
  }
  QTest::keyClick(&reopened, Qt::Key_Y, Qt::ControlModifier);
  application.processEvents();

  const QImage replayed = reopened.renderCurrentOutput().convertToFormat(
      QImage::Format_ARGB32);
  const QColor covered = replayed.pixelColor(220, 210);
  const QColor overlay = replayed.pixelColor(260, 230);
  if (covered == secret || overlay == secret) {
    error = QStringLiteral("Replay leaked source pixels through redaction");
    return false;
  }
  if (covered != QColor(QStringLiteral("#121216"))) {
    error = QStringLiteral("Replay did not keep the redaction layer (%1)")
                .arg(covered.name());
    return false;
  }
  if (overlay != QColor(QStringLiteral("#0a84ff"))) {
    error = QStringLiteral(
                "Replay did not keep default-layer annotations above "
                "redaction (%1)")
                .arg(overlay.name());
    return false;
  }
  reopened.close();
  return true;
}

/**
 * The recents shelf: finishing a capture moves its working document onto the
 * shelf, the next select overlay shows it as a small card on the right that
 * fans out under the pointer, and clicking the card asks main() to reopen it
 * with its layers still editable. Reopening and finishing again replaces the
 * entry rather than adding a twin, and the shelf never grows past its limit.
 */
bool runRecentsShelfSmoke(QApplication &application, QString &error) {
  QTemporaryDir shelf;
  QTemporaryDir screenshots;
  if (!shelf.isValid() || !screenshots.isValid()) {
    error = QStringLiteral("Could not create recents shelf directories");
    return false;
  }
  const QByteArray previousShelf = qgetenv("OMASNAP_RECENT_DIR");
  const QByteArray previousDir = qgetenv("OMASNAP_SCREENSHOT_DIR");
  qputenv("OMASNAP_RECENT_DIR", shelf.path().toUtf8());
  qputenv("OMASNAP_SCREENSHOT_DIR", screenshots.path().toUtf8());
  const auto restoreEnv = qScopeGuard([&] {
    qputenv("OMASNAP_RECENT_DIR", previousShelf);
    if (previousDir.isEmpty())
      qunsetenv("OMASNAP_SCREENSHOT_DIR");
    else
      qputenv("OMASNAP_SCREENSHOT_DIR", previousDir);
  });

  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#204060")));
  {
    QPainter painter(&capture.source);
    painter.fillRect(QRect(100, 100, 200, 120), QColor(QStringLiteral("#ffaa00")));
  }
  capture.previewSize = capture.source.size();

  // An empty shelf draws nothing and claims no pointer.
  {
    CaptureEditor editor(capture, CaptureEditor::CaptureMode::Region);
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
    if (editor.waitForRecents() || editor.recentCountForTest() != 0 ||
        !editor.recentCardRectForTest(0).isNull()) {
      error = QStringLiteral("Empty shelf reported cards");
      return false;
    }
    editor.close();
  }

  // Opening annotation and dismissing it without any edits or output still
  // completes a capture. Cancelling the empty picker above added nothing.
  {
    CaptureEditor untouched(capture, CaptureEditor::CaptureMode::Fullscreen);
    untouched.show();
    QTest::keyClick(&untouched, Qt::Key_Escape);
    if (!QTest::qWaitFor([&] { return !untouched.isVisible(); }, 5000)) {
      error = QStringLiteral("Could not dismiss an untouched capture");
      return false;
    }
  }
  const auto untouched = listRecentSnaps(false);
  if (untouched.size() != 1 ||
      QImage(untouched.constFirst().sourcePath).convertToFormat(capture.source.format()) != capture.source) {
    error = QStringLiteral("An untouched capture was not remembered, or cancelling a selection was");
    return false;
  }
  removeRecentSnap(untouched.constFirst());

  // Take a capture with a layer on it and save: the working document should
  // land on the shelf with a thumbnail and a log that knows its preview size.
  QImage firstOutput;
  {
    CaptureEditor editor(capture, CaptureEditor::CaptureMode::Fullscreen);
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
    QTest::keyClick(&editor, Qt::Key_A);
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(200, 200));
    QTest::mouseMove(&editor, QPoint(400, 320), 20);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(400, 320));
    application.processEvents();
    if (editor.annotationCountForTest() != 1) {
      error = QStringLiteral("Recents smoke could not draw an arrow");
      return false;
    }
    firstOutput = editor.renderCurrentOutput();
    editor.setProcessLauncherForTest([](const QString &, const QStringList &) { return true; });
    QTest::keyClick(&editor, Qt::Key_S, Qt::ControlModifier);
    editor.waitForExport();
  }
  QVector<RecentSnap> shelved = listRecentSnaps(true);
  if (shelved.size() != 1 || shelved.constFirst().thumbnail.isNull() ||
      shelved.constFirst().logPath.isEmpty() ||
      !QFile::exists(shelved.constFirst().sourcePath)) {
    error = QStringLiteral("Saving did not shelve the working document (%1)")
                .arg(shelved.size());
    return false;
  }
  if (shelved.constFirst().thumbnail.width() > kRecentThumbEdge ||
      shelved.constFirst().thumbnail.height() > kRecentThumbEdge) {
    error = QStringLiteral("Shelf thumbnail was not shrunk");
    return false;
  }
  {
    OperationLog log;
    if (!loadOperationLog(shelved.constFirst().logPath, log, error))
      return false;
    if (log.previewSize != QSize(800, 600)) {
      error = QStringLiteral("Shelved log did not record its preview size");
      return false;
    }
  }
  const QString firstSource = shelved.constFirst().sourcePath;

  // The next select overlay shows the card; hovering fans it out; a click
  // asks to reopen it without capturing.
  {
    CaptureEditor editor(capture, CaptureEditor::CaptureMode::Region);
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
    if (!editor.waitForRecents() || editor.recentCountForTest() != 1) {
      error = QStringLiteral("Select overlay did not list the shelved capture");
      return false;
    }
    if (editor.recentsOpenForTest()) {
      error = QStringLiteral("Shelf opened before the pointer reached it");
      return false;
    }
    const QRectF stacked = editor.recentCardRectForTest(0);
    if (stacked.isNull() || stacked.right() > 800 || stacked.left() < 600) {
      error = QStringLiteral("Shelf card is not along the right edge (%1,%2)")
                  .arg(stacked.left())
                  .arg(stacked.right());
      return false;
    }
    QTest::mouseMove(&editor, QPoint(100, 300), 20);
    application.processEvents();
    if (editor.measurementText().isEmpty()) {
      error = QStringLiteral("Selection readout disappeared outside the shelf");
      return false;
    }
    QTest::mouseMove(&editor, stacked.center().toPoint(), 20);
    application.processEvents();
    if (!editor.recentsOpenForTest()) {
      error = QStringLiteral("Hovering the stack did not fan the shelf out");
      return false;
    }
    if (!editor.measurementText().isEmpty()) {
      error = QStringLiteral("Selection readout overlapped the open shelf");
      return false;
    }
    const QRectF fanned = editor.recentCardRectForTest(0);
    // Dragging from inside the open shelf must not start a region.
    QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(qRound(fanned.left()) - 8,
                             qRound(fanned.bottom()) + 4));
    application.processEvents();
    if (!editor.selectingForTest() || !editor.currentSelection().isEmpty()) {
      error = QStringLiteral("A click in the shelf margin started a selection");
      return false;
    }
    QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                      fanned.center().toPoint());
    editor.waitForReopen();
    // Reopened in place: same surface, same picture, layer still undoable.
    if (editor.selectingForTest() || !editor.isVisible() ||
        editor.annotationCountForTest() != 1 ||
        editor.renderCurrentOutput().convertToFormat(QImage::Format_ARGB32) !=
            firstOutput.convertToFormat(QImage::Format_ARGB32)) {
      error = QStringLiteral("Clicking the card did not reopen it in place");
      return false;
    }
    QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
    application.processEvents();
    if (editor.annotationCountForTest() != 0) {
      error = QStringLiteral("Reopened capture lost its undo history");
      return false;
    }
    // Finishing again replaces the shelf entry instead of shelving a twin.
    editor.setProcessLauncherForTest([](const QString &, const QStringList &) { return true; });
    QTest::keyClick(&editor, Qt::Key_S, Qt::ControlModifier);
    editor.waitForExport();

    // Far from the shelf, it folds back.
    CaptureEditor again(capture, CaptureEditor::CaptureMode::Region);
    again.resize(800, 600);
    again.show();
    application.processEvents();
    again.waitForRecents();
    QTest::mouseMove(&again, again.recentCardRectForTest(0).center().toPoint(),
                     20);
    application.processEvents();
    QTest::mouseMove(&again, QPoint(100, 300), 20);
    application.processEvents();
    if (again.recentsOpenForTest()) {
      error = QStringLiteral("Shelf stayed open after the pointer left");
      return false;
    }
    // Space hides the shelf, and the next overlay remembers it.
    const QPoint shelfPoint =
        again.recentCardRectForTest(0).center().toPoint();
    QTest::keyClick(&again, Qt::Key_Space);
    application.processEvents();
    QTest::mouseMove(&again, shelfPoint, 20);
    application.processEvents();
    if (!again.recentsHiddenForTest() || again.recentsOpenForTest() ||
        !again.recentCardRectForTest(0).isNull()) {
      error = QStringLiteral("Space did not hide the recents shelf");
      return false;
    }
    again.close();
    finishSavingStateMarkers();
    {
      CaptureEditor hidden(capture, CaptureEditor::CaptureMode::Region);
      hidden.resize(800, 600);
      hidden.show();
      application.processEvents();
      hidden.waitForRecents();
      if (!hidden.recentsHiddenForTest() ||
          !hidden.recentCardRectForTest(0).isNull()) {
        error = QStringLiteral("A hidden recents shelf came back next capture");
        return false;
      }
      QTest::keyClick(&hidden, Qt::Key_Space);
      application.processEvents();
      if (hidden.recentsHiddenForTest() ||
          hidden.recentCardRectForTest(0).isNull()) {
        error = QStringLiteral("Space did not bring the recents shelf back");
        return false;
      }
      hidden.close();
      finishSavingStateMarkers();
    }
  }
  shelved = listRecentSnaps(false);
  if (shelved.size() != 1 || shelved.constFirst().sourcePath == firstSource ||
      QFile::exists(firstSource)) {
    error = QStringLiteral("Finishing a reopened capture did not replace its "
                           "shelf entry (%1 entries)")
                .arg(shelved.size());
    return false;
  }

  // The shelf holds the newest five and no more.
  for (int index = 0; index < kRecentSnapLimit + 2; ++index) {
    QString saveError;
    if (!recordRecentSnap(capture.source, {}, capture.source, saveError)) {
      error = QStringLiteral("Could not fill the shelf: %1").arg(saveError);
      return false;
    }
    QThread::msleep(2); // distinct millisecond stamps
  }
  const QVector<RecentSnap> full = listRecentSnaps(false);
  if (full.size() != kRecentSnapLimit) {
    error = QStringLiteral("Shelf kept %1 entries, wanted %2")
                .arg(full.size())
                .arg(kRecentSnapLimit);
    return false;
  }
  for (int index = 1; index < full.size(); ++index) {
    if (full.at(index - 1).stampMs < full.at(index).stampMs) {
      error = QStringLiteral("Shelf is not newest first");
      return false;
    }
  }
  return true;
}

/**
 * omarchy-notification-send treats everything after --exec as the click
 * command's argv and runs it without shell parsing. The saved-capture
 * notification must therefore put --exec last and pass the program and the
 * file URL as separate words; a quoted single string or a trailing -t would
 * make the click try to run a program that does not exist.
 */
bool runNotificationArgvCheck(QString &error) {
  const QStringList plain =
      captureNotificationArguments(QStringLiteral("Screenshot copied"));
  if (plain.contains(QStringLiteral("--exec")) ||
      plain.contains(QStringLiteral("--image"))) {
    error = QStringLiteral("image-less notification carried --exec/--image");
    return false;
  }
  if (plain.last() != QStringLiteral("Screenshot copied") ||
      plain.indexOf(QStringLiteral("-t")) < 0 ||
      plain.at(plain.indexOf(QStringLiteral("-t")) + 1) !=
          QStringLiteral("4500")) {
    error = QStringLiteral("image-less notification argv is wrong: %1")
                .arg(plain.join(QStringLiteral(" | ")));
    return false;
  }

  const QString imagePath = QStringLiteral("/tmp/it's a/shot 1.png");
  const QStringList saved = captureNotificationArguments(
      QStringLiteral("Screenshot saved"), imagePath);
  const qsizetype exec = saved.indexOf(QStringLiteral("--exec"));
  if (exec < 0 || saved.size() != exec + 3) {
    error = QStringLiteral("--exec must be followed by exactly program and "
                           "URL, got: %1")
                .arg(saved.join(QStringLiteral(" | ")));
    return false;
  }
  const QString &program = saved.at(exec + 1);
  const QString &url = saved.at(exec + 2);
  if (program.isEmpty() || program.contains(QStringLiteral("'")) ||
      program.contains(QStringLiteral(" ")) ||
      !program.endsWith(QStringLiteral("omasnap"))) {
    error = QStringLiteral("click program is not a bare omasnap path: %1")
                .arg(program);
    return false;
  }
  if (url != QUrl::fromLocalFile(imagePath).toString(QUrl::FullyEncoded) ||
      !url.startsWith(QStringLiteral("file:///")) ||
      QUrl(url).toLocalFile() != imagePath) {
    error = QStringLiteral("click URL does not round-trip the image: %1")
                .arg(url);
    return false;
  }
  const qsizetype timeout = saved.indexOf(QStringLiteral("-t"));
  if (timeout < 0 || timeout > exec) {
    error = QStringLiteral("-t must precede --exec");
    return false;
  }
  const qsizetype image = saved.indexOf(QStringLiteral("--image"));
  if (image < 0 || saved.at(image + 1) != imagePath) {
    error = QStringLiteral("--image does not carry the saved path");
    return false;
  }
  // Under --notify, Open and Edit are buttons that both receive the path
  // through --with, which must therefore end the line as one word.
  QTemporaryDir directory;
  const QString shotPath = directory.filePath(QStringLiteral("it's a shot 1.png"));
  QImage shot(1920, 1080, QImage::Format_RGB32);
  shot.fill(Qt::darkCyan);
  if (!directory.isValid() || !shot.save(shotPath))
    return false;
  const QStringList toast = captureNotificationArguments(
      QStringLiteral("Screenshot saved"), shotPath, {}, true);
  const qsizetype open = toast.indexOf(QStringLiteral("Open"));
  const qsizetype edit = toast.indexOf(QStringLiteral("Edit"));
  const qsizetype headline = toast.indexOf(QStringLiteral("Screenshot saved"));
  if (toast.contains(QStringLiteral("--exec")) || open < 1 || edit < 1 ||
      toast.at(open - 1) != QStringLiteral("--action") ||
      toast.at(open + 1) != QStringLiteral("xdg-open") ||
      toast.at(edit - 1) != QStringLiteral("--action") ||
      !toast.at(edit + 1).endsWith(QStringLiteral("omasnap")) ||
      toast.at(toast.indexOf(QStringLiteral("--image")) + 1) != shotPath ||
      toast.at(toast.size() - 2) != QStringLiteral("--with") ||
      toast.last() != shotPath ||
      !toast.at(headline + 1).startsWith(QLocale().toString(1920) +
                                         QStringLiteral(" × ") +
                                         QLocale().toString(1080))) {
    error = QStringLiteral("--notify toast argv is wrong: %1")
                .arg(toast.join(QStringLiteral(" | ")));
    return false;
  }
  // Under --notify the wording comes from Omarchy's catalog, and an entry
  // Omarchy lacks (omarchy-i18n echoes its key) stays English.
  QFile i18n(directory.filePath(QStringLiteral("omarchy-i18n")));
  if (!i18n.open(QIODevice::WriteOnly) ||
      i18n.write("#!/bin/sh\ncase \"$1\" in\n"
                 "  capture.screenshotSaved) printf 'Sk\303\246rmbillede gemt' ;;\n"
                 "  capture.screenshotOpen) printf '\303\205bn' ;;\n"
                 "  *) printf '%s' \"$1\" ;;\nesac\n") < 0 ||
      !i18n.setPermissions(QFileDevice::ReadOwner | QFileDevice::ExeOwner))
    return false;
  i18n.close();
  const QByteArray oldPath = qgetenv("PATH");
  const auto restore = qScopeGuard([&] {
    qputenv("PATH", oldPath);
    qunsetenv("OMASNAP_NOTIFY");
  });
  qputenv("PATH", directory.path().toUtf8() + ':' + oldPath);
  qputenv("OMASNAP_NOTIFY", "1");
  QStringList worded;
  sendCaptureNotification(QStringLiteral("Screenshot saved"), shotPath, {},
                          [&](const QString &, const QStringList &args) {
                            worded = args;
                            return true;
                          });
  if (!worded.contains(QStringLiteral("Skærmbillede gemt")) ||
      !worded.contains(QStringLiteral("Åbn")) ||
      !worded.contains(QStringLiteral("Edit"))) {
    error = QStringLiteral("--notify toast did not use Omarchy's wording: %1")
                .arg(worded.join(QStringLiteral(" | ")));
    return false;
  }
  sendCaptureNotification(QStringLiteral("smoke"));
  return true;
}

/**
 * Filling the 100-op cap used to drop the leading Crop, so replay started at
 * the full monitor while later annotations stayed in cropped space.
 */
bool runOpLogCapKeepsLeadingCrop(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  const QColor outside(QStringLiteral("#102030"));
  const QColor inside(QStringLiteral("#e8c040"));
  capture.source.fill(outside);
  {
    QPainter painter(&capture.source);
    painter.fillRect(QRect(80, 80, 300, 220), inside);
  }
  capture.previewSize = capture.source.size();

  const QRectF crop(80, 80, 300, 220);
  OperationLog log;
  Operation cropOp;
  cropOp.type = Operation::Type::Crop;
  cropOp.crop = crop;
  log.ops.push_back(cropOp);
  for (int n = 1; n <= 99; ++n) {
    Annotation marker;
    marker.kind = Annotation::Kind::Marker;
    marker.start = QPointF(40, 40);
    marker.number = n;
    marker.color = QColor(QStringLiteral("#ff375f"));
    marker.size = 4.0;
    marker.id = static_cast<quint64>(n);
    Operation annotate;
    annotate.type = Operation::Type::Annotate;
    annotate.annotations = {marker};
    log.ops.push_back(std::move(annotate));
  }
  log.index = log.ops.size();
  log.nextId = 100;
  log.nextMarker = 100;

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::File,
                       QuickOutputMode::None, log);
  editor.setSuppressSnapshots(true);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  if (editor.currentSelection() != crop || editor.operationLog().isEmpty() ||
      editor.operationLog().constFirst().type != Operation::Type::Crop) {
    error = QStringLiteral("Loaded log did not keep the leading crop");
    return false;
  }

  QTest::keyClick(&editor, Qt::Key_C);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(400, 300));
  application.processEvents();

  if (editor.operationLog().size() != 100 ||
      editor.operationLog().constFirst().type != Operation::Type::Crop ||
      editor.currentSelection() != crop) {
    error = QStringLiteral("Op-log cap dropped the initial crop");
    return false;
  }

  const QImage exported = editor.renderCurrentOutput();
  if (exported.size() != QSize(300, 220)) {
    error = QStringLiteral("Capped replay left the full monitor (%1x%2)")
                .arg(exported.width())
                .arg(exported.height());
    return false;
  }
  if (exported.pixelColor(10, 10) != inside) {
    error = QStringLiteral("Capped replay did not stay in cropped space");
    return false;
  }

  QTemporaryDir directory;
  if (!directory.isValid()) {
    error = QStringLiteral("Could not create op-log cap directory");
    return false;
  }
  const QString logPath =
      QDir(directory.path()).filePath(QStringLiteral("capped.json"));
  OperationLog persisted;
  persisted.ops = editor.operationLog();
  persisted.index = editor.operationIndex();
  persisted.nextId = 101;
  persisted.nextMarker = 101;
  if (!saveOperationLog(logPath, persisted, error))
    return false;
  OperationLog reloaded;
  if (!loadOperationLog(logPath, reloaded, error))
    return false;
  if (reloaded.ops.isEmpty() ||
      reloaded.ops.constFirst().type != Operation::Type::Crop ||
      reloaded.ops.constFirst().crop != crop) {
    error = QStringLiteral("Persisted capped log lost the leading crop");
    return false;
  }
  editor.close();
  return true;
}

/** Crop edges track the pointer without moving or scaling the retained pixels.
 *  The fitted image only settles back to the center when the drag ends. */
bool runCropDragKeepsContentStill(QApplication &application, QString &error) {
  const std::array<QPoint, 8> edges{
      QPoint(-1, -1), QPoint(0, -1), QPoint(1, -1), QPoint(1, 0),
      QPoint(1, 1), QPoint(0, 1), QPoint(-1, 1), QPoint(-1, 0)};
  const auto near = [](const QPointF &actual, const QPointF &expected) {
    return QLineF(actual, expected).length() < 0.01;
  };
  for (const bool windowed : {false, true}) {
    // The wide scaled fixture leaves every edge inside the viewport, so all
    // eight handles are available (viewport-clipped edges are not handles).
    for (const QSize sourceSize : {QSize(400, 300), QSize(1600, 600)}) {
      CaptureData capture;
      capture.monitor.scale = 1.0;
      capture.source = QImage(sourceSize, QImage::Format_ARGB32_Premultiplied);
      capture.source.fill(QColor(QStringLiteral("#112233")));
      capture.previewSize = sourceSize;
      const QPointF landmark(sourceSize.width() * 0.6,
                             sourceSize.height() * 0.6);
      const QColor landmarkColor(QStringLiteral("#20d060"));
      {
        QPainter painter(&capture.source);
        painter.fillRect(QRectF(landmark - QPointF(12, 12), QSizeF(24, 24)),
                         landmarkColor);
      }
      for (const QPoint &edge : edges) {
        CaptureEditor editor(capture, CaptureEditor::CaptureMode::File);
        editor.setSuppressSnapshots(true);
        editor.setWindowedPresentation(windowed);
        editor.resize(1000, 800);
        editor.show();
        application.processEvents();
        const QRectF original = editor.currentSelection();
        const QRectF frame = editor.sourceFrameWidgetRectForTest();
        const qreal scale = editor.editScaleForTest();
        const int history = editor.operationIndex();
        const QPointF fixedPixel =
            editor.annotationPointToWidgetForTest(landmark);
        const QPointF boundary(
            edge.x() < 0   ? frame.left()
            : edge.x() > 0 ? frame.right()
                           : frame.center().x(),
            edge.y() < 0   ? frame.top()
            : edge.y() > 0 ? frame.bottom()
                           : frame.center().y());
        const QPoint handle = (boundary + QPointF(edge) * 7).toPoint();
        QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, handle);
        QPoint target;
        // Include a reversal: every sample maps against the press-time frame.
        for (const int distance : {20, 40, 30}) {
          target = (boundary - QPointF(edge) * distance).toPoint();
          QTest::mouseMove(&editor, target, 20);
          application.processEvents();
          QRectF expected = frame;
          if (edge.x() < 0)
            expected.setLeft(target.x());
          if (edge.x() > 0)
            expected.setRight(target.x());
          if (edge.y() < 0)
            expected.setTop(target.y());
          if (edge.y() > 0)
            expected.setBottom(target.y());
          const QRectF actual = editor.sourceFrameWidgetRectForTest();
          const QPointF retained =
              landmark -
              (editor.currentSelection().topLeft() - original.topLeft());
          if (!near(actual.topLeft(), expected.topLeft()) ||
              !near(actual.bottomRight(), expected.bottomRight()) ||
              !near(editor.annotationPointToWidgetForTest(retained), fixedPixel) ||
              std::abs(editor.editScaleForTest() - scale) > 0.0001 ||
              editor.editImageRectForTest() != actual ||
              editor.operationIndex() != history ||
              !colorNear(grabLogicalPixel(editor.grab().toImage(), editor,
                                         fixedPixel), landmarkColor, 2)) {
            error = QStringLiteral("Crop drag moved retained pixels or detached "
                                   "an edge (window %1, source %2, edge %3,%4)")
                        .arg(windowed)
                        .arg(sourceSize.width())
                        .arg(edge.x())
                        .arg(edge.y());
            QDebug(&error) << "frame" << frame << "actual" << actual
                           << "expected" << expected << "scale"
                           << editor.editScaleForTest() << "was" << scale;
            return false;
          }
        }
        const QRectF cropped = editor.currentSelection();
        QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, target);
        application.processEvents();
        const QRectF settled = editor.sourceFrameWidgetRectForTest();
        if (cropped == original || editor.currentSelection() != cropped ||
            editor.operationIndex() != history + 1 ||
            QLineF(settled.center(), frame.center()).length() > 1.0) {
          error = QStringLiteral("Crop release did not commit once and re-center");
          return false;
        }
        QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
        application.processEvents();
        if (editor.currentSelection() != original ||
            editor.sourceFrameWidgetRectForTest() != frame) {
          error = QStringLiteral("Undo did not restore the pre-crop frame");
          return false;
        }
        QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
        application.processEvents();
        if (editor.currentSelection() != cropped ||
            editor.sourceFrameWidgetRectForTest() != settled) {
          error = QStringLiteral("Redo did not restore the centered crop");
          return false;
        }
        // Right-click cancels a second crop without leaving the live mapping.
        const QPoint nextHandle = (settled.topLeft() - QPointF(7, 7)).toPoint();
        QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, nextHandle);
        const QPoint cancelAt = (settled.topLeft() + QPointF(25, 25)).toPoint();
        QTest::mouseMove(&editor, cancelAt, 20);
        QTest::mouseClick(&editor, Qt::RightButton, Qt::NoModifier, cancelAt);
        QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, cancelAt);
        application.processEvents();
        if (editor.currentSelection() != cropped ||
            editor.sourceFrameWidgetRectForTest() != settled ||
            editor.operationIndex() != history + 1) {
          error = QStringLiteral("Cancelling a crop left the image displaced");
          return false;
        }
        if (sourceSize.width() == 400 && edge == QPoint(-1, 0)) {
          for (int step = 0; step < 4; ++step)
            QTest::keyClick(&editor, Qt::Key_Plus, Qt::ControlModifier);
          const QPoint panStart =
              editor.editViewportRectForTest().center().toPoint();
          QTest::mousePress(&editor, Qt::MiddleButton, Qt::NoModifier, panStart);
          QTest::mouseMove(&editor, panStart - QPoint(0, 30), 20);
          QTest::mouseRelease(&editor, Qt::MiddleButton, Qt::NoModifier,
                              panStart - QPoint(0, 30));
          const QRectF panned = editor.sourceFrameWidgetRectForTest();
          const qreal zoomedScale = editor.editScaleForTest();
          const QPoint zoomHandle(qRound(panned.left() - 7),
                                   qRound(panned.center().y()));
          const QPoint zoomTarget = zoomHandle + QPoint(32, 0);
          QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, zoomHandle);
          QTest::mouseMove(&editor, zoomTarget, 20);
          const QRectF live = editor.sourceFrameWidgetRectForTest();
          if (zoomedScale <= scale ||
              settled.center().y() - panned.center().y() < 20 ||
              !near(live.topRight(), panned.topRight()) ||
              std::abs(live.left() - zoomTarget.x()) > 0.01 ||
              std::abs(editor.editScaleForTest() - zoomedScale) > 0.0001) {
            error = QStringLiteral(
                "Cropping a zoomed, panned image moved its pixels");
            return false;
          }
          QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, zoomTarget);
          if (QLineF(editor.sourceFrameWidgetRectForTest().center(),
                     settled.center()).length() > 1.0) {
            error = QStringLiteral("Crop release retained the previous pan offset");
            return false;
          }
        }
        editor.close();
      }
    }
  }
  return true;
}

/** A recrop moves the frame, never the ink: annotations stay over the
 *  pixels they were drawn on when the top/left crop handles move the
 *  selection origin. */
bool runCropKeepsAnnotationsAnchored(QApplication &application,
                                     QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 400, 300};
  capture.monitor.pixelSize = {400, 300};
  capture.monitor.scale = 1.0;
  capture.source = QImage(400, 300, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#112233")));
  capture.previewSize = capture.source.size();

  const auto lineAt = [](const QImage &image, int x, int y) {
    const QColor pixel = image.pixelColor(x, y);
    return pixel.red() > 200 && pixel.green() < 100;
  };

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::File);
  editor.setSuppressSnapshots(true);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_L);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                    editor.toScreenPointForTest(QPointF(100, 100)).toPoint());
  QTest::mouseMove(&editor, editor.toScreenPointForTest(QPointF(300, 100)).toPoint(),
                   20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      editor.toScreenPointForTest(QPointF(300, 100)).toPoint());
  application.processEvents();
  if (!lineAt(editor.renderCurrentOutput(), 150, 100)) {
    error = QStringLiteral("Anchoring check could not draw its line");
    return false;
  }

  QTest::keyClick(&editor, Qt::Key_V);
  application.processEvents();
  const QRectF image = editor.editImageRectForTest();
  const QPoint handle = (image.topLeft() + QPointF(-7, -7)).toPoint();
  const QPoint inward = editor.toScreenPointForTest(QPointF(43, 43)).toPoint();
  QTest::mouseMove(&editor, handle, 20);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, handle);
  QTest::mouseMove(&editor, inward, 20);
  application.processEvents();
  const QPointF linePixel = image.topLeft() + QPointF(150, 100);
  if (!colorNear(grabLogicalPixel(editor.grab().toImage(), editor, linePixel),
                 editor.renderCurrentOutput().pixelColor(107, 57), 2)) {
    error = QStringLiteral("Live top-left crop displaced the annotation on screen");
    return false;
  }
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, inward);
  application.processEvents();
  if (editor.currentSelection() != QRectF(43, 43, 357, 257)) {
    error = QStringLiteral("Top-left crop drag did not land on (43,43): %1,%2 %3x%4")
                .arg(editor.currentSelection().x())
                .arg(editor.currentSelection().y())
                .arg(editor.currentSelection().width())
                .arg(editor.currentSelection().height());
    return false;
  }
  QImage cropped = editor.renderCurrentOutput();
  if (!lineAt(cropped, 150, 57) || !lineAt(cropped, 70, 57) ||
      lineAt(cropped, 280, 57) || lineAt(cropped, 150, 100)) {
    error = QStringLiteral(
        "Crop from the top-left moved the line off its content");
    return false;
  }

  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  const QImage uncropped = editor.renderCurrentOutput();
  if (!lineAt(uncropped, 150, 100) || !lineAt(uncropped, 280, 100) ||
      lineAt(uncropped, 70, 57)) {
    error = QStringLiteral("Undoing the crop did not restore the line");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
  application.processEvents();
  cropped = editor.renderCurrentOutput();
  if (!lineAt(cropped, 150, 57) || !lineAt(cropped, 70, 57) ||
      lineAt(cropped, 280, 57) || lineAt(cropped, 150, 100)) {
    error = QStringLiteral("Redoing the crop lost the content anchoring");
    return false;
  }

  QTemporaryDir directory;
  if (!directory.isValid()) {
    error = QStringLiteral("Could not create crop-anchor directory");
    return false;
  }
  const QString logPath =
      QDir(directory.path()).filePath(QStringLiteral("anchored.json"));
  OperationLog persisted;
  persisted.ops = editor.operationLog();
  persisted.index = editor.operationIndex();
  if (!saveOperationLog(logPath, persisted, error))
    return false;
  OperationLog reloaded;
  if (!loadOperationLog(logPath, reloaded, error))
    return false;
  editor.close();

  CaptureEditor replayed(capture, CaptureEditor::CaptureMode::File,
                         QuickOutputMode::None, reloaded);
  replayed.setSuppressSnapshots(true);
  replayed.resize(800, 600);
  replayed.show();
  application.processEvents();
  const QImage restored = replayed.renderCurrentOutput();
  if (replayed.currentSelection() != QRectF(43, 43, 357, 257) ||
      !lineAt(restored, 150, 57) || !lineAt(restored, 70, 57) ||
      lineAt(restored, 280, 57) || lineAt(restored, 150, 100)) {
    error = QStringLiteral("Reloaded op log lost the crop anchoring");
    return false;
  }
  replayed.close();
  return true;
}

} // namespace
/** Runs the interaction and rendering smoke checks. */
/** Runs the interaction and rendering smoke checks. */
/** Runs the interaction and rendering smoke checks. */
/** Runs the interaction and rendering smoke checks. */
/** Runs the interaction and rendering smoke checks. */
/** Runs the interaction and rendering smoke checks. */
/** Runs the interaction and rendering smoke checks. */
/** Runs the interaction and rendering smoke checks. */
/** Checks that a modifier left over from the launch binding is not believed.
 *  A binding with a modifier in it, such as the README's ALT + SHIFT + 4,
 *  leaves that modifier held as the overlay takes keyboard focus. Its release
 *  goes to the compositor's binding rather than to us, so Qt keeps reporting
 *  it held, and every arrow snaps to 45° until some later key event refreshes
 *  the state. Nothing here presses a key before the check, because that is
 *  exactly what a fresh capture looks like. */
bool runStuckModifierSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();
  const QString snapshotPath = temporarySnapshotPath();

  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  // Mouse only from here: the region, then the arrow tool from the toolbar
  // above the submenu gutter.
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(700, 500), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(700, 500));
  application.processEvents();
  QTest::mouseClick(
      &editor, Qt::LeftButton, Qt::NoModifier,
      editor.toolbarButtonCenterForTest(QStringLiteral("tool-arrow")));
  application.processEvents();

  // A shallow drag, with the stale Shift the compositor still reports. It must
  // draw where it was dragged: snapped to 45°, this arrow would come out flat.
  const QPoint arrowStart =
      editor.toScreenPointForTest(QPointF(100, 295)).toPoint();
  const QPoint arrowEnd =
      editor.toScreenPointForTest(QPointF(300, 265)).toPoint();
  const QImage before = flushedSnapshot(editor, snapshotPath);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::ShiftModifier, arrowStart);
  QTest::mouseMove(&editor, arrowEnd, 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::ShiftModifier,
                      arrowEnd);
  application.processEvents();
  const QImage drawn = flushedSnapshot(editor, snapshotPath);
  if (drawn == before) {
    error = QStringLiteral("Stuck-modifier smoke: nothing was drawn");
    return false;
  }
  // Annotation coords: the shaft runs from (100,295) to (300,265). At x 200 it
  // sits at y 280; a 45° snap would have flattened it to 295.
  const auto ink = [&drawn](int x, int y) {
    for (int dy = -3; dy <= 3; ++dy) {
      for (int dx = -3; dx <= 3; ++dx) {
        if (drawn.pixelColor(x + dx, y + dy) !=
            QColor(QStringLiteral("#182030")))
          return true;
      }
    }
    return false;
  };
  if (!ink(200, 280) || ink(200, 295)) {
    error = QStringLiteral("A modifier left over from the launch chord was "
                           "believed: the first stroke snapped on its own");
    return false;
  }
  // Once a key has been pressed the reported state can be trusted again, so
  // Shift means Shift: the same drag now snaps flat.
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::ShiftModifier, arrowStart);
  QTest::mouseMove(&editor, arrowEnd, 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::ShiftModifier,
                      arrowEnd);
  application.processEvents();
  const QImage snapped = flushedSnapshot(editor, snapshotPath);
  const auto snappedInk = [&snapped](int x, int y) {
    for (int dy = -3; dy <= 3; ++dy) {
      for (int dx = -3; dx <= 3; ++dx) {
        if (snapped.pixelColor(x + dx, y + dy) !=
            QColor(QStringLiteral("#182030")))
          return true;
      }
    }
    return false;
  };
  if (!snappedInk(200, 295)) {
    error = QStringLiteral("Shift stopped meaning Shift after a key event");
    return false;
  }
  editor.close();
  QFile::remove(snapshotPath);
  return true;
}

/** Checks that a spotlight resizes by its corner handle. The handle sits on
 *  the layer's bounds, which for an elliptical spotlight is outside the shape
 *  the hit test uses, so a press there used to read as empty canvas and start
 *  a marquee. */
bool runSpotlightHandleSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  // Fine banding, so a spotlight's lens is visible against the surround.
  for (int y = 0; y < capture.source.height(); ++y) {
    for (int x = 0; x < capture.source.width(); ++x) {
      const int band = ((x / 3) + (y / 5)) % 3;
      capture.source.setPixelColor(
          x, y, QColor(40 + band * 70, 60 + band * 50, 90 + band * 40));
    }
  }
  capture.previewSize = capture.source.size();
  const QString snapshotPath = temporarySnapshotPath();

  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(700, 500), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(700, 500));
  application.processEvents();

  // A spotlight from (300,250) to (500,400), then selected by its middle.
  QTest::keyClick(&editor, Qt::Key_S);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(300, 250));
  QTest::mouseMove(&editor, QPoint(500, 400), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(500, 400));
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_V);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(400, 325));
  application.processEvents();

  const QImage placed = flushedSnapshot(editor, snapshotPath);
  if (placed.isNull()) {
    error = QStringLiteral("Spotlight handle smoke: nothing was rendered");
    return false;
  }
  // Its bottom-right handle is at widget (500,400), on the bounds and outside
  // the ellipse. Dragging it in must resize the spotlight.
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(500, 400));
  QTest::mouseMove(&editor, QPoint(430, 340), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(430, 340));
  application.processEvents();
  const QImage resized = flushedSnapshot(editor, snapshotPath);
  if (resized == placed) {
    error = QStringLiteral("Dragging a spotlight's handle did nothing");
    return false;
  }
  // A resize keeps the opposite corner: moving it by the same delta would
  // have produced a different picture.
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(400, 325));
  QTest::mouseMove(&editor, QPoint(330, 265), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(330, 265));
  application.processEvents();
  if (flushedSnapshot(editor, snapshotPath) == resized) {
    error = QStringLiteral("Dragging a spotlight's handle moved it instead of "
                           "resizing it");
    return false;
  }
  editor.close();
  QFile::remove(snapshotPath);
  return true;
}

/** Canvas boundary policies clip the presentation, never the stored layer. */
bool runCanvasBoundaryModeSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 100, 100};
  capture.monitor.pixelSize = {100, 100};
  capture.monitor.scale = 1.0;
  capture.source = QImage(100, 100, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();

  Annotation outside;
  outside.kind = Annotation::Kind::Rectangle;
  outside.start = {50, 40};
  outside.end = {260, 80};
  outside.color = QColor(QStringLiteral("#ff375f"));
  outside.size = 4.0;
  outside.id = 1;

  Operation annotate;
  annotate.type = Operation::Type::Annotate;
  annotate.annotations = {outside};
  OperationLog log;
  log.ops = {annotate};
  log.index = 1;
  log.nextId = 2;
  log.previewSize = capture.previewSize;

  const QRectF sourceFrame(QPointF(), QSizeF(capture.previewSize));
  const QRectF framedCanvas = captureCanvasRect(
      sourceFrame.size(), {outside}, CanvasBoundaryMode::Framed);
  const QRectF overflowCanvas = captureCanvasRect(
      sourceFrame.size(), {outside}, CanvasBoundaryMode::Overflow);
  const QRectF imageCanvas = captureCanvasRect(
      sourceFrame.size(), {outside}, CanvasBoundaryMode::Image);
  if (captureCanvasRect(sourceFrame.size(), {outside}) != framedCanvas ||
      // Right edge: the box's stroke ends at 263, plus Framed's 15 px of mat
      // beyond a layer that outgrows the normal 64 px frame.
      framedCanvas != QRectF(-64, -64, 342, 228) ||
      overflowCanvas != QRectF(0, 0, 263, 100) ||
      imageCanvas != sourceFrame ||
      captureCanvasRect(sourceFrame.size(), {},
                        CanvasBoundaryMode::Overflow) != sourceFrame) {
    error = QStringLiteral("Canvas boundary geometry reached the wrong bounds");
    return false;
  }

  const auto expectedOutput = [&](CanvasBoundaryMode mode) {
    return renderCapture(capture, sourceFrame, {outside},
                         BackgroundStyle::None, true, mode);
  };
  const QImage framedOutput = expectedOutput(CanvasBoundaryMode::Framed);
  const QImage overflowOutput = expectedOutput(CanvasBoundaryMode::Overflow);
  const QImage imageOutput = expectedOutput(CanvasBoundaryMode::Image);
  const QImage framedOff =
      renderCapture(capture, sourceFrame, {outside}, BackgroundStyle::Off, true,
                    CanvasBoundaryMode::Framed);
  const QImage overflowColor = renderCapture(
      capture, sourceFrame, {outside}, BackgroundStyle::Aurora, true,
      CanvasBoundaryMode::Overflow);
  const QImage imageColor = renderCapture(capture, sourceFrame, {outside},
                                          BackgroundStyle::Aurora, true,
                                          CanvasBoundaryMode::Image);
  QImage customBackdrop(20, 20, QImage::Format_ARGB32_Premultiplied);
  const QColor customGreen(QStringLiteral("#18a558"));
  customBackdrop.fill(customGreen);
  const QImage framedCustom =
      renderCapture(capture, sourceFrame, {outside}, BackgroundStyle::Custom,
                    true, CanvasBoundaryMode::Framed, customBackdrop);
  const QImage overflowCustom =
      renderCapture(capture, sourceFrame, {outside}, BackgroundStyle::Custom,
                    true, CanvasBoundaryMode::Overflow, customBackdrop);
  const QImage imageCustom =
      renderCapture(capture, sourceFrame, {outside}, BackgroundStyle::Custom,
                    true, CanvasBoundaryMode::Image, customBackdrop);
  BackgroundStyle parsedCustom = BackgroundStyle::None;
  if (framedOutput.size() != framedCanvas.size().toSize() ||
      overflowOutput.size() != overflowCanvas.size().toSize() ||
      imageOutput.size() != imageCanvas.size().toSize() ||
      !(framedOutput.width() > overflowOutput.width() &&
        overflowOutput.width() > imageOutput.width()) ||
      framedOutput.pixelColor(0, 0).alpha() != 255 ||
      framedOff.size() != framedOutput.size() ||
      framedOff.pixelColor(0, 0).alpha() != 0 ||
      overflowOutput.pixelColor(200, 10).alpha() != 0 ||
      overflowColor.size() != overflowOutput.size() ||
      overflowColor.pixelColor(200, 10).alpha() != 255 ||
      imageColor != imageOutput ||
      framedCustom.size() != framedOutput.size() ||
      framedCustom.pixelColor(0, 0) != customGreen ||
      overflowCustom.size() != overflowOutput.size() ||
      overflowCustom.pixelColor(200, 10) != customGreen ||
      imageCustom != imageOutput ||
      backgroundStyleName(BackgroundStyle::Custom) !=
          QStringLiteral("custom") ||
      !backgroundStyleFromName(QStringLiteral("custom"), parsedCustom) ||
      parsedCustom != BackgroundStyle::Custom) {
    error = QStringLiteral("Canvas boundary exports were not clipped in order");
    return false;
  }

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::File,
                       QuickOutputMode::None, log);
  editor.resize(640, 480);
  editor.show();
  application.processEvents();
  if (editor.currentCanvasBoundaryForTest() != CanvasBoundaryMode::Framed ||
      editor.currentCanvasForTest() != framedCanvas ||
      editor.renderCurrentOutput() != framedOutput) {
    error = QStringLiteral("Canvas did not default to Framed");
    return false;
  }

  QTest::keyClick(&editor, Qt::Key_G);
  application.processEvents();
  if (editor.currentCanvasBoundaryForTest() != CanvasBoundaryMode::Overflow ||
      editor.currentCanvasForTest() != overflowCanvas ||
      editor.currentAnnotationsForTest() != QVector<Annotation>{outside} ||
      editor.renderCurrentOutput() != overflowOutput ||
      !editor.statusForTest().contains(QStringLiteral("Canvas: Overflow")) ||
      editor.operationLog().constLast().type !=
          Operation::Type::CanvasBoundary ||
      editor.operationLog().constLast().canvasBoundary !=
          CanvasBoundaryMode::Overflow) {
    error = QStringLiteral("G did not switch non-destructively to Overflow");
    return false;
  }

  if (!editor.waitForSnapshot() || editor.workingLogPath().isEmpty()) {
    error = QStringLiteral("Overflow boundary was not persisted");
    return false;
  }
  // File-mode construction autosaves immediately to the per-process working
  // path. Keep the original persisted log separate before creating its reader.
  QTemporaryDir persisted;
  const QString persistedLog = persisted.filePath(QStringLiteral("capture.json"));
  if (!persisted.isValid() || !QFile::copy(editor.workingLogPath(), persistedLog)) {
    error = QStringLiteral("Could not isolate the persisted boundary log");
    return false;
  }
  CaptureEditor restored(capture, CaptureEditor::CaptureMode::File);
  // Force the new editor's initial save to finish first: restoring must not
  // depend on winning a race against its replacement of the shared log.
  if (!restored.waitForSnapshot()) {
    error = QStringLiteral("Restored editor initial snapshot failed");
    return false;
  }
  QString restoreError;
  if (!restored.restoreOperationLog(persistedLog, restoreError) ||
      restored.currentCanvasBoundaryForTest() !=
          CanvasBoundaryMode::Overflow ||
      restored.currentCanvasForTest() != overflowCanvas ||
      restored.currentAnnotationsForTest() != QVector<Annotation>{outside} ||
      restored.renderCurrentOutput() != overflowOutput) {
    error =
        QStringLiteral("Restoring Overflow changed its layers or clipping: %1")
            .arg(restoreError);
    return false;
  }
  if (!restored.waitForSnapshot()) {
    error = QStringLiteral("Restored boundary snapshot failed");
    return false;
  }
  restored.close();

  QTest::keyClick(&editor, Qt::Key_G);
  application.processEvents();
  if (editor.currentCanvasBoundaryForTest() != CanvasBoundaryMode::Image ||
      editor.currentCanvasForTest() != imageCanvas ||
      editor.currentAnnotationsForTest() != QVector<Annotation>{outside} ||
      editor.renderCurrentOutput() != imageOutput ||
      !editor.statusForTest().contains(QStringLiteral("Canvas: Image"))) {
    error = QStringLiteral("G did not switch non-destructively to Image");
    return false;
  }

  QTest::keyClick(&editor, Qt::Key_G, Qt::ShiftModifier);
  QTest::keyClick(&editor, Qt::Key_G, Qt::ShiftModifier);
  application.processEvents();
  if (editor.currentCanvasBoundaryForTest() != CanvasBoundaryMode::Framed ||
      editor.currentCanvasForTest() != framedCanvas ||
      editor.currentAnnotationsForTest() != QVector<Annotation>{outside} ||
      editor.renderCurrentOutput() != framedOutput) {
    error = QStringLiteral("Shift+G did not cycle backward to Framed");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (editor.currentCanvasBoundaryForTest() !=
          CanvasBoundaryMode::Overflow ||
      editor.renderCurrentOutput() != overflowOutput) {
    error = QStringLiteral("Undo did not restore the prior canvas boundary");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
  application.processEvents();
  if (editor.currentCanvasBoundaryForTest() != CanvasBoundaryMode::Framed ||
      editor.renderCurrentOutput() != framedOutput) {
    error = QStringLiteral("Redo did not restore the Framed boundary");
    return false;
  }

  editor.close();
  return true;
}

/** Fullscreen edit chrome is a workspace around the current canvas: a layer
 *  may begin there and grow the document, while source tools, chrome, and the
 *  strict Image boundary remain inert. */
bool runOffCanvasCreationSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 400, 300};
  capture.monitor.pixelSize = {400, 300};
  capture.monitor.scale = 1.0;
  capture.source = QImage(400, 300, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::Fullscreen);
  editor.setSuppressSnapshots(true);
  editor.resize(1200, 700);
  editor.show();
  application.processEvents();

  const QRectF sourceCanvas(QPointF(), capture.previewSize);
  const QRectF initialImage = editor.editImageRectForTest();
  const QPoint outside(qRound(initialImage.left() - 180.0),
                       qRound(initialImage.center().y()));
  const QPoint inside(qRound(initialImage.left() + 120.0), outside.y());
  if (outside.x() < 1 || initialImage.contains(outside) ||
      !initialImage.contains(inside)) {
    error = QStringLiteral("Off-canvas fixture had no fullscreen workspace");
    return false;
  }
  const auto drag = [&](const QPoint &from, const QPoint &to) {
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, from);
    QTest::mouseMove(&editor, to, 20);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, to);
    application.processEvents();
  };

  // The start is in unused fullscreen space and the head is over the source.
  QTest::keyClick(&editor, Qt::Key_A);
  QTest::mouseMove(&editor, outside, 20);
  application.processEvents();
  if (editor.cursor().shape() != Qt::CrossCursor) {
    error = QStringLiteral("Arrow did not advertise the off-canvas workspace");
    return false;
  }
  drag(outside, inside);
  if (editor.currentAnnotationsForTest().size() != 1 ||
      editor.currentAnnotationsForTest().constFirst().kind !=
          Annotation::Kind::Arrow ||
      editor.currentAnnotationsForTest().constFirst().start.x() >= -100.0 ||
      editor.currentAnnotationsForTest().constFirst().end.x() <= 0.0 ||
      editor.currentCanvasForTest().left() >= 0.0 ||
      editor.operationLog().constLast().type != Operation::Type::Annotate) {
    error =
        QStringLiteral("Arrow could not begin outside and point into canvas");
    return false;
  }
  const Annotation arrow = editor.currentAnnotationsForTest().constFirst();

  // Once the arrow grows the canvas, its outer tail is a normal place to add
  // a label. This is the intended callout workflow, not a special arrow/text
  // relationship: both remain ordinary undoable vector operations.
  QTest::keyClick(&editor, Qt::Key_T);
  const QPointF labelPoint = arrow.start + QPointF(8, -34);
  QTest::mouseClick(
      &editor, Qt::LeftButton, Qt::NoModifier,
      editor.annotationPointToWidgetForTest(labelPoint).toPoint());
  application.processEvents();
  auto *textEditor =
      qobject_cast<QPlainTextEdit *>(QApplication::focusWidget());
  if (textEditor == nullptr) {
    error = QStringLiteral("Arrow tail did not accept a text annotation");
    return false;
  }
  QTest::keyClicks(textEditor, QStringLiteral("Outside note"));
  QTest::keyClick(textEditor, Qt::Key_Return, Qt::ControlModifier);
  application.processEvents();
  if (editor.currentAnnotationsForTest().size() != 2 ||
      editor.currentAnnotationsForTest().constLast().kind !=
          Annotation::Kind::Text ||
      annotationTextBounds(editor.currentAnnotationsForTest().constLast())
              .left() >= 0.0 ||
      editor.currentCanvasForTest() !=
          captureCanvasRect(sourceCanvas.size(),
                            editor.currentAnnotationsForTest()) ||
      editor.renderCurrentOutput().size() !=
          editor.currentCanvasForTest().size().toSize()) {
    error = QStringLiteral("Off-canvas arrow label did not enter the output");
    return false;
  }

  // The grown strip is canvas for vector paint, but it is not screenshot
  // data. Redaction cannot begin there even after another layer made it part
  // of the document.
  QTest::keyClick(&editor, Qt::Key_D);
  const QPoint sourceOutside = editor
                                   .annotationPointToWidgetForTest(QPointF(
                                       arrow.start.x(), arrow.start.y() + 80.0))
                                   .toPoint();
  const QPoint sourceInside =
      editor
          .annotationPointToWidgetForTest(QPointF(80.0, arrow.start.y() + 80.0))
          .toPoint();
  drag(sourceOutside, sourceInside);
  if (editor.currentAnnotationsForTest().size() != 2) {
    error = QStringLiteral("Redaction began in a grown background strip");
    return false;
  }

  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (!editor.currentAnnotationsForTest().isEmpty() ||
      editor.currentCanvasForTest() != sourceCanvas) {
    error = QStringLiteral("Undo did not contract the off-canvas workflow");
    return false;
  }

  // Press-to-place tools need an unclamped point too; otherwise every marker
  // stamped in the surround would pile up on the old canvas edge.
  QTest::keyClick(&editor, Qt::Key_C);
  QTest::mouseMove(&editor, outside + QPoint(7, 0), 20);
  QTest::mouseMove(&editor, outside, 20);
  application.processEvents();
  const QImage markerHover = editor.grab().toImage();
  bool markerGhost = false;
  for (int y = std::max(0, outside.y() - 30);
       y <= std::min(markerHover.height() - 1, outside.y() + 20) &&
       !markerGhost;
       ++y) {
    for (int x = std::max(0, outside.x() - 30);
         x <= std::min(markerHover.width() - 1, outside.x() + 20); ++x) {
      const QColor pixel = markerHover.pixelColor(x, y);
      if (pixel.red() > 120 && pixel.red() > pixel.green() + 40 &&
          pixel.red() > pixel.blue() + 20) {
        markerGhost = true;
        break;
      }
    }
  }
  if (editor.cursor().shape() != Qt::PointingHandCursor || !markerGhost) {
    error = QStringLiteral("Off-canvas marker preview was not visible");
    return false;
  }
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, outside);
  application.processEvents();
  if (editor.currentAnnotationsForTest().size() != 1 ||
      editor.currentAnnotationsForTest().constFirst().kind !=
          Annotation::Kind::Marker ||
      editor.currentAnnotationsForTest().constFirst().start.x() >= -100.0 ||
      editor.currentCanvasForTest().left() >= 0.0) {
    error = QStringLiteral("Marker placement clamped to the old canvas edge");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();

  // Text can also be the first layer that grows a side, independently of an
  // arrow having already made that position part of the canvas.
  QTest::keyClick(&editor, Qt::Key_T);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, outside);
  application.processEvents();
  textEditor = qobject_cast<QPlainTextEdit *>(QApplication::focusWidget());
  if (textEditor == nullptr) {
    error = QStringLiteral("Text could not begin outside the current canvas");
    return false;
  }
  QTest::keyClicks(textEditor, QStringLiteral("Standalone note"));
  QTest::keyClick(textEditor, Qt::Key_Return, Qt::ControlModifier);
  application.processEvents();
  if (editor.currentAnnotationsForTest().size() != 1 ||
      editor.currentAnnotationsForTest().constFirst().kind !=
          Annotation::Kind::Text ||
      annotationTextBounds(editor.currentAnnotationsForTest().constFirst())
              .left() >= 0.0 ||
      editor.currentCanvasForTest().left() >= 0.0) {
    error = QStringLiteral("Standalone text did not grow the canvas");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();

  const QPoint rightOutside(qRound(initialImage.right() + 40), outside.y());
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, rightOutside);
  textEditor = qobject_cast<QPlainTextEdit *>(QApplication::focusWidget());
  if (!textEditor) {
    error = QStringLiteral("Right-side workspace did not start a text draft");
    return false;
  }
  QTest::keyClicks(textEditor, QStringLiteral("Right-side note"));
  application.processEvents();
  if (textEditor->width() <= 150 ||
      textEditor->horizontalScrollBar()->maximum() != 0) {
    error = QStringLiteral("Right-side off-canvas draft was clipped while typing");
    return false;
  }
  QTest::keyClick(textEditor, Qt::Key_Return, Qt::ControlModifier);
  if (editor.currentAnnotationsForTest().size() != 1 ||
      editor.currentCanvasForTest().right() <= sourceCanvas.right()) {
    error = QStringLiteral("Right-side text did not grow the canvas");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();

  // Screenshot-derived operations have nothing meaningful to do in the
  // surround, and the narrow band occupied by editor chrome is never canvas.
  QTest::keyClick(&editor, Qt::Key_D);
  drag(outside, inside);
  QTest::keyClick(&editor, Qt::Key_A);
  const QRectF arrowButton =
      editor.toolbarButtonRectForTest(QStringLiteral("tool-arrow"));
  const QPoint chromeGap(outside.x(), qRound(arrowButton.bottom() + 2.0));
  drag(chromeGap, inside);
  if (!editor.currentAnnotationsForTest().isEmpty()) {
    error = QStringLiteral("Source tool or editor chrome grew the canvas");
    return false;
  }

  // Image is the explicit strict boundary: starting outside it must stay a
  // no-op even for a tool that grows Framed and Overflow canvases.
  QTest::keyClick(&editor, Qt::Key_G, Qt::ShiftModifier);
  application.processEvents();
  if (editor.currentCanvasBoundaryForTest() != CanvasBoundaryMode::Image) {
    error = QStringLiteral("Off-canvas fixture did not enter Image boundary");
    return false;
  }
  drag(outside, inside);
  if (!editor.currentAnnotationsForTest().isEmpty() ||
      editor.currentCanvasForTest() != sourceCanvas) {
    error = QStringLiteral("Image boundary accepted an off-canvas start");
    return false;
  }
  // A zoomed image may extend underneath chrome, but those pixels must
  // never become actionable annotation workspace.
  for (int i = 0; i < 10; ++i) {
    QWheelEvent zoom(QPointF(inside), editor.mapToGlobal(inside), QPoint(),
                     QPoint(0, 120), Qt::NoButton, Qt::ControlModifier,
                     Qt::NoScrollPhase, false);
    QApplication::sendEvent(&editor, &zoom);
  }
  const QPoint underChrome(inside.x(), editor.height() - 2);
  if (!editor.editImageRectForTest().contains(underChrome)) {
    error = QStringLiteral("Zoom fixture did not extend under editor chrome");
    return false;
  }
  drag(underChrome, inside);
  if (!editor.currentAnnotationsForTest().isEmpty()) {
    error = QStringLiteral("Zoomed image accepted an annotation under chrome");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_0, Qt::ControlModifier);

  return true;
}

/** Runs the interaction and rendering smoke checks. */
bool runSelectOutsideCanvasSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();
  const QString snapshotPath = temporarySnapshotPath();

  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(700, 500), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(700, 500));
  application.processEvents();
  const QRectF selection(100, 100, 600, 400);
  const QRectF sourceCanvas(QPointF(), selection.size());
  const auto widgetPoint = [&](const QPointF &point) {
    const QPointF mapped = editor.annotationPointToWidgetForTest(point);
    return QPoint(qRound(mapped.x()), qRound(mapped.y()));
  };
  const auto currentOutput = [&] {
    return flushedSnapshot(editor, snapshotPath);
  };
  const auto expectedCurrent = [&](BackgroundStyle background,
                                   bool imageShadow = true) {
    return renderCapture(capture, selection,
                         editor.currentAnnotationsForTest(), background,
                         imageShadow);
  };
  const auto canvasIsDerived = [&] {
    return editor.currentCanvasForTest() ==
           captureCanvasRect(selection.size(),
                             editor.currentAnnotationsForTest());
  };
  const QColor slate(QStringLiteral("#242424"));
  const auto isSlateShadow = [&](const QColor &pixel) {
    return pixel.alpha() == 255 && pixel.red() < slate.red() &&
           pixel.green() < slate.green() && pixel.blue() < slate.blue();
  };
  const auto drag = [&](const QPoint &from, const QPoint &to) {
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, from);
    QTest::mouseMove(&editor, to, 20);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, to);
    application.processEvents();
  };

  // Start with a layer wholly inside the source frame.
  QTest::keyClick(&editor, Qt::Key_R);
  drag(widgetPoint({300, 140}), widgetPoint({450, 260}));
  if (editor.currentAnnotationsForTest().size() != 1 ||
      editor.currentAnnotationsForTest().constFirst().kind !=
          Annotation::Kind::Rectangle ||
      editor.currentCanvasForTest() != sourceCanvas || !canvasIsDerived()) {
    error = QStringLiteral("Outside-canvas smoke: rectangle did not render");
    return false;
  }

  const QImage inside = currentOutput();
  if (inside != expectedCurrent(BackgroundStyle::None)) {
    error = QStringLiteral("Inside rectangle output did not match its layers");
    return false;
  }

  // Carry it across the right edge. Canvas mapping stays fixed for the whole
  // drag and refits only after the patch commits.
  QTest::keyClick(&editor, Qt::Key_V);
  const Annotation initial = editor.currentAnnotationsForTest().constFirst();
  const QPointF initialMovePoint(
      initial.start.x() + (initial.end.x() - initial.start.x()) * 0.3,
      initial.start.y());
  const QPoint moveStart = widgetPoint(initialMovePoint);
  drag(moveStart, moveStart + QPoint(220, 0));
  if (editor.currentAnnotationsForTest().size() != 1 || !canvasIsDerived() ||
      editor.currentCanvasForTest().right() <= sourceCanvas.right()) {
    error = QStringLiteral("Outside-canvas smoke: rectangle did not move");
    return false;
  }
  const Annotation shifted = editor.currentAnnotationsForTest().constFirst();
  const QRectF shiftedCanvas = editor.currentCanvasForTest();
  const QImage shiftedOutput = currentOutput();
  const QPoint shiftedSourceOrigin(qRound(-shiftedCanvas.left()),
                                   qRound(-shiftedCanvas.top()));
  if (shiftedOutput != expectedCurrent(BackgroundStyle::None) ||
      shiftedOutput.size() != shiftedCanvas.size().toSize() ||
      !isSlateShadow(shiftedOutput.pixelColor(shiftedSourceOrigin +
                                              QPoint(610, 350))) ||
      shiftedOutput.pixelColor(shiftedSourceOrigin + QPoint(650, 350)) !=
          slate ||
      shiftedOutput.pixelColor(shiftedSourceOrigin + QPoint(599, 350)) !=
          QColor(QStringLiteral("#182030"))) {
    error = QStringLiteral(
        "Right-side growth did not shadow only the source card");
    return false;
  }

  // Resize its exposed bottom-right handle farther out, then verify that undo
  // and redo derive the exact prior/new canvases instead of accumulating a
  // copied extension.
  const QPoint resizeStart = widgetPoint(shifted.end);
  drag(resizeStart, widgetPoint(shifted.end + QPointF(50, 170)));
  const Annotation resized = editor.currentAnnotationsForTest().constFirst();
  const QRectF resizedCanvas = editor.currentCanvasForTest();
  const QImage resizedOutput = currentOutput();
  if (!canvasIsDerived() || resizedCanvas.right() <= shiftedCanvas.right() ||
      resizedCanvas.bottom() <= sourceCanvas.bottom() ||
      resizedOutput != expectedCurrent(BackgroundStyle::None)) {
    error = QStringLiteral(
        "Dragging an exposed handle did not grow the canvas again");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (editor.currentAnnotationsForTest().constFirst() != shifted ||
      editor.currentCanvasForTest() != shiftedCanvas ||
      currentOutput() != shiftedOutput) {
    error = QStringLiteral("Undo did not restore the outside-handle resize");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
  application.processEvents();
  if (editor.currentAnnotationsForTest().constFirst() != resized ||
      editor.currentCanvasForTest() != resizedCanvas ||
      currentOutput() != resizedOutput) {
    error = QStringLiteral("Redo did not replay the grown-handle resize");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();

  // Carry the layer through the top-left. This forces a non-zero source
  // offset and verifies that the shadow stays anchored to the old frame.
  const QPointF shiftedMovePoint(
      shifted.start.x() + (shifted.end.x() - shifted.start.x()) * 0.3,
      shifted.start.y());
  const QPoint shiftedStart = widgetPoint(shiftedMovePoint);
  drag(shiftedStart, shiftedStart + QPoint(-600, -190));
  const QRectF offsetCanvas = editor.currentCanvasForTest();
  const QImage slateOutput = currentOutput();
  if (!canvasIsDerived() || offsetCanvas.left() >= 0 ||
      offsetCanvas.top() >= 0 ||
      slateOutput != expectedCurrent(BackgroundStyle::None)) {
    error = QStringLiteral(
        "Top-left drag did not grow a stable offset canvas");
    return false;
  }
  const QPoint sourceOrigin(qRound(-offsetCanvas.left()),
                            qRound(-offsetCanvas.top()));
  if (slateOutput.pixelColor(sourceOrigin + QPoint(300, 300)) !=
          QColor(QStringLiteral("#182030")) ||
      !isSlateShadow(
          slateOutput.pixelColor(sourceOrigin + QPoint(-5, 300))) ||
      slateOutput.pixelColor(0, sourceOrigin.y() + 300) != slate ||
      slateOutput.pixelColor(sourceOrigin + QPoint(0, 300)) !=
          QColor(QStringLiteral("#182030")) ||
      slateOutput != currentOutput()) {
    error = QStringLiteral(
        "Grown output shifted the source or misplaced its shadow");
    return false;
  }

  // Shift+B is a document edit, not another backdrop step: it removes only
  // the source card's shadow, can be undone/redone, and survives sidecar
  // persistence with the implicit Slate backdrop still implicit.
  QTest::keyClick(&editor, Qt::Key_B, Qt::ShiftModifier);
  application.processEvents();
  const QImage noShadowOutput = currentOutput();
  if (noShadowOutput == slateOutput ||
      noShadowOutput != expectedCurrent(BackgroundStyle::None, false) ||
      noShadowOutput.pixelColor(sourceOrigin + QPoint(-5, 300)) != slate ||
      editor.operationLog().isEmpty() ||
      editor.operationLog().constLast().type != Operation::Type::Background ||
      editor.operationLog().constLast().background != BackgroundStyle::None ||
      editor.operationLog().constLast().imageShadow) {
    error = QStringLiteral("Shift+B did not disable only the drop shadow");
    return false;
  }
  if (!editor.waitForSnapshot() || editor.workingLogPath().isEmpty()) {
    error = QStringLiteral("Disabled shadow operation was not persisted");
    return false;
  }
  CaptureEditor shadowRestored(capture);
  QString shadowRestoreError;
  if (!shadowRestored.restoreOperationLog(editor.workingLogPath(),
                                          shadowRestoreError) ||
      shadowRestored.renderCurrentOutput() != noShadowOutput) {
    error = QStringLiteral("Restoring disabled shadow changed output: %1")
                .arg(shadowRestoreError);
    return false;
  }
  // Restoring starts an autosave to the shared per-process working path.
  // Drain it before the original editor begins another history write.
  if (!shadowRestored.waitForSnapshot()) {
    error = QStringLiteral("Restored shadow snapshot failed");
    return false;
  }
  shadowRestored.close();
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (currentOutput() != slateOutput) {
    error = QStringLiteral("Undo did not restore the default drop shadow");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
  application.processEvents();
  if (currentOutput() != noShadowOutput) {
    error = QStringLiteral("Redo did not disable the drop shadow again");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_B, Qt::ShiftModifier);
  application.processEvents();
  if (currentOutput() != slateOutput) {
    error = QStringLiteral("Shift+B did not toggle the drop shadow back on");
    return false;
  }

  // Automatic growth starts on an implicit shadowed-gray mat but remains in
  // fullscreen mode: B runs through every shadowed color, then shadowed gray,
  // flat gray, and explicit Off before wrapping back to blue.
  struct BackdropStep {
    BackgroundStyle style;
    bool shadow;
  };
  const std::array<BackdropStep, 7> grownCycle{{
      {BackgroundStyle::Aurora, true},
      {BackgroundStyle::Sunset, true},
      {BackgroundStyle::Lagoon, true},
      {BackgroundStyle::Violet, true},
      {BackgroundStyle::Slate, true},
      {BackgroundStyle::Slate, false},
      {BackgroundStyle::Off, true},
  }};
  for (const BackdropStep step : grownCycle) {
    QTest::keyClick(&editor, Qt::Key_B);
    application.processEvents();
    const Operation &operation = editor.operationLog().constLast();
    if (operation.type != Operation::Type::Background ||
        operation.background != step.style ||
        operation.imageShadow != step.shadow ||
        currentOutput() != expectedCurrent(step.style, step.shadow) ||
        editor.currentCanvasForTest() != offsetCanvas) {
      error = QStringLiteral("Grown backdrop cycle reached the wrong state");
      return false;
    }
  }
  // Leave this larger fixture on shadowed gray for the movement, contraction,
  // and operation-log checks below.
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (currentOutput() != slateOutput) {
    error = QStringLiteral(
        "Undoing the grown backdrop wrap did not restore shadowed Slate");
    return false;
  }

  // Moving the layer wholly back over the source contracts the canvas. Undo
  // grows it from vector geometry again; delete contracts it for the same
  // reason, with no special raster-resize operation to replay.
  const Annotation offset = editor.currentAnnotationsForTest().constFirst();
  const QPointF offsetMovePoint(
      offset.start.x() + (offset.end.x() - offset.start.x()) * 0.3,
      offset.start.y());
  const QPoint offsetStart = widgetPoint(offsetMovePoint);
  drag(offsetStart, offsetStart + QPoint(300, 150));
  if (editor.currentCanvasForTest() != sourceCanvas || !canvasIsDerived()) {
    error = QStringLiteral("Moving a layer back in did not contract canvas");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (editor.currentCanvasForTest() != offsetCanvas ||
      currentOutput() != slateOutput) {
    error = QStringLiteral("Undo did not regrow the offset canvas");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Delete);
  application.processEvents();
  if (!editor.currentAnnotationsForTest().isEmpty() ||
      editor.currentCanvasForTest() != sourceCanvas) {
    error = QStringLiteral("Deleting the outside layer did not contract canvas");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (editor.currentCanvasForTest() != offsetCanvas ||
      currentOutput() != slateOutput) {
    error = QStringLiteral("Undo delete did not regrow canvas");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
  application.processEvents();

  // Typing across the frame grows by the committed glyph/pill bounds. Undo,
  // redo, and operation-log restore all derive the same canvas and pixels.
  QTest::keyClick(&editor, Qt::Key_T);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                    widgetPoint({570, 100}));
  application.processEvents();
  auto *inlineEditor =
      qobject_cast<QPlainTextEdit *>(QApplication::focusWidget());
  if (inlineEditor == nullptr) {
    error = QStringLiteral("Text growth did not open the inline editor");
    return false;
  }
  QTest::keyClicks(inlineEditor,
                   QStringLiteral("Canvas grows for typed labels"));
  QTest::keyClick(inlineEditor, Qt::Key_Return, Qt::ControlModifier);
  application.processEvents();
  if (editor.currentAnnotationsForTest().size() != 1 ||
      editor.currentAnnotationsForTest().constFirst().kind !=
          Annotation::Kind::Text ||
      editor.currentCanvasForTest().right() <= sourceCanvas.right() ||
      !canvasIsDerived()) {
    error = QStringLiteral("Committed text did not grow past the frame");
    return false;
  }
  const QVector<Annotation> textAnnotations =
      editor.currentAnnotationsForTest();
  const QRectF textCanvas = editor.currentCanvasForTest();
  const QImage textOutput = currentOutput();
  const QPoint textSourceOrigin(qRound(-textCanvas.left()),
                                qRound(-textCanvas.top()));
  if (textOutput != expectedCurrent(BackgroundStyle::None) ||
      !isSlateShadow(textOutput.pixelColor(textSourceOrigin +
                                           QPoint(610, 350))) ||
      textOutput.pixelColor(textSourceOrigin + QPoint(650, 350)) != slate) {
    error = QStringLiteral(
        "Text growth did not keep the source shadow on default Slate");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (!editor.currentAnnotationsForTest().isEmpty() ||
      editor.currentCanvasForTest() != sourceCanvas) {
    error = QStringLiteral("Undo text did not contract canvas");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
  application.processEvents();
  if (editor.currentAnnotationsForTest() != textAnnotations ||
      editor.currentCanvasForTest() != textCanvas ||
      currentOutput() != textOutput) {
    error = QStringLiteral("Redo text did not replay canvas growth");
    return false;
  }

  // Crop handles still belong to the source frame inside the wider canvas.
  // Moving its left edge keeps the text at the same absolute capture point,
  // including after Crop replay.
  const QPointF absoluteTextStart =
      editor.currentSelection().topLeft() + textAnnotations.constFirst().start;
  QTest::keyClick(&editor, Qt::Key_V);
  const QRectF sourceFrame = editor.sourceFrameWidgetRectForTest();
  const qreal cropScale = editor.editScaleForTest();
  const QPointF textOnScreen =
      editor.annotationPointToWidgetForTest(textAnnotations.constFirst().start);
  const QPoint cropLeft(qRound(sourceFrame.left() - 7),
                        qRound(sourceFrame.center().y()));
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, cropLeft);
  QTest::mouseMove(&editor, cropLeft + QPoint(20, 0), 20);
  application.processEvents();
  if (std::abs(editor.editScaleForTest() - cropScale) > 0.0001 ||
      QLineF(editor.annotationPointToWidgetForTest(
                 editor.currentAnnotationsForTest().constFirst().start),
             textOnScreen).length() > 0.01 || !canvasIsDerived()) {
    error = QStringLiteral("Live recrop shifted text on the grown canvas");
    return false;
  }
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      cropLeft + QPoint(20, 0));
  application.processEvents();
  const QRectF croppedSelection = editor.currentSelection();
  const QVector<Annotation> croppedAnnotations =
      editor.currentAnnotationsForTest();
  const QRectF croppedCanvas = editor.currentCanvasForTest();
  const QImage croppedOutput = currentOutput();
  const QPointF replayedAbsoluteStart =
      croppedSelection.topLeft() + croppedAnnotations.constFirst().start;
  if (croppedSelection.left() <= selection.left() || !canvasIsDerived() ||
      QLineF(absoluteTextStart, replayedAbsoluteStart).length() > 0.01) {
    error = QStringLiteral("Source recrop shifted grown text");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (editor.currentSelection() != selection ||
      editor.currentAnnotationsForTest() != textAnnotations ||
      editor.currentCanvasForTest() != textCanvas ||
      currentOutput() != textOutput) {
    error = QStringLiteral("Undo recrop changed grown text coordinates");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
  application.processEvents();
  if (editor.currentSelection() != croppedSelection ||
      editor.currentAnnotationsForTest() != croppedAnnotations ||
      editor.currentCanvasForTest() != croppedCanvas ||
      currentOutput() != croppedOutput) {
    error = QStringLiteral("Redo recrop did not replay grown coordinates");
    return false;
  }

  if (!editor.waitForSnapshot() || editor.workingLogPath().isEmpty()) {
    error = QStringLiteral("Text growth operation log was not persisted");
    return false;
  }
  CaptureEditor restored(capture);
  QString restoreError;
  if (!restored.restoreOperationLog(editor.workingLogPath(), restoreError) ||
      restored.currentSelection() != croppedSelection ||
      restored.currentAnnotationsForTest() != croppedAnnotations ||
      restored.currentCanvasForTest() != croppedCanvas ||
      restored.renderCurrentOutput() != croppedOutput) {
    error = QStringLiteral("Restoring text growth changed canvas: %1")
                .arg(restoreError);
    return false;
  }
  if (!restored.waitForSnapshot()) {
    error = QStringLiteral("Restored text-growth snapshot failed");
    return false;
  }
  restored.close();
  editor.close();
  QFile::remove(snapshotPath);
  return true;
}

/** The displayed mat is a scaled preview of the actual saved pixels. */
bool runBackdropPreviewMatchesExport(QApplication &application,
                                      const QString &outputRoot,
                                      QString &error) {
  const struct {
    QSize source;
    qreal nativeScale;
    bool windowed;
    BackgroundStyle background;
    bool shadow;
    bool grown;
    bool zoom;
  } cases[] = {{{320, 220}, 1.0, false, BackgroundStyle::Aurora, true, false, false},
               {{1500, 1000}, 1.5, true, BackgroundStyle::Lagoon, true, false, false},
               {{1400, 900}, 2.0, false, BackgroundStyle::Sunset, false, false, false},
               {{320, 220}, 2.0, true, BackgroundStyle::Violet, true, false, true},
               {{1200, 800}, 1.5, true, BackgroundStyle::Aurora, true, true, false},
               {{320, 220}, 1.0, false, BackgroundStyle::Slate, true, true, true}};
  int index = 0;
  for (const auto &fixture : cases) {
    CaptureData capture;
    capture.monitor.scale = fixture.nativeScale;
    capture.previewSize = fixture.source;
    capture.source = QImage(qRound(fixture.source.width() * fixture.nativeScale),
                            qRound(fixture.source.height() * fixture.nativeScale),
                            QImage::Format_ARGB32_Premultiplied);
    capture.source.fill(QColor(QStringLiteral("#527196")));
    Operation backdrop;
    backdrop.type = Operation::Type::Background;
    backdrop.background = fixture.background;
    backdrop.imageShadow = fixture.shadow;
    OperationLog log;
    log.ops = {backdrop};
    if (fixture.grown) {
      Annotation outside;
      outside.id = 1;
      outside.kind = Annotation::Kind::Rectangle;
      outside.start = {-80, -60};
      outside.end = {-30, -20};
      outside.color = Qt::red;
      outside.size = 3;
      Operation annotate;
      annotate.type = Operation::Type::Annotate;
      annotate.annotations = {outside};
      log.ops.push_back(annotate);
      log.nextId = 2;
    }
    log.index = log.ops.size();
    CaptureEditor editor(capture, CaptureEditor::CaptureMode::File,
                         QuickOutputMode::None, log);
    editor.setSuppressSnapshots(true);
    editor.setWindowedPresentation(fixture.windowed);
    editor.resize(1000, 850);
    editor.show();
    application.processEvents();
    const QString prefix = outputRoot + QStringLiteral("-backdrop-%1").arg(index++);
    const QImage exported = editor.renderCurrentOutput();
    if (!exported.save(prefix + QStringLiteral("-export.png")))
      return false;
    const QImage saved(prefix + QStringLiteral("-export.png"));
    const auto history = editor.operationLog();
    if (fixture.zoom) {
      const QPointF center = editor.sourceFrameWidgetRectForTest().center();
      QWheelEvent zoom(center, editor.mapToGlobal(center.toPoint()), {}, {0, 240},
                       Qt::NoButton, Qt::ControlModifier, Qt::NoScrollPhase, false);
      QApplication::sendEvent(&editor, &zoom);
      application.processEvents();
    }
    const QRectF source = editor.sourceFrameWidgetRectForTest();
    const QRectF canvas = editor.currentCanvasForTest();
    const qreal scaleX = source.width() / capture.source.width();
    const qreal scaleY = source.height() / capture.source.height();
    const QPointF sourceOrigin = fixture.grown
        ? QPointF(std::ceil(-canvas.left() * fixture.nativeScale),
                   std::ceil(-canvas.top() * fixture.nativeScale))
        : QPointF((saved.width() - capture.source.width()) / 2.0,
                   (saved.height() - capture.source.height()) / 2.0);
    const QRectF frame(source.topLeft() -
                           QPointF(sourceOrigin.x() * scaleX, sourceOrigin.y() * scaleY),
                        QSizeF(saved.width() * scaleX, saved.height() * scaleY));
    const QImage actual = editor.grab().toImage();
    QImage expected(actual.size(), QImage::Format_ARGB32_Premultiplied);
    expected.setDevicePixelRatio(actual.devicePixelRatio());
    expected.fill(Qt::transparent);
    {
      QPainter painter(&expected);
      painter.setRenderHint(QPainter::SmoothPixmapTransform);
      painter.drawImage(frame, saved);
    }
    actual.save(prefix + QStringLiteral("-editor.png"));
    expected.save(prefix + QStringLiteral("-expected.png"));
    if (!fixture.zoom &&
        !editor.editViewportRectForTest().adjusted(-1, -1, 1, 1).contains(frame)) {
      error = QStringLiteral("Backdrop fixture %1 did not fit the complete export")
                  .arg(index - 1);
      return false;
    }
    const QRect samples = frame.adjusted(3, 3, -3, -3)
                              .intersected(editor.editViewportRectForTest())
                              .toAlignedRect();
    int count = 0;
    int different = 0;
    qreal totalError = 0;
    for (int y = samples.top(); y <= samples.bottom(); y += 2) {
      for (int x = samples.left(); x <= samples.right(); x += 2) {
        // Exclude the source image and its crop controls. Compare the actual
        // gradient and shadow with the saved PNG at the same presentation size.
        const QPointF point(x, y);
        if (source.adjusted(-10, -10, 10, 10).contains(point))
          continue;
        const QColor a = grabLogicalPixel(actual, editor, point);
        const QColor b = grabLogicalPixel(expected, editor, point);
        const int delta = std::max({std::abs(a.red() - b.red()),
                                    std::abs(a.green() - b.green()),
                                    std::abs(a.blue() - b.blue())});
        totalError += delta;
        different += delta > 12;
        ++count;
      }
    }
    // Rasterizing vectors at display resolution differs slightly from scaling
    // native pixels, particularly along a shadow ring or annotation edge.
    if (count < 200 || totalError / count > 3 || different > count / 50) {
      error = QStringLiteral("Backdrop fixture %1 differs from its saved PNG: "
                             "%2 samples, mean error %3, %4 large differences")
                  .arg(index - 1).arg(count).arg(count ? totalError / count : 0)
                  .arg(different);
      return false;
    }
    if (!fixture.grown && source.width() / fixture.source.width() >= 0.9) {
      // Inside the upper-left corner, away from the external crop handle.
      // The old 10 px preview radius disagrees with the exported 14 px radius.
      const QPointF corner = source.topLeft() +
          QPointF(3, 3) * (source.width() / fixture.source.width());
      if (!colorNear(grabLogicalPixel(actual, editor, corner),
                     grabLogicalPixel(expected, editor, corner), 12)) {
        error = QStringLiteral("The preview corner radius differs from the export");
        return false;
      }
    }
    if (editor.operationLog() != history || editor.renderCurrentOutput() != exported) {
      error = QStringLiteral("Preview fitting or zooming changed the document");
      return false;
    }
    editor.close();
  }
  return true;
}

/** Fullscreen B starts with blue, runs through every shadowed color, then
 *  demonstrates shadowed gray, flat gray, Off, and its blue wrap. */
bool runFullscreenBackdropCycleSmoke(QApplication &application,
                                     QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 180, 120};
  capture.monitor.pixelSize = {180, 120};
  capture.monitor.scale = 1.0;
  capture.source = QImage(180, 120, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#527196")));
  capture.previewSize = capture.source.size();

  struct BackdropStep {
    BackgroundStyle style;
    bool shadow;
  };
  const std::array<BackdropStep, 8> fullscreenCycle{{
      {BackgroundStyle::Aurora, true},
      {BackgroundStyle::Sunset, true},
      {BackgroundStyle::Lagoon, true},
      {BackgroundStyle::Violet, true},
      {BackgroundStyle::Slate, true},
      {BackgroundStyle::Slate, false},
      {BackgroundStyle::Off, true},
      {BackgroundStyle::Aurora, true},
  }};

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::File);
  editor.resize(640, 480);
  editor.show();
  application.processEvents();
  QImage shadowedGray;
  QImage flatGray;
  for (const BackdropStep step : fullscreenCycle) {
    QTest::keyClick(&editor, Qt::Key_B);
    application.processEvents();
    const Operation &operation = editor.operationLog().constLast();
    const QImage output = editor.renderCurrentOutput();
    const QImage expected = renderCapture(capture, editor.currentSelection(),
                                          {}, step.style, step.shadow);
    if (operation.type != Operation::Type::Background ||
        operation.background != step.style ||
        operation.imageShadow != step.shadow || output != expected) {
      error =
          QStringLiteral("Fullscreen backdrop cycle reached the wrong state");
      return false;
    }
    if (step.style == BackgroundStyle::Slate && step.shadow)
      shadowedGray = output;
    else if (step.style == BackgroundStyle::Slate && !step.shadow)
      flatGray = output;
  }
  if (shadowedGray.isNull() || flatGray.isNull() || shadowedGray == flatGray) {
    error = QStringLiteral(
        "Shadowed and flat fullscreen gray rendered identically");
    return false;
  }
  editor.close();

  CaptureEditor overrideEditor(capture, CaptureEditor::CaptureMode::File);
  overrideEditor.resize(640, 480);
  overrideEditor.show();
  application.processEvents();
  QTest::keyClick(&overrideEditor, Qt::Key_B, Qt::ShiftModifier);
  QTest::keyClick(&overrideEditor, Qt::Key_B);
  const Operation &firstColor = overrideEditor.operationLog().constLast();
  if (firstColor.background != BackgroundStyle::Aurora ||
      !firstColor.imageShadow) {
    error = QStringLiteral(
        "Fullscreen B did not restore shadow on its first blue backdrop");
    return false;
  }
  QTest::keyClick(&overrideEditor, Qt::Key_B, Qt::ShiftModifier);
  application.processEvents();
  const Operation &manualOff = overrideEditor.operationLog().constLast();
  if (manualOff.background != BackgroundStyle::Aurora ||
      manualOff.imageShadow) {
    error = QStringLiteral("Shift+B did not disable the current color shadow");
    return false;
  }
  QTest::keyClick(&overrideEditor, Qt::Key_B);
  application.processEvents();
  const Operation &nextColor = overrideEditor.operationLog().constLast();
  if (nextColor.background != BackgroundStyle::Sunset ||
      !nextColor.imageShadow) {
    error = QStringLiteral(
        "B did not restore the next color's canonical shadow");
    return false;
  }
  overrideEditor.close();
  return true;
}


/** Checks that sampling a color is not a change of tool: the eyedropper
 *  hands back whatever was in hand, and recolors the layer that was selected
 *  rather than dropping the selection with it. */
bool runEyedropperSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  // A patch of a color nothing else uses, to sample from.
  QPainter painter(&capture.source);
  painter.fillRect(QRect(560, 380, 120, 120), QColor(QStringLiteral("#12b886")));
  painter.fillRect(QRect(560, 140, 120, 120), QColor(QStringLiteral("#f59f00")));
  painter.end();
  capture.previewSize = capture.source.size();
  const QString snapshotPath = temporarySnapshotPath();

  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(700, 500), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(700, 500));
  application.processEvents();

  // An arrow, selected, then a color sampled from the patch.
  QTest::keyClick(&editor, Qt::Key_A);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(200, 200));
  QTest::mouseMove(&editor, QPoint(360, 300), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(360, 300));
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_V);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(280, 250));
  application.processEvents();
  const QImage before = flushedSnapshot(editor, snapshotPath);
  QTest::keyClick(&editor, Qt::Key_A); // back to the arrow tool
  QTest::keyClick(&editor, Qt::Key_I); // eyedropper
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(620, 440));
  application.processEvents();
  const QImage recolored = flushedSnapshot(editor, snapshotPath);
  if (recolored == before) {
    error = QStringLiteral("Sampling a color did not recolor the selected "
                           "layer");
    return false;
  }
  // The layer is still the selected one, so a second color lands on it too.
  // That is the half a cleared selection would break: the recolor reads the
  // selected index, and dropping it makes every later sample a no-op.
  QTest::keyClick(&editor, Qt::Key_I);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(620, 200));
  application.processEvents();
  const QImage twice = flushedSnapshot(editor, snapshotPath);
  if (twice == recolored) {
    error = QStringLiteral("Sampling a color dropped the selection");
    return false;
  }
  // The tool that was in hand is still in hand: this drag draws a second
  // arrow. With the tool dropped for the select tool it would only have
  // marqueed, leaving the capture as it was.
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(200, 420));
  QTest::mouseMove(&editor, QPoint(340, 470), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(340, 470));
  application.processEvents();
  if (flushedSnapshot(editor, snapshotPath) == twice) {
    error = QStringLiteral("Sampling a color took the tool away");
    return false;
  }
  editor.close();
  QFile::remove(snapshotPath);
  return true;
}

/** Windowed, the color palette hangs off the pinned toolbar, not the canvas. */
bool runWindowedPaletteAnchorCheck(QApplication &application, QString &error,
                                   bool guideShown) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 1000, 800};
  capture.monitor.pixelSize = {1000, 800};
  capture.monitor.scale = 1.0;
  capture.source = QImage(1000, 800, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();

  CaptureEditor editor(capture);
  editor.setWindowedPresentation(true);
  editor.findChild<ShortcutGuide *>()->setExpanded(guideShown);
  editor.resize(1000, 800);
  editor.show();
  application.processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(900, 780), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(900, 780));
  application.processEvents();

  const qreal toolbarY =
      14 +
      (guideShown ? hotkeyLegendAnchoredSize(editorHotkeyEntries(), editor.width() - 28.0)
                        .height() : 0) +
      42;
  const QRectF palette = editor.colorPaletteRectForTest();
  if (!qFuzzyCompare(palette.top(), toolbarY + 36 + 4)) {
    error = QStringLiteral("Windowed palette sits at %1, not under the "
                           "toolbar at %2")
                .arg(palette.top())
                .arg(toolbarY + 36 + 4);
    return false;
  }

  const QRectF paletteButton =
      editor.toolbarButtonRectForTest(QStringLiteral("palette"));
  if (paletteButton.isEmpty()) {
    error = QStringLiteral("Windowed palette button is missing");
    return false;
  }
  QTest::mouseMove(&editor, paletteButton.center().toPoint(), 10);
  application.processEvents();
  if (!editor.colorPaletteOpenForTest()) {
    error = QStringLiteral("Hovering the windowed color button did not open "
                           "the palette");
    return false;
  }
  const QImage frame = editor.grab().toImage();
  // The band-filling capture's crop outline must stay clear below the open
  // palette; without the reserved row the dropdown covers it.
  const int imageTop = qRound(toolbarY) + 36 + 54;
  int outlinePixels = 0;
  for (int x = 140; x < 860; ++x) {
    for (int y = imageTop - 2; y <= imageTop; ++y) {
      const QColor color = frame.pixelColor(x, y);
      if (color.blue() > 110 && color.blue() > color.red() + color.green())
        ++outlinePixels;
    }
  }
  if (outlinePixels < 5) {
    error = QStringLiteral("Open palette covers the crop outline (%1 dash "
                           "pixels)")
                .arg(outlinePixels);
    return false;
  }
  const QColor swatch =
      frame.pixelColor(qRound(palette.left()) + 16, qRound(palette.top()) + 18);
  const int chroma =
      std::max({swatch.red(), swatch.green(), swatch.blue()}) -
      std::min({swatch.red(), swatch.green(), swatch.blue()});
  if (chroma < 60) {
    error = QStringLiteral("No colored swatch rendered under the windowed "
                           "toolbar (probe %1)")
                .arg(swatch.name());
    return false;
  }
  editor.close();
  return true;
}

/** Zoomed past fit in a window, the content stays inside the band and the
 *  crop outline and shadow frame what is visible, not the off-screen rect. */
bool runWindowResizeViewportCheck(QApplication &application, QString &error) {
  CaptureData capture;
  capture.source = QImage(1200, 800, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(Qt::white);
  capture.previewSize = capture.source.size();
  capture.monitor.scale = 1.0;
  CaptureEditor editor(capture, CaptureEditor::CaptureMode::File);
  editor.setSuppressSnapshots(true);
  editor.setWindowedPresentation(true);
  editor.resize(1200, 900);
  editor.show();
  application.processEvents();
  for (int index = 0; index < 8; ++index) {
    QWheelEvent zoom(QPointF(600, 500), QPointF(600, 500), {}, {0, 120},
                     Qt::NoButton, Qt::ControlModifier, Qt::NoScrollPhase, false);
    QApplication::sendEvent(&editor, &zoom);
  }
  QTest::mousePress(&editor, Qt::MiddleButton, Qt::NoModifier, QPoint(600, 500));
  QTest::mouseMove(&editor, QPoint(1100, 750), 20);
  QTest::mouseRelease(&editor, Qt::MiddleButton, Qt::NoModifier, QPoint(1100, 750));
  editor.resize(640, 500);
  application.processEvents();
  const QRectF image = editor.editImageRectForTest();
  const QRectF viewport = editor.editViewportRectForTest();
  if ((image.width() > viewport.width() &&
       (image.left() > viewport.left() + 1 || image.right() < viewport.right() - 1)) ||
      (image.height() > viewport.height() &&
       (image.top() > viewport.top() + 1 || image.bottom() < viewport.bottom() - 1))) {
    error = QStringLiteral("Resizing a panned editor left a gap in its viewport");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_T);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, viewport.center().toPoint());
  auto *draft = qobject_cast<QPlainTextEdit *>(QApplication::focusWidget());
  if (!draft) {
    error = QStringLiteral("Resize fixture did not open a text draft");
    return false;
  }
  QTest::keyClicks(draft, QStringLiteral("keep this draft"));
  editor.resize(900, 700);
  application.processEvents();
  if (!draft->isVisible() || draft->toPlainText() != QStringLiteral("keep this draft") ||
      editor.annotationCountForTest() != 0) {
    error = QStringLiteral("Window resizing changed or committed a live text draft");
    return false;
  }
  editor.close();
  return true;
}

bool runWindowedZoomFramingCheck(QApplication &application, QString &error,
                                 bool guideShown) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 1000, 800};
  capture.monitor.pixelSize = {1000, 800};
  capture.monitor.scale = 1.0;
  capture.source = QImage(1000, 800, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(30, 200, 60));
  capture.previewSize = capture.source.size();

  CaptureEditor editor(capture);
  editor.setWindowedPresentation(true);
  editor.setWindowedBackdropOpaque(true);
  editor.findChild<ShortcutGuide *>()->setExpanded(guideShown);
  editor.resize(1000, 800);
  editor.show();
  application.processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 300));
  QTest::mouseMove(&editor, QPoint(900, 700), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(900, 700));
  application.processEvents();

  const auto wheelAt = [&](int deltaY, int times) {
    for (int i = 0; i < times; ++i) {
      QWheelEvent event(QPointF(500, 450), QPointF(500, 450), {}, {0, deltaY},
                        Qt::NoButton, Qt::ControlModifier, Qt::NoScrollPhase,
                        false);
      QApplication::sendEvent(&editor, &event);
    }
    application.processEvents();
  };
  wheelAt(120, 8);

  const int bandTop =
      14 +
      (guideShown ? hotkeyLegendAnchoredSize(editorHotkeyEntries(), editor.width() - 28.0)
                        .height() : 0) +
      42 + 36;
  const int bandBottom = editor.height() - 64;
  const QImage frame = editor.grab().toImage();
  const auto isContent = [](const QColor &color) {
    return color.green() > 120 && color.green() > color.red() * 2;
  };
  if (isContent(frame.pixelColor(60, bandTop - 18)) ||
      isContent(frame.pixelColor(60, bandBottom + 6))) {
    error = QStringLiteral("Zoomed content escaped the viewport band");
    return false;
  }
  if (!isContent(frame.pixelColor(500, (bandTop + bandBottom) / 2))) {
    error = QStringLiteral("Zoomed content missing inside the viewport band");
    return false;
  }
  int outlinePixels = 0;
  for (int x = 0; x < 80; ++x) {
    // The 1 px dash stroke antialiases across the two rows above the band.
    for (int y = bandTop - 2; y < bandTop; ++y) {
      const QColor color = frame.pixelColor(x, y);
      if (color.blue() > 110 && color.blue() > color.red() + color.green())
        ++outlinePixels;
    }
  }
  if (outlinePixels < 5) {
    error = QStringLiteral("Crop outline does not frame the visible image "
                           "when zoomed (%1 dash pixels)")
                .arg(outlinePixels);
    return false;
  }
  const QColor belowShadow = frame.pixelColor(60, bandBottom + 6);
  if (belowShadow.red() >= 33) {
    error = QStringLiteral("Shadow left the visible image edge when zoomed "
                           "(probe %1)")
                .arg(belowShadow.name());
    return false;
  }
  // Clipped viewport boundaries are not source crop edges.
  const QImage beforeCrop = editor.renderCurrentOutput();
  const QPoint syntheticHandle(500, bandTop - 7);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, syntheticHandle);
  QTest::mouseMove(&editor, syntheticHandle + QPoint(0, 20), 10);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      syntheticHandle + QPoint(0, 20));
  if (editor.renderCurrentOutput() != beforeCrop) {
    error = QStringLiteral("A clipped viewport boundary acted as a crop handle");
    return false;
  }
  const QImage beforeOcr = editor.grab().toImage();
  const QRect topChrome(0, 0, editor.width(), bandTop - 2);
  const QRect bottomChrome(0, bandBottom + 2, editor.width(), editor.height() - bandBottom - 2);
  const QRectF source = editor.sourceFrameWidgetRectForTest();
  const qreal scale = editor.editScaleForTest();
  const QRectF ocr((500 - source.left()) / scale, 0, 20 / scale, source.height() / scale);
  for (const QString &result : {QString(), QStringLiteral("recognized words ").repeated(200)}) {
    editor.setOcrOverlayForTest(ocr, result);
    const QImage withOcr = editor.grab().toImage();
    if (withOcr.copy(topChrome) != beforeOcr.copy(topChrome) ||
        withOcr.copy(bottomChrome) != beforeOcr.copy(bottomChrome)) {
      error = QStringLiteral("OCR painting escaped the window viewport");
      return false;
    }
  }
  editor.setOcrOverlayForTest({}, {});
  QTest::keyClick(&editor, Qt::Key_B, Qt::ShiftModifier);
  application.processEvents();
  if (editor.grab().toImage().pixelColor(60, bandBottom + 6).red() <= belowShadow.red()) {
    error = QStringLiteral("Shift+B did not remove the window shadow");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_A);
  const QPoint chrome(60, bandBottom + 12);
  if (!editor.editImageRectForTest().contains(chrome)) {
    error = QStringLiteral("Window chrome fixture did not overlap the zoomed image");
    return false;
  }
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, chrome);
  QTest::mouseMove(&editor, QPoint(300, bandBottom - 80), 10);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(300, bandBottom - 80));
  if (editor.annotationCountForTest() != 0) {
    error = QStringLiteral("Window chrome created an invisible annotation");
    return false;
  }
  editor.close();

  capture.source = QImage(1600, 900, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(Qt::green);
  capture.previewSize = capture.source.size();
  CaptureEditor scrolling(capture, CaptureEditor::CaptureMode::File);
  scrolling.setWindowedPresentation(true);
  scrolling.findChild<ShortcutGuide *>()->setExpanded(guideShown);
  scrolling.resize(1000, 800);
  scrolling.show();
  application.processEvents();
  QTest::keyClick(&scrolling, Qt::Key_V);
  for (int i = 0; i < 20; ++i) {
    QWheelEvent zoom(QPointF(500, 450), QPointF(500, 450), {}, {0, 30},
                     Qt::NoButton, Qt::ControlModifier, Qt::NoScrollPhase, false);
    QApplication::sendEvent(&scrolling, &zoom);
    if (scrolling.editImageRectForTest().height() > scrolling.editViewportRectForTest().height())
      break;
  }
  const QRectF before = scrolling.editImageRectForTest();
  if (before.height() <= scrolling.height() - scrolling.contentBandTop() - 64 ||
      before.height() >= scrolling.height() - 126) {
    error = QStringLiteral("Window scrolling fixture missed the modest-zoom overflow");
    return false;
  }
  QWheelEvent scroll(QPointF(500, 450), QPointF(500, 450), {}, {0, -120},
                     Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
  QApplication::sendEvent(&scrolling, &scroll);
  const QRectF after = scrolling.editImageRectForTest();
  if (qFuzzyCompare(before.y(), after.y()) || !qFuzzyCompare(before.x(), after.x())) {
    error = QStringLiteral("Vertical wheel was remapped sideways in a window");
    return false;
  }
  scrolling.close();
  return true;
}

/** Diagonal submenu approaches must not dismiss an already-open popover. */
bool runSubmenuSelectionTriangleSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();

  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(700, 500), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(700, 500));
  application.processEvents();

  const QRectF paletteButton =
      editor.toolbarButtonRectForTest(QStringLiteral("palette"));
  QTest::mouseMove(&editor, paletteButton.center().toPoint(), 10);
  application.processEvents();
  if (!editor.colorPaletteOpenForTest()) {
    error = QStringLiteral("Hovering the palette button did not open its submenu");
    return false;
  }

  const QRectF palette = editor.colorPaletteRectForTest();
  const QPointF through = (paletteButton.center() + palette.center()) / 2.0;
  QTest::mouseMove(&editor, through.toPoint(), 10);
  application.processEvents();
  if (!editor.colorPaletteOpenForTest()) {
    error = QStringLiteral("Diagonal movement inside the submenu triangle closed the palette");
    return false;
  }

  QTest::mouseMove(&editor, palette.center().toPoint(), 10);
  application.processEvents();
  if (!editor.colorPaletteOpenForTest()) {
    error = QStringLiteral("Moving from the submenu triangle into the palette closed it");
    return false;
  }

  QTest::mouseMove(
      &editor,
      editor.toolbarButtonCenterForTest(QStringLiteral("tool-arrow")), 10);
  application.processEvents();
  if (editor.colorPaletteOpenForTest()) {
    error = QStringLiteral("Movement away from the submenu triangle kept the palette open");
    return false;
  }

  editor.close();
  return true;
}

/** Runs the interaction and rendering smoke checks. */
bool runEllipseRenderingCheck(QString &error) {
  error = QStringLiteral("Ellipse rendering check failed");
  CaptureData capture;
  capture.monitor.scale = 1.0;
  capture.monitor.pixelSize = {200, 100};
  capture.source = QImage(200, 100, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(Qt::transparent);
  capture.previewSize = capture.source.size();

  Annotation ellipse;
  ellipse.kind = Annotation::Kind::Ellipse;
  ellipse.color = QColor(QStringLiteral("#ff375f"));
  ellipse.size = 4;
  ellipse.start = {20, 20};
  ellipse.end = {180, 80};
  const QImage rendered = renderCapture(capture, QRectF(0, 0, 200, 100),
                                        {ellipse}, BackgroundStyle::None);
  if (rendered.isNull())
    return false;
  // Stroke lands on the ellipse (bounding-box edge midpoints)...
  for (const QPoint &onStroke :
       {QPoint(100, 20), QPoint(100, 80), QPoint(20, 50), QPoint(180, 50)}) {
    if (rendered.pixelColor(onStroke).alpha() < 200) {
      error = QStringLiteral("Ellipse stroke missing at bounding-box edge");
      return false;
    }
  }
  // ...but not on the bounding-box corners (a rectangle would paint these)...
  for (const QPoint &corner :
       {QPoint(22, 22), QPoint(178, 22), QPoint(22, 78), QPoint(178, 78)}) {
    if (rendered.pixelColor(corner).alpha() != 0) {
      error = QStringLiteral("Ellipse painted its bounding-box corner");
      return false;
    }
  }
  // ...and the interior stays hollow.
  if (rendered.pixelColor(100, 50).alpha() != 0) {
    error = QStringLiteral("Ellipse interior was not hollow");
    return false;
  }
  return true;
}

bool runEllipseToolSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();
  const QString snapshotPath = temporarySnapshotPath();

  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();

  // 600x400 selection shown 1:1 at widget offset (100, 117).
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(700, 500), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(700, 500));
  application.processEvents();
  const QRectF selection(100, 100, 600, 400);
  const auto expected = [&](const QVector<Annotation> &annotations) {
    return renderCapture(capture, selection, annotations,
                         BackgroundStyle::None);
  };
  const auto snapshotMatches = [&](const QImage &image) {
    return flushedSnapshot(editor, snapshotPath)
                   .convertToFormat(image.format()) == image;
  };
  const auto ellipseAnnotation = [](const QPointF &start, const QPointF &end) {
    Annotation ellipse;
    ellipse.kind = Annotation::Kind::Ellipse;
    ellipse.start = start;
    ellipse.end = end;
    ellipse.color = QColor(QStringLiteral("#ff375f"));
    ellipse.size = 4;
    return ellipse;
  };

  QTest::keyClick(&editor, Qt::Key_E);
  application.processEvents();
  if (editor.cursor().shape() != Qt::CrossCursor) {
    error = QStringLiteral("E did not select the ellipse tool");
    return false;
  }
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(200, 212));
  QTest::mouseMove(&editor, QPoint(400, 312), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(400, 312));
  application.processEvents();
  const Annotation ellipse = ellipseAnnotation({100, 95}, {300, 195});
  if (!snapshotMatches(expected({ellipse}))) {
    error = QStringLiteral("Dragged ellipse did not render as an ellipse");
    return false;
  }
  if (editor.cursor().shape() != Qt::CrossCursor) {
    error = QStringLiteral("Ellipse tool did not stay active after drawing");
    return false;
  }

  // Shift keeps the bounding box 1:1 (a circle), extending the short axis.
  QTest::mousePress(&editor, Qt::LeftButton, Qt::ShiftModifier,
                    QPoint(500, 212));
  QTest::mouseMove(&editor, QPoint(560, 312), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::ShiftModifier,
                      QPoint(560, 312));
  application.processEvents();
  const Annotation circle = ellipseAnnotation({400, 95}, {500, 195});
  if (!snapshotMatches(expected({ellipse, circle}))) {
    error = QStringLiteral("Shift-drag did not create a circle");
    return false;
  }

  // Hollow hit-test: the bounding-box corner and the interior miss, the
  // stroke hits (Delete only removes a selected layer).
  QTest::keyClick(&editor, Qt::Key_V);
  application.processEvents();
  for (const QPoint &miss : {QPoint(203, 215), QPoint(300, 262)}) {
    QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, miss);
    QTest::keyClick(&editor, Qt::Key_Delete);
    application.processEvents();
    if (!snapshotMatches(expected({ellipse, circle}))) {
      error = QStringLiteral("Ellipse hit-test selected outside its stroke");
      return false;
    }
  }
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(250, 212));
  QTest::keyClick(&editor, Qt::Key_Delete);
  application.processEvents();
  if (!snapshotMatches(expected({circle}))) {
    error = QStringLiteral("Ellipse stroke click did not select the layer");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (!snapshotMatches(expected({ellipse, circle}))) {
    error = QStringLiteral("Undo did not restore the deleted ellipse");
    return false;
  }

  // Selected ellipse moves with its whole (hollow) body like other layers.
  // Off the mid-side handle (300,200) so this is a move, not a resize.
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(250, 212));
  QTest::mouseMove(&editor, QPoint(270, 242), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(270, 242));
  application.processEvents();
  if (!snapshotMatches(
          expected({ellipseAnnotation({120, 125}, {320, 225}), circle}))) {
    error = QStringLiteral("Selected ellipse did not move");
    return false;
  }

  // The grouped shape submenu arms the ellipse tool without a separate
  // top-level toolbar slot.
  QTest::keyClick(&editor, Qt::Key_V);
  application.processEvents();
  if (editor.cursor().shape() != Qt::ArrowCursor) {
    error = QStringLiteral("V did not return to Select");
    return false;
  }
  QTest::mouseMove(&editor,
                   editor.toolbarButtonCenterForTest(
                       QStringLiteral("tool-rectangle")),
                   10);
  application.processEvents();
  if (!editor.shapeMenuOpenForTest()) {
    error = QStringLiteral("Hovering the shape button did not open its submenu");
    return false;
  }
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                    editor.toolbarButtonCenterForTest(
                        QStringLiteral("shape-ellipse")));
  QTest::mouseMove(&editor, QPoint(300, 312), 20);
  application.processEvents();
  if (editor.cursor().shape() != Qt::CrossCursor) {
    error = QStringLiteral("Ellipse submenu button did not arm the tool");
    return false;
  }

  editor.close();
  QFile::remove(snapshotPath);
  return true;
}

bool runShapeFillRenderingCheck(QString &error) {
  error = QStringLiteral("Shape fill rendering check failed");
  CaptureData capture;
  capture.monitor.scale = 1.0;
  capture.monitor.pixelSize = {200, 100};
  capture.source = QImage(200, 100, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(Qt::transparent);
  capture.previewSize = capture.source.size();
  const auto render = [&](Annotation shape) {
    shape.color = QColor(QStringLiteral("#ff375f"));
    shape.size = 4;
    shape.start = {20, 20};
    shape.end = {180, 80};
    return renderCapture(capture, QRectF(0, 0, 200, 100), {shape},
                         BackgroundStyle::None);
  };

  Annotation filledRectangle;
  filledRectangle.kind = Annotation::Kind::Rectangle;
  filledRectangle.filled = true;
  const QImage filled = render(filledRectangle);
  if (filled.pixelColor(100, 50).alpha() != 255 ||
      filled.pixelColor(21, 21).alpha() != 255 ||
      filled.pixelColor(10, 50).alpha() != 0) {
    error = QStringLiteral("Filled rectangle did not paint a flat silhouette");
    return false;
  }

  Annotation roundedRectangle;
  roundedRectangle.kind = Annotation::Kind::Rectangle;
  roundedRectangle.cornerRadius = 12;
  const QImage rounded = render(roundedRectangle);
  if (rounded.pixelColor(21, 21).alpha() != 0 ||
      rounded.pixelColor(100, 20).alpha() < 200 ||
      rounded.pixelColor(20, 50).alpha() < 200 ||
      rounded.pixelColor(100, 50).alpha() != 0) {
    error = QStringLiteral("Rounded rectangle did not clip its corners");
    return false;
  }

  Annotation filledEllipse;
  filledEllipse.kind = Annotation::Kind::Ellipse;
  filledEllipse.filled = true;
  const QImage ellipse = render(filledEllipse);
  if (ellipse.pixelColor(100, 50).alpha() != 255 ||
      ellipse.pixelColor(22, 22).alpha() != 0) {
    error = QStringLiteral("Filled ellipse did not fill its silhouette only");
    return false;
  }

  // The selection box follows the corners, so the radius can be seen while it
  // is being set rather than judged against a square frame around it.
  Annotation roundedBox;
  roundedBox.kind = Annotation::Kind::Rectangle;
  roundedBox.cornerRadius = 8.0;
  if (selectionBoundsRadius(roundedBox, 4.0) != 12.0) {
    error = QStringLiteral("Selection box did not stay concentric with a "
                           "rounded rectangle");
    return false;
  }
  Annotation squareBox;
  squareBox.kind = Annotation::Kind::Rectangle;
  if (selectionBoundsRadius(squareBox, 4.0) != 0.0) {
    error = QStringLiteral("Selection box rounded a square rectangle");
    return false;
  }
  Annotation ellipseBox;
  ellipseBox.kind = Annotation::Kind::Ellipse;
  ellipseBox.cornerRadius = 8.0;
  if (selectionBoundsRadius(ellipseBox, 4.0) != 0.0) {
    error = QStringLiteral("Selection box rounded a kind that has no corners");
    return false;
  }
  return true;
}

bool runShapeFillToolSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();
  const QString snapshotPath = temporarySnapshotPath();

  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(700, 500), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(700, 500));
  application.processEvents();
  const QRectF selection(100, 100, 600, 400);
  const auto expected = [&](const QVector<Annotation> &annotations) {
    return renderCapture(capture, selection, annotations,
                         BackgroundStyle::None);
  };
  const auto snapshotMatches = [&](const QImage &image) {
    return flushedSnapshot(editor, snapshotPath)
                   .convertToFormat(image.format()) == image;
  };
  const auto shape = [](Annotation::Kind kind, const QPointF &start,
                        const QPointF &end, bool filled, qreal radius = 0) {
    Annotation annotation;
    annotation.kind = kind;
    annotation.start = start;
    annotation.end = end;
    annotation.filled = filled;
    annotation.cornerRadius = radius;
    annotation.color = QColor(QStringLiteral("#ff375f"));
    annotation.size = 4;
    return annotation;
  };
  const auto drag = [&](const QPoint &from, const QPoint &to) {
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, from);
    QTest::mouseMove(&editor, to, 20);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, to);
    application.processEvents();
  };
  const auto wheel = [&](int steps,
                         Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
    for (int step = 0; step < std::abs(steps); ++step) {
      QWheelEvent event(QPointF(400, 300), QPointF(400, 300), {},
                        {0, steps > 0 ? 120 : -120}, Qt::NoButton, modifiers,
                        Qt::NoScrollPhase, false);
      QApplication::sendEvent(&editor, &event);
    }
    application.processEvents();
  };
  const auto shapeSized = [&shape](Annotation::Kind kind, const QPointF &start,
                                   const QPointF &end, bool filled,
                                   qreal radius, qreal size) {
    Annotation annotation = shape(kind, start, end, filled, radius);
    annotation.size = size;
    return annotation;
  };

  // R arms a hollow rectangle; the wheel sets its stroke size like every
  // other tool; R again toggles fill for the next shapes.
  QTest::keyClick(&editor, Qt::Key_R);
  wheel(1);
  drag(QPoint(200, 212), QPoint(400, 312));
  const Annotation hollow = shapeSized(Annotation::Kind::Rectangle, {100, 95},
                                       {300, 195}, false, 0, 5);
  if (!snapshotMatches(expected({hollow}))) {
    error = QStringLiteral("Rectangle did not start hollow at wheel size 5");
    return false;
  }
  wheel(-1);
  QTest::keyClick(&editor, Qt::Key_R);
  drag(QPoint(200, 362), QPoint(400, 462));
  const Annotation filled =
      shape(Annotation::Kind::Rectangle, {100, 245}, {300, 345}, true);
  if (!snapshotMatches(expected({hollow, filled}))) {
    error = QStringLiteral("R again did not fill the next rectangle");
    return false;
  }

  // Alt+wheel rounds the corners of new rectangles (2 px per notch, 0–24);
  // the plain wheel keeps meaning stroke size, as for every other tool.
  wheel(6, Qt::AltModifier);
  drag(QPoint(450, 212), QPoint(650, 312));
  const Annotation rounded =
      shape(Annotation::Kind::Rectangle, {350, 95}, {550, 195}, true, 12);
  if (!snapshotMatches(expected({hollow, filled, rounded}))) {
    error = QStringLiteral("Alt+wheel did not round the next rectangle");
    return false;
  }
  wheel(-20, Qt::AltModifier);
  drag(QPoint(450, 362), QPoint(650, 462));
  const Annotation squareAgain =
      shape(Annotation::Kind::Rectangle, {350, 245}, {550, 345}, true, 0);
  if (!snapshotMatches(expected({hollow, filled, rounded, squareAgain}))) {
    error = QStringLiteral("Alt+wheel did not clamp the corner radius to 0");
    return false;
  }

  // Alt+wheel on a selected rectangle rounds that rectangle, undoably,
  // instead of retuning the armed tool's default.
  QTest::keyClick(&editor, Qt::Key_V);
  application.processEvents();
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                    editor.toScreenPointForTest(QPointF(450, 145)).toPoint());
  wheel(1, Qt::AltModifier);
  Annotation roundedMore = rounded;
  roundedMore.cornerRadius = 14;
  if (!snapshotMatches(expected({hollow, filled, roundedMore, squareAgain}))) {
    error = QStringLiteral("Alt+wheel did not round the selected rectangle");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (!snapshotMatches(expected({hollow, filled, rounded, squareAgain}))) {
    error = QStringLiteral("Rounding the selected rectangle was not undoable");
    return false;
  }

  // Ellipses share the fill flag; E again toggles it back to hollow.
  QTest::keyClick(&editor, Qt::Key_E);
  QTest::keyClick(&editor, Qt::Key_E);
  drag(QPoint(200, 492), QPoint(300, 512));
  const Annotation ellipse =
      shape(Annotation::Kind::Ellipse, {100, 375}, {200, 395}, false);
  if (!snapshotMatches(
          expected({hollow, filled, rounded, squareAgain, ellipse}))) {
    error = QStringLiteral("E again did not toggle the shared fill off");
    return false;
  }

  // Filled shapes hit anywhere inside; hollow ones still only on the band.
  QTest::keyClick(&editor, Qt::Key_V);
  application.processEvents();
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(300, 262));
  QTest::keyClick(&editor, Qt::Key_Delete);
  application.processEvents();
  if (!snapshotMatches(
          expected({hollow, filled, rounded, squareAgain, ellipse}))) {
    error = QStringLiteral("Hollow rectangle interior selected a layer");
    return false;
  }
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(300, 412));
  QTest::keyClick(&editor, Qt::Key_Delete);
  application.processEvents();
  if (!snapshotMatches(expected({hollow, rounded, squareAgain, ellipse}))) {
    error = QStringLiteral("Filled rectangle interior did not select it");
    return false;
  }

  // R with a selected rectangle toggles that layer's fill (undoable).
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(300, 212));
  QTest::keyClick(&editor, Qt::Key_R);
  application.processEvents();
  Annotation hollowNowFilled = hollow;
  hollowNowFilled.filled = true;
  if (!snapshotMatches(
          expected({hollowNowFilled, rounded, squareAgain, ellipse}))) {
    error = QStringLiteral("R did not fill the selected rectangle");
    return false;
  }
  // Off any handle: with eight box handles the press point may be a resize
  // cursor even though the tool is still Select.
  QTest::mouseMove(&editor, QPoint(160, 492));
  application.processEvents();
  if (editor.cursor().shape() != Qt::ArrowCursor) {
    error = QStringLiteral("Toggling a selected rectangle switched tools");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (!snapshotMatches(expected({hollow, rounded, squareAgain, ellipse}))) {
    error = QStringLiteral("Undo did not restore the hollow rectangle");
    return false;
  }

  // Clicking the armed rectangle's toolbar button toggles fill as well
  // (deselect first: R with a rectangle selected targets that layer).
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(680, 492));
  QTest::keyClick(&editor, Qt::Key_R);
  application.processEvents();
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                    editor.toolbarButtonCenterForTest(
                        QStringLiteral("tool-rectangle")));
  application.processEvents();
  drag(QPoint(500, 492), QPoint(600, 512));
  const Annotation viaButton =
      shape(Annotation::Kind::Rectangle, {400, 375}, {500, 395}, true);
  if (!snapshotMatches(
          expected({hollow, rounded, squareAgain, ellipse, viaButton}))) {
    error = QStringLiteral("Toolbar re-click did not toggle fill");
    return false;
  }

  editor.close();
  QFile::remove(snapshotPath);
  return true;
}

bool runCenteredCreationSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();
  const QString snapshotPath = temporarySnapshotPath();

  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(700, 500), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(700, 500));
  application.processEvents();
  const QRectF selection(100, 100, 600, 400);
  const auto expected = [&](const QVector<Annotation> &annotations) {
    return renderCapture(capture, selection, annotations,
                         BackgroundStyle::None);
  };
  const auto snapshotMatches = [&](const QImage &image) {
    return flushedSnapshot(editor, snapshotPath)
                   .convertToFormat(image.format()) == image;
  };
  const auto shape = [](Annotation::Kind kind, const QPointF &start,
                        const QPointF &end) {
    Annotation annotation;
    annotation.kind = kind;
    annotation.start = start;
    annotation.end = end;
    annotation.color = QColor(QStringLiteral("#ff375f"));
    annotation.size = 4;
    return annotation;
  };

  // Alt held from the press: the ellipse is centered on the press point
  // (widget (400,300) = annotation (300,195)) with the cursor on its corner.
  QTest::keyClick(&editor, Qt::Key_E);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::AltModifier, QPoint(400, 312));
  QTest::mouseMove(&editor, QPoint(500, 362), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::AltModifier,
                      QPoint(500, 362));
  application.processEvents();
  const Annotation centeredEllipse =
      shape(Annotation::Kind::Ellipse, {200, 145}, {400, 245});
  if (!snapshotMatches(expected({centeredEllipse}))) {
    error = QStringLiteral("Alt-drag did not center the ellipse");
    return false;
  }

  // Alt+Shift: centered square whose half-extent is the longer drag axis.
  QTest::keyClick(&editor, Qt::Key_R);
  QTest::mousePress(&editor, Qt::LeftButton,
                    Qt::AltModifier | Qt::ShiftModifier, QPoint(400, 312));
  QTest::mouseMove(&editor, QPoint(460, 352), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton,
                      Qt::AltModifier | Qt::ShiftModifier, QPoint(460, 352));
  application.processEvents();
  const Annotation centeredSquare =
      shape(Annotation::Kind::Rectangle, {240, 135}, {360, 255});
  if (!snapshotMatches(expected({centeredEllipse, centeredSquare}))) {
    error = QStringLiteral("Alt+Shift-drag did not create a centered square");
    return false;
  }

  // Alt pressed mid-drag applies; released before the mouse it does not.
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(200, 212));
  QTest::mouseMove(&editor, QPoint(250, 242), 20);
  QTest::keyPress(&editor, Qt::Key_Alt);
  application.processEvents();
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::AltModifier,
                      QPoint(250, 242));
  QTest::keyRelease(&editor, Qt::Key_Alt);
  application.processEvents();
  const Annotation midDrag =
      shape(Annotation::Kind::Rectangle, {50, 65}, {150, 125});
  if (!snapshotMatches(expected({centeredEllipse, centeredSquare, midDrag}))) {
    error = QStringLiteral("Alt pressed mid-drag did not center the shape");
    return false;
  }
  QTest::mousePress(&editor, Qt::LeftButton, Qt::AltModifier, QPoint(600, 212));
  QTest::mouseMove(&editor, QPoint(650, 242), 20);
  QTest::keyRelease(&editor, Qt::Key_Alt);
  application.processEvents();
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(650, 242));
  application.processEvents();
  const Annotation released =
      shape(Annotation::Kind::Rectangle, {500, 95}, {550, 125});
  if (!snapshotMatches(
          expected({centeredEllipse, centeredSquare, midDrag, released}))) {
    error = QStringLiteral("Alt released before the mouse still centered");
    return false;
  }

  // Spotlight (Omasnap's own drag-rectangle shape) centers the same way.
  QTest::keyClick(&editor, Qt::Key_S);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::AltModifier, QPoint(600, 412));
  QTest::mouseMove(&editor, QPoint(660, 452), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::AltModifier,
                      QPoint(660, 452));
  application.processEvents();
  Annotation spotlight =
      shape(Annotation::Kind::Spotlight, {440, 255}, {560, 335});
  spotlight.magnification = 2.0;
  spotlight.spotlightShape = SpotlightShape::Ellipse;
  if (!snapshotMatches(expected(
          {centeredEllipse, centeredSquare, midDrag, released, spotlight}))) {
    error = QStringLiteral("Alt-drag did not center the spotlight");
    return false;
  }

  // Alt leaves lines alone.
  QTest::keyClick(&editor, Qt::Key_L);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::AltModifier, QPoint(200, 412));
  QTest::mouseMove(&editor, QPoint(300, 462), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::AltModifier,
                      QPoint(300, 462));
  application.processEvents();
  const Annotation line = shape(Annotation::Kind::Line, {100, 295}, {200, 345});
  if (!snapshotMatches(expected({centeredEllipse, centeredSquare, midDrag,
                                 released, spotlight, line}))) {
    error = QStringLiteral("Alt changed a line's start point");
    return false;
  }

  editor.close();
  QFile::remove(snapshotPath);
  return true;
}

/** Bundled fonts resolve without system dependencies, render as distinct
 *  faces, cycle for the next/selected label, and survive the operation log. */
bool runTextFontSmoke(QApplication &application, QString &error) {
  error = QStringLiteral("Text font smoke failed");
  const std::array<std::pair<TextFont, QString>, 3> fonts{{
      {TextFont::Neucha, QStringLiteral("Neucha")},
      {TextFont::JetBrainsMono, QStringLiteral("JetBrains Mono")},
      {TextFont::InterDisplay, QStringLiteral("Inter Display")}}};
  for (const auto &[textFont, family] : fonts) {
    const QFont resolved = annotationTextFont(5.0, textFont);
    if (annotationTextFontName(textFont) != family ||
        QFontInfo(resolved).family() != family) {
      error = QStringLiteral("Bundled %1 did not resolve (got %2)")
                  .arg(family, QFontInfo(resolved).family());
      return false;
    }
  }

  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();

  Annotation rendered;
  rendered.kind = Annotation::Kind::Text;
  rendered.start = {80, 100};
  rendered.text = QStringLiteral("Font 0123");
  rendered.color = QColor(QStringLiteral("#ff375f"));
  rendered.size = 5.0;
  rendered.textBackground = TextBackground::Plain;
  std::array<QImage, 3> renderedFonts;
  for (std::size_t index = 0; index < fonts.size(); ++index) {
    rendered.textFont = fonts.at(index).first;
    renderedFonts.at(index) = renderCapture(
        capture, QRectF(0, 0, 400, 200), {rendered}, BackgroundStyle::None);
  }
  if (renderedFonts.at(0) == renderedFonts.at(1) ||
      renderedFonts.at(1) == renderedFonts.at(2) ||
      renderedFonts.at(0) == renderedFonts.at(2)) {
    error = QStringLiteral("Text font selection did not change rendered ink");
    return false;
  }

  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(700, 500), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(700, 500));
  application.processEvents();

  const auto typeText = [&](const QPoint &at, const QString &content) {
    QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, at);
    application.processEvents();
    QTest::keyClicks(QApplication::focusWidget(), content);
    QTest::keyClick(QApplication::focusWidget(), Qt::Key_Return,
                    Qt::ControlModifier);
    application.processEvents();
  };
  const auto lastChangedText = [&]() -> const Annotation * {
    if (editor.operationLog().isEmpty() ||
        editor.operationLog().constLast().annotations.isEmpty())
      return nullptr;
    const Annotation &annotation =
        editor.operationLog().constLast().annotations.constFirst();
    return annotation.kind == Annotation::Kind::Text ? &annotation : nullptr;
  };

  // Neucha remains the default.
  QTest::keyClick(&editor, Qt::Key_T);
  typeText(QPoint(250, 250), QStringLiteral("Default"));
  if (lastChangedText() == nullptr ||
      lastChangedText()->textFont != TextFont::Neucha) {
    error = QStringLiteral("New text did not default to Neucha");
    return false;
  }

  // With no text selected, Shift+T cycles the next label and arms Text.
  QTest::keyClick(&editor, Qt::Key_T, Qt::ShiftModifier);
  if (editor.armedToolForTest() != CaptureEditor::Tool::Text ||
      !editor.statusForTest().contains(QStringLiteral("JetBrains Mono"))) {
    error = QStringLiteral("Shift+T did not select JetBrains Mono");
    return false;
  }
  const QPoint monoPoint(430, 250);
  typeText(monoPoint, QStringLiteral("Mono"));
  if (lastChangedText() == nullptr ||
      lastChangedText()->textFont != TextFont::JetBrainsMono) {
    error = QStringLiteral("Next text did not keep the cycled font");
    return false;
  }

  // A selected label cycles independently and records one undoable patch.
  QTest::keyClick(&editor, Qt::Key_V);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                    monoPoint + QPoint(12, 8));
  application.processEvents();
  if (editor.selectedCountForTest() != 1) {
    error = QStringLiteral("JetBrains Mono text could not be selected");
    return false;
  }
  const int beforeSelectedCycle = editor.operationIndex();
  QTest::keyClick(&editor, Qt::Key_T, Qt::ShiftModifier);
  application.processEvents();
  if (editor.operationIndex() != beforeSelectedCycle + 1 ||
      lastChangedText() == nullptr ||
      lastChangedText()->textFont != TextFont::InterDisplay ||
      !editor.statusForTest().contains(QStringLiteral("Inter Display"))) {
    error = QStringLiteral("Shift+T did not cycle selected text to Inter");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (editor.operationIndex() != beforeSelectedCycle) {
    error = QStringLiteral("Selected text font change was not undoable");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
  application.processEvents();
  if (editor.operationIndex() != beforeSelectedCycle + 1) {
    error = QStringLiteral("Selected text font change was not redoable");
    return false;
  }

  // Changing a selected layer did not change the next-label default: it was
  // still Mono, so one Shift+T advances that independent state to Inter.
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(650, 450));
  QTest::keyClick(&editor, Qt::Key_T, Qt::ShiftModifier);
  if (!editor.statusForTest().contains(QStringLiteral("Inter Display"))) {
    error = QStringLiteral("Selected font leaked into the next-text default");
    return false;
  }
  const QPoint interPoint(330, 380);
  typeText(interPoint, QStringLiteral("Inter"));
  if (lastChangedText() == nullptr ||
      lastChangedText()->textFont != TextFont::InterDisplay) {
    error = QStringLiteral("Inter Display did not apply to the next text");
    return false;
  }

  // Reopening a layer uses its own face in the native inline editor and
  // commits it unchanged.
  QTest::keyClick(&editor, Qt::Key_V);
  QTest::mouseDClick(&editor, Qt::LeftButton, Qt::NoModifier,
                     interPoint + QPoint(12, 8));
  application.processEvents();
  QWidget *draft = QApplication::focusWidget();
  if (draft == nullptr || draft == &editor ||
      QFontInfo(draft->font()).family() != QStringLiteral("Inter Display")) {
    error = QStringLiteral("Inline editor did not use the layer font");
    return false;
  }
  QTest::keyClick(draft, Qt::Key_Return, Qt::ControlModifier);
  application.processEvents();
  if (lastChangedText() == nullptr ||
      lastChangedText()->textFont != TextFont::InterDisplay) {
    error = QStringLiteral("Re-editing changed the layer font");
    return false;
  }

  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(650, 450));
  QTest::keyClick(&editor, Qt::Key_T, Qt::ShiftModifier);
  if (!editor.statusForTest().contains(QStringLiteral("Neucha"))) {
    error = QStringLiteral("Shift+T did not cycle Inter back to Neucha");
    return false;
  }

  QTemporaryDir directory;
  if (!directory.isValid()) {
    error = QStringLiteral("Could not create text-font log directory");
    return false;
  }
  OperationLog saved;
  saved.ops = editor.operationLog();
  saved.index = editor.operationIndex();
  saved.previewSize = capture.previewSize;
  const QString path =
      QDir(directory.path()).filePath(QStringLiteral("text-fonts.json"));
  OperationLog loaded;
  if (!saveOperationLog(path, saved, error) ||
      !loadOperationLog(path, loaded, error) || loaded != saved) {
    error = QStringLiteral("Text fonts did not survive operation-log reload: %1")
                .arg(error);
    return false;
  }
  editor.close();
  return true;
}

/** Runs the interaction and rendering smoke checks. */
/** Checks text wrapping: a long line breaks at the wrap width, hard newlines
 *  survive alongside it, a word too long for the width breaks mid-word rather
 *  than running off, and a bounds box follows the wrapped shape. */
bool runTextWrapRenderingCheck(QString &error) {
  error = QStringLiteral("Text wrap rendering check failed");
  Annotation text;
  text.kind = Annotation::Kind::Text;
  text.start = {20, 40};
  text.color = QColor(QStringLiteral("#ff375f"));
  text.size = 5;
  text.text = QStringLiteral("the quick brown fox jumps over the lazy dog");

  Annotation indented = text;
  indented.text = QStringLiteral("one\n  indented paragraph with more words");
  indented.textWidth = 120;
  const QStringList indentLines = annotationTextLines(indented);
  if (indentLines.join(QString()) != QString(indented.text).remove('\n')) {
    error = QStringLiteral("Wrapping discarded whitespace from the text");
    return false;
  }
  const QTemporaryDir roundTrip;
  Operation annotate;
  annotate.type = Operation::Type::Annotate;
  annotate.annotations = {indented};
  const OperationLog saved{{annotate}, 1, 2, 1, QSize(800, 600)};
  OperationLog loaded;
  const QString logPath = roundTrip.filePath(QStringLiteral("wrapped.json"));
  if (!saveOperationLog(logPath, saved, error) ||
      !loadOperationLog(logPath, loaded, error) || loaded != saved) {
    error = QStringLiteral("Wrapped text did not survive operation-log reload");
    return false;
  }
  // Unbounded: one line, however long it is.
  if (annotationTextLines(text, 0.0).size() != 1) {
    error = QStringLiteral("Unbounded text did not stay on one line");
    return false;
  }

  // A dragged width breaks it into several.
  text.textWidth = 120.0;
  const QStringList wrapped = annotationTextLines(text, 0.0);
  if (wrapped.size() < 2) {
    error = QStringLiteral("Text did not wrap at its dragged width");
    return false;
  }
  const QFontMetricsF metrics(annotationTextFont(text.size));
  for (const QString &line : wrapped) {
    if (metrics.horizontalAdvance(line.trimmed()) > 120.0) {
      error = QStringLiteral("A wrapped line ran past the wrap width");
      return false;
    }
  }

  // The bounds follow the wrapped shape rather than the unwrapped run.
  const QRectF box = annotationTextBounds(text, 0.0);
  if (box.width() > 120.0 + 2 * std::max(4.0, metrics.height() * 0.18) + 1.0) {
    error = QStringLiteral("Wrapped text bounds kept the unwrapped width");
    return false;
  }

  // Hard newlines still split, and wrapping applies within each paragraph.
  text.text = QStringLiteral("one\ntwo three four five six seven eight nine");
  const QStringList mixed = annotationTextLines(text, 0.0);
  if (mixed.size() < 3 || mixed.first() != QStringLiteral("one")) {
    error = QStringLiteral("Hard newlines did not survive wrapping");
    return false;
  }

  // A single word wider than the wrap width breaks rather than overflowing.
  text.text = QStringLiteral("supercalifragilisticexpialidocious");
  for (const QString &line : annotationTextLines(text, 0.0)) {
    if (metrics.horizontalAdvance(line.trimmed()) > 120.0) {
      error = QStringLiteral("An over-long word ran past the wrap width");
      return false;
    }
  }

  // With no width of its own, text wraps at the canvas edge instead.
  text.textWidth = 0.0;
  text.text = QStringLiteral("the quick brown fox jumps over the lazy dog");
  if (annotationTextLines(text, 200.0).size() < 2) {
    error = QStringLiteral("Text did not wrap at the canvas edge");
    return false;
  }
  const QRectF expanded =
      captureCanvasRect(QSizeF(200, 100), {text}, CanvasBoundaryMode::Framed);
  if (expanded.right() <= 200.0 || annotationTextLines(text).size() != 1) {
    error = QStringLiteral(
        "Committed zero-width text did not expand the canvas unbounded");
    return false;
  }

  // And the painted pixels wrap, not just the layout: rendered at a dragged
  // width, ink appears on a second line and never past the wrap width. The
  // layout helpers wrapping while the painter split on newlines is exactly
  // the break this would have caught.
  CaptureData capture;
  capture.monitor.scale = 1.0;
  capture.monitor.pixelSize = {400, 200};
  capture.source = QImage(400, 200, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(Qt::transparent);
  capture.previewSize = capture.source.size();
  Annotation painted = text;
  painted.start = {20, 40};
  painted.textWidth = 120.0;
  painted.textBackground = TextBackground::Plain;
  const QImage out = renderCapture(capture, QRectF(0, 0, 400, 200), {painted},
                                   BackgroundStyle::None);
  const QFontMetricsF painterMetrics(annotationTextFont(painted.size));
  bool secondLineInk = false;
  const int secondBaseline = qRound(40 + painterMetrics.lineSpacing());
  for (int x = 20; x < 140 && !secondLineInk; ++x)
    secondLineInk = out.pixelColor(x, secondBaseline - 2).alpha() > 0;
  if (!secondLineInk) {
    error = QStringLiteral("Rendered text did not paint a wrapped second line");
    return false;
  }
  for (int x = 170; x < 400; ++x) {
    if (out.pixelColor(x, qRound(40 - painterMetrics.ascent() / 2)).alpha() >
        0) {
      error = QStringLiteral("Rendered text ran past its wrap width");
      return false;
    }
  }
  return true;
}

bool runTextPillRenderingCheck(QString &error) {
  error = QStringLiteral("Text pill rendering check failed");
  CaptureData capture;
  capture.monitor.scale = 1.0;
  capture.monitor.pixelSize = {300, 100};
  capture.source = QImage(300, 100, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(Qt::transparent);
  capture.previewSize = capture.source.size();
  Annotation text;
  text.kind = Annotation::Kind::Text;
  text.text = QStringLiteral("Readable");
  text.color = QColor(QStringLiteral("#ff375f"));
  text.size = 5;
  text.start = {40, 60};
  const QRectF pill = annotationTextBounds(text);
  const QImage withPill = renderCapture(capture, QRectF(0, 0, 300, 100), {text},
                                        BackgroundStyle::None);
  // Cream just left of the first glyph and just above the ascent, inside
  // the pill but away from any ink.
  const QPoint beside(qRound(pill.left() + 2), 55);
  const QPoint above(60, qRound(pill.top() + 2));
  for (const QPoint &probe : {beside, above}) {
    if (withPill.pixelColor(probe) != QColor(248, 245, 235)) {
      error = QStringLiteral("Text pill was not painted around the glyphs");
      return false;
    }
  }
  if (withPill.pixelColor(pill.left() - 3, 55).alpha() != 0) {
    error = QStringLiteral("Text pill spilled outside its bounds");
    return false;
  }
  text.textBackground = TextBackground::Plain;
  const QImage plain = renderCapture(capture, QRectF(0, 0, 300, 100), {text},
                                     BackgroundStyle::None);
  if (plain.pixelColor(beside).alpha() != 0 ||
      plain.pixelColor(above).alpha() != 0) {
    error = QStringLiteral("Plain text still painted a pill");
    return false;
  }

  Annotation multiline = text;
  multiline.text = QStringLiteral("Readable\nsecond line");
  multiline.textBackground = TextBackground::Pill;
  const QRectF multilineBounds = annotationTextBounds(multiline);
  if (multilineBounds.height() <= pill.height() ||
      multilineBounds.width() <= pill.width()) {
    error = QStringLiteral("Multiline text bounds did not include every line");
    return false;
  }
  const QImage multilineImage = renderCapture(
      capture, QRectF(0, 0, 300, 100), {multiline}, BackgroundStyle::None);
  const QPoint secondLinePill(qRound(multilineBounds.left() + 2),
                              qRound(text.start.y() +
                                     QFontMetricsF(annotationTextFont(text.size))
                                         .lineSpacing()));
  const QRectF multilineCanvas =
      captureCanvasRect(QSizeF(300, 100), {multiline});
  const QPoint multilineOrigin = (-multilineCanvas.topLeft()).toPoint();
  if (multilineImage.pixelColor(multilineOrigin + secondLinePill) !=
      QColor(248, 245, 235)) {
    error = QStringLiteral("Multiline text pill did not cover the second line");
    return false;
  }

  // The selection box follows the pill, so a rounded background does not sit
  // inside a square dashed frame.
  Annotation pilled = text;
  pilled.textBackground = TextBackground::Pill;
  const qreal pillHeight = annotationTextBounds(pilled).height();
  const qreal want = std::min(pillHeight / 4.0, 6.0) + 4.0;
  if (selectionBoundsRadius(pilled, 4.0) != want) {
    error = QStringLiteral("Selection box did not follow the text pill");
    return false;
  }
  Annotation bare = text;
  bare.textBackground = TextBackground::Plain;
  if (selectionBoundsRadius(bare, 4.0) != 0.0) {
    error = QStringLiteral("Selection box rounded text that has no pill");
    return false;
  }
  Annotation rect;
  rect.kind = Annotation::Kind::Rectangle;
  if (selectionBoundsRadius(rect, 4.0) != 0.0) {
    error = QStringLiteral("Selection box rounded a kind with no pill");
    return false;
  }
  return true;
}

bool runTextPillSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();
  const QString snapshotPath = temporarySnapshotPath();

  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(700, 500), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(700, 500));
  application.processEvents();
  const QRectF selection(100, 100, 600, 400);
  const auto expected = [&](const QVector<Annotation> &annotations) {
    return renderCapture(capture, selection, annotations,
                         BackgroundStyle::None);
  };
  const auto snapshotMatches = [&](const QImage &image) {
    return flushedSnapshot(editor, snapshotPath)
                   .convertToFormat(image.format()) == image;
  };
  const qreal ascent = QFontMetricsF(annotationTextFont(5.0)).ascent();
  const auto text = [&](const QPointF &clicked, const QString &content,
                        TextBackground background) {
    Annotation annotation;
    annotation.kind = Annotation::Kind::Text;
    annotation.start = clicked + QPointF(0, ascent);
    annotation.text = content;
    annotation.color = QColor(QStringLiteral("#ff375f"));
    annotation.size = 5;
    annotation.textBackground = background;
    return annotation;
  };
  const auto typeText = [&](const QPoint &at, const QString &content) {
    QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, at);
    application.processEvents();
    QTest::keyClicks(QApplication::focusWidget(), content);
    QTest::keyClick(QApplication::focusWidget(), Qt::Key_Return, Qt::ControlModifier);
    application.processEvents();
  };

  // New text gets the pill by default.
  QTest::keyClick(&editor, Qt::Key_T);
  typeText(QPoint(300, 312), QStringLiteral("Pill"));
  const Annotation pill =
      text({200, 195}, QStringLiteral("Pill"), TextBackground::Pill);
  if (!snapshotMatches(expected({pill}))) {
    error = QStringLiteral("New text did not get a readability pill");
    return false;
  }

  // T twice more (tool still armed) cycles pill, outline, plain, so the next
  // text lands on plain.
  QTest::keyClick(&editor, Qt::Key_T);
  QTest::keyClick(&editor, Qt::Key_T);
  typeText(QPoint(300, 412), QStringLiteral("Plain"));
  const Annotation plain =
      text({200, 295}, QStringLiteral("Plain"), TextBackground::Plain);
  if (!snapshotMatches(expected({pill, plain}))) {
    error = QStringLiteral("T twice did not cycle new text to plain");
    return false;
  }

  // T with a text layer selected cycles that layer, undoably.
  QTest::keyClick(&editor, Qt::Key_V);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(310, 302));
  QTest::keyClick(&editor, Qt::Key_T);
  application.processEvents();
  Annotation pillNowOutline = pill;
  pillNowOutline.textBackground = TextBackground::Outline;
  if (!snapshotMatches(expected({pillNowOutline, plain}))) {
    error = QStringLiteral("T did not cycle the selected text's style");
    return false;
  }
  if (editor.cursor().shape() != Qt::ArrowCursor) {
    error = QStringLiteral("Toggling a selected text switched tools");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (!snapshotMatches(expected({pill, plain}))) {
    error = QStringLiteral("Undo did not restore the text pill");
    return false;
  }

  // Re-editing keeps the layer's own background.
  QTest::mouseDClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(310, 422));
  application.processEvents();
  QTest::keyClick(QApplication::focusWidget(), Qt::Key_End); // text is selected
  QTest::keyClicks(QApplication::focusWidget(), QStringLiteral(" text"));
  QTest::keyClick(QApplication::focusWidget(), Qt::Key_Return, Qt::ControlModifier);
  application.processEvents();
  const Annotation plainEdited =
      text({200, 295}, QStringLiteral("Plain text"), TextBackground::Plain);
  if (!snapshotMatches(expected({pill, plainEdited}))) {
    error = QStringLiteral("Re-editing changed the text's background");
    return false;
  }

  editor.close();
  QFile::remove(snapshotPath);
  return true;
}

/** Runs the interaction and rendering smoke checks. */
bool runSelectAllDeleteSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();
  const QString snapshotPath = temporarySnapshotPath();

  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(700, 500), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(700, 500));
  application.processEvents();
  const QRectF selection(100, 100, 600, 400);
  const auto expected = [&](const QVector<Annotation> &annotations) {
    return renderCapture(capture, selection, annotations,
                         BackgroundStyle::None);
  };
  const auto snapshotMatches = [&](const QImage &image) {
    // Snapshots are written off the UI thread, so flush before reading.
    return flushedSnapshot(editor, snapshotPath).convertToFormat(image.format()) ==
           image;
  };
  const auto drag = [&](const QPoint &from, const QPoint &to) {
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, from);
    QTest::mouseMove(&editor, to, 20);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, to);
    application.processEvents();
  };
  const auto layer = [](Annotation::Kind kind, const QPointF &start,
                        const QPointF &end, int number = 0) {
    Annotation annotation;
    annotation.kind = kind;
    annotation.start = start;
    annotation.end = end;
    annotation.number = number;
    annotation.color = QColor(QStringLiteral("#ff375f"));
    annotation.size = 4;
    return annotation;
  };

  // A rectangle, an arrow and two markers.
  QTest::keyClick(&editor, Qt::Key_R);
  drag(QPoint(200, 212), QPoint(400, 312));
  QTest::keyClick(&editor, Qt::Key_A);
  drag(QPoint(450, 212), QPoint(650, 312));
  QTest::keyClick(&editor, Qt::Key_M);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(250, 412));
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(350, 412));
  application.processEvents();
  const QVector<Annotation> all = {
      layer(Annotation::Kind::Rectangle, {100, 95}, {300, 195}),
      layer(Annotation::Kind::Arrow, {350, 95}, {550, 195}),
      layer(Annotation::Kind::Marker, {141, 286}, {}, 1),
      layer(Annotation::Kind::Marker, {241, 286}, {}, 2)};
  if (!snapshotMatches(expected(all))) {
    error = QStringLiteral("Select-all smoke could not draw its four layers");
    return false;
  }

  // Delete with nothing selected leaves everything alone.
  QTest::keyClick(&editor, Qt::Key_V);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(680, 492));
  QTest::keyClick(&editor, Qt::Key_Delete);
  application.processEvents();
  if (!snapshotMatches(expected(all))) {
    error = QStringLiteral("Delete with nothing selected removed layers");
    return false;
  }

  // Every member of a select-all is outlined, including a flat arrow whose
  // bounds have no height: the group must look selected, not just delete.
  QTest::keyClick(&editor, Qt::Key_A, Qt::ControlModifier);
  application.processEvents();
  const QImage grouped = editor.grab().toImage();
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(680, 492));
  application.processEvents();
  if (grouped == editor.grab().toImage()) {
    error = QStringLiteral("Select-all drew no selection indicator");
    return false;
  }

  // Clicking empty canvas drops the group selection again, so a following
  // Delete is a no-op.
  QTest::keyClick(&editor, Qt::Key_A, Qt::ControlModifier);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(680, 492));
  QTest::keyClick(&editor, Qt::Key_Backspace);
  application.processEvents();
  if (!snapshotMatches(expected(all))) {
    error = QStringLiteral("Delete after leaving select-all removed layers");
    return false;
  }

  // Ctrl+A then Delete removes every layer as one undo step, even with a
  // single layer selected beforehand.
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(300, 212));
  QTest::keyClick(&editor, Qt::Key_A, Qt::ControlModifier);
  QTest::keyClick(&editor, Qt::Key_Delete);
  application.processEvents();
  if (!snapshotMatches(expected({}))) {
    error = QStringLiteral("Ctrl+A then Delete did not remove every layer");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (!snapshotMatches(expected(all))) {
    error = QStringLiteral("Undo did not restore all deleted layers");
    return false;
  }

  // After clearing, marker numbering restarts at 1.
  QTest::keyClick(&editor, Qt::Key_A, Qt::ControlModifier);
  QTest::keyClick(&editor, Qt::Key_Backspace);
  QTest::keyClick(&editor, Qt::Key_M);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(300, 312));
  application.processEvents();
  if (!snapshotMatches(
          expected({layer(Annotation::Kind::Marker, {191, 186}, {}, 1)}))) {
    error = QStringLiteral("Marker numbering did not restart after clearing");
    return false;
  }

  editor.close();
  QFile::remove(snapshotPath);
  return true;
}

/** A grown canvas keeps selection chrome on real layers only. Screenshot
 *  boundaries dim and crop handles disappear for single- and multi-layer
 *  selections, then return to crop mode when the layers are put down. */
bool runGrownCanvasSelectAllChromeSmoke(QApplication &application,
                                        QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 600, 400};
  capture.monitor.pixelSize = {600, 400};
  capture.monitor.scale = 1.0;
  capture.source = QImage(600, 400, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();

  Annotation inside;
  inside.id = 1;
  inside.kind = Annotation::Kind::Rectangle;
  inside.start = {60, 100};
  inside.end = {160, 200};
  inside.color = QColor(QStringLiteral("#ff375f"));
  inside.size = 4;
  Annotation outside = inside;
  outside.id = 2;
  outside.start = {650, 250};
  outside.end = {750, 350};

  Operation annotate;
  annotate.type = Operation::Type::Annotate;
  annotate.annotations = {inside, outside};
  OperationLog log;
  log.ops = {annotate};
  log.index = 1;
  log.nextId = 3;
  log.previewSize = capture.previewSize;

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::File,
                       QuickOutputMode::None, log);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  if (editor.currentCanvasForTest().right() <= capture.previewSize.width()) {
    error = QStringLiteral("Select-all chrome fixture did not grow its canvas");
    return false;
  }

  const QImage idle = editor.grab().toImage();
  const QColor liveShadow = grabLogicalPixel(
      idle, editor, editor.annotationPointToWidgetForTest({610, 220}));
  const QColor liveMatte = grabLogicalPixel(
      idle, editor, editor.annotationPointToWidgetForTest({648, 220}));
  if (liveShadow.alpha() != 255 || liveShadow.red() >= 36 ||
      liveShadow.green() >= 36 || liveShadow.blue() >= 36 ||
      liveMatte != QColor(QStringLiteral("#242424"))) {
    error = QStringLiteral(
        "Live grown canvas did not shadow only the source frame");
    return false;
  }

  // This canvas already shows the shadowed-gray opening state, so B advances
  // directly to the first shadowed color rather than repeating gray.
  QTest::keyClick(&editor, Qt::Key_B);
  application.processEvents();
  if (editor.operationLog().constLast().background !=
          BackgroundStyle::Aurora ||
      !editor.operationLog().constLast().imageShadow) {
    error = QStringLiteral(
        "B did not advance live grown gray to shadowed Aurora");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  const QColor automaticShadow = grabLogicalPixel(
      editor.grab().toImage(), editor,
      editor.annotationPointToWidgetForTest({610, 220}));
  if (automaticShadow.alpha() != 255 || automaticShadow.red() >= 36 ||
      automaticShadow.green() >= 36 || automaticShadow.blue() >= 36) {
    error = QStringLiteral(
        "Undo did not restore automatic grown-canvas shadow");
    return false;
  }

  QTest::keyClick(&editor, Qt::Key_B, Qt::ShiftModifier);
  application.processEvents();
  const QImage shadowDisabled = editor.grab().toImage();
  const QColor formerShadow = grabLogicalPixel(
      shadowDisabled, editor, editor.annotationPointToWidgetForTest({610, 220}));
  if (formerShadow != QColor(QStringLiteral("#242424"))) {
    error = QStringLiteral("Shift+B did not remove the live source shadow");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  const QColor restoredShadow = grabLogicalPixel(
      editor.grab().toImage(), editor,
      editor.annotationPointToWidgetForTest({610, 220}));
  if (restoredShadow.alpha() != 255 || restoredShadow.red() >= 36 ||
      restoredShadow.green() >= 36 || restoredShadow.blue() >= 36) {
    error = QStringLiteral("Undo did not restore the live source shadow");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_A, Qt::ControlModifier);
  application.processEvents();
  const QImage selected = editor.grab().toImage();
  if (editor.selectedCountForTest() != 2) {
    error = QStringLiteral("Ctrl+A did not select both grown-canvas layers");
    return false;
  }

  const auto widgetRectForAnnotationRect = [&](const QRectF &logical) {
    return QRectF(editor.annotationPointToWidgetForTest(logical.topLeft()),
                  editor.annotationPointToWidgetForTest(logical.bottomRight()))
        .normalized();
  };
  const auto imageRectForWidgetRect = [&](const QRectF &widgetRect) {
    const qreal scaleX =
        selected.width() / static_cast<qreal>(std::max(1, editor.width()));
    const qreal scaleY =
        selected.height() / static_cast<qreal>(std::max(1, editor.height()));
    return QRect(qFloor(widgetRect.left() * scaleX),
                 qFloor(widgetRect.top() * scaleY),
                 std::max(1, qCeil(widgetRect.width() * scaleX)),
                 std::max(1, qCeil(widgetRect.height() * scaleY)))
        .intersected(selected.rect());
  };
  const auto differenceCount = [](const QImage &first, const QImage &second,
                                  const QRect &region) {
    int differences = 0;
    for (int y = region.top(); y <= region.bottom(); ++y) {
      for (int x = region.left(); x <= region.right(); ++x) {
        if (first.pixel(x, y) != second.pixel(x, y))
          ++differences;
      }
    }
    return differences;
  };
  const auto blueChromeCount = [](const QImage &image, const QRect &region) {
    int bluePixels = 0;
    for (int y = region.top(); y <= region.bottom(); ++y) {
      for (int x = region.left(); x <= region.right(); ++x) {
        const QColor pixel = image.pixelColor(x, y);
        // Include the dimmed boundary, but exclude the #182030 source pixels.
        if (pixel.blue() > 55 && pixel.blue() > pixel.red() + 30 &&
            pixel.blue() > pixel.green() + 15)
          ++bluePixels;
      }
    }
    return bluePixels;
  };
  const auto brightChromeCount = [](const QImage &image,
                                    const QRect &region) {
    int brightPixels = 0;
    for (int y = region.top(); y <= region.bottom(); ++y) {
      for (int x = region.left(); x <= region.right(); ++x) {
        const QColor pixel = image.pixelColor(x, y);
        if (pixel.red() > 220 && pixel.green() > 220 && pixel.blue() > 220)
          ++brightPixels;
      }
    }
    return brightPixels;
  };

  const QRectF canvas = editor.currentCanvasForTest();
  const QPointF outerEdgeTop =
      editor.annotationPointToWidgetForTest({canvas.right(), 40});
  const QPointF outerEdgeBottom =
      editor.annotationPointToWidgetForTest({canvas.right(), 180});
  const QRect outerCanvasEdge = imageRectForWidgetRect(
      QRectF(outerEdgeTop - QPointF(3, 0),
             outerEdgeBottom + QPointF(3, 0))
          .normalized());
  if (blueChromeCount(idle, outerCanvasEdge) == 0 ||
      blueChromeCount(selected, outerCanvasEdge) == 0 ||
      differenceCount(idle, selected, outerCanvasEdge) == 0) {
    error = QStringLiteral(
        "Ctrl+A did not preserve a dimmed grown-canvas boundary");
    return false;
  }

  // The old union's top edge crossed this empty gap. Ctrl+A must leave it
  // untouched while adding dashed chrome around each actual rectangle.
  const QRect groupOnly = imageRectForWidgetRect(
      widgetRectForAnnotationRect(QRectF(230, 94, 360, 6)));
  const QRect firstLayer = imageRectForWidgetRect(
      widgetRectForAnnotationRect(QRectF(55, 94, 110, 8)));
  const QRect secondLayer = imageRectForWidgetRect(
      widgetRectForAnnotationRect(QRectF(645, 244, 110, 8)));
  if (differenceCount(idle, selected, groupOnly) != 0 ||
      differenceCount(idle, selected, firstLayer) == 0 ||
      differenceCount(idle, selected, secondLayer) == 0) {
    error = QStringLiteral(
        "Multi-selection drew a union box instead of per-layer chrome");
    return false;
  }

  const QRectF sourceFrame = editor.sourceFrameWidgetRectForTest();
  const QRect sourceFrameEdge = imageRectForWidgetRect(
      QRectF(QPointF(sourceFrame.right() - 3, sourceFrame.top() + 40),
             QPointF(sourceFrame.right() + 3, sourceFrame.top() + 180)));
  if (blueChromeCount(idle, sourceFrameEdge) == 0 ||
      blueChromeCount(selected, sourceFrameEdge) == 0 ||
      differenceCount(idle, selected, sourceFrameEdge) == 0) {
    error = QStringLiteral("Ctrl+A did not preserve a dimmed source boundary");
    return false;
  }
  const QRect cropHandle = imageRectForWidgetRect(
      QRectF(sourceFrame.right() + 1, sourceFrame.center().y() - 6, 12, 12));
  if (brightChromeCount(idle, cropHandle) == 0 ||
      brightChromeCount(selected, cropHandle) != 0 ||
      differenceCount(idle, selected, cropHandle) == 0) {
    error = QStringLiteral("Ctrl+A left the source crop handles selected");
    return false;
  }

  // Putting the group down brightens the boundary and restores crop handles.
  QTest::mouseClick(
      &editor, Qt::LeftButton, Qt::NoModifier,
      editor.annotationPointToWidgetForTest({400, 50}).toPoint());
  application.processEvents();
  const QImage restored = editor.grab().toImage();
  if (editor.selectedCountForTest() != 0 ||
      blueChromeCount(restored, outerCanvasEdge) == 0 ||
      blueChromeCount(restored, sourceFrameEdge) == 0 ||
      brightChromeCount(restored, cropHandle) == 0) {
    error = QStringLiteral(
        "Putting layers down did not restore screenshot crop chrome");
    return false;
  }

  // A single selected layer must hide the same crop handles while
  // retaining that layer's own bounds and handles.
  QTest::mouseClick(
      &editor, Qt::LeftButton, Qt::NoModifier,
      editor.annotationPointToWidgetForTest({60, 150}).toPoint());
  application.processEvents();
  const QImage single = editor.grab().toImage();
  if (editor.selectedCountForTest() != 1) {
    error = QStringLiteral("Single-layer chrome check did not select a layer");
    return false;
  }
  if (blueChromeCount(single, sourceFrameEdge) == 0 ||
      differenceCount(selected, single, sourceFrameEdge) != 0) {
    error = QStringLiteral("Single selection lost the dimmed source boundary");
    return false;
  }
  if (brightChromeCount(single, cropHandle) != 0) {
    error = QStringLiteral("Single selection left a crop handle visible");
    return false;
  }
  if (differenceCount(restored, single, firstLayer) == 0) {
    error = QStringLiteral("Single selection did not retain layer chrome");
    return false;
  }

  editor.close();
  return true;
}

/** Runs the interaction and rendering smoke checks. */
bool runDuplicateLayerSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();
  const QString snapshotPath = temporarySnapshotPath();

  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();

  // 600x400 selection shown 1:1 at widget offset (100, 117).
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(700, 500), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(700, 500));
  application.processEvents();
  const QRectF selection(100, 100, 600, 400);
  const auto expected = [&](const QVector<Annotation> &annotations) {
    return renderCapture(capture, selection, annotations,
                         BackgroundStyle::None);
  };
  const auto snapshotMatches = [&](const QImage &image) {
    return flushedSnapshot(editor, snapshotPath)
                   .convertToFormat(image.format()) == image;
  };
  const auto rectangle = [](const QPointF &start, const QPointF &end) {
    Annotation annotation;
    annotation.kind = Annotation::Kind::Rectangle;
    annotation.start = start;
    annotation.end = end;
    annotation.color = QColor(QStringLiteral("#ff375f"));
    annotation.size = 4;
    return annotation;
  };
  const auto marker = [](const QPointF &at, int number) {
    Annotation annotation;
    annotation.kind = Annotation::Kind::Marker;
    annotation.start = at;
    annotation.number = number;
    annotation.color = QColor(QStringLiteral("#ff375f"));
    annotation.size = 4;
    return annotation;
  };
  const auto drag = [&](const QPoint &from, const QPoint &to) {
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, from);
    QTest::mouseMove(&editor, to, 20);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, to);
    application.processEvents();
  };

  // A rectangle hugging the left edge: the default down-left offset would
  // leave the canvas, so the copy goes down-right instead.
  QTest::keyClick(&editor, Qt::Key_R);
  drag(QPoint(120, 212), QPoint(220, 272));
  const Annotation left = rectangle({20, 95}, {120, 155});
  QTest::keyClick(&editor, Qt::Key_V);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(170, 212));
  QTest::keyClick(&editor, Qt::Key_D, Qt::AltModifier);
  application.processEvents();
  const Annotation leftCopy = rectangle({120, 195}, {220, 255});
  if (!snapshotMatches(expected({left, leftCopy}))) {
    error = QStringLiteral("Alt+D did not flip the offset away from the edge");
    return false;
  }

  // Mid-canvas: down-left, and chained Alt+D keeps stepping from the copy.
  // R with a rectangle selected toggles that layer's fill (#56), so drop the
  // selection before arming the tool.
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(150, 462));
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_R);
  drag(QPoint(400, 262), QPoint(500, 312));
  const Annotation middle = rectangle({300, 145}, {400, 195});
  QTest::keyClick(&editor, Qt::Key_V);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(450, 262));
  QTest::keyClick(&editor, Qt::Key_D, Qt::AltModifier);
  QTest::keyClick(&editor, Qt::Key_D, Qt::AltModifier);
  application.processEvents();
  const Annotation middleCopy = rectangle({200, 245}, {300, 295});
  const Annotation middleCopyCopy = rectangle({100, 345}, {200, 395});
  if (!snapshotMatches(
          expected({left, leftCopy, middle, middleCopy, middleCopyCopy}))) {
    error = QStringLiteral("Chained Alt+D did not offset down-left twice");
    return false;
  }

  // A duplicated marker takes the next number.
  // Alt+D leaves the copy selected; a Marker press on empty canvas first
  // puts that layer down (#65) and would not stamp, so drop the selection.
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(150, 462));
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_C);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(600, 212));
  QTest::keyClick(&editor, Qt::Key_V);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(600, 212));
  QTest::keyClick(&editor, Qt::Key_D, Qt::AltModifier);
  application.processEvents();
  const Annotation first = marker({491, 86}, 1);
  const Annotation second = marker({391, 186}, 2);
  const QVector<Annotation> withMarkers = {
      left, leftCopy, middle, middleCopy, middleCopyCopy, first, second};
  if (!snapshotMatches(expected(withMarkers))) {
    error = QStringLiteral("Duplicated marker did not take the next number");
    return false;
  }

  // Delete removes the selected copy; undo brings it back.
  QTest::keyClick(&editor, Qt::Key_Delete);
  application.processEvents();
  if (!snapshotMatches(expected(
          {left, leftCopy, middle, middleCopy, middleCopyCopy, first}))) {
    error = QStringLiteral("Delete did not remove the selected copy");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (!snapshotMatches(expected(withMarkers))) {
    error = QStringLiteral("Undo did not restore the deleted layer");
    return false;
  }

  // Plain D still arms the Redact tool.
  QTest::keyClick(&editor, Qt::Key_D);
  application.processEvents();
  if (editor.armedToolForTest() != CaptureEditor::Tool::Redact) {
    error = QStringLiteral("Plain D no longer arms the Redact tool");
    return false;
  }
  if (!snapshotMatches(expected(withMarkers))) {
    error = QStringLiteral("Plain D changed the layers");
    return false;
  }

  editor.close();
  QFile::remove(snapshotPath);
  return true;
}

/** Runs the interaction and rendering smoke checks. */
bool runKeyboardNudgeSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();
  const QString snapshotPath = temporarySnapshotPath();

  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  // 600x400 selection shown 1:1 at widget offset (100, 117).
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(700, 500), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(700, 500));
  application.processEvents();
  const QRectF selection(100, 100, 600, 400);
  const auto rectangle = [](const QPointF &start, const QPointF &end) {
    Annotation annotation;
    annotation.kind = Annotation::Kind::Rectangle;
    annotation.start = start;
    annotation.end = end;
    annotation.color = QColor(QStringLiteral("#ff375f"));
    annotation.size = 4;
    return annotation;
  };
  const auto snapshotMatches = [&](const Annotation &expected) {
    const QImage image =
        renderCapture(capture, selection, {expected}, BackgroundStyle::None);
    return flushedSnapshot(editor, snapshotPath)
                   .convertToFormat(image.format()) == image;
  };
  // A run of nudges writes its snapshot once, ~100 ms after the last key.
  const auto settle = [&] {
    QTest::qWait(150);
    application.processEvents();
  };

  QTest::keyClick(&editor, Qt::Key_R);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(200, 212));
  QTest::mouseMove(&editor, QPoint(400, 312), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(400, 312));
  application.processEvents();
  const Annotation drawn = rectangle({100, 95}, {300, 195});
  if (!snapshotMatches(drawn)) {
    error = QStringLiteral("Nudge smoke: rectangle did not render");
    return false;
  }

  // Arrow keys with nothing selected leave the layer alone.
  QTest::keyClick(&editor, Qt::Key_V);
  QTest::keyClick(&editor, Qt::Key_Right);
  application.processEvents();
  if (!snapshotMatches(drawn)) {
    error = QStringLiteral("Arrow key moved a layer that was not selected");
    return false;
  }

  // Select the rectangle on its stroke, then nudge: quick presses coalesce
  // into one undo entry.
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(300, 212));
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_Right);
  QTest::keyClick(&editor, Qt::Key_Right);
  QTest::keyClick(&editor, Qt::Key_Down);
  QTest::keyClick(&editor, Qt::Key_Left, Qt::ShiftModifier);
  settle();
  if (!snapshotMatches(rectangle({92, 96}, {292, 196}))) {
    error = QStringLiteral("Arrow nudges did not move the selected layer");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (!snapshotMatches(drawn)) {
    error = QStringLiteral("Quick nudges did not coalesce into one undo step");
    return false;
  }

  // A pause between presses starts a new undo entry.
  QTest::keyClick(&editor, Qt::Key_Down, Qt::ShiftModifier);
  settle();
  QTest::keyClick(&editor, Qt::Key_Down, Qt::ShiftModifier);
  settle();
  if (!snapshotMatches(rectangle({100, 115}, {300, 215}))) {
    error = QStringLiteral("Shift nudges did not move by 10 px");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (!snapshotMatches(rectangle({100, 105}, {300, 205}))) {
    error = QStringLiteral("Separated nudges did not get separate undo steps");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (!snapshotMatches(drawn)) {
    error = QStringLiteral("Second undo did not restore the drawn rectangle");
    return false;
  }

  // Arrow keys typed into the inline text editor edit text, not layers:
  // put down the selected rectangle, then open a text field and press Down.
  QTest::keyClick(&editor, Qt::Key_T);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(500, 462));
  application.processEvents();
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(500, 462));
  application.processEvents();
  if (!qobject_cast<QPlainTextEdit *>(QApplication::focusWidget())) {
    error = QStringLiteral("Nudge fixture did not focus its text field");
    return false;
  }
  QTest::keyClick(QApplication::focusWidget(), Qt::Key_Down);
  QTest::keyClick(QApplication::focusWidget(), Qt::Key_Return, Qt::ControlModifier);
  settle();
  if (!snapshotMatches(drawn)) {
    error = QStringLiteral("Arrow key inside the text editor nudged a layer");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_V);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(300, 212));
  application.processEvents();

  // Shift while dragging the end handle keeps the original 2:1 aspect ratio;
  // the axis scaled more (x: 200 -> 300) wins, so y follows to 150.
  QTest::mousePress(&editor, Qt::LeftButton, Qt::ShiftModifier,
                    QPoint(400, 312));
  QTest::mouseMove(&editor, QPoint(500, 332), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::ShiftModifier,
                      QPoint(500, 332));
  application.processEvents();
  if (!snapshotMatches(rectangle({100, 95}, {400, 245}))) {
    error = QStringLiteral("Shift resize did not keep the aspect ratio");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (!snapshotMatches(drawn)) {
    error = QStringLiteral("Undo did not revert the constrained resize");
    return false;
  }
  // Without Shift the same drag lands on the raw point.
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(400, 312));
  QTest::mouseMove(&editor, QPoint(500, 332), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(500, 332));
  application.processEvents();
  if (!snapshotMatches(rectangle({100, 95}, {400, 215}))) {
    error = QStringLiteral("Plain resize was constrained without Shift");
    return false;
  }

  // A held keyboard nudge refits immediately, before the coalesced patch is
  // persisted, so an edge crossing never clips and then pops into place.
  for (int step = 0; step < 21; ++step)
    QTest::keyClick(&editor, Qt::Key_Right, Qt::ShiftModifier);
  application.processEvents();
  const Annotation nudgedOutside = rectangle({310, 95}, {610, 215});
  if (editor.currentCanvasForTest().right() <= selection.width() ||
      !snapshotMatches(nudgedOutside)) {
    error = QStringLiteral("Edge-crossing nudge did not refit immediately");
    return false;
  }
  settle();
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (!snapshotMatches(rectangle({100, 95}, {400, 215})) ||
      editor.currentCanvasForTest() != QRectF(QPointF(), selection.size())) {
    error = QStringLiteral("Undo did not contract a nudged canvas");
    return false;
  }

  editor.close();
  QFile::remove(snapshotPath);
  return true;
}

/** Checks the handle set: a box offers eight, a counter four, a line two.
 *  Side handles stretch one axis, corners take Shift for the proportions, and
 *  a box dragged through itself comes out the other side. */
bool runLayerHandlesSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();
  const QString snapshotPath = temporarySnapshotPath();

  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  // 600x400 selection shown 1:1 at widget offset (100, 116).
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(700, 500), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(700, 500));
  application.processEvents();
  const auto drag = [&](const QPoint &from, const QPoint &to,
                        Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
    QTest::mousePress(&editor, Qt::LeftButton, modifiers, from);
    QTest::mouseMove(&editor, to, 20);
    QTest::mouseRelease(&editor, Qt::LeftButton, modifiers, to);
    application.processEvents();
  };
  const auto inkBounds = [](const QImage &image) {
    QRect bounds;
    for (int y = 0; y < image.height(); ++y) {
      for (int x = 0; x < image.width(); ++x) {
        if (image.pixelColor(x, y) != QColor(QStringLiteral("#182030")))
          bounds = bounds.isNull() ? QRect(x, y, 1, 1)
                                   : bounds.united(QRect(x, y, 1, 1));
      }
    }
    return bounds;
  };

  // A rectangle at annotation (100,95)-(300,195).
  QTest::keyClick(&editor, Qt::Key_R);
  drag(QPoint(200, 211), QPoint(400, 311));
  QTest::keyClick(&editor, Qt::Key_V);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(200, 261));
  application.processEvents();

  // Its right edge midpoint is at widget (400,261): a side handle stretches
  // that axis and leaves the other alone, however far the pointer wanders.
  QTest::mouseMove(&editor, QPoint(400, 261), 10);
  application.processEvents();
  if (editor.cursor().shape() != Qt::SizeHorCursor) {
    error = QStringLiteral("A box offered no handle on its right edge");
    return false;
  }
  drag(QPoint(400, 261), QPoint(460, 331));
  {
    const QRect after = inkBounds(flushedSnapshot(editor, snapshotPath));
    if (std::abs(after.right() - 360) > 4) {
      error = QStringLiteral("The right handle did not move that edge");
      return false;
    }
    if (std::abs(after.top() - 95) > 4 || std::abs(after.bottom() - 195) > 4) {
      error = QStringLiteral("A side handle changed the other axis too");
      return false;
    }
  }

  // Dragged through itself, the box comes out the other side rather than
  // collapsing against the edge it crossed.
  drag(QPoint(460, 261), QPoint(150, 261));
  {
    const QRect flipped = inkBounds(flushedSnapshot(editor, snapshotPath));
    if (flipped.width() < 20) {
      error = QStringLiteral("Dragging an edge through the shape collapsed it");
      return false;
    }
    if (std::abs(flipped.right() - 100) > 6) {
      error = QStringLiteral("The crossed edge did not become the far side");
      return false;
    }
  }
  editor.close();
  QFile::remove(snapshotPath);
  return true;
}


/**
 * Selecting a line near mid-canvas must leave both endpoint handles visible.
 * The help card flips away from the pointer; after Cut added a row it was
 * tall enough that this click parked the card on the start handle.
 */
bool runLineHandleLegendSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();

  CaptureEditor editor(capture);
  editor.setSuppressSnapshots(true);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(650, 470), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(650, 470));
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_L);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(260, 210));
  QTest::mouseMove(&editor, QPoint(520, 265), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(520, 265));
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_V);
  application.processEvents();
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(390, 238));
  application.processEvents();
  const QImage ui = editor.grab().toImage();
  const QColor handle(QStringLiteral("#0a84ff"));
  if (ui.pixelColor(260, 210) != handle || ui.pixelColor(520, 265) != handle) {
    error = QStringLiteral(
        "Selected line start handle %1 end handle %2 (want #0a84ff)")
                .arg(ui.pixelColor(260, 210).name(QColor::HexArgb),
                     ui.pixelColor(520, 265).name(QColor::HexArgb));
    return false;
  }
  editor.close();
  return true;
}

/** A layer grab owns the gesture, even while a different tool is armed. */
bool runLayerDragSuppressesTool(QApplication &application, QString &error) {
  using Tool = CaptureEditor::Tool;
  const struct {
    Qt::Key key;
    Tool tool;
    const char *name;
  } tools[] = {{Qt::Key_X, Tool::Cut, "Cut"},
               {Qt::Key_A, Tool::Arrow, "Arrow"},
               {Qt::Key_L, Tool::Line, "Line"},
               {Qt::Key_F, Tool::Freehand, "Pen"},
               {Qt::Key_H, Tool::Highlighter, "Highlighter"},
               {Qt::Key_S, Tool::Spotlight, "Spotlight"},
               {Qt::Key_R, Tool::Rectangle, "Rectangle"},
               {Qt::Key_E, Tool::Ellipse, "Ellipse"},
               {Qt::Key_D, Tool::Redact, "Redact"},
               {Qt::Key_T, Tool::Text, "Text"},
               {Qt::Key_C, Tool::Marker, "Marker"}};
  CaptureData capture;
  const QColor background(QStringLiteral("#182030"));
  capture.monitor.scale = 1.0;
  capture.source = QImage(500, 320, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(background);
  capture.previewSize = capture.source.size();
  for (const auto &armed : tools) {
    Annotation layer;
    layer.id = 1;
    layer.kind = armed.tool == Tool::Marker ? Annotation::Kind::Marker
                                            : Annotation::Kind::Arrow;
    layer.start = armed.tool == Tool::Marker ? QPointF(130, 80) : QPointF(80, 80);
    layer.end = {180, 80};
    layer.color = QColor(QStringLiteral("#ff375f"));
    layer.size = 4;
    layer.number = 1;
    Operation annotate;
    annotate.type = Operation::Type::Annotate;
    annotate.annotations = {layer};
    OperationLog log;
    log.ops = {annotate};
    log.index = 1;
    log.nextId = 2;
    CaptureEditor editor(capture, CaptureEditor::CaptureMode::File,
                         QuickOutputMode::None, log);
    editor.setSuppressSnapshots(true);
    editor.resize(900, 700);
    editor.show();
    application.processEvents();
    const auto widgetPoint = [&](const QPointF &point) {
      return editor.annotationPointToWidgetForTest(point).toPoint();
    };
    const auto untouchedCanvas = [&] {
      const QImage ui = editor.grab().toImage();
      // These points catch both an accidental cut band from the origin and
      // a drawing preview between the press and the moved pointer.
      for (const QPointF point : {QPointF(40, 40), QPointF(160, 105),
                                  QPointF(130, 100)}) {
        if (!colorNear(grabLogicalPixel(ui, editor, widgetPoint(point)),
                       background, 2)) {
          error = QStringLiteral("%1 painted its tool preview during a layer grab")
                      .arg(QString::fromLatin1(armed.name));
          return false;
        }
      }
      return true;
    };
    const QImage before = editor.renderCurrentOutput();
    const int history = editor.operationIndex();
    QTest::keyClick(&editor, armed.key);
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                       widgetPoint({130, 80}));
    QTest::mouseMove(&editor, widgetPoint({190, 130}), 20);
    application.processEvents();
    if (!untouchedCanvas())
      return false;
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                         widgetPoint({190, 130}));
    application.processEvents();
    if (!untouchedCanvas())
      return false;
    if (editor.currentAnnotationsForTest().size() != 1 ||
        editor.currentAnnotationsForTest().constFirst().start !=
            layer.start + QPointF(60, 50) ||
        editor.captureData().source != capture.source ||
        editor.operationIndex() != history + 1 ||
        editor.operationLog().constLast().type != Operation::Type::Patch ||
        editor.armedToolForTest() != armed.tool) {
      error = QStringLiteral("%1 did not leave exactly one layer-move operation")
                  .arg(QString::fromLatin1(armed.name));
      return false;
    }
    const QImage moved = editor.renderCurrentOutput();
    QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
    if (editor.renderCurrentOutput() != before) {
      error = QStringLiteral("Undo did not restore the layer moved with %1 armed")
                  .arg(QString::fromLatin1(armed.name));
      return false;
    }
    QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
    if (editor.renderCurrentOutput() != moved)
      return false;
    if (armed.tool != Tool::Marker) {
      // The selected arrow's end handle must also suppress the armed tool.
      QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                         widgetPoint({240, 130}));
      QTest::mouseMove(&editor, widgetPoint({300, 180}), 20);
      application.processEvents();
      if (!untouchedCanvas())
        return false;
      QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                           widgetPoint({300, 180}));
      application.processEvents();
      if (!untouchedCanvas())
        return false;
      const auto &resized = editor.currentAnnotationsForTest().constFirst();
      if (editor.annotationCountForTest() != 1 ||
          resized.start != QPointF(140, 130) || resized.end != QPointF(300, 180) ||
          editor.operationIndex() != history + 2 ||
          editor.operationLog().constLast().type != Operation::Type::Patch ||
          editor.captureData().source != capture.source ||
          editor.armedToolForTest() != armed.tool) {
        error = QStringLiteral("%1 interfered with resizing an existing layer")
                    .arg(QString::fromLatin1(armed.name));
        return false;
      }
    }
    if (armed.tool == Tool::Cut) {
      // The tool remains usable: only a subsequent canvas drag removes pixels.
      const QImage beforeCut = editor.renderCurrentOutput();
      QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                         widgetPoint({50, 230}));
      QTest::mouseMove(&editor, widgetPoint({50, 260}), 20);
      QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                           widgetPoint({50, 260}));
      if (editor.renderCurrentOutput().size() != QSize(500, 290) ||
          editor.operationLog().constLast().type != Operation::Type::Cut) {
        error = QStringLiteral("Cut did not resume after moving/resizing a layer");
        return false;
      }
      QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
      if (editor.renderCurrentOutput() != beforeCut) {
        error = QStringLiteral("Undoing the subsequent cut changed the layer edit");
        return false;
      }
    }
    editor.close();
  }
  return true;
}

/** Checks that a drawing tool moves the layer under its edge without losing
 *  the tool: adjust what is there, then keep drawing. */
bool runHoverMoveSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();
  const QString snapshotPath = temporarySnapshotPath();
  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(700, 500), 10);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(700, 500));
  application.processEvents();

  // A hollow rectangle, then the arrow tool armed.
  QTest::keyClick(&editor, Qt::Key_R);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(300, 250));
  QTest::mouseMove(&editor, QPoint(500, 400), 10);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(500, 400));
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_A);
  application.processEvents();

  // Inside the outline is canvas: the arrow tool draws there.
  const QImage beforeDraw = flushedSnapshot(editor, snapshotPath);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(380, 320));
  QTest::mouseMove(&editor, QPoint(450, 360), 10);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(450, 360));
  application.processEvents();
  if (flushedSnapshot(editor, snapshotPath) == beforeDraw) {
    error = QStringLiteral("Drawing inside a hollow shape did not draw");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();

  // On the outline it grabs and moves, and the arrow tool survives.
  const QImage beforeMove = flushedSnapshot(editor, snapshotPath);
  const int layersBeforeMove = editor.annotationCountForTest();
  QTest::mouseMove(&editor, QPoint(300, 250), 10);
  application.processEvents();
  if (editor.cursor().shape() != Qt::SizeAllCursor) {
    error = QStringLiteral("An edge under a drawing tool showed no move cursor");
    return false;
  }
  // The border is wide enough to hit without aiming: 10 px outside the stroke
  // still grabs, which is what makes a hollow shape draggable in practice.
  QTest::mouseMove(&editor, QPoint(400, 240), 10);
  application.processEvents();
  if (editor.cursor().shape() != Qt::SizeAllCursor) {
    error = QStringLiteral("The edge grab band was too narrow to hit");
    return false;
  }
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(300, 250));
  QTest::mouseMove(&editor, QPoint(340, 290), 10);
  application.processEvents();
  {
    // Mid-grab there must be no half-drawn annotation following the pointer:
    // the on-screen frame should differ from a live arrow being dragged out.
    const QImage midGrab = editor.grab().toImage();
    QTest::mouseMove(&editor, QPoint(420, 370), 10);
    application.processEvents();
    const QImage laterGrab = editor.grab().toImage();
    if (midGrab == laterGrab) {
      error = QStringLiteral("Grab did not track the pointer");
      return false;
    }
    // With the arrow tool armed, a grab must not also draw an arrow from the
    // grab point to the pointer. Halfway along that line is empty canvas once
    // the rectangle has moved away, so it must still read as background.
    const QColor midLine = laterGrab.pixelColor(360, 310);
    if (midLine != QColor(QStringLiteral("#182030"))) {
      error = QStringLiteral("A grab also drew the armed tool (%1 at 360,310)")
                  .arg(midLine.name());
      return false;
    }
  }
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(420, 370));
  application.processEvents();
  if (editor.annotationCountForTest() != layersBeforeMove) {
    error = QStringLiteral("A grab left a stray annotation behind (%1 -> %2)")
                .arg(layersBeforeMove)
                .arg(editor.annotationCountForTest());
    return false;
  }
  if (flushedSnapshot(editor, snapshotPath) == beforeMove) {
    error = QStringLiteral("Grabbing an edge did not move the layer");
    return false;
  }
  // The distinction that matters: it moved the layer rather than drawing a
  // new one, which would also have changed the snapshot.
  if (editor.annotationCountForTest() != layersBeforeMove) {
    error = QStringLiteral("Grabbing an edge drew instead of moving (%1 -> %2)")
                .arg(layersBeforeMove)
                .arg(editor.annotationCountForTest());
    return false;
  }

  // That move is an edit like any other, so one undo puts it back and a
  // second one is needed to reach whatever came before it.
  {
    const QImage moved = flushedSnapshot(editor, snapshotPath);
    QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
    application.processEvents();
    const QImage undone = flushedSnapshot(editor, snapshotPath);
    if (undone == moved) {
      error = QStringLiteral("Undo did not put the moved layer back");
      return false;
    }
    if (editor.annotationCountForTest() != layersBeforeMove) {
      error = QStringLiteral("Undoing a move removed the layer instead");
      return false;
    }
    QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
    application.processEvents();
    if (flushedSnapshot(editor, snapshotPath) != moved) {
      error = QStringLiteral("Redo did not restore the move");
      return false;
    }
  }

  // Still the arrow tool. The moved layer is selected, so one click on empty
  // canvas puts it down without drawing anything...
  const QImage beforeDismiss = flushedSnapshot(editor, snapshotPath);
  const int layersBeforeDismiss = editor.annotationCountForTest();
  if (editor.selectedCountForTest() == 0) {
    error = QStringLiteral("Moving a layer did not leave it selected");
    return false;
  }
  QTest::mouseMove(&editor, QPoint(620, 200), 10);
  application.processEvents();
  if (editor.cursor().shape() != Qt::CrossCursor) {
    error = QStringLiteral("Moving a layer left the drawing tool behind");
    return false;
  }
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(620, 200));
  application.processEvents();
  if (editor.annotationCountForTest() != layersBeforeDismiss ||
      flushedSnapshot(editor, snapshotPath) != beforeDismiss) {
    error = QStringLiteral("Clicking off a selected layer drew something");
    return false;
  }
  // ...and it really is deselected.
  if (editor.selectedCountForTest() != 0) {
    error = QStringLiteral("Clicking off a selected layer left it selected");
    return false;
  }

  // A selected layer's handle resizes it rather than being grabbed as a move,
  // with the tool still armed. The text tool's wrap handle depends on this.
  {
    QTest::keyClick(&editor, Qt::Key_R);
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(200, 200));
    QTest::mouseMove(&editor, QPoint(350, 300), 10);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(350, 300));
    application.processEvents();
    QTest::keyClick(&editor, Qt::Key_V);
    QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(275, 200));
    application.processEvents();
    if (editor.selectedCountForTest() == 0) {
      error = QStringLiteral("Could not select the rectangle to resize it");
      return false;
    }
    QTest::keyClick(&editor, Qt::Key_A); // a drawing tool, not Select
    application.processEvents();
    const QImage beforeResize = flushedSnapshot(editor, snapshotPath);
    const int layersBeforeResize = editor.annotationCountForTest();
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(350, 300));
    QTest::mouseMove(&editor, QPoint(420, 360), 10);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(420, 360));
    application.processEvents();
    if (editor.annotationCountForTest() != layersBeforeResize) {
      error = QStringLiteral("Dragging a handle drew instead of resizing");
      return false;
    }
    if (flushedSnapshot(editor, snapshotPath) == beforeResize) {
      error = QStringLiteral("Dragging a handle did not resize the layer");
      return false;
    }
    // The distinction that matters: a resize leaves the opposite corner where
    // it was, a move would have taken the whole rectangle with it.
    const QImage resized = editor.grab().toImage();
    if (resized.pixelColor(202, 202) == QColor(QStringLiteral("#182030"))) {
      error = QStringLiteral("Dragging a handle moved the layer instead of "
                             "resizing it");
      return false;
    }
  }

  // A counter is stamped on top of the work, so it goes down over an existing
  // layer instead of grabbing it, including on the edge that every other tool
  // would move.
  {
    QTest::keyClick(&editor, Qt::Key_C);
    application.processEvents();
    QTest::mouseMove(&editor, QPoint(420, 370), 10);
    application.processEvents();
    if (editor.cursor().shape() != Qt::PointingHandCursor) {
      error = QStringLiteral("The counter offered to move the layer under it");
      return false;
    }
    const int layersBeforeMarker = editor.annotationCountForTest();
    // The resized layer is still selected, so this click only puts it down.
    QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(420, 370));
    application.processEvents();
    if (editor.annotationCountForTest() != layersBeforeMarker ||
        editor.selectedCountForTest() != 0) {
      error = QStringLiteral("Dismissing a selection also placed a counter");
      return false;
    }
    QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(420, 370));
    application.processEvents();
    if (editor.annotationCountForTest() != layersBeforeMarker + 1) {
      error = QStringLiteral("A counter on top of a layer did not go down");
      return false;
    }
    if (editor.selectedCountForTest() != 0) {
      error = QStringLiteral("Placing a counter grabbed the layer under it");
      return false;
    }
    // Its own counters it does pick up: one just placed has to be movable
    // without changing tools, and two that must overlap are placed apart and
    // dragged together.
    QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(420, 370));
    application.processEvents();
    if (editor.annotationCountForTest() != layersBeforeMarker + 1) {
      error = QStringLiteral("Clicking a counter placed another on top of it");
      return false;
    }
    if (editor.selectedCountForTest() != 1) {
      error = QStringLiteral("Clicking a counter did not pick it up");
      return false;
    }
    QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
    application.processEvents();
    QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
    application.processEvents();
    QTest::keyClick(&editor, Qt::Key_A);
    application.processEvents();
  }

  // ...and the drag after that draws an arrow.
  const QImage beforeSecond = flushedSnapshot(editor, snapshotPath);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(620, 200));
  QTest::mouseMove(&editor, QPoint(660, 260), 10);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(660, 260));
  application.processEvents();
  if (flushedSnapshot(editor, snapshotPath) == beforeSecond) {
    error = QStringLiteral("Could not draw after dismissing the selection");
    return false;
  }
  editor.close();
  QFile::remove(snapshotPath);
  return true;
}

/** Checks the stacking: the last layer picked up sits on top of the ones it
 *  overlaps, and text and counters stay above whatever the order. */
bool runLayerOrderSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();
  const QString snapshotPath = temporarySnapshotPath();

  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(700, 500), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(700, 500));
  application.processEvents();

  // Two overlapping strokes in different colors: the second is on top.
  QTest::keyClick(&editor, Qt::Key_L);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(200, 311));
  QTest::mouseMove(&editor, QPoint(500, 311), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(500, 311));
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_4);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(350, 211));
  QTest::mouseMove(&editor, QPoint(350, 411), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(350, 411));
  application.processEvents();
  const QPoint crossing(250, 195); // annotation coords, where they meet
  const QImage drawn = flushedSnapshot(editor, snapshotPath);
  const QColor second = drawn.pixelColor(crossing);
  if (second == QColor(QStringLiteral("#182030"))) {
    error = QStringLiteral("Layer order smoke: the strokes did not cross");
    return false;
  }

  // Picking the first one up puts it back on top.
  QTest::keyClick(&editor, Qt::Key_V);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(220, 311));
  application.processEvents();
  const QColor raised =
      flushedSnapshot(editor, snapshotPath).pixelColor(crossing);
  if (raised == second) {
    error = QStringLiteral("Clicking a layer did not bring it to the top");
    return false;
  }
  // And that reorder is an edit like any other.
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (flushedSnapshot(editor, snapshotPath).pixelColor(crossing) != second) {
    error = QStringLiteral("Undo did not put the order back");
    return false;
  }

  // A counter keeps the top even when something is drawn over it afterwards.
  // The undo left a layer selected, so the first click puts it down and the
  // second places the counter.
  QTest::keyClick(&editor, Qt::Key_C);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(620, 211));
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(620, 211));
  application.processEvents();
  const QPoint counterCenter(511, 86);
  const QColor counterInk =
      flushedSnapshot(editor, snapshotPath).pixelColor(counterCenter);
  if (counterInk == QColor(QStringLiteral("#182030"))) {
    error = QStringLiteral("Layer order smoke: the counter did not go down");
    return false;
  }
  // A line straight through it, drawn afterwards and painted in the same pass:
  // in plain order it would take the middle of the counter.
  QTest::keyClick(&editor, Qt::Key_L);
  QTest::keyClick(&editor, Qt::Key_4); // a color the counter is not
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(560, 211));
  QTest::mouseMove(&editor, QPoint(690, 211), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(690, 211));
  application.processEvents();
  if (flushedSnapshot(editor, snapshotPath).pixelColor(counterCenter) !=
      counterInk) {
    error = QStringLiteral("A layer drawn later covered the counter");
    return false;
  }
  editor.close();
  QFile::remove(snapshotPath);
  return true;
}

/** Runs the interaction and rendering smoke checks. */
bool runViewportZoomSmoke(QApplication &application, QString &error) {
  // A capture much taller than the window: fit shows it all (tiny); zoom in
  // and pan to navigate it.
  const QSize size(600, 6000);
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = QRect(QPoint(), size);
  capture.monitor.pixelSize = size;
  capture.monitor.scale = 1.0;
  capture.source = QImage(size, QImage::Format_ARGB32);
  for (int y = 0; y < size.height(); ++y) {
    QRgb *row = reinterpret_cast<QRgb *>(capture.source.scanLine(y));
    for (int x = 0; x < size.width(); ++x)
      row[x] = qRgb((x * 7) & 0xff, (y * 3) & 0xff, ((x + y) * 5) & 0xff);
  }
  capture.previewSize = capture.source.size();

  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  // Whole-monitor selection so the tall image fills the edit surface.


  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(40, 80));
  QTest::mouseMove(&editor, QPoint(760, 560), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(760, 560));
  application.processEvents();

  // Compare only the content band (exclude the toolbar row and the status
  // line, which carry zoom text that is not part of the view).
  const auto contentBand = [](const QImage &image) {
    return image.copy(0, 80, image.width(), image.height() - 140);
  };
  const QImage fitView = contentBand(editor.grab().toImage());
  const auto wheel = [&](int deltaY, Qt::KeyboardModifiers modifiers) {
    QWheelEvent event(QPointF(400, 300), QPointF(400, 300), {}, {0, deltaY},
                      Qt::NoButton, modifiers, Qt::NoScrollPhase, false);
    QApplication::sendEvent(&editor, &event);
    application.processEvents();
  };
  // Scrolling must never change the zoom: at fit, plain wheel and Shift+wheel
  // are inert.
  wheel(-120, Qt::NoModifier);
  wheel(-120, Qt::ShiftModifier);
  if (contentBand(editor.grab().toImage()) != fitView) {
    error = QStringLiteral("Scrolling at fit changed the view");
    return false;
  }
  // Ctrl+wheel is the zoom gesture.
  wheel(360, Qt::ControlModifier);
  const QImage zoomedView = contentBand(editor.grab().toImage());
  if (zoomedView == fitView) {
    error = QStringLiteral("Ctrl+wheel did not zoom the view");
    return false;
  }
  // Plain wheel scrolls the zoomed view vertically.
  wheel(-120, Qt::NoModifier);
  const QImage pannedView = contentBand(editor.grab().toImage());
  if (pannedView == zoomedView) {
    error = QStringLiteral("Plain wheel did not scroll the zoomed view");
    return false;
  }
  // Deep zoom gives horizontal slack; Shift+wheel then scrolls sideways.
  for (int i = 0; i < 13; ++i)
    wheel(120, Qt::ControlModifier);
  const QImage deepView = contentBand(editor.grab().toImage());
  wheel(-120, Qt::ShiftModifier);
  if (contentBand(editor.grab().toImage()) == deepView) {
    error = QStringLiteral("Shift+wheel did not scroll sideways when zoomed");
    return false;
  }
  // Arrows pan the zoomed view when nothing is selected, which is how a long
  // capture is walked without a middle mouse button.
  {
    const QImage beforeArrow = contentBand(editor.grab().toImage());
    QTest::keyClick(&editor, Qt::Key_Down);
    application.processEvents();
    if (contentBand(editor.grab().toImage()) == beforeArrow) {
      error = QStringLiteral("Arrow keys did not pan the zoomed view");
      return false;
    }
    QTest::keyClick(&editor, Qt::Key_Up);
    application.processEvents();
    if (contentBand(editor.grab().toImage()) != beforeArrow) {
      error = QStringLiteral("Arrow panning did not come back");
      return false;
    }
  }

  // Middle-drag also pans.
  const QImage beforeDrag = contentBand(editor.grab().toImage());
  QTest::mousePress(&editor, Qt::MiddleButton, Qt::NoModifier, QPoint(400, 300));
  QTest::mouseMove(&editor, QPoint(400, 380), 20);
  QTest::mouseRelease(&editor, Qt::MiddleButton, Qt::NoModifier, QPoint(400, 380));
  application.processEvents();
  if (contentBand(editor.grab().toImage()) == beforeDrag) {
    error = QStringLiteral("Middle-drag did not pan the view");
    return false;
  }
  // Ctrl+0 restores fit exactly.
  QTest::keyClick(&editor, Qt::Key_0, Qt::ControlModifier);
  application.processEvents();
  if (contentBand(editor.grab().toImage()) != fitView) {
    error = QStringLiteral("Ctrl+0 did not restore the fitted view");
    return false;
  }
  // Placing an annotation while zoomed lands at the intended image point:
  // zoom back in, draw a rectangle, fit, and confirm the layer persisted.
  wheel(360, Qt::ControlModifier);
  QTest::keyClick(&editor, Qt::Key_R);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(300, 250));
  QTest::mouseMove(&editor, QPoint(450, 400), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(450, 400));
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_0, Qt::ControlModifier);
  application.processEvents();
  if (contentBand(editor.grab().toImage()) == fitView) {
    error = QStringLiteral("A layer drawn while zoomed did not persist to fit");
    return false;
  }
  editor.close();

  // A wide capture whose full height fits: the plain vertical wheel scrolls
  // the only overflowing axis (horizontal) instead of doing nothing.
  {
    const QSize wideSize(6000, 600);
    CaptureData wide;
    wide.monitor.name = QStringLiteral("TEST");
    wide.monitor.geometry = QRect(QPoint(), wideSize);
    wide.monitor.pixelSize = wideSize;
    wide.monitor.scale = 1.0;
    wide.source = QImage(wideSize, QImage::Format_ARGB32);
    for (int y = 0; y < wideSize.height(); ++y) {
      QRgb *row = reinterpret_cast<QRgb *>(wide.source.scanLine(y));
      for (int x = 0; x < wideSize.width(); ++x)
        row[x] = qRgb((x * 3) & 0xff, (y * 7) & 0xff, ((x ^ y) * 5) & 0xff);
    }
    wide.previewSize = wide.source.size();
    CaptureEditor wideEditor(wide);
    wideEditor.resize(800, 600);
    wideEditor.show();
    application.processEvents();
    QTest::mousePress(&wideEditor, Qt::LeftButton, Qt::NoModifier, QPoint(40, 80));
    QTest::mouseMove(&wideEditor, QPoint(760, 560), 20);
    QTest::mouseRelease(&wideEditor, Qt::LeftButton, Qt::NoModifier, QPoint(760, 560));
    application.processEvents();
    const auto wideWheel = [&](int deltaY, Qt::KeyboardModifiers modifiers) {
      QWheelEvent event(QPointF(400, 300), QPointF(400, 300), {}, {0, deltaY},
                        Qt::NoButton, modifiers, Qt::NoScrollPhase, false);
      QApplication::sendEvent(&wideEditor, &event);
      application.processEvents();
    };
    for (int i = 0; i < 6; ++i)
      wideWheel(120, Qt::ControlModifier);
    const QImage zoomedWide = contentBand(wideEditor.grab().toImage());
    wideWheel(-120, Qt::NoModifier);
    if (contentBand(wideEditor.grab().toImage()) == zoomedWide) {
      error = QStringLiteral(
          "Plain wheel did not scroll a wide capture sideways");
      return false;
    }
    // A horizontal touchpad swipe (x-axis delta) scrolls sideways too.
    const QImage beforeSwipe = contentBand(wideEditor.grab().toImage());
    QWheelEvent swipe(QPointF(400, 300), QPointF(400, 300), {}, {120, 0},
                      Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
    QApplication::sendEvent(&wideEditor, &swipe);
    application.processEvents();
    if (contentBand(wideEditor.grab().toImage()) == beforeSwipe) {
      error = QStringLiteral(
          "A horizontal wheel delta did not scroll the wide capture");
      return false;
    }
    wideEditor.close();
  }
  return true;
}

/** Smart capture has no mode switcher: the former top strip is ordinary
 *  selection space and Space does not change capture behavior. Scroll capture
 *  remains reachable through S/--scroll and the editor's explicit button. */
bool runCaptureControlsSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();
  capture.windows = {{QRect(100, 100, 300, 200), QStringLiteral("w1"),
                      QStringLiteral("One"), QStringLiteral("firefox")}};

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::Smart);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_Space);
  application.processEvents();
  if (!editor.smartModeForTest() || !editor.selectingForTest() ||
      editor.windowModeForTest() || editor.scrollModeForTest()) {
    error = QStringLiteral("Space still changed the smart capture mode");
    return false;
  }
  const QPoint formerSwitcher(400, 18);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, formerSwitcher);
  QTest::mouseMove(&editor, QPoint(520, 100), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(520, 100));
  application.processEvents();
  if (!editor.editingForTest() ||
      editor.currentSelection() != QRectF(400, 18, 120, 82)) {
    error = QStringLiteral(
        "The removed top switcher still intercepted region selection");
    return false;
  }
  editor.close();

  // Drawing in explicit scroll mode brings the panel up in place; dismissing
  // it returns to selecting in that same mode.
  {
    CaptureEditor scrollEditor(capture, CaptureEditor::CaptureMode::Scroll);
    scrollEditor.resize(800, 600);
    scrollEditor.show();
    application.processEvents();
    if (!scrollEditor.scrollModeForTest() || !scrollEditor.selectingForTest()) {
      error = QStringLiteral("--scroll did not open selecting in scroll mode");
      return false;
    }
    QTest::keyClick(&scrollEditor, Qt::Key_Space);
    application.processEvents();
    if (!scrollEditor.scrollModeForTest()) {
      error = QStringLiteral("Space changed explicit scroll mode");
      return false;
    }
    QTest::mousePress(&scrollEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(100, 100));
    QTest::mouseMove(&scrollEditor, QPoint(500, 400), 20);
    QTest::mouseRelease(&scrollEditor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(500, 400));
    application.processEvents();
    if (!scrollEditor.scrollPanelActiveForTest() ||
        !scrollEditor.selectingForTest()) {
      error = QStringLiteral("A region in scroll mode did not bring the scroll "
                             "panel up");
      return false;
    }
    QTest::keyClick(QApplication::focusWidget(), Qt::Key_Escape);
    application.processEvents();
    if (scrollEditor.scrollPanelActiveForTest() ||
        !scrollEditor.scrollModeForTest() || !scrollEditor.isVisible()) {
      error = QStringLiteral("Esc on the scroll panel did not return to "
                             "selecting a scrolling region");
      return false;
    }
    // A stitched result is handed to the same editor and annotates like any
    // capture: the whole image is the selection, a drawn layer renders on it,
    // and V switches back to selecting layers without leaving the editor.
    QImage tall(400, 1800, QImage::Format_ARGB32);
    tall.fill(QColor(QStringLiteral("#204060")));
    scrollEditor.adoptStitchedForTest(tall);
    application.processEvents();
    if (scrollEditor.selectingForTest() ||
        scrollEditor.renderCurrentOutput().size() != tall.size() ||
        scrollEditor.scrollPanelActiveForTest()) {
      error = QStringLiteral("Stitched image did not open in the editor whole");
      return false;
    }
    QTest::keyClick(&scrollEditor, Qt::Key_R);
    QTest::mousePress(&scrollEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(380, 200));
    QTest::mouseMove(&scrollEditor, QPoint(420, 300), 20);
    QTest::mouseRelease(&scrollEditor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(420, 300));
    application.processEvents();
    if (scrollEditor.annotationCountForTest() != 1) {
      error = QStringLiteral("Could not annotate the stitched image");
      return false;
    }
    QTest::keyClick(&scrollEditor, Qt::Key_V);
    application.processEvents();
    if (!scrollEditor.isVisible() || scrollEditor.selectingForTest()) {
      error = QStringLiteral("V in the editor closed or left it");
      return false;
    }
    const QRectF scrollPill = scrollEditor.scrollPillRectForTest();
    if (scrollPill.isNull()) {
      error = QStringLiteral("Stitched edit did not offer scroll capture");
      return false;
    }
    QTest::mouseClick(&scrollEditor, Qt::LeftButton, Qt::NoModifier,
                      scrollPill.center().toPoint());
    application.processEvents();
    if (!scrollEditor.selectingForTest() ||
        !scrollEditor.scrollModeForTest() ||
        !scrollEditor.scrollPanelActiveForTest()) {
      error = QStringLiteral(
          "Scroll capture button did not reopen the region in the panel");
      return false;
    }
    scrollEditor.close();
    application.processEvents();
  }
  return true;
}

/** Checks that the wheel over a selected layer changes its weight, not its
 *  extent: a stroke gets heavier where it already is, and resizing stays with
 *  the corner handle. */
bool runLayerWeightSmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();
  const QString snapshotPath = temporarySnapshotPath();

  CaptureEditor editor(capture);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  // 600x400 selection shown 1:1 at widget offset (100, 117).
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(700, 500), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(700, 500));
  application.processEvents();
  const auto wheel = [&](int notches) {
    for (int notch = 0; notch < std::abs(notches); ++notch) {
      QWheelEvent event(QPointF(400, 300), QPointF(400, 300), {},
                        {0, notches > 0 ? 120 : -120}, Qt::NoButton,
                        Qt::NoModifier, Qt::NoScrollPhase, false);
      QApplication::sendEvent(&editor, &event);
    }
    application.processEvents();
  };
  const auto ink = [](const QImage &image, int x, int y) {
    return image.pixelColor(x, y) != QColor(QStringLiteral("#182030"));
  };

  // A rectangle at annotation (100,95)-(300,195), stroke 4.
  QTest::keyClick(&editor, Qt::Key_R);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(200, 200));
  QTest::mouseMove(&editor, QPoint(400, 300), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(400, 300));
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_V);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(200, 250));
  application.processEvents();
  {
    const QImage drawn = flushedSnapshot(editor, snapshotPath);
    if (!ink(drawn, 100, 145) || ink(drawn, 105, 145)) {
      error = QStringLiteral("Weight smoke: the stroke is not where expected");
      return false;
    }
  }
  // Four notches take the stroke from 4 to 8: it thickens about the same
  // outline, so the left edge stays at x 100 and now reaches x 103. Scaling
  // instead would have carried that edge out to x 54.
  wheel(4);
  {
    const QImage heavier = flushedSnapshot(editor, snapshotPath);
    if (!ink(heavier, 100, 145) || !ink(heavier, 103, 145)) {
      error = QStringLiteral("The wheel did not thicken the selected layer");
      return false;
    }
    if (ink(heavier, 54, 145)) {
      error = QStringLiteral("The wheel resized the layer instead of "
                             "thickening it");
      return false;
    }
  }
  wheel(-4);
  {
    const QImage lighter = flushedSnapshot(editor, snapshotPath);
    if (!ink(lighter, 100, 145) || ink(lighter, 105, 145)) {
      error = QStringLiteral("The wheel did not thin the layer back down");
      return false;
    }
  }
  // The chrome steps back while the wheel is turning, because the handles sit
  // where the change shows, and comes back once it settles.
  wheel(2);
  if (!editor.selectionFadedForTest()) {
    error = QStringLiteral("Selection chrome did not step back for the wheel");
    return false;
  }
  QTest::qWait(600);
  application.processEvents();
  if (editor.selectionFadedForTest()) {
    error = QStringLiteral("Selection chrome stayed faint after the wheel "
                           "settled");
    return false;
  }
  // A filled shape has no stroke to thicken, so its wheel grows it about its
  // center instead of doing nothing visible.
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(650, 150));
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_R);
  QTest::keyClick(&editor, Qt::Key_R); // R again: fill on for the next shape
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(450, 350));
  QTest::mouseMove(&editor, QPoint(550, 420), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(550, 420));
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_V);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(500, 385));
  application.processEvents();
  {
    // Filled interior: (350,265)-(450,335) in annotation space. Just outside
    // the left edge is bare; two notches up must cover it, and two back down
    // must uncover it again.
    const QImage before = flushedSnapshot(editor, snapshotPath);
    if (!ink(before, 360, 300) || ink(before, 340, 300)) {
      error = QStringLiteral("Filled shape did not render where expected");
      return false;
    }
    wheel(2);
    const QImage grown = flushedSnapshot(editor, snapshotPath);
    if (!ink(grown, 340, 300)) {
      error = QStringLiteral("The wheel did not grow the filled shape");
      return false;
    }
    wheel(-2);
    const QImage back = flushedSnapshot(editor, snapshotPath);
    if (ink(back, 340, 300)) {
      error = QStringLiteral("The wheel did not shrink the filled shape back");
      return false;
    }
  }
  editor.close();
  QFile::remove(snapshotPath);
  return true;
}

/** Checks that R restores the last drawn region on the same monitor and
 *  ignores one stored for a different monitor. */
bool runAreaLastRegionSmoke(QApplication &application, QString &error) {
  const auto makeCapture = [](const QString &name) {
    CaptureData capture;
    capture.monitor.name = name;
    capture.monitor.geometry = {0, 0, 800, 600};
    capture.monitor.pixelSize = {800, 600};
    capture.monitor.scale = 1.0;
    capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
    capture.source.fill(QColor(QStringLiteral("#182030")));
    capture.previewSize = capture.source.size();
    return capture;
  };

  // Draw a region; committing it writes the session memory.
  {
    CaptureEditor editor(makeCapture(QStringLiteral("TEST")));
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(120, 140));
    QTest::mouseMove(&editor, QPoint(520, 380), 20);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(520, 380));
    application.processEvents();
    editor.close();
    application.processEvents();
  }

  // A fresh overlay on the same monitor at the same size restores it with R.
  {
    CaptureEditor editor(makeCapture(QStringLiteral("TEST")));
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
    QTest::keyClick(&editor, Qt::Key_R);
    application.processEvents();
    if (!editor.statusForTest().contains(QStringLiteral("Last area restored"))) {
      error = QStringLiteral("R did not restore the last region");
      return false;
    }
    const QImage out = editor.renderCurrentOutput();
    if (out.size() != QSize(400, 240)) {
      error = QStringLiteral("Restored region was not the drawn 400x240");
      return false;
    }
    editor.close();
    application.processEvents();
  }

  // A different monitor ignores it: R stays in the select phase.
  {
    CaptureEditor editor(makeCapture(QStringLiteral("OTHER")));
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
    QTest::keyClick(&editor, Qt::Key_R);
    application.processEvents();
    if (editor.statusForTest().contains(QStringLiteral("Last area restored"))) {
      error = QStringLiteral("R restored a region stored for another monitor");
      return false;
    }
    editor.close();
    application.processEvents();
  }
  return true;
}

bool runArrowStyleSmoke(QApplication &application, QString &error) {
  const std::array<QString, 4> iconActions{
      QStringLiteral("tool-arrow-standard"),
      QStringLiteral("tool-arrow-pointy"),
      QStringLiteral("tool-arrow-curved"),
      QStringLiteral("tool-arrow-double")};
  const std::array<ArrowStyle, 4> styles{ArrowStyle::Standard,
                                         ArrowStyle::Pointy, ArrowStyle::Curved,
                                         ArrowStyle::Double};
  // Canvas growth must include the real arc and heads, including controls
  // far outside the source and endpoint-degenerate tangents.
  for (const ArrowStyle style : styles) {
    Annotation edge;
    edge.kind = Annotation::Kind::Arrow;
    edge.start = {10, 20};
    edge.end = {190, 20};
    edge.size = 12;
    edge.arrowStyle = style;
    edge.curveControl = QPointF(100, -180);
    const QRectF visual = arrowVisualBounds(edge);
    if (!captureCanvasRect(QSizeF(200, 100), {edge}).contains(visual)) {
      error = QStringLiteral("Canvas clipped styled arrow geometry");
      return false;
    }
    if (style == ArrowStyle::Curved || style == ArrowStyle::Double) {
      edge.curveControl = edge.end;
      if (arrowVisualBounds(edge).height() < 10) {
        error = QStringLiteral("Endpoint control removed the arrow head");
        return false;
      }
      if (style == ArrowStyle::Double) {
        edge.curveControl = edge.start;
        if (arrowVisualBounds(edge).height() < 10) {
          error = QStringLiteral("Endpoint control removed the double head");
          return false;
        }
      }
    }
  }
  for (const ArrowStyle style : styles) {
    Annotation collapsed;
    collapsed.kind = Annotation::Kind::Arrow;
    collapsed.arrowStyle = style;
    collapsed.start = {80, 50};
    collapsed.end = {80.5, 50};
    for (const CanvasBoundaryMode boundary :
         {CanvasBoundaryMode::Framed, CanvasBoundaryMode::Overflow}) {
      if (captureCanvasRect(QSizeF(200, 100), {collapsed}, boundary) !=
          QRectF(0, 0, 200, 100)) {
        error = QStringLiteral("An invisible collapsed arrow grew the canvas");
        return false;
      }
    }
  }
  const auto exactArrowIcon = [](ArrowStyle style) {
    QImage image(36, 36, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    Annotation arrow;
    arrow.kind = Annotation::Kind::Arrow;
    arrow.start = {0, 0};
    arrow.end = {100, 0};
    arrow.color = Qt::white;
    arrow.size = 5;
    arrow.arrowStyle = style;
    const QRectF natural = arrowVisualBounds(arrow);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.translate(QRectF(0, 0, 36, 36).center());
    const qreal scale = 28.0 / natural.width();
    painter.scale(scale, scale);
    painter.translate(-natural.center());
    paintAnnotation(painter, arrow);
    return image;
  };
  std::array<QImage, 4> arrowIcons;
  for (std::size_t index = 0; index < iconActions.size(); ++index) {
    arrowIcons.at(index) =
        QImage(36, 36, QImage::Format_ARGB32_Premultiplied);
    arrowIcons.at(index).fill(Qt::transparent);
    QPainter painter(&arrowIcons.at(index));
    painter.setRenderHint(QPainter::Antialiasing);
    drawToolbarIcon(painter, QRectF(0, 0, 36, 36), iconActions.at(index), {},
                    Qt::white);
    painter.end();
    if (arrowIcons.at(index) != exactArrowIcon(styles.at(index))) {
      error = QStringLiteral(
          "Arrow toolbar icon did not use exact annotation geometry");
      return false;
    }
  }
  const auto visibleIconBounds = [](const QImage &image) {
    QRect bounds;
    for (int y = 0; y < image.height(); ++y) {
      for (int x = 0; x < image.width(); ++x) {
        if (image.pixelColor(x, y).alpha() > 32)
          bounds |= QRect(x, y, 1, 1);
      }
    }
    return bounds;
  };
  const QRect firstIconBounds = visibleIconBounds(arrowIcons.front());
  for (const QImage &icon : arrowIcons) {
    const QRect bounds = visibleIconBounds(icon);
    if (bounds.width() < 27 || bounds.width() != firstIconBounds.width() ||
        bounds.center().x() != firstIconBounds.center().x()) {
      error = QStringLiteral(
          "Arrow toolbar icons did not share one centered visible width");
      return false;
    }
  }
  for (std::size_t first = 0; first < arrowIcons.size(); ++first) {
    for (std::size_t second = first + 1; second < arrowIcons.size(); ++second) {
      if (arrowIcons.at(first) == arrowIcons.at(second)) {
        error = QStringLiteral("Two arrow toolbar icons rendered identically");
        return false;
      }
    }
  }

  Annotation arrow;
  arrow.kind = Annotation::Kind::Arrow;
  arrow.start = {30, 80};
  arrow.end = {170, 80};
  arrow.color = QColor(QStringLiteral("#ff375f"));
  arrow.size = 5;

  std::array<QImage, 4> rendered;
  for (std::size_t index = 0; index < styles.size(); ++index) {
    arrow.arrowStyle = styles.at(index);
    rendered.at(index) = QImage(200, 120, QImage::Format_ARGB32_Premultiplied);
    rendered.at(index).fill(Qt::transparent);
    QPainter painter(&rendered.at(index));
    painter.setRenderHint(QPainter::Antialiasing);
    paintAnnotation(painter, arrow);
  }
  for (std::size_t first = 0; first < rendered.size(); ++first) {
    for (std::size_t second = first + 1; second < rendered.size(); ++second) {
      if (rendered.at(first) == rendered.at(second)) {
        error = QStringLiteral("Two arrow styles rendered identically");
        return false;
      }
    }
  }

  const auto rectNear = [](const QRectF &actual, const QRectF &expected,
                           qreal tolerance = 0.01) {
    return std::abs(actual.x() - expected.x()) <= tolerance &&
           std::abs(actual.y() - expected.y()) <= tolerance &&
           std::abs(actual.width() - expected.width()) <= tolerance &&
           std::abs(actual.height() - expected.height()) <= tolerance;
  };

  arrow.arrowStyle = ArrowStyle::Standard;
  const QRectF standardBounds = arrowVisualBounds(arrow);
  if (!rectNear(standardBounds, QRectF(28.25, 63.75, 143.5, 32.5))) {
    error = QStringLiteral("Standard arrow geometry drifted (%1,%2 %3x%4)")
                .arg(standardBounds.x())
                .arg(standardBounds.y())
                .arg(standardBounds.width())
                .arg(standardBounds.height());
    return false;
  }
  arrow.arrowStyle = ArrowStyle::Pointy;
  const QRectF pointyBounds = arrowVisualBounds(arrow);
  if (!rectNear(pointyBounds, QRectF(30.0, 59.87, 140.0, 40.26)) ||
      pointyBounds.height() <= standardBounds.height() ||
      !arrowContainsPoint(arrow, QPointF(100, 80))) {
    error = QStringLiteral("Pointy arrow did not use the swept-back geometry");
    return false;
  }

  // The calibrated polygon rotates with the chord and keeps its full head on
  // short arrows rather than shrinking into an unrecognizable triangle.
  arrow.arrowStyle = ArrowStyle::Standard;
  arrow.start = {80, 30};
  arrow.end = {80, 170};
  if (!rectNear(arrowVisualBounds(arrow),
                QRectF(63.75, 28.25, 32.5, 143.5))) {
    error = QStringLiteral("Standard arrow did not rotate its exact geometry");
    return false;
  }
  arrow.start = {30, 80};
  arrow.end = {40, 80};
  if (!rectNear(arrowVisualBounds(arrow),
                QRectF(28.25, 63.75, 13.5, 32.5))) {
    error = QStringLiteral("Short arrow changed the calibrated head geometry");
    return false;
  }
  arrow.end = {170, 80};

  // Use generous body-aligned pick bands, not the narrow visible
  // polygon/stroke alone.
  if (!arrowContainsPoint(arrow, QPointF(100, 95.7)) ||
      arrowContainsPoint(arrow, QPointF(100, 95.8))) {
    error = QStringLiteral("Standard arrow pick band was not head-width based");
    return false;
  }
  arrow.arrowStyle = ArrowStyle::Pointy;
  if (!arrowContainsPoint(arrow, QPointF(100, 97.2)) ||
      arrowContainsPoint(arrow, QPointF(100, 97.3))) {
    error = QStringLiteral("Pointy arrow pick band was not head-width based");
    return false;
  }

  arrow.arrowStyle = ArrowStyle::Curved;
  const QPointF curveMidpoint(100, 62.5);
  if (!arrowContainsPoint(arrow, curveMidpoint) ||
      arrowContainsPoint(arrow, QPointF(100, 80)) ||
      !arrowContainsPoint(arrow, QPointF(100, 80), 2.0)) {
    error = QStringLiteral("Curved arrow did not follow the expected arc");
    return false;
  }
  // One outer corner of the Double style's start V. It is deliberately far
  // from the Curved style's shaft, so this checks the second head itself.
  const QPoint doubleStartHeadCorner(35, 66);
  if (rendered.at(2).pixelColor(doubleStartHeadCorner).alpha() > 8) {
    error = QStringLiteral("Curved arrow unexpectedly had a start head");
    return false;
  }
  arrow.arrowStyle = ArrowStyle::Double;
  if (rendered.at(3).pixelColor(doubleStartHeadCorner).alpha() < 64) {
    error = QStringLiteral("Double arrow did not draw its start head");
    return false;
  }

  // The third handle is the visible t=.5 point, while the persisted point is
  // the off-curve quadratic control. Both geometry and hit testing must use
  // the override.
  arrow.arrowStyle = ArrowStyle::Curved;
  arrow.curveControl = QPointF(100, 20);
  if (QLineF(arrowCurveHandlePoint(arrow), QPointF(100, 50)).length() > 0.001 ||
      !rectNear(arrowVisualBounds(arrow),
                QRectF(27.0, 47.0, 146.0, 37.150447), 0.02) ||
      !arrowContainsPoint(arrow, QPointF(100, 65.7)) ||
      arrowContainsPoint(arrow, QPointF(100, 65.8))) {
    error = QStringLiteral("Custom arrow curve was not used consistently");
    return false;
  }
  arrow.curveControl.reset();

  const auto renderAtDisplayScale = [&](ArrowStyle style, qreal displayScale) {
    arrow.arrowStyle = style;
    QImage image(200, 120, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    paintAnnotation(painter, arrow, displayScale);
    return image;
  };
  const auto tailSpan = [](const QImage &image, int x) {
    int first = image.height();
    int last = -1;
    for (int y = 0; y < image.height(); ++y) {
      if (image.pixelColor(x, y).alpha() <= 8)
        continue;
      first = std::min(first, y);
      last = std::max(last, y);
    }
    return last >= first ? last - first + 1 : 0;
  };
  const QImage standardNatural = renderAtDisplayScale(ArrowStyle::Standard, 1);
  const QImage standardFit = renderAtDisplayScale(ArrowStyle::Standard, 0.5);
  const QImage standardCapped = renderAtDisplayScale(ArrowStyle::Standard, 0.1);
  arrow.arrowStyle = ArrowStyle::Standard;
  const QRectF standardFitBounds = arrowVisualBounds(arrow, 0.5);
  if (standardNatural != rendered.at(0) ||
      tailSpan(standardFit, 30) <= tailSpan(standardNatural, 30) ||
      standardCapped != renderAtDisplayScale(ArrowStyle::Standard, 0.01) ||
      !rectNear(standardFitBounds, QRectF(26.5, 62.0, 147.0, 36.0)) ||
      standardFitBounds.left() >= standardBounds.left() ||
      standardFitBounds.right() <= standardBounds.right() ||
      arrowVisualBounds(arrow) != standardBounds ||
      arrowVisualBounds(arrow, 1.0) != standardBounds) {
    error = QStringLiteral(
        "Standard preview bounds did not include the zoom-aware tail");
    return false;
  }
  const QImage pointyNatural = renderAtDisplayScale(ArrowStyle::Pointy, 1);
  const QImage pointyFit = renderAtDisplayScale(ArrowStyle::Pointy, 0.5);
  const QImage pointyCapped = renderAtDisplayScale(ArrowStyle::Pointy, 0.1);
  if (pointyNatural != rendered.at(1) ||
      tailSpan(pointyFit, 30) <= tailSpan(pointyNatural, 30) ||
      pointyCapped != renderAtDisplayScale(ArrowStyle::Pointy, 0.01) ||
      arrowVisualBounds(arrow) != pointyBounds) {
    error = QStringLiteral("Pointy preview tail changed export geometry");
    return false;
  }

  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();
  CaptureEditor editor(capture, CaptureEditor::CaptureMode::Fullscreen);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();

  const auto draw = [&](int y) {
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(240, y));
    QTest::mouseMove(&editor, QPoint(560, y), 20);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(560, y));
    application.processEvents();
  };
  QTest::keyClick(&editor, Qt::Key_A);
  if (!editor.statusForTest().contains(QStringLiteral("Standard"))) {
    error = QStringLiteral("Arming Arrow did not report Standard");
    return false;
  }
  draw(210);
  QTest::keyClick(&editor, Qt::Key_A);
  draw(270);
  QTest::keyClick(&editor, Qt::Key_A);
  draw(330);
  QTest::keyClick(&editor, Qt::Key_A);
  draw(390);

  QVector<ArrowStyle> committed;
  for (const Operation &operation : editor.operationLog()) {
    if (operation.type == Operation::Type::Annotate &&
        operation.annotations.size() == 1 &&
        operation.annotations.constFirst().kind == Annotation::Kind::Arrow)
      committed.push_back(operation.annotations.constFirst().arrowStyle);
  }
  if (committed != QVector<ArrowStyle>{ArrowStyle::Standard, ArrowStyle::Pointy,
                                       ArrowStyle::Curved,
                                       ArrowStyle::Double}) {
    error = QStringLiteral("Repeated A did not cycle all four arrow styles");
    return false;
  }

  // The same cycle restyles the one selected arrow, seeding from that
  // arrow's own style instead of the style most recently used for drawing.
  QTest::keyClick(&editor, Qt::Key_V);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(400, 210));
  QTest::keyClick(&editor, Qt::Key_A);
  QTest::keyClick(&editor, Qt::Key_A);
  const Operation &restyled = editor.operationLog().constLast();
  if (restyled.type != Operation::Type::Patch ||
      restyled.annotations.size() != 1 ||
      restyled.annotations.constFirst().arrowStyle != ArrowStyle::Pointy) {
    error = QStringLiteral("Repeated A did not restyle the selected arrow");
    return false;
  }

  // Select the Curved arrow at its default on-curve midpoint, then drag that
  // third handle. The committed value is the back-solved Bezier control, not
  // the visible midpoint itself.
  const auto expectPointChrome = [&](bool visible, const QString &gesture) {
    if ((editor.cursor().shape() != Qt::BlankCursor) != visible) {
      error = QStringLiteral("%1 left the cursor %2")
                  .arg(gesture, visible ? QStringLiteral("hidden")
                                        : QStringLiteral("visible"));
      return false;
    }
    // Each selected layer is raised to the top by the gesture below.
    const Annotation &selected = editor.currentAnnotationsForTest().constLast();
    QVector<QPointF> points{selected.start, selected.end};
    if (selected.kind == Annotation::Kind::Arrow &&
        (selected.arrowStyle == ArrowStyle::Curved ||
         selected.arrowStyle == ArrowStyle::Double))
      points.push_back(arrowCurveHandlePoint(selected));
    const QImage ui = editor.grab().toImage();
    for (const QPointF &point : points) {
      const QColor pixel = grabLogicalPixel(
          ui, editor, editor.annotationPointToWidgetForTest(point));
      if ((pixel == QColor(QStringLiteral("#0a84ff"))) != visible) {
        error = QStringLiteral("%1 left a point handle %2 at %3,%4 (pixel %5)")
                    .arg(gesture, visible ? QStringLiteral("hidden")
                                          : QStringLiteral("visible"))
                    .arg(point.x()).arg(point.y()).arg(pixel.name());
        return false;
      }
    }
    return true;
  };
  QTest::keyClick(&editor, Qt::Key_V);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(400, 290));
  application.processEvents();
  const int beforeBend = editor.operationIndex();
  // Begin 15 screen px off the handle: Curved/Double intentionally double
  // the normal 9 px target radius for all three handles.
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(400, 305));
  if (!expectPointChrome(false, QStringLiteral("Pressing an arrow bend")))
    return false;
  QTest::mouseMove(&editor, QPoint(420, 250), 20);
  if (!expectPointChrome(false, QStringLiteral("Dragging an arrow bend")))
    return false;
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(420, 250));
  application.processEvents();
  if (!expectPointChrome(true, QStringLiteral("Releasing an arrow bend")))
    return false;
  if (editor.operationIndex() != beforeBend + 1 ||
      editor.operationLog().constLast().type != Operation::Type::Patch ||
      editor.operationLog().constLast().annotations.size() != 1) {
    error = QStringLiteral("Dragging the curve handle did not commit one patch");
    return false;
  }
  const Annotation bent =
      editor.operationLog().constLast().annotations.constFirst();
  const qreal annotationPerScreen = (bent.end.x() - bent.start.x()) / 320.0;
  const QPointF expectedHandle =
      bent.start + QPointF(180, -80) * annotationPerScreen;
  const QPointF expectedControl =
      expectedHandle * 2.0 - (bent.start + bent.end) * 0.5;
  if (bent.kind != Annotation::Kind::Arrow ||
      bent.arrowStyle != ArrowStyle::Curved || !bent.curveControl ||
      QLineF(*bent.curveControl, expectedControl).length() > 1.0 ||
      QLineF(arrowCurveHandlePoint(bent), expectedHandle).length() > 1.0) {
    error = QStringLiteral("Curve handle did not back-solve its control point");
    return false;
  }
  const QPointF bentCurveControl =
      bent.curveControl.value_or(QPointF());

  // Moving the bent arrow translates all three defining points together.
  const int beforeMove = editor.operationIndex();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(335, 270));
  QTest::mouseMove(&editor, QPoint(345, 280), 20);
  if (!expectPointChrome(true, QStringLiteral("Moving a whole arrow")))
    return false;
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(345, 280));
  application.processEvents();
  if (editor.operationIndex() != beforeMove + 1 ||
      editor.operationLog().constLast().annotations.size() != 1) {
    error = QStringLiteral("Moving a bent arrow did not commit one patch");
    return false;
  }
  const Annotation moved =
      editor.operationLog().constLast().annotations.constFirst();
  if (!moved.curveControl) {
    error = QStringLiteral("Moving an arrow dropped its curve control");
    return false;
  }
  const QPointF movedCurveControl =
      moved.curveControl.value_or(QPointF());
  const QPointF movedStart = moved.start - bent.start;
  const QPointF movedEnd = moved.end - bent.end;
  const QPointF movedControl = movedCurveControl - bentCurveControl;
  if (QLineF(movedStart, movedEnd).length() > 0.001 ||
      QLineF(movedStart, movedControl).length() > 0.001) {
    error = QStringLiteral("Moving an arrow left its curve control behind");
    return false;
  }

  // Keep an explicit control fixed in canvas space when one endpoint is
  // resized, so the same arc can be refined without its bend drifting.
  const int beforeResize = editor.operationIndex();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(250, 355));
  QTest::mouseMove(&editor, QPoint(270, 340), 20);
  if (!expectPointChrome(false, QStringLiteral("Dragging an arrow tail")))
    return false;
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(270, 340));
  application.processEvents();
  if (editor.operationIndex() != beforeResize + 1 ||
      editor.operationLog().constLast().annotations.size() != 1) {
    error = QStringLiteral("Resizing a bent arrow did not commit one patch");
    return false;
  }
  const Annotation resized =
      editor.operationLog().constLast().annotations.constFirst();
  if (!resized.curveControl || resized.start == moved.start ||
      resized.end != moved.end ||
      QLineF(resized.curveControl.value_or(QPointF()), movedCurveControl)
              .length() >
          0.001) {
    error = QStringLiteral("Endpoint resize changed the explicit arrow curve");
    return false;
  }

  // Keep Arrow armed while editing its selected handle: this is the implicit
  // layer-grab path that used to ignore Shift if it was already held before
  // mouse-down. Constraining the middle handle removes its along-chord drift
  // while preserving the perpendicular bend selected by the pointer.
  QTest::keyClick(&editor, Qt::Key_A);
  const QPointF arrowStartScreen(270, 340);
  const QPointF arrowEndScreen(570, 340);
  const qreal arrowScreenScale =
      QLineF(resized.start, resized.end).length() /
      QLineF(arrowStartScreen, arrowEndScreen).length();
  const auto arrowPointFromScreen = [&](const QPointF &screenPoint) {
    return resized.start +
           (screenPoint - arrowStartScreen) * arrowScreenScale;
  };
  const auto arrowPointToScreen = [&](const QPointF &annotationPoint) {
    return arrowStartScreen +
           (annotationPoint - resized.start) / arrowScreenScale;
  };
  const QPoint curveHandleScreen =
      arrowPointToScreen(arrowCurveHandlePoint(resized)).toPoint();
  const QPointF rawCurveScreen(500, 230);
  const QPointF rawCurvePoint = arrowPointFromScreen(rawCurveScreen);
  const QPointF chord = resized.end - resized.start;
  const QPointF chordMidpoint = (resized.start + resized.end) * 0.5;
  const QPointF expectedCenteredHandle =
      rawCurvePoint -
      chord * (QPointF::dotProduct(rawCurvePoint - chordMidpoint, chord) /
               QPointF::dotProduct(chord, chord));
  const int beforeCenteredBend = editor.operationIndex();
  QTest::keyPress(&editor, Qt::Key_Shift);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::ShiftModifier,
                    curveHandleScreen);
  QTest::mouseMove(&editor, rawCurveScreen.toPoint(), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::ShiftModifier,
                      rawCurveScreen.toPoint());
  QTest::keyRelease(&editor, Qt::Key_Shift);
  application.processEvents();
  if (editor.operationIndex() != beforeCenteredBend + 1 ||
      editor.operationLog().constLast().type != Operation::Type::Patch ||
      editor.operationLog().constLast().annotations.size() != 1) {
    error =
        QStringLiteral("Pre-held Shift did not resize the arrow curve handle");
    return false;
  }
  const Annotation centered =
      editor.operationLog().constLast().annotations.constFirst();
  const QPointF centeredHandle = arrowCurveHandlePoint(centered);
  if (QLineF(centeredHandle, expectedCenteredHandle).length() > 1.5 ||
      std::abs(QPointF::dotProduct(centeredHandle - chordMidpoint, chord)) >
          chord.manhattanLength() ||
      QLineF(centeredHandle, chordMidpoint).length() < 20.0) {
    error = QStringLiteral(
        "Shift did not center the curved-arrow bend without flattening it");
    return false;
  }

  // The same pre-held gesture on an endpoint snaps to the nearest 45-degree
  // ray immediately; it must not require releasing and pressing Shift again.
  const QPointF rawArrowEndScreen(620, 400);
  const QPointF rawArrowEnd = arrowPointFromScreen(rawArrowEndScreen);
  const QPointF expectedArrowEnd = constrainedCreationEndpoint(
      CaptureEditor::Tool::Line, centered.start, rawArrowEnd);
  const int beforeShiftArrowResize = editor.operationIndex();
  QTest::keyPress(&editor, Qt::Key_Shift);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::ShiftModifier,
                    arrowEndScreen.toPoint());
  QTest::mouseMove(&editor, rawArrowEndScreen.toPoint(), 20);
  if (!expectPointChrome(false, QStringLiteral("Dragging an arrow head")))
    return false;
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::ShiftModifier,
                      rawArrowEndScreen.toPoint());
  QTest::keyRelease(&editor, Qt::Key_Shift);
  application.processEvents();
  if (editor.operationIndex() != beforeShiftArrowResize + 1 ||
      editor.operationLog().constLast().annotations.size() != 1) {
    error = QStringLiteral("Pre-held Shift did not resize the arrow endpoint");
    return false;
  }
  const Annotation snappedArrow =
      editor.operationLog().constLast().annotations.constFirst();
  if (snappedArrow.start != centered.start ||
      QLineF(snappedArrow.end, expectedArrowEnd).length() > 1.5) {
    error = QStringLiteral("Pre-held Shift did not snap the arrow endpoint");
    return false;
  }

  // Exercise the identical implicit-grab path for a Line. Drawing it leaves
  // Line armed; clicking the shaft selects it, then Shift is held before the
  // endpoint press.
  QTest::keyClick(&editor, Qt::Key_L);
  const QPointF lineStartScreen(220, 430);
  const QPointF lineEndScreen(480, 455);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier,
                    lineStartScreen.toPoint());
  QTest::mouseMove(&editor, lineEndScreen.toPoint(), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      lineEndScreen.toPoint());
  application.processEvents();
  const Annotation lineBefore =
      editor.operationLog().constLast().annotations.constFirst();
  if (lineBefore.kind != Annotation::Kind::Line) {
    error = QStringLiteral("Could not set up the line endpoint Shift check");
    return false;
  }
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                    ((lineStartScreen + lineEndScreen) * 0.5).toPoint());
  application.processEvents();
  const qreal lineScreenScale =
      QLineF(lineBefore.start, lineBefore.end).length() /
      QLineF(lineStartScreen, lineEndScreen).length();
  const QPointF rawLineEndScreen(620, 500);
  const QPointF rawLineEnd =
      lineBefore.start +
      (rawLineEndScreen - lineStartScreen) * lineScreenScale;
  const QPointF expectedLineEnd = constrainedCreationEndpoint(
      CaptureEditor::Tool::Line, lineBefore.start, rawLineEnd);
  const int beforeShiftLineResize = editor.operationIndex();
  QTest::keyPress(&editor, Qt::Key_Shift);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::ShiftModifier,
                    lineEndScreen.toPoint());
  QTest::mouseMove(&editor, rawLineEndScreen.toPoint(), 20);
  if (!expectPointChrome(false, QStringLiteral("Dragging a line endpoint")))
    return false;
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::ShiftModifier,
                      rawLineEndScreen.toPoint());
  QTest::keyRelease(&editor, Qt::Key_Shift);
  application.processEvents();
  if (!expectPointChrome(true, QStringLiteral("Releasing a line endpoint")))
    return false;
  if (editor.operationIndex() != beforeShiftLineResize + 1 ||
      editor.operationLog().constLast().annotations.size() != 1) {
    error = QStringLiteral("Pre-held Shift did not resize the line endpoint");
    return false;
  }
  const Annotation snappedLine =
      editor.operationLog().constLast().annotations.constFirst();
  if (snappedLine.start != lineBefore.start ||
      QLineF(snappedLine.end, expectedLineEnd).length() > 1.5) {
    error = QStringLiteral("Pre-held Shift did not snap the line endpoint");
    return false;
  }

  // Right-click and an empty redo both cancel the in-progress drag. Neither
  // may strand the hidden cursor or commit the temporary geometry.
  const QImage beforeCancel = editor.renderCurrentOutput();
  const int historyBeforeCancel = editor.operationIndex();
  for (const bool cancelWithRedo : {false, true}) {
    const QPoint endpoint =
        editor.annotationPointToWidgetForTest(snappedLine.end).toPoint();
    const QPoint target = endpoint + QPoint(-30, -35);
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, endpoint);
    QTest::mouseMove(&editor, target, 20);
    if (!expectPointChrome(false, QStringLiteral("Dragging before cancellation")))
      return false;
    if (cancelWithRedo)
      QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
    else
      QTest::mouseClick(&editor, Qt::RightButton, Qt::NoModifier, target);
    application.processEvents();
    if (!expectPointChrome(true, QStringLiteral("Cancelling a point drag")) ||
        editor.renderCurrentOutput() != beforeCancel ||
        editor.operationIndex() != historyBeforeCancel) {
      if (error.isEmpty())
        error = QStringLiteral("Cancelling a point drag changed the document");
      return false;
    }
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, target);
  }

  QTemporaryDir directory;
  if (!directory.isValid()) {
    error = QStringLiteral("Could not create arrow log directory");
    return false;
  }
  OperationLog saved;
  saved.ops = editor.operationLog();
  saved.index = editor.operationIndex();
  saved.previewSize = capture.previewSize;
  const QString path =
      QDir(directory.path()).filePath(QStringLiteral("arrows.json"));
  if (!saveOperationLog(path, saved, error))
    return false;
  OperationLog loaded;
  if (!loadOperationLog(path, loaded, error) || loaded.ops != saved.ops) {
    error = QStringLiteral("Arrow state did not survive operation-log reload");
    return false;
  }
  const bool loadedCurve = std::ranges::any_of(
      loaded.ops, [](const Operation &operation) {
        return std::ranges::any_of(
            operation.annotations, [](const Annotation &annotation) {
              return annotation.kind == Annotation::Kind::Arrow &&
                     annotation.curveControl.has_value();
            });
      });
  if (!loadedCurve) {
    error = QStringLiteral("Custom arrow curve was missing after log reload");
    return false;
  }
  editor.close();
  application.processEvents();

  // A mixed multi-selection applies one common next style to every arrow,
  // leaves non-arrows alone, and records the whole restyle as one undo step.
  Annotation firstArrow;
  firstArrow.kind = Annotation::Kind::Arrow;
  firstArrow.start = {100, 180};
  firstArrow.end = {300, 180};
  firstArrow.color = QColor(QStringLiteral("#ff375f"));
  firstArrow.size = 5;
  firstArrow.id = 1;
  Annotation secondArrow = firstArrow;
  secondArrow.start = {380, 300};
  secondArrow.end = {650, 300};
  secondArrow.color = QColor(QStringLiteral("#64d2ff"));
  secondArrow.id = 2;
  Annotation rectangle;
  rectangle.kind = Annotation::Kind::Rectangle;
  rectangle.start = {330, 90};
  rectangle.end = {460, 150};
  rectangle.color = QColor(QStringLiteral("#30d158"));
  rectangle.size = 4;
  rectangle.id = 3;

  OperationLog groupLog;
  for (const Annotation &annotation :
       {firstArrow, secondArrow, rectangle}) {
    Operation annotate;
    annotate.type = Operation::Type::Annotate;
    annotate.annotations = {annotation};
    groupLog.ops.push_back(std::move(annotate));
  }
  groupLog.index = static_cast<int>(groupLog.ops.size());
  groupLog.nextId = 4;
  groupLog.previewSize = capture.previewSize;
  CaptureEditor groupEditor(capture, CaptureEditor::CaptureMode::Fullscreen,
                            QuickOutputMode::None, groupLog);
  groupEditor.setSuppressSnapshots(true);
  groupEditor.resize(800, 600);
  groupEditor.show();
  application.processEvents();
  const QImage beforeGroupRestyle = groupEditor.renderCurrentOutput();
  QTest::keyClick(&groupEditor, Qt::Key_A, Qt::ControlModifier);
  QTest::keyClick(&groupEditor, Qt::Key_A); // arm Arrow
  const int beforeGroupPatch = groupEditor.operationIndex();
  QTest::keyClick(&groupEditor, Qt::Key_A); // cycle the selection
  application.processEvents();
  if (groupEditor.operationIndex() != beforeGroupPatch + 1 ||
      groupEditor.operationLog().constLast().type != Operation::Type::Patch ||
      groupEditor.operationLog().constLast().annotations.size() != 2 ||
      !std::ranges::all_of(
          groupEditor.operationLog().constLast().annotations,
          [](const Annotation &annotation) {
            return annotation.kind == Annotation::Kind::Arrow &&
                   annotation.arrowStyle == ArrowStyle::Pointy;
          })) {
    error =
        QStringLiteral("Repeated A did not restyle selected arrows in one patch");
    return false;
  }
  const QImage afterGroupRestyle = groupEditor.renderCurrentOutput();
  if (afterGroupRestyle == beforeGroupRestyle) {
    error = QStringLiteral("Multi-arrow restyle did not change the output");
    return false;
  }
  QTest::keyClick(&groupEditor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (groupEditor.operationIndex() != beforeGroupPatch ||
      groupEditor.renderCurrentOutput() != beforeGroupRestyle) {
    error = QStringLiteral("One undo did not restore a multi-arrow restyle");
    return false;
  }
  QTest::keyClick(&groupEditor, Qt::Key_Y, Qt::ControlModifier);
  application.processEvents();
  if (groupEditor.operationIndex() != beforeGroupPatch + 1 ||
      groupEditor.renderCurrentOutput() != afterGroupRestyle) {
    error = QStringLiteral("Redo did not restore a multi-arrow restyle");
    return false;
  }
  groupEditor.close();
  return true;
}


/** Unedited native exports retain their pixels through PNG output. */
bool runNativeExportCheck(QString &error) {
  // An unedited fractional-scale export must be the native pixels the
  // selection covers, bit for bit, including after a PNG round trip.
  QImage checker(1920, 1200, QImage::Format_RGB32);
  for (int y = 0; y < checker.height(); ++y) {
    auto *line = reinterpret_cast<QRgb *>(checker.scanLine(y));
    for (int x = 0; x < checker.width(); ++x)
      line[x] = (x + y) % 2 ? qRgb(255, 255, 255) : qRgb(0, 0, 0);
  }
  CaptureData fractional;
  fractional.monitor.scale = 4.0 / 3.0;
  fractional.monitor.pixelSize = checker.size();
  fractional.source = checker;
  fractional.previewSize = {1440, 900};
  CaptureData rounded = fractional;
  rounded.monitor.scale = 1.5;
  rounded.previewSize = {1707, 100};
  rounded.source = QImage(2560, 150, QImage::Format_RGB32);
  rounded.source.fill(Qt::black);
  rounded.source.setPixelColor(1279, 50, Qt::white);
  rounded.monitor.pixelSize = rounded.source.size();
  const struct {
    const CaptureData *capture;
    QRectF selection;
    QRect pixels;
    QSize logical;
  } cases[] = {
      {&fractional, QRectF(1, 1, 81, 81), QRect(1, 1, 109, 109), {82, 82}},
      {&fractional, QRectF(3, 6, 300, 150), QRect(4, 8, 400, 200), {300, 150}},
      {&fractional, QRectF(0, 0, 1440, 900), QRect(0, 0, 1920, 1200),
       {1440, 900}},
      {&rounded, QRectF(0, 0, 1707, 100), QRect(0, 0, 2560, 150), {1707, 100}},
  };
  for (const auto &item : cases) {
    for (const BackgroundStyle style :
         {BackgroundStyle::None, BackgroundStyle::Off}) {
      const QImage exported =
          renderCapture(*item.capture, item.selection, {}, style);
      const QImage expected = item.capture->source.copy(item.pixels)
                                  .convertToFormat(QImage::Format_ARGB32);
      QByteArray bytes;
      QBuffer buffer(&bytes);
      const bool encoded =
          buffer.open(QIODevice::WriteOnly) && writePng(exported, buffer);
      const QImage decoded = QImage::fromData(bytes, "PNG");
      if (exported.convertToFormat(QImage::Format_ARGB32) != expected ||
          pngLogicalSize(exported) != item.logical || !encoded ||
          decoded.convertToFormat(QImage::Format_ARGB32) != expected ||
          pngLogicalSize(decoded) != item.logical) {
        error = QStringLiteral("Unedited export changed native pixels or logical size");
        return false;
      }
    }
  }
  return true;
}

int main(int argc, char **argv) {
  if (qEnvironmentVariableIsSet(kPinSmokeEditorChild)) {
    QSaveFile arguments(qEnvironmentVariable(kPinSmokeEditorChild));
    if (!arguments.open(QIODevice::WriteOnly))
      return 1;
    for (int i = 1; i < argc; ++i) {
      const QByteArray argument = QByteArray(argv[i]) + '\0';
      if (arguments.write(argument) != argument.size())
        return 1;
    }
    return arguments.commit() ? 0 : 1;
  }
  // Re-executed by the instance-lock checks as the process holding the lock.
  const QString heldLockPath =
      qEnvironmentVariable(kInstanceLockHolderVariable);
  if (!heldLockPath.isEmpty())
    return runInstanceLockHolder(heldLockPath);

  qputenv("QT_QPA_PLATFORMTHEME", "generic"); // as main() does
  QApplication application(argc, argv);
  QCommandLineParser parser;
  parser.setApplicationDescription(QStringLiteral("Omasnap headless smoke checks"));
  parser.addHelpOption();
  const QCommandLineOption outputDirectoryOption(
      QStringLiteral("output-dir"),
      QStringLiteral("Write test artifacts here (default: smoke-output beside the executable)."),
      QStringLiteral("directory"));
  const QCommandLineOption outputChecksOption(
      QStringLiteral("output-checks"), QStringLiteral("Run only output checks."));
  parser.addOption(outputDirectoryOption);
  parser.addOption(outputChecksOption);
  const QCommandLineOption monitorChecksOption(
      QStringLiteral("monitor-checks"), QStringLiteral("Run only monitor selection checks."));
  parser.addOption(monitorChecksOption);
  parser.process(application);
  if (!parser.positionalArguments().isEmpty()) {
    qCritical("Unexpected positional argument; use --output-dir <directory>.");
    return EXIT_FAILURE;
  }
  const QString outputDirectory =
      parser.isSet(outputDirectoryOption)
          ? parser.value(outputDirectoryOption)
          : QDir(QCoreApplication::applicationDirPath())
                .filePath(QStringLiteral("smoke-output"));
  if (outputDirectory.isEmpty() || !QDir().mkpath(outputDirectory)) {
    qCritical().noquote() << "Could not create smoke output directory:" << outputDirectory;
    return EXIT_FAILURE;
  }
  const QString outputRoot =
      QDir(outputDirectory).absoluteFilePath(QStringLiteral("capture"));
  QApplication::setFont(chromeDefaultFont()); // as main() does
  if (!loadCaptureFonts())
    return 17;

  // Every finish() in this suite shelves a working document; keep those out
  // of the developer's own recents.
  QTemporaryDir smokeShelf;
  if (!smokeShelf.isValid())
    return 18;
  qputenv("OMASNAP_RECENT_DIR", smokeShelf.path().toUtf8());
  // Remembered UI state, such as a closed shortcuts card, stays out of the
  // developer's own.
  QTemporaryDir smokeState;
  if (!smokeState.isValid())
    return 18;
  qputenv("XDG_STATE_HOME", smokeState.path().toUtf8());
  // The recents shelf is opt-in; the shelf tests run with it opted into.
  setStateMarker(QStringLiteral("recents-shown"), true);
  finishSavingStateMarkers();
  // Outputs notify through omarchy-notification-send. Answer those with a
  // no-op so a run on a desktop does not post notifications for temporary
  // PNGs that are gone before the daemon loads them.
  QTemporaryDir quietCommands;
  QFile notifier(QDir(quietCommands.path())
                     .filePath(QStringLiteral("omarchy-notification-send")));
  if (!quietCommands.isValid() || !notifier.open(QIODevice::WriteOnly) ||
      notifier.write("#!/bin/sh\n") < 0 ||
      !notifier.setPermissions(QFileDevice::ReadOwner |
                               QFileDevice::ExeOwner))
    return 226;
  notifier.close();
  qputenv("PATH", quietCommands.path().toUtf8() + ':' + qgetenv("PATH"));

  // Live output capture against a real compositor (the smoke's own Wayland
  // connection; Qt's platform does not matter): open a session on the named
  // output and grab several frames through the same buffer, timing them,
  // since scroll capture needs many per second.
  const QString liveOutputName = qEnvironmentVariable("OMASNAP_SMOKE_OUTPUT");
  if (!liveOutputName.isEmpty()) {
    OutputCapture output;
    QString outputError;
    if (!output.open(liveOutputName, outputError)) {
      qWarning().noquote() << outputError;
      return 105;
    }
    QImage frame;
    QElapsedTimer stopwatch;
    for (int index = 0; index < 5; ++index) {
      stopwatch.start();
      if (!output.grab(frame, outputError)) {
        qWarning().noquote() << outputError;
        return 105;
      }
      if (frame.isNull() || frame.size() != output.bufferSize()) {
        qWarning().noquote() << QStringLiteral(
            "Output frame size does not match the announced buffer");
        return 105;
      }
      qInfo().noquote() << QStringLiteral("output %1 frame %2: %3x%4 in %5 ms")
                               .arg(liveOutputName)
                               .arg(index + 1)
                               .arg(frame.width())
                               .arg(frame.height())
                               .arg(stopwatch.elapsed());
    }
    if (!frame.save(outputRoot + QStringLiteral("-native-output.png"), "PNG"))
      return 105;
    return 0;
  }
  QString snapshotError;
  if (!runNativeExportCheck(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 232;
  }
  if (parser.isSet(outputChecksOption)) {
    if (!runQuickOutputChecks(snapshotError) ||
        !runPostCaptureChecks(snapshotError, false) ||
        !runPostCaptureChecks(snapshotError, true) ||
        !runScreenshotFilenameChecks(snapshotError)) {
      qWarning().noquote() << snapshotError;
      return 1;
    }
    return 0;
  }
  if (!runShortcutGuideSmoke(application, snapshotError) ||
      !runWindowedShortcutGuideSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 216;
  }
  if (parser.isSet(monitorChecksOption))
    return runMonitorChecks(application, true);
  if (!runScrollFocusSmoke(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 224;
  }
  if (!runAreaLastRegionSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 119;
  }

  if (!runPositionalImageTargetCheck(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 70;
  }
  if (!runTemporarySnapshotChecks(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 68;
  }
  if (!runHighlighterRenderingCheck(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 69;
  }
  if (!runTextBandDetectionCheck(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 128;
  }
  if (!runChromeFontCheck(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 130;
  }
  if (!runTextAwareHighlighterEditorCheck(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 129;
  }
  if (!runArrowStyleSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 203;
  }
  if (!runSecureRedactionChecks(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 71;
  }
  if (!runBackdropCacheRenderingCheck(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 88;
  }
  if (!runSelectUndimHoleCheck(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 96;
  }
  if (!runCreationConstraintCheck(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 90;
  }
  if (!runMeasurementReadoutCheck(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 95;
  }
  if (!runRegionAspectCheck(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 225;
  }
  if (!runSmartSelectionSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 136;
  }
  if (const int failure = runMonitorChecks(application, false))
    return failure;
  if (!runPointerDamageRegionCheck(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 135;
  }
  if (!runSelectionRepaintSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 215;
  }
  if (!runPointerDamageRepaintSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 138;
  }
  if (!runFramedLiveGrowthSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 139;
  }
  if (!runTextDraftGrowsCanvasSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 140;
  }
  if (!runSpotlightTextDraftCanvasSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 142;
  }
  if (!runTextDraftNeverScrollsSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 141;
  }
  if (!runQuickOutputChecks(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 73;
  }
  if (!runPostCaptureChecks(snapshotError, false) ||
        !runPostCaptureChecks(snapshotError, true)) {
    qWarning().noquote() << snapshotError;
    return 137;
  }
  if (!runScreenshotFilenameChecks(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 126;
  }
  if (!runStuckModifierSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 97;
  }
  if (!runSpotlightHandleSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 98;
  }
  if (!runEyedropperSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 107;
  }
  if (!runSubmenuSelectionTriangleSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 124;
  }
  if (!runLayerHandlesSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 120;
  }
  if (!runLayerDragSuppressesTool(application, snapshotError) ||
      !runHoverMoveSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 114;
  }
  if (!runLayerOrderSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 122;
  }
  {
    // A notch that arrives on the horizontal axis (Alt+wheel does, on some
    // setups) must step both ways. Reading only the vertical delta left every
    // Alt-adjusted setting able to rise and never fall.
    CaptureData capture;
    capture.monitor.name = QStringLiteral("TEST");
    capture.monitor.geometry = {0, 0, 800, 600};
    capture.monitor.pixelSize = {800, 600};
    capture.monitor.scale = 1.0;
    capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
    capture.source.fill(QColor(QStringLiteral("#182030")));
    capture.previewSize = capture.source.size();
    CaptureEditor editor(capture, CaptureEditor::CaptureMode::Fullscreen);
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
    QTest::keyClick(&editor, Qt::Key_A); // a tool whose wheel sets its size
    application.processEvents();
    const auto sideways = [&](int deltaX) {
      QWheelEvent event(QPointF(400, 300), QPointF(400, 300), {}, {deltaX, 0},
                        Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
      QApplication::sendEvent(&editor, &event);
      application.processEvents();
      return editor.statusForTest();
    };
    const QString up = sideways(120);
    const QString down = sideways(-120);
    // One notch each way must land back where it started, not climb twice.
    if (!up.contains(QStringLiteral("Size 5")) ||
        !down.contains(QStringLiteral("Size 4"))) {
      qWarning().noquote()
          << QStringLiteral("A horizontal notch stepped only one way: up=") +
                 up + QStringLiteral(" down=") + down;
      return 116;
    }
    editor.close();
  }
  {
    // A capture past the advisory edge still opens and edits; the only
    // difference is that it says so.
    CaptureData tall;
    tall.monitor.name = QStringLiteral("TEST");
    tall.monitor.scale = 1.0;
    tall.monitor.pixelSize = {8, stitch::kWidelyOpenableEdge + 2};
    tall.source = QImage(8, stitch::kWidelyOpenableEdge + 2,
                         QImage::Format_ARGB32_Premultiplied);
    tall.source.fill(QColor(QStringLiteral("#203040")));
    tall.previewSize = tall.source.size();
    CaptureEditor editor(std::move(tall), CaptureEditor::CaptureMode::File);
    editor.resize(400, 300);
    editor.show();
    application.processEvents();
    if (!editor.statusForTest().contains(QStringLiteral("Very long capture")) ||
        !editor.statusForTest().contains(QStringLiteral("edits and saves"))) {
      qWarning().noquote()
          << QStringLiteral("Oversized capture did not explain itself: ")
          << editor.statusForTest();
      return 112;
    }
    editor.close();
  }
  if (!runViewportZoomSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 123;
  }
  if (!runLayerWeightSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 118;
  }
  if (!runCaptureControlsSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 127;
  }
  if (!runAsyncCaptureRegionSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 82;
  }
  if (!runScrollStartupSmoke(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return EXIT_FAILURE;
  }
  if (!runSaveAsSmoke(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return EXIT_FAILURE;
  }
  if (!runPinLayoutSmoke(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 77;
  }
  if (!runPinLifecycleSmoke(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 78;
  }
  if (!runPinExpirySmoke(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 211;
  }
  if (!runPinInteractionSmoke(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 212;
  }
  if (!runSpotlightAndSampleChecks(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 79;
  }
  if (!runZoomOutCheck(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 10;
  }
  if (!runTextOutlineCheck(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 34;
  }
  if (!runEditorWindowConfigCheck(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 4;
  }
  if (!runPinEditorReturnChecks(application, snapshotError)) {
    qCritical().noquote() << snapshotError;
    return 65;
  }
  if (!runForeignSidecarChecks(snapshotError)) {
    qCritical().noquote() << snapshotError;
    return 232;
  }
  if (!runEditorHandoffRoundTrip(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 6;
  }
  if (!runWindowedPaletteAnchorCheck(application, snapshotError, true) ||
      !runWindowedPaletteAnchorCheck(application, snapshotError, false)) {
    qWarning().noquote() << snapshotError;
    return 125;
  }
  if (!runNativeCaretHiddenCheck(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 121;
  }
  if (!runInputMethodCaretCheck(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 236;
  }
  if (!runDraftViewLockCheck(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 11;
  }
  if (!runWindowResizeViewportCheck(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 204;
  }
  if (!runWindowedZoomFramingCheck(application, snapshotError, true) ||
      !runWindowedZoomFramingCheck(application, snapshotError, false)) {
    qWarning().noquote() << snapshotError;
    return 200;
  }
  if (!runDraftPillStaysPutCheck(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 12;
  }
  if (!runTextVerticalOverrunHandleCheck(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 13;
  }
  if (!runTextOverrunHandleCheck(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 35;
  }
  if (!runTextClickAwayCommitCheck(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 87;
  }
  if (!runTextEnterSemanticsCheck(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 121;
  }
  if (!runAnnotationLayerChecks(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 86;
  }
  if (!runMarkerPointerOffsetSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 128;
  }
  if (!runContinuousAnnotationToolsSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 80;
  }
  if (!runCanvasBoundaryModeSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 202;
  }
  if (!runOffCanvasCreationSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 203;
  }
  if (!runStrokeSmoothingSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 128;
  }
  if (!runSelectOutsideCanvasSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 106;
  }
  if (!runFullscreenBackdropCycleSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 142;
  }
  if (!runCenteredCreationSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 112;
  }
  if (!runShapeFillRenderingCheck(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 110;
  }
  if (!runShapeFillToolSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 111;
  }
  if (!runEllipseRenderingCheck(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 108;
  }
  if (!runEllipseToolSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 109;
  }
  if (!runTextFontSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 128;
  }
  if (!runTextWrapRenderingCheck(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 125;
  }
  if (!runTextPillRenderingCheck(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 102;
  }
  if (!runTextPillSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 103;
  }
  if (!runSelectAllDeleteSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 101;
  }
  if (!runGrownCanvasSelectAllChromeSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 134;
  }
  if (!runDuplicateLayerSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 100;
  }
  if (!runKeyboardNudgeSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 117;
  }
  {
    // 1x is a named state ("no zoom"), not the bottom of a magnification
    // range, and the line names the whole spotlight, so the two settings you
    // are not touching never have to be remembered.
    const QString plain =
        spotlightStatusForTest(SpotlightShape::Ellipse, 1.0, 4.0);
    const QString magnified =
        spotlightStatusForTest(SpotlightShape::Rectangle, 2.0, 0.0);
    if (!plain.contains(QStringLiteral("no zoom")) ||
        !plain.contains(QStringLiteral("ellipse")) ||
        !plain.contains(QStringLiteral("border 4")) ||
        !magnified.contains(QStringLiteral("2.0×")) ||
        !magnified.contains(QStringLiteral("rectangle")) ||
        !magnified.contains(QStringLiteral("no border"))) {
      qWarning().noquote()
          << QStringLiteral("Spotlight status did not name the no-zoom state");
      return 113;
    }
  }
  {
    // Arming a tool says what it is set to; the spotlight names its shape,
    // zoom and border, which is the whole point of showing it.
    CaptureData capture;
    capture.monitor.name = QStringLiteral("TEST");
    capture.monitor.geometry = {0, 0, 800, 600};
    capture.monitor.pixelSize = {800, 600};
    capture.monitor.scale = 1.0;
    capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
    capture.source.fill(QColor(QStringLiteral("#182030")));
    capture.previewSize = capture.source.size();
    CaptureEditor editor(capture, CaptureEditor::CaptureMode::Fullscreen);
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
    QTest::keyClick(&editor, Qt::Key_S);
    application.processEvents();
    const QString armed = editor.statusForTest();
    if (!armed.contains(QStringLiteral("Spotlight")) ||
        !armed.contains(QStringLiteral("ellipse")) ||
        !armed.contains(QStringLiteral("2.0×")) ||
        !armed.contains(QStringLiteral("border"))) {
      qWarning().noquote()
          << QStringLiteral("Arming the spotlight did not report it: ") + armed;
      return 115;
    }
    // Adjusting one setting still reports all three: the shape and the ring
    // stay on screen while the wheel moves the zoom, and the zoom while
    // Alt+wheel moves the ring.
    {
      const auto spotlightWheel = [&](Qt::KeyboardModifiers modifiers) {
        QWheelEvent event(QPointF(400, 300), QPointF(400, 300), {}, {0, 120},
                          Qt::NoButton, modifiers, Qt::NoScrollPhase, false);
        QApplication::sendEvent(&editor, &event);
        application.processEvents();
      };
      spotlightWheel(Qt::NoModifier);
      if (editor.statusForTest() !=
          spotlightStatusForTest(SpotlightShape::Ellipse, 2.25, 4.0)) {
        qWarning().noquote()
            << QStringLiteral("Wheel reported only the zoom: ") +
                   editor.statusForTest();
        return 115;
      }
      spotlightWheel(Qt::AltModifier);
      if (editor.statusForTest() !=
          spotlightStatusForTest(SpotlightShape::Ellipse, 2.25, 6.0)) {
        qWarning().noquote()
            << QStringLiteral("Alt+wheel reported only the ring: ") +
                   editor.statusForTest();
        return 115;
      }
    }
    // S again cycles the shape and says so.
    QTest::keyClick(&editor, Qt::Key_S);
    application.processEvents();
    if (!editor.statusForTest().contains(QStringLiteral("rectangle"))) {
      qWarning().noquote() << QStringLiteral("Cycling the shape was silent: ") +
                                  editor.statusForTest();
      return 115;
    }
    QTest::keyClick(&editor, Qt::Key_A);
    application.processEvents();
    if (!editor.statusForTest().contains(QStringLiteral("Arrow"))) {
      qWarning().noquote() << QStringLiteral("Arming the arrow was silent: ") +
                                  editor.statusForTest();
      return 115;
    }
    editor.close();
  }
  if (!runStitchChecks()) {
    qWarning().noquote() << QStringLiteral("Stitcher checks failed");
    return 104;
  }
  if (!runSpotlightWheelSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 94;
  }
  if (!runCutToolSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 95;
  }
  if (!runLineHandleLegendSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 89;
  }
  if (!runOpLogSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 98;
  }
  if (!runRecentPersistenceSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 1;
  }
  if (!runRecentsShelfSmoke(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 120;
  }
  if (!runNotificationArgvCheck(snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 83;
  }
  if (!runOpLogCapKeepsLeadingCrop(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 84;
  }
  if (!runCropDragKeepsContentStill(application, snapshotError) ||
      !runCropKeepsAnnotationsAnchored(application, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 125;
  }
  if (!runBackdropPreviewMatchesExport(application, outputRoot, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 214;
  }
  if (!runCutMappingSmoke(application, outputRoot, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 96;
  }
  const QString snapshotPath = temporarySnapshotPath();
  QFile::remove(snapshotPath);
  const QString savedRoot = QDir(outputDirectory).absoluteFilePath(QStringLiteral("saved"));
  QDir(savedRoot).removeRecursively();
  qputenv("OMASNAP_SCREENSHOT_DIR", savedRoot.toUtf8());

  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.workspaceId = 42;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  {
    QPainter painter(&capture.source);
    QLinearGradient gradient(0, 0, 800, 600);
    gradient.setColorAt(0, QColor(QStringLiteral("#172033")));
    gradient.setColorAt(1, QColor(QStringLiteral("#5278b5")));
    painter.fillRect(capture.source.rect(), gradient);
    painter.setPen(Qt::white);
    painter.setFont(QFont(QStringLiteral("Noto Sans"), 34, QFont::Bold));
    painter.drawText(capture.source.rect(), Qt::AlignCenter,
                     QStringLiteral("Native Qt capture editor"));
  }
  capture.previewSize = capture.source.size();
  capture.windows = {
      {{80, 80, 300, 220}, QStringLiteral("1"), QStringLiteral("first"), {}},
      {{420, 120, 300, 320}, QStringLiteral("2"), QStringLiteral("second"), {}}};

  if (!runCrashSnapshotChecks(capture, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 99;
  }

  {
    CaptureEditor constraintEditor(capture);
    constraintEditor.resize(800, 600);
    constraintEditor.show();
    application.processEvents();
    QTest::mousePress(&constraintEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(100, 100));
    QTest::mouseMove(&constraintEditor, QPoint(650, 470), 20);
    QTest::mouseRelease(&constraintEditor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(650, 470));
    application.processEvents();

    const auto expectedRectangle = [&](const QPointF &end) {
      Annotation rectangle;
      rectangle.kind = Annotation::Kind::Rectangle;
      rectangle.start = {175, 100};
      rectangle.end = end;
      rectangle.color = QColor(QStringLiteral("#ff375f"));
      rectangle.size = 4;
      return renderCapture(capture, QRectF(100, 100, 550, 370), {rectangle},
                           BackgroundStyle::None);
    };
    // Arm once: pressing R again would toggle the fill instead.
    QTest::keyClick(&constraintEditor, Qt::Key_R);
    const QPointF constraintOrigin =
        constraintEditor.editImageRectForTest().topLeft();
    const qreal constraintScale = constraintEditor.editScaleForTest();
    const QPoint dragPress =
        (constraintOrigin + QPointF(175, 100) * constraintScale).toPoint();
    const QPoint dragTo =
        (constraintOrigin + QPointF(295, 160) * constraintScale).toPoint();
    const auto dragRectangle = [&](bool releaseShiftBeforeMouse) {
      QTest::mousePress(&constraintEditor, Qt::LeftButton, Qt::NoModifier,
                        dragPress);
      QTest::mouseMove(&constraintEditor, dragTo, 20);
      QTest::keyPress(&constraintEditor, Qt::Key_Shift);
      application.processEvents();
      if (releaseShiftBeforeMouse)
        QTest::keyRelease(&constraintEditor, Qt::Key_Shift);
      QTest::mouseRelease(&constraintEditor, Qt::LeftButton, Qt::NoModifier,
                          dragTo);
      if (!releaseShiftBeforeMouse)
        QTest::keyRelease(&constraintEditor, Qt::Key_Shift);
      application.processEvents();
    };

    dragRectangle(true);
    const QImage freeExpected = expectedRectangle(QPointF(295, 160));
    if (flushedSnapshot(constraintEditor, snapshotPath).convertToFormat(freeExpected.format()) !=
        freeExpected)
      return 91;
    QTest::keyClick(&constraintEditor, Qt::Key_Z, Qt::ControlModifier);
    application.processEvents();

    dragRectangle(false);
    const QImage constrainedExpected = expectedRectangle(QPointF(295, 220));
    if (flushedSnapshot(constraintEditor, snapshotPath).convertToFormat(constrainedExpected.format()) !=
        constrainedExpected)
      return 92;
    constraintEditor.close();
  }

  {
    CaptureEditor quickEditor(capture, CaptureEditor::CaptureMode::Region,
                              QuickOutputMode::Save);
    quickEditor.resize(800, 600);
    quickEditor.show();
    application.processEvents();
    QTest::mousePress(&quickEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(100, 100));
    QTest::mouseMove(&quickEditor, QPoint(650, 470), 20);
    QTest::mouseRelease(&quickEditor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(650, 470));
    if (!quickEditor.exportingForTest() || quickEditor.editingForTest())
      return 74;
    quickEditor.waitForExport();
    const QStringList files =
        QDir(savedRoot).entryList({QStringLiteral("*.png")}, QDir::Files);
    if (quickEditor.isVisible() || files.size() != 1 ||
        QImage(QDir(savedRoot).filePath(files.constFirst())).isNull())
      return 75;
  }
  QDir(savedRoot).removeRecursively();
  QImage hoverUi;
  QImage keyboardWindowUi;

  {
    CaptureData cropCapture;
    cropCapture.monitor.geometry = {0, 0, 800, 600};
    cropCapture.monitor.pixelSize = {64, 64};
    cropCapture.source = QImage(64, 64, QImage::Format_ARGB32_Premultiplied);
    cropCapture.source.fill(QColor(QStringLiteral("#112233")));
    cropCapture.previewSize = cropCapture.source.size();
    CaptureEditor cropEditor(cropCapture, CaptureEditor::CaptureMode::File);
    cropEditor.resize(800, 600);
    cropEditor.show();
    application.processEvents();
    const QRectF image = cropEditor.editImageRectForTest();
    const QPoint leftHandle(qRound(image.left() - 7.0),
                            qRound(image.center().y()));
    QTest::mousePress(&cropEditor, Qt::LeftButton, Qt::NoModifier, leftHandle);
    QTest::mouseMove(&cropEditor, QPoint(0, leftHandle.y()), 20);
    QTest::mouseRelease(&cropEditor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(0, leftHandle.y()));
    application.processEvents();
    const QImage cropped = flushedSnapshot(cropEditor, snapshotPath);
    if (cropped.isNull() || cropped.width() < 16 || cropped.width() > 64 ||
        cropped.height() != 64)
      return 93;
    cropEditor.close();
    QFile::remove(snapshotPath);
  }

  {
    CaptureEditor windowNavigationEditor(
        capture, CaptureEditor::CaptureMode::Window);
    windowNavigationEditor.resize(800, 600);
    windowNavigationEditor.show();
    application.processEvents();
    QTest::mouseMove(&windowNavigationEditor, QPoint(200, 160), 20);
    application.processEvents();
    hoverUi = windowNavigationEditor.grab().toImage();
    if (hoverUi.pixelColor(200, 160) !=
        capture.source.pixelColor(200, 160))
      return 7;
    QTest::keyClick(&windowNavigationEditor, Qt::Key_Right, Qt::MetaModifier);
    application.processEvents();
    keyboardWindowUi = windowNavigationEditor.grab().toImage();
    if (keyboardWindowUi.pixelColor(500, 200) !=
            capture.source.pixelColor(500, 200) ||
        keyboardWindowUi.pixelColor(200, 160) ==
            capture.source.pixelColor(200, 160))
      return 8;
    windowNavigationEditor.close();
  }

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::Region);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(650, 470), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(650, 470));
  application.processEvents();
  const QImage initialSnapshot = flushedSnapshot(editor, snapshotPath);
  if (initialSnapshot.isNull())
    return 37;
  if (editor.cursor().shape() != Qt::ArrowCursor ||
      !editor.grab().save(outputRoot + QStringLiteral("-selector-default.png"),
                          "PNG"))
    return 29;
  const QImage editBackdropUi = editor.grab().toImage();
  const QColor backdropCorner = editBackdropUi.pixelColor(5, 5);
  if (backdropCorner.alpha() != 160 || backdropCorner.red() != 0 ||
      backdropCorner.green() != 0 || backdropCorner.blue() != 0)
    return 9;
  QTest::keyClick(&editor, Qt::Key_A);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(230, 250));
  QTest::mouseMove(&editor, QPoint(570, 350), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(570, 350));
  application.processEvents();
  if (editor.cursor().shape() != Qt::CrossCursor)
    return 26;
  const QImage arrowSnapshot = flushedSnapshot(editor, snapshotPath);
  if (arrowSnapshot.isNull() || arrowSnapshot == initialSnapshot)
    return 38;
  QTest::mouseClick(&editor, Qt::RightButton, Qt::NoModifier, QPoint(100, 100));
  application.processEvents();
  if (editor.cursor().shape() != Qt::ArrowCursor)
    return 26;
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(400, 300));
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(400, 300));
  QTest::mouseMove(&editor, QPoint(420, 315), 20);
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(420, 315));
  application.processEvents();
  if (flushedSnapshot(editor, snapshotPath) != initialSnapshot)
    return 56;
  QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
  application.processEvents();
  if (flushedSnapshot(editor, snapshotPath) != arrowSnapshot)
    return 57;
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(140, 140));
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_Delete);
  application.processEvents();
  if (flushedSnapshot(editor, snapshotPath) != arrowSnapshot)
    return 39;
  QTest::keyClick(&editor, Qt::Key_L);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(260, 210));
  QTest::mouseMove(&editor, QPoint(520, 265), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(520, 265));
  application.processEvents();
  if (editor.cursor().shape() != Qt::CrossCursor)
    return 27;
  const QImage lineSnapshot = flushedSnapshot(editor, snapshotPath);
  if (lineSnapshot.isNull() || lineSnapshot == arrowSnapshot)
    return 40;
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (flushedSnapshot(editor, snapshotPath) != arrowSnapshot)
    return 41;
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier | Qt::ShiftModifier);
  application.processEvents();
  if (flushedSnapshot(editor, snapshotPath) != lineSnapshot)
    return 42;

  QTest::keyClick(&editor, Qt::Key_V);
  application.processEvents();
  const QImage lineUnselectedUi = editor.grab().toImage();
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(390, 238));
  application.processEvents();
  const QImage lineSelectedUi = editor.grab().toImage();
  // Handles stay visible even when this click would flip the help card.
  if (lineSelectedUi.pixelColor(260, 210) !=
          QColor(QStringLiteral("#0a84ff")) ||
      lineSelectedUi.pixelColor(520, 265) != QColor(QStringLiteral("#0a84ff")))
    return 43;
  for (int x = 280; x <= 500; ++x) {
    if (lineSelectedUi.pixelColor(x, 206) !=
        lineUnselectedUi.pixelColor(x, 206))
      return 44;
  }

  const QImage beforeSelectorZoom =
      editor.grab().toImage().copy(QRect(100, 150, 600, 350));
  QWheelEvent selectorZoom(QPointF(520, 265), QPointF(520, 265), {}, {0, 120},
                           Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase,
                           false);
  QApplication::sendEvent(&editor, &selectorZoom);
  application.processEvents();
  const QImage afterSelectorZoom =
      editor.grab().toImage().copy(QRect(100, 150, 600, 350));
  if (beforeSelectorZoom == afterSelectorZoom)
    return 30;
  const QImage scaledLineSnapshot = flushedSnapshot(editor, snapshotPath);
  if (scaledLineSnapshot.isNull() || scaledLineSnapshot == lineSnapshot)
    return 45;
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (flushedSnapshot(editor, snapshotPath) != lineSnapshot)
    return 46;
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier | Qt::ShiftModifier);
  application.processEvents();
  if (flushedSnapshot(editor, snapshotPath) != scaledLineSnapshot)
    return 47;
  const QImage beforeFreehandSnapshot = flushedSnapshot(editor, snapshotPath);
  QTest::keyClick(&editor, Qt::Key_F);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(270, 390));
  QTest::mouseMove(&editor, QPoint(330, 360), 10);
  QTest::mouseMove(&editor, QPoint(390, 410), 10);
  QTest::mouseMove(&editor, QPoint(460, 370), 10);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(530, 420));
  application.processEvents();
  if (flushedSnapshot(editor, snapshotPath) == beforeFreehandSnapshot)
    return 28;
  // The pointer is left on the stroke it just drew, where a press would move
  // it; the crosshair belongs to empty canvas.
  QTest::mouseMove(&editor, QPoint(680, 470), 10);
  application.processEvents();
  if (editor.cursor().shape() != Qt::CrossCursor)
    return 28;
  const QImage beforeMarkerSnapshot = flushedSnapshot(editor, snapshotPath);
  QTest::keyClick(&editor, Qt::Key_2);
  QTest::keyClick(&editor, Qt::Key_C);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(470, 300));
  application.processEvents();
  if (editor.armedToolForTest() != CaptureEditor::Tool::Marker ||
      flushedSnapshot(editor, snapshotPath) == beforeMarkerSnapshot)
    return 48;
  const QImage beforeTextSnapshot = flushedSnapshot(editor, snapshotPath);
  QTest::keyClick(&editor, Qt::Key_T);
  // Text size options appear when the text button is hovered.
  QTest::mouseMove(
      &editor,
      editor.toolbarButtonCenterForTest(QStringLiteral("tool-text")), 10);
  application.processEvents();
  const QRectF textSizes = editor.textSizePanelRectForTest();
  QTest::mouseClick(
      &editor, Qt::LeftButton, Qt::NoModifier,
      QPoint(qRound(textSizes.left() + 17), qRound(textSizes.center().y())));
  QWheelEvent textSizeWheel(QPointF(360, 320), QPointF(360, 320), {}, {0, -120},
                            Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase,
                            false);
  QApplication::sendEvent(&editor, &textSizeWheel);
  application.processEvents();
  if (!editor.grab().save(outputRoot + QStringLiteral("-text-sizes.png"),
                          "PNG"))
    return 18;
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(360, 320));
  QTest::keyClicks(QApplication::focusWidget(), QStringLiteral("Inline text"));
  application.processEvents();
  if (!editor.grab().save(outputRoot + QStringLiteral("-text-inline.png"),
                          "PNG"))
    return 19;
  QTest::keyClick(QApplication::focusWidget(), Qt::Key_Return, Qt::ControlModifier);
  application.processEvents();
  if (!editor.grab().save(outputRoot + QStringLiteral("-text-committed.png"),
                          "PNG") ||
      flushedSnapshot(editor, snapshotPath) == beforeTextSnapshot)
    return 20;
  const QImage beforeMoveSnapshot = flushedSnapshot(editor, snapshotPath);
  QTest::keyClick(&editor, Qt::Key_V);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(400, 300));
  QTest::mouseMove(&editor, QPoint(420, 315), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(420, 315));
  application.processEvents();
  const QImage movedSnapshot = flushedSnapshot(editor, snapshotPath);
  if (movedSnapshot.isNull() || movedSnapshot == beforeMoveSnapshot)
    return 49;
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (flushedSnapshot(editor, snapshotPath) != beforeMoveSnapshot)
    return 50;
  QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
  application.processEvents();
  if (flushedSnapshot(editor, snapshotPath) != movedSnapshot)
    return 51;
  const QImage beforeEndpointSnapshot = flushedSnapshot(editor, snapshotPath);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(590, 365));
  QTest::mouseMove(&editor, QPoint(620, 380), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(620, 380));
  application.processEvents();
  const QImage resizedSnapshot = flushedSnapshot(editor, snapshotPath);
  if (resizedSnapshot.isNull() || resizedSnapshot == beforeEndpointSnapshot)
    return 52;
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (flushedSnapshot(editor, snapshotPath) != beforeEndpointSnapshot)
    return 53;
  QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
  application.processEvents();
  if (flushedSnapshot(editor, snapshotPath) != resizedSnapshot)
    return 54;
  if (!editor.grab().save(outputRoot + QStringLiteral("-vector-selected.png"),
                          "PNG"))
    return 21;
  QTest::mouseDClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(380, 330));
  if (QApplication::focusWidget() != nullptr &&
      QApplication::focusWidget() != &editor) {
    QTest::keyClicks(QApplication::focusWidget(),
                     QStringLiteral("Edited Neucha"));
    QTest::keyClick(QApplication::focusWidget(), Qt::Key_Return, Qt::ControlModifier);
  } else {
    return 22;
  }
  const QImage beforeBackdropSnapshot = flushedSnapshot(editor, snapshotPath);
  QTest::keyClick(&editor, Qt::Key_B);
  application.processEvents();
  if (flushedSnapshot(editor, snapshotPath) == beforeBackdropSnapshot)
    return 55;
  // Palette toolbar button in the Style group.
  QTest::mouseMove(
      &editor,
      editor.toolbarButtonCenterForTest(QStringLiteral("palette")), 20);
  application.processEvents();
  if (!editor.grab().save(outputRoot + QStringLiteral("-palette.png"), "PNG"))
    return 14;
  // Custom color control in the open palette strip.
  QTest::mouseClick(
      &editor, Qt::LeftButton, Qt::NoModifier,
      editor.toolbarButtonCenterForTest(QStringLiteral("custom-color")));
  const QRectF customColor = editor.customColorPanelRectForTest();
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                    customColor.center().toPoint());
  // Freehand toolbar button.
  QTest::mouseMove(
      &editor,
      editor.toolbarButtonCenterForTest(QStringLiteral("tool-freehand")), 20);
  application.processEvents();
  if (editor.cursor().shape() != Qt::PointingHandCursor)
    return 12;
  if (!editor.grab().save(outputRoot + QStringLiteral("-ui.png"), "PNG") ||
      !hoverUi.save(outputRoot + QStringLiteral("-window-hover.png"), "PNG") ||
      !keyboardWindowUi.save(
          outputRoot + QStringLiteral("-window-keyboard.png"), "PNG"))
    return 2;

  {
    CaptureEditor redactionEditor(capture);
    redactionEditor.resize(800, 600);
    redactionEditor.show();
    application.processEvents();
    QTest::mousePress(&redactionEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(100, 100));
    QTest::mouseMove(&redactionEditor, QPoint(650, 470), 20);
    QTest::mouseRelease(&redactionEditor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(650, 470));
    const QPointF redactOrigin =
        redactionEditor.editImageRectForTest().topLeft();
    const qreal redactScale = redactionEditor.editScaleForTest();
    const auto redactToScreen = [&](const QPointF &point) {
      return (redactOrigin + point * redactScale).toPoint();
    };
    const QImage beforeRedaction = flushedSnapshot(redactionEditor, snapshotPath);
    const QImage beforeRedactionUi = redactionEditor.grab().toImage();
    QTest::keyClick(&redactionEditor, Qt::Key_D);
    QTest::mousePress(&redactionEditor, Qt::LeftButton, Qt::NoModifier,
                      redactToScreen({175, 80}));
    QTest::mouseMove(&redactionEditor, redactToScreen({295, 80}), 20);
    QTest::mouseRelease(&redactionEditor, Qt::LeftButton, Qt::NoModifier,
                        redactToScreen({295, 80}));
    application.processEvents();
    if (flushedSnapshot(redactionEditor, snapshotPath) != beforeRedaction)
      return 72;
    QTest::mousePress(&redactionEditor, Qt::LeftButton, Qt::NoModifier,
                      redactToScreen({175, 80}));
    QTest::mouseMove(&redactionEditor, redactToScreen({295, 140}), 20);
    QTest::mouseRelease(&redactionEditor, Qt::LeftButton, Qt::NoModifier,
                        redactToScreen({295, 140}));
    application.processEvents();
    const QImage pixelatedRedactionUi = redactionEditor.grab().toImage();
    if (pixelatedRedactionUi == beforeRedactionUi)
      return 83;
    const QImage pixelatedRedaction = flushedSnapshot(redactionEditor, snapshotPath);
    if (pixelatedRedaction.isNull() || pixelatedRedaction == beforeRedaction)
      return 73;

    QTest::keyClick(&redactionEditor, Qt::Key_V);
    QTest::mouseClick(&redactionEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(360, 242));
    QTest::keyClick(&redactionEditor, Qt::Key_D);
    application.processEvents();
    const QImage solidRedaction = flushedSnapshot(redactionEditor, snapshotPath);
    if (solidRedaction.isNull() || solidRedaction == pixelatedRedaction)
      return 74;
    QTest::keyClick(&redactionEditor, Qt::Key_Z, Qt::ControlModifier);
    application.processEvents();
    if (flushedSnapshot(redactionEditor, snapshotPath) != pixelatedRedaction)
      return 75;
    QTest::keyClick(&redactionEditor, Qt::Key_Y, Qt::ControlModifier);
    application.processEvents();
    if (flushedSnapshot(redactionEditor, snapshotPath) != solidRedaction)
      return 76;

    QTest::mousePress(&redactionEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(360, 242));
    QTest::mouseMove(&redactionEditor, QPoint(380, 257), 20);
    QTest::mouseRelease(&redactionEditor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(380, 257));
    application.processEvents();
    const QImage movedRedaction = flushedSnapshot(redactionEditor, snapshotPath);
    if (movedRedaction.isNull() || movedRedaction == solidRedaction)
      return 77;
    QTest::keyClick(&redactionEditor, Qt::Key_Z, Qt::ControlModifier);
    application.processEvents();
    if (flushedSnapshot(redactionEditor, snapshotPath) != solidRedaction)
      return 78;

    QTest::keyClick(&redactionEditor, Qt::Key_D);
    QTest::mousePress(&redactionEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(300, 212));
    QTest::mouseMove(&redactionEditor, QPoint(280, 202), 20);
    QTest::mouseRelease(&redactionEditor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(280, 202));
    application.processEvents();
    if (flushedSnapshot(redactionEditor, snapshotPath) == solidRedaction ||
        !redactionEditor.grab().save(
            outputRoot + QStringLiteral("-secure-redaction.png"), "PNG"))
      return 79;
    QTest::mousePress(&redactionEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(280, 202));
    QTest::mouseMove(&redactionEditor, QPoint(420, 202), 20);
    QTest::mouseRelease(&redactionEditor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(420, 202));
    application.processEvents();
    if (flushedSnapshot(redactionEditor, snapshotPath) == beforeRedaction)
      return 81;
  }

  {
    CaptureEditor overlapEditor(capture);
    overlapEditor.resize(800, 600);
    overlapEditor.show();
    application.processEvents();
    QTest::mousePress(&overlapEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(100, 100));
    QTest::mouseMove(&overlapEditor, QPoint(650, 470), 20);
    QTest::mouseRelease(&overlapEditor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(650, 470));
    QTest::keyClick(&overlapEditor, Qt::Key_L);
    QTest::mousePress(&overlapEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(300, 312));
    QTest::mouseMove(&overlapEditor, QPoint(500, 312), 20);
    QTest::mouseRelease(&overlapEditor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(500, 312));
    QTest::keyClick(&overlapEditor, Qt::Key_D);
    QTest::mousePress(&overlapEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(350, 282));
    QTest::mouseMove(&overlapEditor, QPoint(450, 342), 20);
    QTest::mouseRelease(&overlapEditor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(450, 342));
    QTest::keyClick(&overlapEditor, Qt::Key_V);
    QTest::mouseClick(&overlapEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(400, 312));
    application.processEvents();
    const QImage overlapUi = overlapEditor.grab().toImage();
    if (overlapUi.pixelColor(300, 312) != QColor(QStringLiteral("#0a84ff")) ||
        overlapUi.pixelColor(500, 312) != QColor(QStringLiteral("#0a84ff")) ||
        !overlapUi.save(outputRoot + QStringLiteral("-redaction-overlap.png"),
                        "PNG"))
      return 80;

    QTest::keyClick(&overlapEditor, Qt::Key_R);
    QTest::mousePress(&overlapEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(330, 262));
    QTest::mouseMove(&overlapEditor, QPoint(470, 362), 20);
    QTest::mouseRelease(&overlapEditor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(470, 362));
    QTest::keyClick(&overlapEditor, Qt::Key_V);
    QTest::mouseClick(&overlapEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(400, 297));
    application.processEvents();
    const QImage enclosedRedactionUi = overlapEditor.grab().toImage();
    if (enclosedRedactionUi.pixelColor(350, 282) !=
            QColor(QStringLiteral("#0a84ff")) ||
        enclosedRedactionUi.pixelColor(450, 342) !=
            QColor(QStringLiteral("#0a84ff")))
      return 84;
  }

  CaptureEditor fullscreenEditor(capture,
                                 CaptureEditor::CaptureMode::Fullscreen);
  fullscreenEditor.resize(800, 600);
  fullscreenEditor.show();
  application.processEvents();
  CaptureEditor compactToolbarEditor(capture,
                                     CaptureEditor::CaptureMode::Fullscreen);
  compactToolbarEditor.resize(720, 600);
  compactToolbarEditor.show();
  application.processEvents();
  QTest::mouseMove(&compactToolbarEditor, QPoint(20, 54), 20);
  application.processEvents();
  QTest::mouseMove(&compactToolbarEditor, QPoint(700, 54), 20);
  application.processEvents();
  const QImage compactToolbarUi = compactToolbarEditor.grab().toImage();
  if (compactToolbarUi.pixelColor(20, 54).alpha() < 240 ||
      compactToolbarUi.pixelColor(700, 54).alpha() < 240 ||
      !compactToolbarUi.save(
          outputRoot + QStringLiteral("-compact-toolbar.png"), "PNG"))
    return 83;
  CaptureEditor windowModeEditor(capture, CaptureEditor::CaptureMode::Window);
  windowModeEditor.resize(800, 600);
  windowModeEditor.show();
  application.processEvents();
  if (!windowModeEditor.grab().save(
          outputRoot + QStringLiteral("-window-mode.png"), "PNG"))
    return 36;

  CaptureData windowPickCapture = capture;
  const QImage originalSource = windowPickCapture.source.copy();
  CaptureEditor windowPickEditor(windowPickCapture,
                                 CaptureEditor::CaptureMode::Window);
  windowPickEditor.resize(800, 600);
  windowPickEditor.show();
  application.processEvents();
  QTest::mouseClick(&windowPickEditor, Qt::LeftButton, Qt::NoModifier,
                    QPoint(200, 160));
  application.processEvents();
  const QImage windowCrop = windowPickEditor.renderCurrentOutput();
  const QImage expectedCrop = renderCapture(
      capture, QRectF(80, 80, 300, 220), {}, BackgroundStyle::None);
  if (windowPickEditor.captureData().source != originalSource ||
      windowPickEditor.currentSelection() != QRectF(80, 80, 300, 220) ||
      windowCrop.convertToFormat(QImage::Format_ARGB32) !=
          expectedCrop.convertToFormat(QImage::Format_ARGB32) ||
      !windowPickEditor.grab().save(
          outputRoot + QStringLiteral("-window-pick-crop.png"), "PNG"))
    return 63;
  windowPickEditor.close();

  CaptureData nativePreviewCapture = capture;
  nativePreviewCapture.monitor.scale = 2.0;
  nativePreviewCapture.monitor.pixelSize = {1600, 1200};
  nativePreviewCapture.source = QImage(1600, 1200, QImage::Format_RGB32);
  nativePreviewCapture.source.fill(QColor(QStringLiteral("#123456")));
  nativePreviewCapture.previewSize = QSize(800, 600);
  CaptureEditor nativePreviewEditor(nativePreviewCapture,
                                    CaptureEditor::CaptureMode::Fullscreen);
  nativePreviewEditor.resize(800, 600);
  nativePreviewEditor.show();
  application.processEvents();
  const QImage nativePreviewUi = nativePreviewEditor.grab().toImage();
  if (nativePreviewUi.pixelColor(400, 300) !=
          QColor(QStringLiteral("#123456")) ||
      !nativePreviewUi.save(outputRoot + QStringLiteral("-native-preview.png"),
                            "PNG"))
    return 23;
  if (!fullscreenEditor.grab().save(
          outputRoot + QStringLiteral("-fullscreen-editor.png"), "PNG"))
    return 16;

  // File mode opens an existing image straight into the edit phase: whole
  // image selected, Select tool armed, annotation canvas showing the pixels.
  // (Not asserting the cursor shape here: with several editors from earlier
  // in this sequence never closed, a synthetic move can be delivered to an
  // older top-level window instead of this one, at the same offscreen
  // position, which armedToolForTest() does not depend on.)
  CaptureData fileData;
  fileData.monitor.scale = 1.0;
  fileData.monitor.pixelSize = {300, 200};
  fileData.source = QImage(300, 200, QImage::Format_RGB32);
  fileData.source.fill(QColor(QStringLiteral("#1a2b3c")));
  fileData.previewSize = fileData.source.size();
  CaptureEditor fileEditor(fileData, CaptureEditor::CaptureMode::File);
  fileEditor.resize(800, 600);
  fileEditor.show();
  application.processEvents();
  const QImage fileUi = fileEditor.grab().toImage();
  if (fileEditor.armedToolForTest() != CaptureEditor::Tool::Select ||
      fileUi.pixelColor(400, 305) != QColor(QStringLiteral("#1a2b3c")) ||
      !fileUi.save(outputRoot + QStringLiteral("-file-mode.png"), "PNG"))
    return 70;

  CaptureData windowSurfaceCapture = capture;
  windowSurfaceCapture.monitor.scale = 1.0;
  windowSurfaceCapture.monitor.pixelSize = {320, 180};
  windowSurfaceCapture.source =
      QImage(320, 180, QImage::Format_ARGB32_Premultiplied);
  windowSurfaceCapture.source.fill(QColor(QStringLiteral("#d12f45")));
  windowSurfaceCapture.previewSize = windowSurfaceCapture.source.size();
  CaptureEditor windowSurfaceEditor(windowSurfaceCapture,
                                    CaptureEditor::CaptureMode::Fullscreen);
  windowSurfaceEditor.resize(800, 600);
  windowSurfaceEditor.show();
  application.processEvents();
  const QImage windowSurfaceUi = windowSurfaceEditor.grab().toImage();
  const QColor windowSurfaceCorner = windowSurfaceUi.pixelColor(5, 5);
  if (windowSurfaceCorner.alpha() != 160 || windowSurfaceCorner.red() != 0 ||
      windowSurfaceCorner.green() != 0 || windowSurfaceCorner.blue() != 0 ||
      windowSurfaceUi.pixelColor(400, 300) !=
          QColor(QStringLiteral("#d12f45")) ||
      !windowSurfaceUi.save(
          outputRoot + QStringLiteral("-window-surface-editor.png"), "PNG"))
    return 62;

  CaptureEditor cropEditor(capture);
  cropEditor.resize(800, 600);
  cropEditor.show();
  application.processEvents();
  QTest::mousePress(&cropEditor, Qt::LeftButton, Qt::NoModifier,
                    QPoint(100, 100));
  QTest::mouseMove(&cropEditor, QPoint(650, 470), 20);
  QTest::mouseRelease(&cropEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(650, 470));
  application.processEvents();
  QTest::keyClick(&cropEditor, Qt::Key_L);
  QTest::mousePress(&cropEditor, Qt::LeftButton, Qt::NoModifier,
                    QPoint(260, 222));
  QTest::mouseMove(&cropEditor, QPoint(520, 277), 20);
  QTest::mouseRelease(&cropEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(520, 277));
  QTest::keyClick(&cropEditor, Qt::Key_V);
  QTest::mouseClick(&cropEditor, Qt::LeftButton, Qt::NoModifier,
                    QPoint(390, 238));
  // Layer selection owns the chrome until it is put down. Clicking empty
  // canvas restores the source crop handles before the crop begins.
  QTest::mouseClick(&cropEditor, Qt::LeftButton, Qt::NoModifier,
                    QPoint(600, 400));
  application.processEvents();
  const QImage beforeCrop = cropEditor.grab().toImage();
  const QRectF beforeCropFrame = cropEditor.sourceFrameWidgetRectForTest();
  if (!beforeCrop.save(outputRoot + QStringLiteral("-crop-handles.png"), "PNG"))
    return 31;
  QTest::mouseMove(&cropEditor, QPoint(682, 509), 20);
  QTest::mousePress(&cropEditor, Qt::LeftButton, Qt::NoModifier,
                    QPoint(682, 509));
  QTest::mouseMove(&cropEditor, QPoint(620, 452), 20);
  QTest::mouseRelease(&cropEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(620, 452));
  application.processEvents();
  const QImage afterCrop = cropEditor.grab().toImage();
  if (beforeCrop == afterCrop ||
      cropEditor.sourceFrameWidgetRectForTest() == beforeCropFrame ||
      !afterCrop.save(outputRoot + QStringLiteral("-cropped.png"), "PNG"))
    return 32;
  QTest::keyClick(&cropEditor, Qt::Key_Z, Qt::ControlModifier);
  application.processEvents();
  if (cropEditor.sourceFrameWidgetRectForTest() != beforeCropFrame)
  if (cropEditor.grab().toImage().pixelColor(260, 222) !=
      QColor(QStringLiteral("#0a84ff")))
    return 58;

  CaptureEditor previewClipEditor(capture);
  previewClipEditor.resize(800, 600);
  previewClipEditor.show();
  application.processEvents();
  QTest::mousePress(&previewClipEditor, Qt::LeftButton, Qt::NoModifier,
                    QPoint(100, 100));
  QTest::mouseMove(&previewClipEditor, QPoint(650, 470), 20);
  QTest::mouseRelease(&previewClipEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(650, 470));
  QTest::keyClick(&previewClipEditor, Qt::Key_C);
  QTest::mouseClick(&previewClipEditor, Qt::LeftButton, Qt::NoModifier,
                    QPoint(640, 312));
  QTest::keyClick(&previewClipEditor, Qt::Key_B);
  QTest::mousePress(&previewClipEditor, Qt::LeftButton, Qt::NoModifier,
                    QPoint(682, 317));
  QTest::mouseMove(&previewClipEditor, QPoint(500, 317), 20);
  QTest::mouseRelease(&previewClipEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(500, 317));
  application.processEvents();
  const QImage clippedPreview = previewClipEditor.grab().toImage();
  for (int y = 282; y <= 342; ++y) {
    for (int x = 690; x <= 760; ++x) {
      const QColor pixel = clippedPreview.pixelColor(x, y);
      if (pixel.red() > 240 && pixel.green() < 96 && pixel.blue() < 128)
        return 66;
    }
  }

  QVector<Annotation> annotations;
  annotations.push_back({Annotation::Kind::Arrow,
                         {50, 60},
                         {390, 150},
                         {},
                         QColor(QStringLiteral("#ff375f")),
                         5,
                         0,
                         {}});
  annotations.push_back({Annotation::Kind::Line,
                         {40, 260},
                         {430, 250},
                         {},
                         QColor(QStringLiteral("#bf5af2")),
                         4,
                         0,
                         {}});
  Annotation freehand;
  freehand.kind = Annotation::Kind::Freehand;
  freehand.color = QColor(QStringLiteral("#ffd60a"));
  freehand.size = 4;
  freehand.points = {{40, 170}, {110, 145}, {165, 185}, {225, 150}};
  annotations.push_back(std::move(freehand));
  Annotation highlighter;
  highlighter.kind = Annotation::Kind::Highlighter;
  highlighter.color = QColor(QStringLiteral("#ffd60a"));
  highlighter.size = 5;
  highlighter.points = {{50, 210}, {140, 205}, {220, 215}, {300, 200}};
  annotations.push_back(std::move(highlighter));
  annotations.push_back({Annotation::Kind::Marker,
                         {260, 180},
                         {},
                         {},
                         QColor(QStringLiteral("#ff9f0a")),
                         5,
                         1,
                         {}});
  annotations.push_back({Annotation::Kind::Rectangle,
                         {30, 30},
                         {450, 230},
                         {},
                         QColor(QStringLiteral("#30d158")),
                         4,
                         0,
                         {}});
  annotations.push_back({Annotation::Kind::Text,
                         {80, 210},
                         {},
                         QStringLiteral("Qt C++"),
                         QColor(QStringLiteral("#0a84ff")),
                         4,
                         0,
                         {}});
  const QImage rendered = renderCapture(capture, QRectF(100, 100, 500, 300),
                                        annotations, BackgroundStyle::Aurora);
  if (rendered.isNull() || rendered.size() != QSize(628, 428) ||
      !rendered.save(outputRoot + QStringLiteral("-render.png"), "PNG"))
    return 3;

  CaptureData clippingCapture;
  clippingCapture.monitor.scale = 1.0;
  clippingCapture.source = QImage(100, 100, QImage::Format_RGB32);
  clippingCapture.source.fill(Qt::white);
  clippingCapture.previewSize = clippingCapture.source.size();
  Annotation croppedOut;
  croppedOut.kind = Annotation::Kind::Rectangle;
  croppedOut.start = {120, 20};
  croppedOut.end = {150, 60};
  croppedOut.color = QColor(QStringLiteral("#ff00ff"));
  croppedOut.size = 4;
  const QRectF grownCanvas =
      captureCanvasRect(QSizeF(100, 100), {croppedOut});
  const QImage grownExport =
      renderCapture(clippingCapture, QRectF(0, 0, 100, 100), {croppedOut},
                    BackgroundStyle::Aurora);
  const QPoint grownOrigin(qRound(-grownCanvas.left()),
                           qRound(-grownCanvas.top()));
  bool paintedOutsideSource = false;
  for (int y = 0; y < grownExport.height(); ++y) {
    for (int x = grownOrigin.x() + 100; x < grownExport.width(); ++x) {
      const QColor pixel = grownExport.pixelColor(x, y);
      if (pixel.red() > 240 && pixel.green() < 32 && pixel.blue() > 240)
        paintedOutsideSource = true;
    }
  }
  const QImage slateExport =
      renderCapture(clippingCapture, QRectF(0, 0, 100, 100), {croppedOut},
                    BackgroundStyle::None);
  const QImage unshadowedSlateExport =
      renderCapture(clippingCapture, QRectF(0, 0, 100, 100), {croppedOut},
                    BackgroundStyle::None, false);
  CaptureData highDpiGrowth = clippingCapture;
  highDpiGrowth.monitor.scale = 2.0;
  highDpiGrowth.monitor.pixelSize = {200, 200};
  highDpiGrowth.source = clippingCapture.source.scaled(
      200, 200, Qt::IgnoreAspectRatio, Qt::FastTransformation);
  const QImage highDpiGrowthExport =
      renderCapture(highDpiGrowth, QRectF(0, 0, 100, 100), {croppedOut},
                    BackgroundStyle::None);
  const QColor slate(QStringLiteral("#242424"));
  const auto isSlateShadow = [&](const QColor &pixel) {
    return pixel.alpha() == 255 && pixel.red() < slate.red() &&
           pixel.green() < slate.green() && pixel.blue() < slate.blue();
  };
  QImage shadowProbe(220, 220, QImage::Format_ARGB32_Premultiplied);
  shadowProbe.fill(slate);
  {
    QPainter shadowPainter(&shadowProbe);
    const QRectF sourceCard(60, 50, 100, 100);
    paintCaptureImageShadow(shadowPainter, sourceCard);
    shadowPainter.fillRect(sourceCard, Qt::white);
  }
  const std::array<int, 6> bottomShadowProfile = {
      shadowProbe.pixelColor(110, 150).red(),
      shadowProbe.pixelColor(110, 157).red(),
      shadowProbe.pixelColor(110, 170).red(),
      shadowProbe.pixelColor(110, 190).red(),
      shadowProbe.pixelColor(110, 202).red(),
      shadowProbe.pixelColor(110, 206).red()};
  const bool softAmbientAndKeyShadow =
      bottomShadowProfile.at(0) <= bottomShadowProfile.at(1) &&
      bottomShadowProfile.at(1) < bottomShadowProfile.at(2) &&
      bottomShadowProfile.at(2) < bottomShadowProfile.at(3) &&
      bottomShadowProfile.at(3) < bottomShadowProfile.at(4) &&
      bottomShadowProfile.at(4) < bottomShadowProfile.at(5) &&
      bottomShadowProfile.back() == slate.red() &&
      isSlateShadow(shadowProbe.pixelColor(110, 40)) &&
      shadowProbe.pixelColor(110, 20) == slate;
  const std::array<int, 5> slateShadowProfile = {
      slateExport.pixelColor(grownOrigin + QPoint(100, 90)).red(),
      slateExport.pixelColor(grownOrigin + QPoint(111, 90)).red(),
      slateExport.pixelColor(grownOrigin + QPoint(123, 90)).red(),
      slateExport.pixelColor(grownOrigin + QPoint(138, 90)).red(),
      slateExport.pixelColor(grownOrigin + QPoint(142, 90)).red()};
  const QPoint highDpiGrowthOrigin = grownOrigin * 2;
  const std::array<int, 5> highDpiShadowProfile = {
      highDpiGrowthExport.pixelColor(highDpiGrowthOrigin + QPoint(200, 180))
          .red(),
      highDpiGrowthExport.pixelColor(highDpiGrowthOrigin + QPoint(222, 180))
          .red(),
      highDpiGrowthExport.pixelColor(highDpiGrowthOrigin + QPoint(246, 180))
          .red(),
      highDpiGrowthExport.pixelColor(highDpiGrowthOrigin + QPoint(276, 180))
          .red(),
      highDpiGrowthExport.pixelColor(highDpiGrowthOrigin + QPoint(284, 180))
          .red()};
  bool scaleIndependentShadow = true;
  for (std::size_t i = 0; i < slateShadowProfile.size(); ++i) {
    scaleIndependentShadow =
        scaleIndependentShadow &&
        std::abs(slateShadowProfile.at(i) - highDpiShadowProfile.at(i)) <= 2;
  }
  const bool softlyFadingShadow =
      slateShadowProfile.at(0) < slateShadowProfile.at(1) &&
      slateShadowProfile.at(1) < slateShadowProfile.at(2) &&
      slateShadowProfile.at(2) < slateShadowProfile.at(3) &&
      slateShadowProfile.at(3) < slateShadowProfile.at(4) &&
      slateShadowProfile.back() == slate.red();
  const bool restrainedShadowStrength =
      bottomShadowProfile.front() >= 20 && slateShadowProfile.front() >= 20;
  // The box's stroke ends at 153, inside the 64 px frame but closer to its
  // edge than Framed's 15 px of mat allows, so that side reaches 168.
  if (grownCanvas != QRectF(-64, -64, 232, 228) ||
      grownExport.size() != QSize(232, 228) || !paintedOutsideSource ||
      grownExport.pixelColor(grownOrigin) != QColor(Qt::white) ||
      slateExport.size() != grownExport.size() ||
      slateExport.pixelColor(grownOrigin + QPoint(99, 90)) !=
          QColor(Qt::white) ||
      unshadowedSlateExport.size() != slateExport.size() ||
      unshadowedSlateExport.pixelColor(grownOrigin + QPoint(99, 90)) !=
          QColor(Qt::white) ||
      unshadowedSlateExport.pixelColor(grownOrigin + QPoint(100, 90)) !=
          slate ||
      unshadowedSlateExport.pixelColor(grownOrigin + QPoint(152, 90)) !=
          slate ||
      !softAmbientAndKeyShadow || !softlyFadingShadow ||
      !restrainedShadowStrength ||
      !scaleIndependentShadow ||
      slateExport.pixelColor(grownOrigin + QPoint(152, 90)) != slate ||
      highDpiGrowthExport.size() != QSize(464, 456) ||
      highDpiGrowthExport.pixelColor(highDpiGrowthOrigin + QPoint(199, 180)) !=
          QColor(Qt::white) ||
      !isSlateShadow(highDpiGrowthExport.pixelColor(highDpiGrowthOrigin +
                                                    QPoint(200, 180))) ||
      highDpiGrowthExport.pixelColor(highDpiGrowthOrigin +
                                     QPoint(304, 180)) != slate ||
      slateExport != renderCapture(clippingCapture, QRectF(0, 0, 100, 100),
                                   {croppedOut}, BackgroundStyle::None))
    return 65;

  CaptureData highDpiCapture = capture;
  highDpiCapture.monitor.scale = 2.0;
  highDpiCapture.monitor.pixelSize = {1600, 1200};
  highDpiCapture.source = capture.source.scaled(
      1500, 1125, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
  const QImage highDpiRendered = renderCapture(
      highDpiCapture, QRectF(100, 100, 500, 300), {}, BackgroundStyle::None);
  if (highDpiRendered.size() != QSize(1000, 600))
    return 13;
  const QImage fullHighDpi = renderCapture(
      highDpiCapture, QRectF(0, 0, 800, 600), {}, BackgroundStyle::None);
  if (fullHighDpi.size() != QSize(1600, 1200) ||
      !fullHighDpi.save(outputRoot + QStringLiteral("-fullscreen-hidpi.png"),
                        "PNG"))
    return 15;

  QImage ocrImage(1000, 260, QImage::Format_RGB32);
  ocrImage.fill(Qt::white);
  {
    QPainter painter(&ocrImage);
    painter.setPen(Qt::black);
    painter.setFont(QFont(QStringLiteral("Noto Sans"), 64, QFont::Bold));
    painter.drawText(ocrImage.rect(), Qt::AlignCenter,
                     QStringLiteral("OCR smoke test 42"));
  }
  QString ocrError;
  if (!recognizeText(ocrImage, ocrError)
           .contains(QStringLiteral("OCR smoke test 42")))
    return 5;
  const QByteArray savedOmasnapLangs = qgetenv("OMASNAP_OCR_LANGS");
  const QByteArray savedOmarchyLangs = qgetenv("OMARCHY_OCR_LANGS");
  qputenv("OMASNAP_OCR_LANGS", "");
  qputenv("OMARCHY_OCR_LANGS", "eng");
  const QString fallbackOcr = recognizeText(ocrImage, ocrError);
  if (savedOmasnapLangs.isEmpty())
    qunsetenv("OMASNAP_OCR_LANGS");
  else
    qputenv("OMASNAP_OCR_LANGS", savedOmasnapLangs);
  if (savedOmarchyLangs.isEmpty())
    qunsetenv("OMARCHY_OCR_LANGS");
  else
    qputenv("OMARCHY_OCR_LANGS", savedOmarchyLangs);
  if (!fallbackOcr.contains(QStringLiteral("OCR smoke test 42")))
    return 65;
  // Tesseract's OpenMP pool spins on every core for no gain on a screenshot:
  // a single thread reads the same text faster. Put a wrapper ahead of the
  // real tesseract on PATH that records OMP_THREAD_LIMIT, then runs it.
  {
    const QString realTesseract =
        QStandardPaths::findExecutable(QStringLiteral("tesseract"));
    const QTemporaryDir wrapperDirectory;
    if (realTesseract.isEmpty() || !wrapperDirectory.isValid())
      return 231;
    const QString recorded =
        wrapperDirectory.filePath(QStringLiteral("omp-thread-limit"));
    QFile wrapper(wrapperDirectory.filePath(QStringLiteral("tesseract")));
    if (!wrapper.open(QIODevice::WriteOnly) ||
        wrapper.write(QStringLiteral("#!/bin/sh\n"
                                     "printf '%s' \"${OMP_THREAD_LIMIT-unset}\" > '%1'\n"
                                     "exec '%2' \"$@\"\n")
                          .arg(recorded, realTesseract)
                          .toUtf8()) < 0 ||
        !wrapper.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                QFileDevice::ExeOwner))
      return 231;
    wrapper.close();
    const QByteArray savedPath = qgetenv("PATH");
    qputenv("PATH", QFile::encodeName(wrapperDirectory.path()) + ':' + savedPath);
    const QString wrappedOcr = recognizeText(ocrImage, ocrError);
    qputenv("PATH", savedPath);
    QFile recordedLimit(recorded);
    const QByteArray threadLimit =
        recordedLimit.open(QIODevice::ReadOnly) ? recordedLimit.readAll()
                                                : QByteArrayLiteral("not run");
    if (!wrappedOcr.contains(QStringLiteral("OCR smoke test 42")) ||
        threadLimit != "1") {
      qWarning().noquote()
          << QStringLiteral("OCR ran tesseract with OMP_THREAD_LIMIT=%1, not 1")
                 .arg(QString::fromUtf8(threadLimit));
      return 231;
    }
  }
  QTest::mouseMove(&editor, QPoint(400, 312), 20);
  QTest::keyClick(&editor, Qt::Key_T);
  QTest::keyClick(&editor, Qt::Key_Escape);
  if (!QTest::qWaitFor([&] { return !editor.isVisible(); }, 5000))
    return 24;

  QString savedPath;
  {
    CaptureEditor finishEditor(capture);
    finishEditor.resize(800, 600);
    finishEditor.show();
    application.processEvents();
    QTest::mousePress(&finishEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(100, 100));
    QTest::mouseMove(&finishEditor, QPoint(650, 470), 20);
    QTest::mouseRelease(&finishEditor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(650, 470));
    QTest::keyClick(&finishEditor, Qt::Key_C);
    QTest::mouseClick(&finishEditor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(470, 312));
    application.processEvents();
    const QImage snapshotBeforeSave =
        flushedSnapshot(finishEditor, snapshotPath)
            .convertToFormat(QImage::Format_ARGB32);
    if (snapshotBeforeSave.isNull())
      return 59;
    finishEditor.setProcessLauncherForTest([](const QString &, const QStringList &) { return true; });
    QTest::keyClick(&finishEditor, Qt::Key_S, Qt::ControlModifier);
    finishEditor.waitForExport();
    const QStringList savedFiles =
        QDir(QDir(outputDirectory).absoluteFilePath(QStringLiteral("saved")))
            .entryList({QStringLiteral("*.png")}, QDir::Files);
    if (finishEditor.isVisible() || savedFiles.size() != 1)
      return 60;
    savedPath = QDir(QDir(outputDirectory).absoluteFilePath(QStringLiteral("saved")))
                    .filePath(savedFiles.constFirst());
    if (QImage(savedPath).convertToFormat(QImage::Format_ARGB32) !=
            snapshotBeforeSave ||
        QFile::exists(snapshotPath))
      return 61;
  }
  if (!QFile::exists(savedPath))
    return 70;
  if (qEnvironmentVariableIsSet("OMASNAP_SMOKE_COPY")) {
    QString clipboardError;
    if (!copyPngFileToClipboard(savedPath, clipboardError)) {
      qWarning().noquote() << clipboardError;
      return 64;
    }
  }

  QString pngError;
  if (!runPngSmoke(pngError)) {
    qWarning().noquote() << pngError;
    return EXIT_FAILURE;
  }
  if (!runPngLogicalSizeBoundsSmoke(pngError)) {
    qWarning().noquote() << pngError;
    return 235;
  }

  QString clipboardError;
  if (!runClipboardSmoke(clipboardError)) {
    qWarning().noquote() << clipboardError;
    return 88;
  }
  if (!runClipboardSizeLimitSmoke(clipboardError)) {
    qWarning().noquote() << clipboardError;
    return 234;
  }

  QString transformError;
  if (!runTransformSmoke(transformError)) {
    qWarning().noquote() << transformError;
    return 67;
  }

  QString cutError;
  if (!runCutSmoke(cutError)) {
    qWarning().noquote() << "cut smoke failed:" << cutError;
    return EXIT_FAILURE;
  }

  QString paletteError;
  if (!runPaletteConfigSmoke(paletteError)) {
    qWarning().noquote() << "palette config smoke failed:" << paletteError;
    return EXIT_FAILURE;
  }

  QString instanceError;
  if (!runInstanceLockSmoke(instanceError)) {
    qWarning().noquote() << instanceError;
    return 85;
  }
  if (!runInstanceLockReusedPidSmoke(instanceError)) {
    qWarning().noquote() << instanceError;
    return 233;
  }
  if (!runChromeThemeSmoke(outputRoot, snapshotError)) {
    qWarning().noquote() << snapshotError;
    return 140;
  }
  return 0;
}
