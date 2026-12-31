/** @fileoverview Drives the cut tool over banded BMP fixtures.
 *
 *  The source is ten named color bands. A cut is specified in annotation
 *  space (the pixels you see), converted to a widget drag through the
 *  editor's live geometry, then checked against an expected BMP of the
 *  remaining bands. Failures name the first wrong row by band index.
 */
#include "cut-mapping-smoke.hpp"

#include "capture.hpp"
#include "editor.hpp"
#include "image-fixture.hpp"

#include <QApplication>
#include <QDir>
#include <QFileInfo>
#include <QPainter>
#include <QTest>

namespace {

CaptureData fixtureCapture(const QImage &source) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = source.convertToFormat(QImage::Format_ARGB32_Premultiplied);
  capture.previewSize = source.size();
  return capture;
}

QPoint screenOf(const CaptureEditor &editor, qreal ax, qreal ay) {
  return editor.toScreenPointForTest(QPointF(ax, ay)).toPoint();
}

bool dragCut(QApplication &application, CaptureEditor &editor, QPoint from,
             QPoint to, QString &error) {
  QTest::keyClick(&editor, Qt::Key_X);
  application.processEvents();
  if (editor.armedToolForTest() != CaptureEditor::Tool::Cut) {
    error = QStringLiteral("X did not arm the cut tool");
    return false;
  }
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, from);
  QTest::mouseMove(&editor, to, 10);
  application.processEvents();
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, to);
  application.processEvents();
  return true;
}

bool checkCut(const CaptureEditor &editor, const QImage &expected,
              const QString &label, QString &error) {
  const QImage actual = editor.renderCurrentOutput();
  QString mismatch;
  if (sameRaster(actual, expected, mismatch))
    return true;
  error = label + QStringLiteral(": ") + mismatch;
  const auto lastCut = [&]() -> QString {
    for (int i = editor.operationIndex() - 1; i >= 0; --i) {
      const Operation &op = editor.operationLog().at(i);
      if (op.type != Operation::Type::Cut)
        continue;
      return QStringLiteral(" cut src=[%1,%2) logical=[%3,%4) sel=%5,%6 %7x%8")
          .arg(op.cut.sourceStart)
          .arg(op.cut.sourceEnd)
          .arg(op.cut.logicalStart)
          .arg(op.cut.logicalEnd)
          .arg(editor.currentSelection().x())
          .arg(editor.currentSelection().y())
          .arg(editor.currentSelection().width())
          .arg(editor.currentSelection().height());
    }
    return QStringLiteral(" (no cut in log)");
  };
  error += lastCut();
  error += QStringLiteral(" imageRect=%1,%2 %3x%4 scale=%5")
               .arg(editor.editImageRectForTest().x())
               .arg(editor.editImageRectForTest().y())
               .arg(editor.editImageRectForTest().width())
               .arg(editor.editImageRectForTest().height())
               .arg(editor.editScaleForTest());
  return false;
}

