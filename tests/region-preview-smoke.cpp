#include "region-preview-smoke.hpp"

#include "editor.hpp"

#include <QApplication>
#include <QMouseEvent>
#include <QPainter>
#include <QtTest/qtestkeyboard.h>
#include <QtTest/qtestmouse.h>

bool runRegionPreviewSmoke(const QString &outputRoot, QString &error) {
  CaptureData capture;
  capture.previewSize = {900, 640};
  capture.monitor.scale = qApp->devicePixelRatio();
  capture.monitor.pixelSize = capture.previewSize * capture.monitor.scale;
  capture.source = QImage(capture.monitor.pixelSize, QImage::Format_RGB32);
  capture.source.fill(Qt::white);
  // Thin strokes make even a single pixel of resampling visible.
  QPainter painter(&capture.source);
  for (int x = 0; x < capture.source.width(); x += 3)
    painter.drawLine(x, 0, x, capture.source.height());
  for (int y = 0; y < capture.source.height(); y += 5)
    painter.drawLine(0, y, capture.source.width(), y);
  painter.end();

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::Region);
  editor.setSuppressSnapshots(true);
  editor.resize(capture.previewSize);
  editor.show();
  QApplication::processEvents();
  const auto send = [&editor](QEvent::Type type, QPointF point) {
    QMouseEvent event(type, point, editor.mapToGlobal(point),
                      type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton,
                      type == QEvent::MouseButtonRelease ? Qt::NoButton
                                                         : Qt::LeftButton,
                      Qt::NoModifier);
    QApplication::sendEvent(&editor, &event);
  };
  // At 1.25× the right edge of the aligned logical rectangle can map
  // back to 503.00000000000006, pulling in a column beyond the drag.
  const QPointF start(101.375, 160.375);
  const QPointF end(402.125, 360.125);
  send(QEvent::MouseButtonPress, start);
  send(QEvent::MouseMove, end);
  const QString readout = editor.measurementText();
  send(QEvent::MouseButtonRelease, end);
  const QImage ui = editor.grab().toImage();
  const QImage output = editor.renderCurrentOutput();
  const qreal scale = capture.monitor.scale;
  // The drag starts inside the first pixel and ends inside the last.
  const QRect crop = QRectF(start * scale, end * scale).toAlignedRect();
  const QRect interior = output.rect().adjusted(12, 12, -12, -12);
  const QPoint origin =
      (editor.sourceFrameWidgetRectForTest().topLeft() * scale).toPoint();
  if (!ui.save(outputRoot + QStringLiteral("-region-preview.png")) ||
      output.convertToFormat(QImage::Format_RGB32) !=
          capture.source.copy(crop) ||
      ui.copy(interior.translated(origin))
              .convertToFormat(QImage::Format_RGB32) !=
          output.copy(interior).convertToFormat(QImage::Format_RGB32)) {
    error =
        QStringLiteral("Fractional drag resampled native pixels in the editor");
    return false;
  }
  if (readout !=
      QStringLiteral("%1 × %2").arg(crop.width()).arg(crop.height())) {
    error = QStringLiteral("Drag badge differs from exported pixel count");
    return false;
  }
  CaptureEditor recalled(capture, CaptureEditor::CaptureMode::Region);
  recalled.setSuppressSnapshots(true);
  recalled.resize(capture.previewSize);
  recalled.show();
  QApplication::processEvents();
  QTest::keyClick(&recalled, Qt::Key_R);
  if (!recalled.editingForTest() || recalled.renderCurrentOutput() != output) {
    error = QStringLiteral("Last region lost fractional drag edges");
    return false;
  }
  // A mask ending on an exact pixel boundary must leave the same adjacent
  // strip visible in the editor and export.
  Annotation mask;
  mask.id = 1;
  mask.kind = Annotation::Kind::Redaction;
  mask.redactionStyle = RedactionStyle::Solid;
  mask.start = {40, 40};
  mask.end = {80, 80};
  Operation annotate;
  annotate.type = Operation::Type::Annotate;
  annotate.annotations = {mask};
  OperationLog log;
  log.ops = editor.operationLog();
  log.ops.append(annotate);
  log.index = log.ops.size();
  log.previewSize = capture.previewSize;
  CaptureEditor masked(capture, CaptureEditor::CaptureMode::File,
                       QuickOutputMode::None, log);
  masked.setSuppressSnapshots(true);
  masked.resize(capture.previewSize);
  masked.show();
  QApplication::processEvents();
  const QImage covered = masked.renderCurrentOutput();
  const QImage preview = masked.grab().toImage();
  if (covered == output ||
      preview.copy(interior.translated(origin))
              .convertToFormat(QImage::Format_RGB32) !=
          covered.copy(interior).convertToFormat(QImage::Format_RGB32)) {
    error = QStringLiteral("Redaction edges differ from exported pixels");
    return false;
  }
  // Rounding 3840 / 2.25 to 1707 logical pixels makes the monitor's
  // nominal scale differ from the actual horizontal pixel density.
  CaptureData rounded;
  rounded.previewSize = {1707, 120};
  rounded.monitor.scale = 2.25;
  rounded.source = QImage(3840, 270, QImage::Format_RGB32);
  rounded.source.fill(Qt::white);
  QPainter stripes(&rounded.source);
  for (int x = 0; x < rounded.source.width(); x += 2)
    stripes.drawLine(x, 0, x, rounded.source.height());
  stripes.end();
  const QRectF region = alignedCaptureRegion(
      rounded, QRectF(QPointF(50.125, 0), QPointF(1550.375, 120)));
  const QImage plain = renderCapture(rounded, region, {}, BackgroundStyle::None);
  const QImage edited =
      renderCapture(rounded, region, {mask}, BackgroundStyle::None);
  if (plain.size() != QSize(3376, 270) || edited == plain ||
      edited != applyRedactionsScaled(plain, {mask}, region, rounded)) {
    error = QStringLiteral("Annotation resampled a native crop from %1 to %2 columns")
                .arg(plain.width()).arg(edited.width());
    return false;
  }
  // Exercise the actual display cache at the current Qt scale. At 2.25×
  // this yields the same 3840-wide buffer as above, with a mask whose
  // right edge rounds to column 301 at nominal scale but 300 at source scale.
  rounded.monitor.scale = scale;
  rounded.monitor.pixelSize = rounded.previewSize * scale - QSize(1, 0);
  rounded.source = QImage(rounded.monitor.pixelSize, QImage::Format_RGB32);
  rounded.source.fill(Qt::white);
  Operation cropOp;
  cropOp.type = Operation::Type::Crop;
  cropOp.crop = alignedCaptureRegion(
      rounded, QRectF(QPointF(50.125, 0), QPointF(1550.375, 120)));
  mask.end.setX(133.34);
  annotate.annotations = {mask};
  log.ops = {cropOp, annotate};
  log.index = log.ops.size();
  log.previewSize = rounded.previewSize;
  CaptureEditor edge(rounded, CaptureEditor::CaptureMode::File,
                     QuickOutputMode::None, log);
  edge.setSuppressSnapshots(true);
  edge.resize(1707, 480);
  edge.show();
  QApplication::processEvents();
  const QImage exported = edge.renderCurrentOutput();
  const QPoint offset =
      (edge.sourceFrameWidgetRectForTest().topLeft() * scale).toPoint();
  const QRect strip = exported.rect().adjusted(12, 12, -12, -12);
  if (edge.grab().toImage().copy(strip.translated(offset))
          .convertToFormat(QImage::Format_RGB32) !=
      exported.copy(strip).convertToFormat(QImage::Format_RGB32)) {
    error = QStringLiteral("Rounded monitor preview misrepresented a redaction");
    return false;
  }
  // At 1.5× the compositor starts the window at column 17, even though
  // 2560 / 1707 would put its left edge just below 16.5.
  CaptureData window;
  window.previewSize = {1707, 480};
  window.monitor.scale = 1.5;
  window.monitor.pixelSize = {2560, 720};
  window.source = QImage(window.monitor.pixelSize, QImage::Format_RGB32);
  window.source.fill(Qt::blue);
  window.windows = {{QRect(11, 37, 801, 201), {}, {}, {}}};
  const QRect pixels(17, 56, 1201, 301);
  QPainter border(&window.source);
  border.fillRect(pixels, Qt::white);
  border.end();
  CaptureEditor picker(window, CaptureEditor::CaptureMode::Window);
  picker.setSuppressSnapshots(true);
  picker.resize(window.previewSize);
  picker.show();
  QApplication::processEvents();
  QEnterEvent enter({200, 150}, {200, 150}, picker.mapToGlobal(QPoint(200, 150)));
  QApplication::sendEvent(&picker, &enter);
  const QString badge = picker.measurementText();
  QTest::mouseClick(&picker, Qt::LeftButton, Qt::NoModifier, {200, 150});
  const QImage expected = window.source.copy(pixels);
  if (badge != QStringLiteral("1201 × 301") ||
      picker.renderCurrentOutput().convertToFormat(QImage::Format_RGB32) != expected) {
    error = QStringLiteral("Window crop includes the border or misreports its size: %1")
                .arg(badge);
    return false;
  }
  window.preserveSourceResolution = true;
  window.monitor.scale = 1;
  log.ops = picker.operationLog();
  log.index = log.ops.size();
  log.previewSize = window.previewSize;
  CaptureEditor reopened(window, CaptureEditor::CaptureMode::File,
                         QuickOutputMode::None, log);
  if (reopened.renderCurrentOutput().convertToFormat(QImage::Format_RGB32) != expected) {
    error = QStringLiteral("Reopening moved the window crop");
    return false;
  }

  const QRectF frame = editor.sourceFrameWidgetRectForTest();
  const QPointF handle(frame.right() + 7, frame.center().y());
  const QPointF inside(frame.right() - 20.25, frame.center().y());
  send(QEvent::MouseButtonPress, handle);
  send(QEvent::MouseMove, inside);
  send(QEvent::MouseButtonRelease, inside);
  const QImage recropped = editor.renderCurrentOutput();
  if (recropped.width() >= output.width() ||
      qAbs(editor.currentSelection().width() * scale - recropped.width()) > 1e-6) {
    error = QStringLiteral("Dragging a crop handle lost native alignment");
    return false;
  }
  // A reopened crop can have fractional edges. Moving the bottom handle
  // must leave both side edges and the annotated export width alone.
  cropOp.crop = {10.25, 20, 100, 160};
  annotate.annotations[0].end = {80, 80};
  log.ops = {cropOp, annotate};
  log.index = log.ops.size();
  log.previewSize = capture.previewSize;
  CaptureEditor prior(capture, CaptureEditor::CaptureMode::File,
                      QuickOutputMode::None, log);
  prior.setSuppressSnapshots(true);
  prior.resize(capture.previewSize);
  prior.show();
  QApplication::processEvents();
  const int width = prior.renderCurrentOutput().width();
  const QRectF old = prior.sourceFrameWidgetRectForTest();
  const QPoint bottom(qRound(old.center().x()), qRound(old.bottom()));
  const QPoint target = bottom - QPoint(0, 30);
  QTest::mousePress(&prior, Qt::LeftButton, Qt::NoModifier, bottom + QPoint(0, 7));
  QTest::mouseMove(&prior, target, 20);
  QTest::mouseRelease(&prior, Qt::LeftButton, Qt::NoModifier, target);
  const QRectF result = prior.currentSelection();
  if (result.height() >= cropOp.crop.height() || result.x() != cropOp.crop.x() ||
      result.width() != cropOp.crop.width() ||
      prior.renderCurrentOutput().width() != width) {
    error = QStringLiteral("Bottom handle changed a fractional crop from %1 to %2 columns")
                .arg(width).arg(prior.renderCurrentOutput().width());
    return false;
  }
  // Fitting the same crop into a shorter viewport must keep its outer
  // edges visible. Otherwise the editor hides the corresponding handles.
  editor.resize(900, 300);
  QApplication::processEvents();
  if (!editor.editViewportRectForTest().contains(
          editor.sourceFrameWidgetRectForTest())) {
    error = QStringLiteral("Fitted crop extends outside the viewport");
    return false;
  }
  return true;
}
