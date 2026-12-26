#include "fullscreen-overlay-smoke.hpp"

#include "capture.hpp"
#include "editor.hpp"

#include <QApplication>
#include <QImage>
#include <QTest>

bool runFullscreenOverlaySmoke(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {1200, 0, 800, 600};
  capture.monitor.pixelSize = {1600, 1200};
  capture.monitor.scale = 2;
  capture.previewSize = capture.monitor.geometry.size();
  capture.source = QImage(capture.monitor.pixelSize, QImage::Format_RGB32);
  capture.source.fill(Qt::yellow);
  CaptureEditor editor(capture, CaptureEditor::CaptureMode::Fullscreen);
  editor.setSuppressSnapshots(true);
  editor.resize(capture.previewSize);
  const QRectF full(editor.rect());
  if (editor.editImageRectForTest() == full) {
    error = QStringLiteral("In-place editing was not opt-in");
    return false;
  }
  editor.setFullscreenOverlay();
  editor.show();
  application.processEvents();
  if (editor.editImageRectForTest() != full ||
      editor.editViewportRectForTest() != full ||
      editor.scrollPillRectForTest().isEmpty() ||
      editor.scrollPillRectForTest().bottom() >= full.bottom() - 42) {
    error = QStringLiteral("Fullscreen canvas or floating controls misplaced");
    return false;
  }

  // A press on chrome belongs to it, even with the crop tool armed.
  const QPoint button =
      editor.toolbarButtonCenterForTest(QStringLiteral("tool-line"));
  QTest::keyClick(&editor, Qt::Key_K);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, button);
  if (editor.armedToolForTest() != CaptureEditor::Tool::Line ||
      editor.operationIndex() != 0) {
    error = QStringLiteral("Fullscreen crop intercepted a toolbar click");
    return false;
  }
  const auto drag = [&](QPoint from, QPoint to) {
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, from);
    QTest::mouseMove(&editor, to);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, to);
  };
  drag({0, 5}, {180, 140});
  if (editor.annotationCountForTest() != 1 ||
      editor.currentAnnotationsForTest().first().start != QPointF(0, 5)) {
    error = QStringLiteral("Could not annotate the monitor edge in place");
    return false;
  }
  // A stroke over the edge can grow the framed canvas. Undo that stroke
  // and keep the second one inside the intended crop.
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  QTest::keyClick(&editor, Qt::Key_Plus);
  if (editor.editScaleForTest() <= 1) {
    error = QStringLiteral("Fullscreen editor could not zoom in");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_0);
  QTest::keyClick(&editor, Qt::Key_Minus);
  if (editor.editScaleForTest() >= 1) {
    error = QStringLiteral("Could not reveal the area under the toolbar");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_0);
  if (editor.sourceFrameWidgetRectForTest() != full) {
    error = QStringLiteral("Reset lost the monitor alignment");
    return false;
  }

  // Release over a toolbar button still completes the drag. Crop coordinates
  // are logical even though the resulting export has twice the resolution.
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, button);
  drag({350, 250}, {500, 350});
  const QImage before = editor.renderCurrentOutput();
  const QPoint from(760, 599);
  QTest::keyClick(&editor, Qt::Key_K);
  drag(from, button);
  const QRectF crop = QRectF(QPointF(button), QPointF(from)).normalized();
  const QRect pixels(button * 2, crop.size().toSize() * 2);
  if (editor.annotationCountForTest() != 1 ||
      editor.currentSelection() != crop ||
      editor.renderCurrentOutput() != before.copy(pixels) ||
      editor.editViewportRectForTest() == full) {
    error = QStringLiteral("Toolbar swallowed a crop or shifted the exported region");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  if (editor.sourceFrameWidgetRectForTest() != full ||
      editor.renderCurrentOutput() != before) {
    error = QStringLiteral("Undo did not restore the annotated full monitor");
    return false;
  }
  return true;
}