// Cutting a cropped, annotated screenshot should keep the same pixels as
// cutting its export, while retaining editable layers and a single undo step.
bool checkAnnotatedCut(QApplication &application, const QString &outputRoot,
                       QString &error) {
  CaptureData capture = fixtureCapture(columnBandImage(384, 48, 10));
  capture.previewSize = capture.source.size() / 2;
  capture.monitor.scale = 2.0;
  capture.monitor.pixelSize = capture.source.size();
  OperationLog log;
  Operation crop;
  crop.type = Operation::Type::Crop;
  crop.crop = QRectF(48, 32, 160, 144);
  log.ops.push_back(crop);
  const auto add = [&](Annotation layer) {
    layer.id = log.nextId++;
    Operation op;
    op.type = Operation::Type::Annotate;
    op.annotations = {layer};
    log.ops.push_back(op);
  };
  Annotation mask;
  mask.kind = Annotation::Kind::Redaction;
  mask.redactionStyle = RedactionStyle::Solid;
  mask.start = {60, 12};
  mask.end = {88, 32};
  add(mask); // entirely inside
  mask.start = {112, 40};
  mask.end = {28, 20};
  add(mask); // spans the seam, drawn right to left
  mask.start = {42, 54};
  mask.end = {64, 84};
  add(mask); // only the left edge survives
  mask.start = {108, 48};
  mask.end = {140, 88};
  mask.redactionStyle = RedactionStyle::Pixelate;
  mask.redactionSeed = 42;
  add(mask); // follows the pixels on the right
  Annotation marker;
  marker.kind = Annotation::Kind::Marker;
  marker.start = {72, 74};
  marker.number = 1;
  marker.color = Qt::red;
  add(marker);
  Annotation line;
  line.kind = Annotation::Kind::Line;
  line.start = {20, 106};
  line.end = {136, 106};
  line.color = Qt::white;
  add(line); // crosses the vertical cut and moves up with the row cut
  log.index = log.ops.size();
  log.previewSize = capture.previewSize;

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::File,
                       QuickOutputMode::None, log);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  const QImage before = editor.renderCurrentOutput();
  const auto original = editor.currentAnnotationsForTest();
  if (!dragCut(application, editor, screenOf(editor, 48, 120),
               screenOf(editor, 96, 120), error))
    return false;
  const QImage narrower = removeBand(before, Qt::Vertical, 96, 192);
  if (!saveBmp(before, outputRoot + QStringLiteral("-cut-layers-before.bmp"), error) ||
      !saveBmp(editor.renderCurrentOutput(),
               outputRoot + QStringLiteral("-cut-layers-after.bmp"), error))
    return false;
  if (!checkCut(editor, narrower, QStringLiteral("annotated column cut"), error))
    return false;
  const auto &layers = editor.currentAnnotationsForTest();
  if (layers.size() != 4 || layers[0].id != 2 || layers[1].id != 3 ||
      layers[2].id != 4 || layers[2].redactionSeed != 42 ||
      layers[3].end != QPointF(88, 106)) {
    error = QStringLiteral("Cut left a layer at the seam or replaced a survivor");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  if (layers != original || editor.renderCurrentOutput() != before) {
    error = QStringLiteral("Undo did not restore the annotated crop");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
  if (!checkCut(editor, narrower, QStringLiteral("redo annotated cut"), error))
    return false;

  // Remove rows 48..96 of the crop, which are rows 80..128 of the source.
  editor.applyCutForTest({Qt::Horizontal, 160, 256, 80, 128});
  const QImage shorter = removeBand(narrower, Qt::Horizontal, 96, 192);
  if (!checkCut(editor, shorter, QStringLiteral("annotated row cut"), error))
    return false;
  if (layers.size() != 2 || layers.first().id != 2 ||
      layers.last().start != QPointF(20, 58)) {
    error = QStringLiteral("Row cut did not retain just the spanning mask and line");
    return false;
  }
  if (!editor.waitForSnapshot() ||
      !loadOperationLog(editor.workingLogPath(), log, error))
    return false;
  CaptureEditor restored(capture, CaptureEditor::CaptureMode::File,
                         QuickOutputMode::None, log);
  return checkCut(restored, shorter, QStringLiteral("reopened annotated cut"),
                  error);
}

bool checkPixelatedCut(QApplication &application, QString &error) {
  // All the contrast under the mask is in the rows we remove. Resampling
  // the shorter image would turn the existing mosaic into a solid block.
  QImage source(480, 384, QImage::Format_RGB32);
  source.fill(Qt::darkGray);
  // One-pixel stripes blend into a different palette in the 1x preview.
  for (int y = 132; y < 174; ++y)
    QPainter(&source).fillRect(0, y, source.width(), 1,
                               y % 2 ? QColor(250, 160, 50) : Qt::blue);
  CaptureData capture = fixtureCapture(source);
  capture.previewSize = source.size() / 2;
  capture.monitor.scale = 2.0;
  capture.monitor.pixelSize = source.size();
  Operation crop;
  crop.type = Operation::Type::Crop;
  crop.crop = QRectF(48, 32, 160, 144);
  Annotation mask;
  mask.id = 1;
  mask.kind = Annotation::Kind::Redaction;
  mask.start = {12, 12};
  mask.end = {108, 94};
  mask.redactionStyle = RedactionStyle::Pixelate;
  mask.redactionSeed = 42;
  Operation annotate;
  annotate.annotations = {mask};
  OperationLog log;
  log.ops = {crop, annotate};
  log.index = log.ops.size();
  log.previewSize = capture.previewSize;
  CaptureEditor editor(capture, CaptureEditor::CaptureMode::File,
                       QuickOutputMode::None, log);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  const auto preview = [&] {
    const QRectF selection = editor.currentSelection();
    const QSize size = selection.size().toSize();
    return applyRedactionsScaled(
        renderSelectionBase(editor.captureData(), selection, size),
        editor.currentAnnotationsForTest(), selection, size);
  };
  const QImage displayBefore = preview();
  const QImage before = editor.renderCurrentOutput();
  // A cut spans the source even if the current crop hides the mask.
  // Expanding again must reveal the surviving tiles at their original size.
  for (const bool rows : {false, true}) {
    Operation hide = crop;
    hide.crop = rows ? QRectF(168, 32, 40, 144) : QRectF(48, 136, 160, 40);
    Operation cut;
    cut.type = Operation::Type::Cut;
    cut.cut = rows ? CutOp{Qt::Horizontal, 132, 174, 66, 87}
                   : CutOp{Qt::Vertical, 154, 212, 77, 106};
    Operation expand = crop;
    expand.crop.setSize(rows ? QSizeF(160, 123) : QSizeF(131, 144));
    OperationLog hidden = log;
    hidden.ops << hide << cut << expand;
    hidden.index = hidden.ops.size();
    CaptureEditor restored(capture, CaptureEditor::CaptureMode::File,
                           QuickOutputMode::None, hidden);
    const QImage expected = rows ? removeBand(before, Qt::Horizontal, 68, 110)
                                 : removeBand(before, Qt::Vertical, 58, 116);
    const QString label = rows ? QStringLiteral("row cut through hidden mosaic")
                               : QStringLiteral("column cut through hidden mosaic");
    if (!checkCut(restored, expected, label, error))
      return false;

    // Reveal just the grey top of the mask after inserting a band. That
    // sliver must not become the palette for the rest of the mosaic.
    cut.cut.insert = true;
    Operation reveal = crop;
    reveal.crop.setHeight(24);
    expand.crop.setSize(rows ? QSizeF(160, 165) : QSizeF(189, 144));
    hidden = log;
    hidden.ops << hide << cut << reveal << expand;
    hidden.index = hidden.ops.size();
    CaptureEditor inserted(capture, CaptureEditor::CaptureMode::File,
                           QuickOutputMode::None, hidden);
    const QImage result = inserted.renderCurrentOutput();
    const QImage retained = rows ? removeBand(result, Qt::Horizontal, 68, 110)
                                 : removeBand(result, Qt::Vertical, 58, 116);
    if (!sameRaster(retained, before, error)) {
      error.prepend(rows ? QStringLiteral("hidden row insertion: ")
                         : QStringLiteral("hidden column insertion: "));
      return false;
    }
  }

  // Both right edges round to pixel 312. Only the exact endpoint moves
  // when inserting there. A fractional endpoint leaves the gap transparent.
  for (const qreal right : {107.75, 108.0}) {
    OperationLog edge = log;
    edge.ops[1].annotations[0].end.setX(right);
    CaptureEditor original(capture, CaptureEditor::CaptureMode::File,
                           QuickOutputMode::None, edge);
    const QImage masked = original.renderCurrentOutput();
    Operation insert;
    insert.type = Operation::Type::Cut;
    insert.cut = {Qt::Vertical, 312, 336, 156, 168, true};
    edge.ops << insert;
    edge.index = edge.ops.size();
    CaptureEditor widened(capture, CaptureEditor::CaptureMode::File,
                          QuickOutputMode::None, edge);
    const QImage output = widened.renderCurrentOutput();
    const QRgb gap = right == 108.0 ? masked.pixel(215, 50) : qRgba(0, 0, 0, 0);
    if (output.pixel(224, 50) != gap ||
        !sameRaster(removeBand(output, Qt::Vertical, 216, 240), masked, error)) {
      error.prepend(QStringLiteral("insert at mask edge %1: ").arg(right));
      return false;
    }
  }

  // Crop away the stripes before any cut has prepared the mosaic. Replay
  // must sample the original mask even when only grey rows remain visible.
  const QPoint handle =
      (editor.sourceFrameWidgetRectForTest().topLeft() - QPointF(7, 7)).toPoint();
  const QPoint inward = screenOf(editor, 24, 57);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, handle);
  QTest::mouseMove(&editor, inward);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, inward);
  const QImage cropped = before.copy(48, 114, 272, 174);
  if (!checkCut(editor, cropped, QStringLiteral("pixelated crop"), error))
    return false;
  if (preview() != displayBefore.copy(24, 57, 136, 87)) {
    error = QStringLiteral("Crop changed the scaled mosaic preview");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  if (!checkCut(editor, before, QStringLiteral("undo pixelated crop"), error))
    return false;
  QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
  if (!checkCut(editor, cropped, QStringLiteral("redo pixelated crop"), error) ||
      !editor.waitForSnapshot() ||
      !loadOperationLog(editor.workingLogPath(), log, error))
    return false;
  CaptureEditor reopened(capture, CaptureEditor::CaptureMode::File,
                         QuickOutputMode::None, log);
  if (!checkCut(reopened, cropped, QStringLiteral("reopened pixelated crop"),
                error))
    return false;
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);

  if (!dragCut(application, editor, screenOf(editor, 135, 34),
               screenOf(editor, 135, 55), error))
    return false;
  const QImage shorter = removeBand(before, Qt::Horizontal, 68, 110);
  const auto &layers = editor.currentAnnotationsForTest();
  if (layers.size() != 1 ||
      layers.first().redactionStyle != RedactionStyle::Pixelate ||
      layers.first().end != QPointF(108, 73)) {
    error = QStringLiteral("Row cut changed the pixelate style or mask geometry");
    return false;
  }
  if (!checkCut(editor, shorter, QStringLiteral("pixelated row cut"), error))
    return false;
  if (preview() != removeBand(displayBefore, Qt::Horizontal, 34, 55)) {
    error = QStringLiteral("Row cut changed the scaled mosaic preview");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
  if (!checkCut(editor, before, QStringLiteral("undo pixelated cut"), error))
    return false;
  QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
  if (!checkCut(editor, shorter, QStringLiteral("redo pixelated cut"), error))
    return false;

  // Changing the style and switching back must keep the clipped pattern.
  QTest::keyClick(&editor, Qt::Key_V);
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                    screenOf(editor, 50, 30));
  QTest::keyClick(&editor, Qt::Key_D);
  if (layers.first().redactionStyle != RedactionStyle::Solid) {
    error = QStringLiteral("Clipped mosaic was no longer editable");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_D);
  editor.applyCutForTest({Qt::Vertical, 154, 212, 77, 106});
  const QImage smaller = removeBand(shorter, Qt::Vertical, 58, 116);
  if (!checkCut(editor, smaller, QStringLiteral("pixelated column cut"), error) ||
      !editor.waitForSnapshot() ||
      !loadOperationLog(editor.workingLogPath(), log, error))
    return false;
  CaptureEditor restored(capture, CaptureEditor::CaptureMode::File,
                         QuickOutputMode::None, log);
  if (!checkCut(restored, smaller, QStringLiteral("reopened pixelated cuts"),
                error))
    return false;

  // A later crop hides a tile on the left and top. The remaining tiles keep
  // their original sizes, including through another cut in this crop.
  crop.crop = QRectF(72, 56, 107, 99);
  log.ops.push_back(crop);
  log.index = log.ops.size();
  CaptureEditor recropped(capture, CaptureEditor::CaptureMode::File,
                          QuickOutputMode::None, log);
  const QImage visible = smaller.copy(48, 48, 214, 198);
  if (!checkCut(recropped, visible, QStringLiteral("recropped mosaic"), error))
    return false;
  recropped.applyCutForTest({Qt::Horizontal, 128, 150, 64, 75});
  return checkCut(recropped, removeBand(visible, Qt::Horizontal, 16, 38),
                  QStringLiteral("cut through recropped mosaic"), error);
}

