#include "region-preview-smoke.hpp"

#include "editor.hpp"

#include <QApplication>
#include <QMouseEvent>
#include <QPainter>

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
  painter.end();

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::Region);
  editor.setSuppressSnapshots(true);
  editor.resize(capture.previewSize);
  editor.show();
  QApplication::processEvents();
  const auto send = [&editor](QEvent::Type type, QPointF point) {
    QMouseEvent event(type, point, editor.mapToGlobal(point), Qt::LeftButton,
                      type == QEvent::MouseButtonPress ? Qt::LeftButton
                                                       : Qt::NoButton,
                      Qt::NoModifier);
    QApplication::sendEvent(&editor, &event);
  };
  send(QEvent::MouseButtonPress, {100.375, 160.375});
  send(QEvent::MouseButtonRelease, {500.125, 360.125});
  const QImage ui = editor.grab().toImage();
  const QImage output = editor.renderCurrentOutput();
  const qreal scale = capture.monitor.scale;
  // The drag starts inside the first pixel and ends inside the last.
  const QRect crop(QPoint(100, 160) * scale, QPoint(500, 360) * scale);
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