bool checkNativeMosaic(QApplication &application, QString &error) {
  // Straight-alpha imports can carry arbitrary RGB behind zero alpha.
  // Replay must produce the same opaque mask as the premultiplied export.
  CaptureData capture;
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.source = QImage(640, 480, QImage::Format_ARGB32);
  capture.source.fill(qRgba(255, 0, 0, 0));
  capture.previewSize = capture.source.size() / 2;
  capture.monitor.scale = 2.0;
  capture.monitor.pixelSize = capture.source.size();
  Annotation mask;
  mask.kind = Annotation::Kind::Redaction;
  mask.id = 1;
  mask.start = {40, 40};
  mask.end = {232, 160};
  mask.redactionSeed = 11;
  Operation annotate;
  annotate.annotations = {mask};
  OperationLog log;
  log.ops = {annotate};
  log.index = 1;
  CaptureEditor transparent(capture, CaptureEditor::CaptureMode::File,
                            QuickOutputMode::None, log);
  const QImage expected = renderCapture(capture, transparent.currentSelection(),
                                        {mask}, BackgroundStyle::None);
  if (!checkCut(transparent, expected, QStringLiteral("hidden RGB"), error))
    return false;
  transparent.applyCutForTest({Qt::Horizontal, 112, 148, 56, 74});
  if (!checkCut(transparent, removeBand(expected, Qt::Horizontal, 112, 148),
                QStringLiteral("hidden RGB after cut"), error))
    return false;

  // These colors blend at display resolution. Releasing at the same point
  // should keep the tiles seen during the drag.
  {
    QPainter painter(&capture.source);
    painter.fillRect(capture.source.rect(), Qt::green);
    for (int y = 0; y < 240; ++y)
      painter.fillRect(0, y, capture.source.width(), 1,
                       y % 2 ? Qt::blue : Qt::red);
  }
  CaptureEditor editor(capture, CaptureEditor::CaptureMode::File);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::keyClick(&editor, Qt::Key_D);
  const QPoint start = screenOf(editor, 40, 40);
  const QPoint end = screenOf(editor, 232, 100);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, start);
  QTest::mouseMove(&editor, end, 10);
  const QRect inside = QRect(start, end).adjusted(10, 10, -10, -10);
  const QImage draft = editor.grab(inside).toImage();
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, end);
  if (editor.annotationCountForTest() != 1 ||
      editor.grab(inside).toImage() != draft) {
    error = QStringLiteral("Scaled mosaic changed when the drag ended");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_V);
  const QPoint from = screenOf(editor, 100, 70);
  const QPoint to = screenOf(editor, 100, 170);
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, from);
  QTest::mouseMove(&editor, to, 10);
  const QRect moved = inside.translated(to - from);
  const QImage moving = editor.grab(moved).toImage();
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, to);
  if (moving.pixelColor(10, 10) != QColor(Qt::green) ||
      editor.grab(moved).toImage() != moving) {
    error = QStringLiteral("Moving mosaic kept the previous area's colors");
    return false;
  }
  return true;
}

bool checkOverlappingPixelatedCut(QString &error) {
  const CaptureData capture = fixtureCapture(rowBandImage(160, 16, 10));
  Operation trim;
  trim.type = Operation::Type::Cut;
  trim.cut = {Qt::Horizontal, 8, 21, 8, 21};
  Annotation back;
  back.kind = Annotation::Kind::Redaction;
  back.id = 1;
  back.start = {8, 20};
  back.end = {92, 120};
  back.redactionSeed = 17;
  Annotation front = back;
  front.id = 2;
  front.start = {118, 104};
  front.end = {35, 12};
  front.redactionSeed = 56;
  Operation annotate;
  annotate.annotations = {back, front};
  OperationLog log;
  log.ops = {trim, annotate};
  log.index = log.ops.size();
  CaptureEditor editor(capture, CaptureEditor::CaptureMode::File,
                       QuickOutputMode::None, log);
  const QImage before = editor.renderCurrentOutput();
  // Remove the top of both masks, then the middle of both shortened grids.
  editor.applyCutForTest({Qt::Horizontal, 6, 36, 6, 36});
  const QImage shorter = removeBand(before, Qt::Horizontal, 6, 36);
  if (!checkCut(editor, shorter, QStringLiteral("overlapping row cut"), error))
    return false;
  editor.applyCutForTest({Qt::Horizontal, 18, 37, 18, 37});
  return checkCut(editor, removeBand(shorter, Qt::Horizontal, 18, 37),
                  QStringLiteral("repeated overlapping row cut"), error);
}

bool checkSubpixelCut(QString &error) {
  CaptureData capture = fixtureCapture(columnBandImage(160, 32, 10));
  capture.previewSize = capture.source.size() / 2;
  capture.monitor.scale = 2.0;
  capture.preserveSourceResolution = true;
  Annotation mask;
  mask.kind = Annotation::Kind::Redaction;
  mask.id = 1;
  mask.redactionStyle = RedactionStyle::Solid;
  mask.start = {48, 12};
  mask.end = {65, 36};
  Operation annotate;
  annotate.annotations = {mask};
  OperationLog log;
  log.ops = {annotate};
  log.index = 1;
  CaptureEditor editor(capture, CaptureEditor::CaptureMode::File,
                       QuickOutputMode::None, log);
  const QImage before = editor.renderCurrentOutput();
  // A drag from 48.5 to 64.5 rounds outward to the entire logical mask
  // but leaves one protected native column on each side of the seam.
  editor.applyCutForTest({Qt::Vertical, 97, 129, 48, 65});
  if (!checkCut(editor, removeBand(before, Qt::Vertical, 97, 129),
                QStringLiteral("subpixel redaction cut"), error))
    return false;
  // The logical band rounds out to the entire width. One native column
  // remains on each side, so this is still a valid cut.
  CaptureEditor almostFull(capture, CaptureEditor::CaptureMode::File,
                           QuickOutputMode::None, log);
  almostFull.applyCutForTest({Qt::Vertical, 1, 319, 0, 160});
  return checkCut(almostFull, removeBand(before, Qt::Vertical, 1, 319),
                  QStringLiteral("near-full HiDPI cut"), error);
}

} // namespace

bool runCutMappingSmoke(QApplication &application, const QString &outputRoot,
                        QString &error) {
  constexpr int kWidth = 160;
  constexpr int kBand = 16;
  constexpr int kBands = 10;
  const QImage source = rowBandImage(kWidth, kBand, kBands);
  QDir().mkpath(QFileInfo(outputRoot).path());
  if (!checkAnnotatedCut(application, outputRoot, error) ||
      !checkPixelatedCut(application, error) ||
      !checkNativeMosaic(application, error) ||
      !checkOverlappingPixelatedCut(error) ||
      !checkSubpixelCut(error))
    return false;
  if (!saveBmp(source, outputRoot + QStringLiteral("-cut-source.bmp"), error))
    return false;

  // Direct apply: no widget mapping. Green band (rows 48..64) must vanish.
  {
    CaptureEditor editor(fixtureCapture(source),
                         CaptureEditor::CaptureMode::File);
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
    editor.applyCutForTest(CutOp{Qt::Horizontal, 48, 64, 48, 64});
    const QImage expected =
        rowBandsKept(kWidth, kBand, {0, 1, 2, 4, 5, 6, 7, 8, 9});
    if (!saveBmp(editor.renderCurrentOutput(),
                 outputRoot + QStringLiteral("-cut-direct-actual.bmp"),
                 error) ||
        !saveBmp(expected,
                 outputRoot + QStringLiteral("-cut-direct-expected.bmp"),
                 error))
      return false;
    if (!checkCut(editor, expected, QStringLiteral("direct green band"),
                  error))
      return false;
    editor.close();
  }

  // HiDPI: source is 2× preview. Cut is specified in both spaces.
  {
    const QImage logical = rowBandImage(kWidth, kBand, kBands);
    QImage native = logical.scaled(kWidth * 2, logical.height() * 2,
                                   Qt::IgnoreAspectRatio, Qt::FastTransformation);
    CaptureData hidpi = fixtureCapture(native);
    hidpi.previewSize = logical.size();
    hidpi.monitor.scale = 2.0;
    hidpi.monitor.pixelSize = native.size();
    CaptureEditor editor(hidpi, CaptureEditor::CaptureMode::File);
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
    editor.applyCutForTest(CutOp{Qt::Horizontal, 96, 128, 48, 64});
    const QImage expected =
        rowBandsKept(kWidth, kBand, {0, 1, 2, 4, 5, 6, 7, 8, 9})
            .scaled(kWidth * 2, (kBands - 1) * kBand * 2, Qt::IgnoreAspectRatio,
                    Qt::FastTransformation);
    if (!saveBmp(editor.renderCurrentOutput(),
                 outputRoot + QStringLiteral("-cut-hidpi-actual.bmp"), error))
      return false;
    if (!checkCut(editor, expected, QStringLiteral("hidpi green band"), error))
      return false;
    editor.close();
  }

  // Vertical cut: drop the green column from a column-banded fixture.
  {
    const QImage columns = columnBandImage(kWidth, kBand, kBands);
    CaptureEditor editor(fixtureCapture(columns),
                         CaptureEditor::CaptureMode::File);
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
    editor.applyCutForTest(CutOp{Qt::Vertical, 48, 64, 48, 64});
    QImage expected(kBand * (kBands - 1), kWidth, QImage::Format_RGB32);
    const QVector<int> keep{0, 1, 2, 4, 5, 6, 7, 8, 9};
    for (int out = 0; out < keep.size(); ++out)
      for (int y = 0; y < kWidth; ++y)
        for (int x = 0; x < kBand; ++x)
          expected.setPixelColor(out * kBand + x, y,
                                 fixtureBandColor(keep.at(out)));
    if (!saveBmp(editor.renderCurrentOutput(),
                 outputRoot + QStringLiteral("-cut-columns-actual.bmp"),
                 error))
      return false;
    if (!checkCut(editor, expected, QStringLiteral("vertical green column"),
                  error))
      return false;
    editor.close();
  }

  // File mode, image small enough to sit at scale 1. Cut the green band
  // (index 3, annotation y 48..64). Remaining: 0 1 2 4 5 6 7 8 9.
  {
    CaptureEditor editor(fixtureCapture(source),
                         CaptureEditor::CaptureMode::File);
    editor.resize(800, 600);
    editor.show();
    application.processEvents();

    const QPoint from = screenOf(editor, kWidth / 2.0, 48);
    const QPoint to = screenOf(editor, kWidth / 2.0, 64);
    if (!dragCut(application, editor, from, to, error))
      return false;

    const QImage expected =
        rowBandsKept(kWidth, kBand, {0, 1, 2, 4, 5, 6, 7, 8, 9});
    if (!saveBmp(editor.renderCurrentOutput(),
                 outputRoot + QStringLiteral("-cut-file-actual.bmp"), error) ||
        !saveBmp(expected,
                 outputRoot + QStringLiteral("-cut-file-expected.bmp"),
                 error))
      return false;
    if (!checkCut(editor, expected, QStringLiteral("file-mode green band"),
                  error))
      return false;
    editor.close();
  }

  // Monitor-sized source in a same-size window: the new header means the
  // image no longer fits at 1:1, so the drag must go through editScale().
  {
    constexpr int wide = 800;
    constexpr int tallBand = 60;
    const QImage big = rowBandImage(wide, tallBand, kBands);
    CaptureEditor editor(fixtureCapture(big),
                         CaptureEditor::CaptureMode::File);
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
    if (editor.editScaleForTest() >= 0.999) {
      error = QStringLiteral("expected a scaled-down 800x600 file image");
      return false;
    }

    // Green band is index 3: annotation y 180..240.
    const QPoint from = screenOf(editor, wide / 2.0, 180);
    const QPoint to = screenOf(editor, wide / 2.0, 240);
    if (!dragCut(application, editor, from, to, error))
      return false;

    const QImage actual = editor.renderCurrentOutput();
    if (!saveBmp(actual,
                 outputRoot + QStringLiteral("-cut-scaled-actual.bmp"),
                 error))
      return false;
    // Widget pixels cannot hit annotation edges exactly when scale ≠ 1, so
    // the cut may nibble one pixel of a neighbour. Green (band 3) must be
    // gone; red/orange/yellow (0-2) and cyan-onward (4-9) must remain.
    bool sawGreen = false;
    bool sawYellow = false;
    bool sawCyan = false;
    for (int y = 0; y < actual.height(); ++y) {
      const int band = fixtureBandIndex(actual.pixelColor(0, y));
      sawGreen = sawGreen || band == 3;
      sawYellow = sawYellow || band == 2;
      sawCyan = sawCyan || band == 4;
    }
    if (sawGreen || !sawYellow || !sawCyan) {
      error = QStringLiteral(
                  "scaled-window: green gone=%1 yellow=%2 cyan=%3 size=%4x%5")
                  .arg(!sawGreen)
                  .arg(sawYellow)
                  .arg(sawCyan)
                  .arg(actual.width())
                  .arg(actual.height());
      return false;
    }
    editor.close();
  }

  // Region mode: select the middle six bands (y 32..128 of an 800x600
  // canvas that starts with the same 160px strip at the top), then cut
  // the green band of that crop (annotation y 16..32 of the selection,
  // which is source y 48..64).
  {
    QImage canvas(800, 600, QImage::Format_RGB32);
    canvas.fill(QColor(10, 10, 10));
    {
      const QImage strip = rowBandImage(kWidth, kBand, kBands);
      for (int y = 0; y < strip.height(); ++y)
        for (int x = 0; x < strip.width(); ++x)
          canvas.setPixelColor(x, y, strip.pixelColor(x, y));
    }
    CaptureEditor editor(fixtureCapture(canvas));
    editor.resize(800, 600);
    editor.show();
    application.processEvents();

    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(0, 32));
    QTest::mouseMove(&editor, QPoint(kWidth, 128), 20);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                        QPoint(kWidth, 128));
    application.processEvents();
    if (editor.selectingForTest()) {
      error = QStringLiteral("region select did not enter edit");
      return false;
    }

    const QPoint from = screenOf(editor, kWidth / 2.0, 16);
    const QPoint to = screenOf(editor, kWidth / 2.0, 32);
    if (!dragCut(application, editor, from, to, error))
      return false;

    // Selection is y 32..128: bands 2-7. Cutting green (3) leaves 2,4,5,6,7.
    const QImage expected = rowBandsKept(kWidth, kBand, {2, 4, 5, 6, 7});
    if (!saveBmp(editor.renderCurrentOutput(),
                 outputRoot + QStringLiteral("-cut-region-actual.bmp"),
                 error) ||
        !saveBmp(expected,
                 outputRoot + QStringLiteral("-cut-region-expected.bmp"),
                 error))
      return false;
    if (!checkCut(editor, expected, QStringLiteral("region-mode green band"),
                  error))
      return false;
    editor.close();
  }

  // Ctrl+drag inserts a transparent band and grows the image.
  {
    CaptureEditor editor(fixtureCapture(source),
                         CaptureEditor::CaptureMode::File);
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
    QTest::keyClick(&editor, Qt::Key_X, Qt::ControlModifier);
    application.processEvents();
    if (editor.armedToolForTest() != CaptureEditor::Tool::Cut) {
      error = QStringLiteral("Ctrl+X did not arm the cut tool");
      return false;
    }
    const QPoint from = screenOf(editor, kWidth / 2.0, 80);
    const QPoint to = screenOf(editor, kWidth / 2.0, 96);
    QTest::mousePress(&editor, Qt::LeftButton, Qt::ControlModifier, from);
    QTest::mouseMove(&editor, to, 10);
    application.processEvents();
    if (editor.composedSourceForTest() !=
        source.convertToFormat(QImage::Format_ARGB32_Premultiplied)) {
      error = QStringLiteral("insert preview changed pixels before release");
      return false;
    }
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::ControlModifier, to);
    application.processEvents();
    bool inserted = false;
    for (const Operation &op : editor.operationLog()) {
      if (op.type == Operation::Type::Cut && op.cut.insert)
        inserted = true;
    }
    if (!inserted) {
      error = QStringLiteral("Ctrl+drag did not log an insert band");
      return false;
    }
    const QImage composed = editor.composedSourceForTest();
    if (composed.height() != kBand * kBands + 16 ||
        composed.pixelColor(0, 80).alpha() != 0) {
      error = QStringLiteral("insert band did not open a transparent gap");
      return false;
    }
    const QImage output = editor.renderCurrentOutput();
    QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
    application.processEvents();
    if (!checkCut(editor, source, QStringLiteral("undo insertion"), error))
      return false;
    QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
    application.processEvents();
    if (!checkCut(editor, output, QStringLiteral("redo insertion"), error))
      return false;

    // Read the actual persisted log; reopening must retain insertion semantics.
    OperationLog log;
    if (!editor.waitForSnapshot() ||
        !loadOperationLog(editor.workingLogPath(), log, error))
      return false;
    CaptureEditor restored(fixtureCapture(source),
                            CaptureEditor::CaptureMode::File,
                            QuickOutputMode::None, log);
    if (!checkCut(restored, output, QStringLiteral("restored insertion"), error))
      return false;
    restored.close();
    editor.close();
  }

  // A dragged region starts partway into the capture. A redaction made before a
  // cut above it has to move with the picture, or it lets go of what it hid.
  {
    constexpr int kHidden = 7;
    OperationLog log;
    log.previewSize = source.size();
    Operation region;
    region.type = Operation::Type::Crop;
    region.crop = QRectF(0, 3 * kBand, kWidth, 7 * kBand);
    Operation hide;
    hide.type = Operation::Type::Annotate;
    Annotation solid;
    solid.id = 1;
    solid.kind = Annotation::Kind::Redaction;
    solid.redactionStyle = RedactionStyle::Solid;
    solid.start = QPointF(0, (kHidden - 3) * kBand);
    solid.end = QPointF(kWidth, (kHidden - 2) * kBand);
    hide.annotations = {solid};
    log.ops = {region, hide};
    log.index = 2;
    log.nextId = 2;
    CaptureEditor editor(fixtureCapture(source),
                         CaptureEditor::CaptureMode::File,
                         QuickOutputMode::None, log);
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
    editor.applyCutForTest(CutOp{Qt::Horizontal, 5 * kBand, 6 * kBand,
                                 5 * kBand, 6 * kBand});
    QImage expected = rowBandsKept(kWidth, kBand, {3, 4, 6, 7, 8, 9});
    QPainter painter(&expected);
    painter.fillRect(0, 3 * kBand, kWidth, kBand, QColor(0x12, 0x12, 0x16));
    painter.end();
    if (!checkCut(editor, expected,
                  QStringLiteral("redaction after a cut on a dragged region"),
                  error))
      return false;
    editor.close();
  }

  return true;
}
