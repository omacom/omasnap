/** @fileoverview Exercises editor rotation, replay, and the raster it exports. */
#include "rotation-smoke.hpp"

#include "editor.hpp"
#include "pin-file.hpp"
#include "png.hpp"
#include "scroll-capture.hpp"

#include <QException>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QPromise>
#include <QScopeGuard>
#include <QSemaphore>
#include <QTemporaryDir>
#include <QTest>
#include <QThreadPool>
#include <QtConcurrent/QtConcurrentRun>

#include <array>

namespace {
const QString kRotate = QStringLiteral("rotate-clockwise");

QImage pattern(QSize size) {
  QImage image(size, QImage::Format_ARGB32_Premultiplied);
  for (int y = 0; y < image.height(); ++y)
    for (int x = 0; x < image.width(); ++x)
      image.setPixelColor(x, y, QColor(x % 256, y % 256, (x + y) % 256));
  return image;
}

QImage turned(const QImage &image) {
  QImage result(image.size().transposed(), image.format());
  for (int y = 0; y < image.height(); ++y)
    for (int x = 0; x < image.width(); ++x)
      result.setPixel(image.height() - y - 1, x, image.pixel(x, y));
  return result;
}

void click(CaptureEditor &editor, const QString &action) {
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier,
                    editor.toolbarButtonCenterForTest(action));
}

void showEditor(CaptureEditor &editor) {
  editor.resize(640, 480);
  editor.show();
  QCoreApplication::processEvents();
}

} // namespace

bool runRotationSmoke(QString &error) {
  const QTemporaryDir directory;
  if (!directory.isValid()) {
    error = QStringLiteral("Could not create rotation test directory");
    return false;
  }
  const QByteArray oldConfig = qgetenv("XDG_CONFIG_HOME");
  qputenv("XDG_CONFIG_HOME", directory.path().toUtf8());
  const auto restoreConfig = qScopeGuard([&] {
    oldConfig.isNull() ? qunsetenv("XDG_CONFIG_HOME") : qputenv("XDG_CONFIG_HOME", oldConfig);
  });
  const auto check = [&](bool ok, const char *reason) {
    if (!ok)
      error = QString::fromLatin1(reason);
    return ok;
  };
  const auto settled = [](const CaptureEditor &editor) {
    return QTest::qWaitFor([&] { return !editor.busy_; }, 5000);
  };
  const auto toolbarState = [](const CaptureEditor &editor) {
    for (const auto &button : editor.toolbarButtons())
      if (button.action == kRotate)
        return button;
    return CaptureEditor::ToolbarButton{};
  };
  using Mode = CaptureEditor::CaptureMode;

  QImage tiny = pattern({3, 2});
  tiny.setPixelColor(2, 1, QColor(136, 200, 8, 77));
  CaptureData capture;
  describeFileCapture(capture, tiny, {});
  {
    CaptureEditor editor(capture, Mode::File);
    editor.setSuppressSnapshots(true);
    editor.setWindowedPresentation(true);
    showEditor(editor);
    const auto button = toolbarState(editor);
    if (!check(button.enabled && button.tooltip.contains(QStringLiteral("Shift counterclockwise")) &&
                   button.tooltip.contains(QStringLiteral("Ctrl flip horizontal")) &&
                   button.tooltip.contains(QStringLiteral("Alt flip vertical")) &&
                   button.rect.left() > editor.toolbarButtonRectForTest(QStringLiteral("tool-cut")).right() &&
                   button.rect.right() < editor.toolbarButtonRectForTest(QStringLiteral("tool-text")).left(),
               "Rotation button is missing, mislabeled or out of order"))
      return false;
    QImage expected = tiny;
    for (int turns = 1; turns <= 4; ++turns) {
      expected = turned(expected);
      click(editor, kRotate);
      if (!check(settled(editor) && editor.operationIndex() == turns &&
                     editor.composedSourceForTest() == expected &&
                     editor.renderCurrentOutput() == expected,
                 "A quarter turn changed pixels, dimensions or history"))
        return false;
    }
    if (!check(editor.renderCurrentOutput() == tiny,
               "Four turns did not restore the original raster"))
      return false;
    click(editor, QStringLiteral("undo"));
    if (!check(settled(editor) && editor.operationIndex() == 3 &&
                   editor.renderCurrentOutput() == turned(turned(turned(tiny))),
               "Undo did not reverse one rotation"))
      return false;
    click(editor, QStringLiteral("redo"));
    if (!check(settled(editor) && editor.operationIndex() == 4 &&
                   editor.renderCurrentOutput() == tiny,
               "Redo did not reapply one rotation"))
      return false;

    // Occupy the only worker so the click batch and attempted output are
    // deterministic even on machines that rotate this fixture in microseconds.
    auto *pool = QThreadPool::globalInstance();
    const int previousThreads = pool->maxThreadCount();
    pool->setMaxThreadCount(1);
    QSemaphore gate;
    auto blocker = QtConcurrent::run([&gate] { gate.acquire(); });
    const auto releaseWorker = qScopeGuard([&] {
      gate.release();
      blocker.waitForFinished();
      pool->setMaxThreadCount(previousThreads);
    });
    editor.setSuppressSnapshots(false);
    editor.scheduleSnapshot();
    const QPoint rotateCenter = editor.toolbarButtonCenterForTest(kRotate);
    // Qt delivers a native double click as press/release/double-click/release.
    // Repeated QTest::mouseClick calls suppress that double-click recognition.
    const auto doubleClickPress = [&] {
      QMouseEvent press(QEvent::MouseButtonDblClick, rotateCenter,
                        editor.mapToGlobal(rotateCenter), Qt::LeftButton,
                        Qt::LeftButton, Qt::NoModifier);
      QCoreApplication::sendEvent(&editor, &press);
    };
    const auto releaseRotation = [&] {
      QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, rotateCenter);
    };
    click(editor, kRotate);
    doubleClickPress();
    releaseRotation();
    click(editor, QStringLiteral("copy"));
    click(editor, kRotate);
    doubleClickPress();
    const QString premature = directory.filePath(QStringLiteral("premature.png"));
    editor.saveAsToPath(premature);
    if (!check(editor.busy_ && editor.operationIndex() == 4 &&
                   editor.renderCurrentOutput() == tiny &&
                   !editor.saveAsActive_,
               "Pending rotation exposed an intermediate state to output"))
      return false;
    gate.release();
    if (!check(settled(editor) && editor.operationIndex() == 7 &&
                   editor.renderCurrentOutput() == turned(turned(turned(tiny))),
               "Native double-click lost a rotation while the raster worker was busy"))
      return false;
    // The fourth press arrived during the worker, its release after completion.
    releaseRotation();
    OperationLog saved;
    if (!check(settled(editor) && editor.operationIndex() == 8 &&
                   editor.renderCurrentOutput() == tiny &&
                   editor.waitForSnapshot() &&
                   loadOperationLog(editor.workingLogPath(), saved, error) &&
                   saved.index == 8,
               "Four rapid clicks did not restore the orientation and save four operations"))
      return false;
    QImage undoExpected = tiny;
    for (int index = 7; index >= 4; --index) {
      undoExpected = turned(turned(turned(undoExpected)));
      click(editor, QStringLiteral("undo"));
      if (!check(settled(editor) && editor.operationIndex() == index &&
                     editor.renderCurrentOutput() == undoExpected,
                 "Rapid rotations did not retain individual undo steps"))
        return false;
    }
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, rotateCenter);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(4, 4));
    if (!check(!editor.busy_ && editor.operationIndex() == 4,
               "Releasing outside the rotation button still rotated the image"))
      return false;
  }

  {
    CaptureEditor editor(capture, Mode::Region);
    editor.setSuppressSnapshots(true);
    showEditor(editor);
    // Let the shelf finish decoding while a new capture's rotation is queued.
    QPromise<CaptureEditor::ReopenResult> reopen;
    reopen.start();
    editor.reopenPending_ = true;
    editor.reopenWatcher_.setFuture(reopen.future());
    const QString captureId = editor.currentOperationLog().recentId;
    QTest::keyClick(&editor, Qt::Key_A, Qt::ControlModifier);

    auto *pool = QThreadPool::globalInstance();
    const int previousThreads = pool->maxThreadCount();
    pool->setMaxThreadCount(1);
    QSemaphore gate;
    auto blocker = QtConcurrent::run([&gate] { gate.acquire(); });
    const auto releaseWorker = qScopeGuard([&] {
      gate.release();
      blocker.waitForFinished();
      pool->setMaxThreadCount(previousThreads);
    });
    click(editor, kRotate);
    if (!check(editor.rotationReplay_.has_value(), "The race fixture did not start rotating"))
      return false;
    CaptureEditor::ReopenResult recent;
    recent.image = pattern({9, 5});
    recent.log.recentId = QStringLiteral("different-document");
    const QImage other = recent.image;
    reopen.addResult(std::move(recent));
    reopen.finish();
    if (!check(QTest::qWaitFor([&] { return !editor.reopenPending_; }),
               "The late shelf result was never delivered"))
      return false;
    if (!check(editor.pristineSource_ == tiny &&
                   editor.currentOperationLog().recentId == captureId &&
                   !editor.editingRecent_,
               "A late shelf result replaced a capture with a pending rotation"))
      return false;

    // The other image adoption path must also respect the pending replay.
    editor.adoptStitchedForTest(other);
    if (!check(editor.pristineSource_ == tiny &&
                   editor.currentOperationLog().recentId == captureId,
               "A stitched result replaced the source during rotation"))
      return false;
    gate.release();
    if (!check(settled(editor) && editor.renderCurrentOutput() == turned(tiny) &&
                   editor.currentOperationLog().recentId == captureId &&
                   editor.operationIndex() == 1,
               "The completed rotation lost its document or operation"))
      return false;
  }

  {
    CaptureEditor editor(capture, Mode::File);
    editor.setSuppressSnapshots(true);
    const OperationLog initial = editor.currentOperationLog();
    OperationLog pending = initial;
    Operation rotate;
    rotate.type = Operation::Type::RotateClockwise;
    pending.ops.push_back(rotate);
    pending.index = static_cast<int>(pending.ops.size());
    enum class Failure { MissingResult, EmptyRaster, Exception };
    for (const auto failure : {Failure::MissingResult, Failure::EmptyRaster,
                               Failure::Exception}) {
      QPromise<CaptureEditor::RotationRaster> worker;
      worker.start();
      editor.rotationReplay_ = CaptureEditor::RotationReplay{pending, {}, true};
      editor.busy_ = true;
      editor.rotationWatcher_.setFuture(worker.future());
      if (failure == Failure::EmptyRaster) {
        worker.addResult(CaptureEditor::RotationRaster{});
      }
#ifndef QT_NO_EXCEPTIONS
      if (failure == Failure::Exception)
        worker.setException(QException());
#endif
      worker.finish();
      if (!check(settled(editor) && !editor.rotationReplay_ &&
                     editor.currentOperationLog() == initial &&
                     editor.renderCurrentOutput() == tiny &&
                     editor.statusForTest() == QStringLiteral("Could not change orientation"),
                 "A failed rotation changed the last valid document or left the editor busy"))
        return false;
    }

    // Restoring an edit may have redactions. Keep the pristine source
    // hidden if the rotated raster cannot be restored.
    Annotation redaction;
    redaction.kind = Annotation::Kind::Redaction;
    redaction.id = 1;
    redaction.start = QPointF(0, 0);
    redaction.end = QPointF(2, 2);
    Operation annotate;
    annotate.type = Operation::Type::Annotate;
    annotate.annotations = {redaction};
    pending.ops.push_back(annotate);
    ++pending.index;
    CaptureEditor restored(capture, Mode::File, QuickOutputMode::None, pending);
    restored.setSuppressSnapshots(true);
    QPromise<CaptureEditor::RotationRaster> missing;
    missing.start();
    restored.rotationWatcher_.setFuture(missing.future());
    missing.finish();
    if (!check(settled(restored) && restored.rotationLoading_ &&
                   !restored.rotationReplay_ && restored.renderCurrentOutput().isNull(),
               "A failed restore exposed the pristine raster"))
      return false;
  }

  {
    enum class Edit { Rotate, Undo, Redo, Recrop };
    struct ScrollFixture {
      int clicks;
      Edit edit;
      QRect region;
    };
    const QRect original(100, 140, 220, 80);
    const std::array<ScrollFixture, 7> fixtures{{
        {1, Edit::Rotate, original},
        {2, Edit::Rotate, original},
        {3, Edit::Rotate, original},
        {1, Edit::Undo, original},
        {2, Edit::Undo, original},
        {3, Edit::Redo, original},
        {3, Edit::Recrop, QRect(290, 80, 220, 110)},
    }};
    OperationLog screenLog;
    screenLog.previewSize = {640, 480};
    CaptureData screen;
    describeFileCapture(screen, pattern({960, 720}), screenLog);
    screen.monitor.name = QStringLiteral("TEST");
    for (const auto &fixture : fixtures) {
      CaptureEditor editor(screen, Mode::Fullscreen);
      editor.setSuppressSnapshots(true);
      showEditor(editor);
      editor.commitCrop(original);
      int index = editor.operationIndex();
      for (int turn = 0; turn < fixture.clicks; ++turn) {
        click(editor, kRotate);
        ++index;
        if (!check(settled(editor) && editor.operationIndex() == index,
                   "The scroll fixture did not rotate"))
          return false;
      }
      if (fixture.edit == Edit::Undo || fixture.edit == Edit::Redo) {
        click(editor, QStringLiteral("undo"));
        if (!check(settled(editor) && editor.operationIndex() == index - 1,
                   "Undo did not change the rotation before scrolling"))
          return false;
      }
      if (fixture.edit == Edit::Redo) {
        click(editor, QStringLiteral("redo"));
        if (!check(settled(editor) && editor.operationIndex() == index,
                   "Redo did not restore the rotation before scrolling"))
          return false;
      }
      if (fixture.edit == Edit::Recrop)
        editor.commitCrop(QRectF(80, 130, 110, 220));
      const QRectF pill = editor.scrollPillRectForTest();
      if (!check(!pill.isEmpty(), "The rotated capture did not offer scroll capture"))
        return false;
      QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, pill.center().toPoint());
      if (!check(editor.scrollPanel_ && editor.scrollPanel_->region_ == fixture.region &&
                     editor.orientation_.isIdentity(),
                 "Scroll capture opened for the wrong screen region"))
        return false;
    }
  }

  {
    struct CropFixture {
      QRectF logical;
      QRect pixels;
    };
    const std::array<CropFixture, 2> crops{{
        {QRectF(2, 1, 18, 20), QRect(3, 1, 27, 27)},
        {QRectF(2.25, 7, 17.5, 16), QRect(3, 9, 27, 21)},
    }};
    const QImage source = pattern({39, 36});
    OperationLog initial;
    initial.previewSize = {26, 28};
    CaptureData scaled;
    describeFileCapture(scaled, source, initial);
    const auto matchesCrop = [](CaptureEditor &editor, const QImage &expected) {
      static_cast<void>(editor.grab());
      const QImage &preview = editor.redactionBase_;
      return editor.renderCurrentOutput() == expected && !preview.isNull() &&
             preview == expected.scaled(preview.size(), Qt::IgnoreAspectRatio,
                                        Qt::SmoothTransformation);
    };
    for (const auto &crop : crops) {
      CaptureEditor editor(scaled, Mode::File);
      editor.setSuppressSnapshots(true);
      showEditor(editor);
      editor.commitCrop(crop.logical);
      const QImage originalCrop = source.copy(crop.pixels);
      if (!check(matchesCrop(editor, originalCrop),
                 "The fractional crop fixture selected unexpected original pixels"))
        return false;
      QImage expected = originalCrop;
      for (int turns = 1; turns <= 4; ++turns) {
        expected = turned(expected);
        click(editor, kRotate);
        if (!check(settled(editor) && matchesCrop(editor, expected),
                   "A fractional crop gained or lost a pixel edge after rotation"))
          return false;
        if (turns != 1)
          continue;
        const QString path = directory.filePath(QStringLiteral("fractional-crop.json"));
        OperationLog saved;
        if (!saveOperationLog(path, editor.currentOperationLog(), error) ||
            !loadOperationLog(path, saved, error))
          return false;
        CaptureEditor reopened(scaled, Mode::File, QuickOutputMode::None, saved);
        reopened.setSuppressSnapshots(true);
        showEditor(reopened);
        if (!check(settled(reopened) && matchesCrop(reopened, expected),
                   "The exact rotated crop changed after reopening"))
          return false;
        click(reopened, QStringLiteral("undo"));
        if (!check(settled(reopened) && matchesCrop(reopened, originalCrop),
                   "Undo changed the original native crop bounds"))
          return false;
        click(reopened, QStringLiteral("redo"));
        if (!check(settled(reopened) && matchesCrop(reopened, expected),
                   "Redo changed the rotated native crop bounds"))
          return false;
        reopened.close();
      }
    }

    struct CutFixture {
      CutOp cut;
      int localStart;
      int localEnd;
    };
    const std::array<CutFixture, 3> cuts{{
        {{Qt::Horizontal, 12, 18, 8, 12}, 9, 15},
        {{Qt::Vertical, 11, 16, 9, 12}, 3, 8},
        {{Qt::Horizontal, 12, 18, 8, 12, true}, 9, 15},
    }};
    const QImage rotated = turned(source.copy(crops.front().pixels));
    for (const auto &fixture : cuts) {
      CaptureEditor editor(scaled, Mode::File);
      editor.setSuppressSnapshots(true);
      showEditor(editor);
      editor.commitCrop(crops.front().logical);
      click(editor, kRotate);
      if (!check(settled(editor) && matchesCrop(editor, rotated),
                 "The cut fixture did not start with the exact rotated crop"))
        return false;
      editor.applyCutForTest(fixture.cut);
      const auto axis = fixture.cut.orientation;
      const QImage expected = fixture.cut.insert
                                  ? insertBand(rotated, axis, fixture.localStart, fixture.localEnd)
                                  : removeBand(rotated, axis, fixture.localStart, fixture.localEnd);
      if (!check(matchesCrop(editor, expected),
                 "A cut changed the rotated crop outside the selected band"))
        return false;
      click(editor, QStringLiteral("undo"));
      if (!check(matchesCrop(editor, rotated), "Undo changed the exact rotated crop"))
        return false;
      click(editor, QStringLiteral("redo"));
      if (!check(matchesCrop(editor, expected), "Redo changed the crop after a cut"))
        return false;
      const QString path = directory.filePath(QStringLiteral("rotated-cut.json"));
      OperationLog saved;
      if (!saveOperationLog(path, editor.currentOperationLog(), error) ||
          !loadOperationLog(path, saved, error))
        return false;
      QString preview;
      const auto cleanup = qScopeGuard([&] {
        if (!preview.isEmpty()) {
          const PinSnapshotFile owned(preview);
        }
      });
      CaptureEditor reopened(scaled, Mode::File, QuickOutputMode::None, saved);
      reopened.setSuppressSnapshots(true);
      showEditor(reopened);
      if (!check(settled(reopened) && matchesCrop(reopened, expected),
                 "Reopening an active cut did not restore its exact crop"))
        return false;

      if (axis == Qt::Horizontal && !fixture.cut.insert) {
        // A new crop is measured in the already-cut raster. Undo must put
        // the earlier, transported pixel bounds back.
        reopened.commitCrop(QRectF(4, 4, 14, 12));
        const QImage recropped = reopened.composedSourceForTest().copy(5, 6, 19, 18);
        if (!check(matchesCrop(reopened, recropped),
                   "A crop after a cut reused the earlier native bounds"))
          return false;
        click(reopened, QStringLiteral("undo"));
        if (!check(matchesCrop(reopened, expected),
                   "Undoing a new crop did not restore the transported bounds"))
          return false;

        reopened.setProcessLauncherForTest([&](const QString &, const QStringList &args) {
          preview = args.value(1);
          return args.value(0) == QStringLiteral("--preview");
        });
        const QString png = directory.filePath(QStringLiteral("rotated-cut.png"));
        reopened.saveAsToPath(png);
        if (!check(settled(reopened) && !reopened.isVisible() &&
                       QImage(png).convertToFormat(expected.format()) == expected,
                   "Save As exported different crop pixels after a cut"))
          return false;
      }
    }
  }

  {
    // At 2× scale the second cut rounds to the full remaining logical
    // width, but leaves one native column on each side.
    const QImage original = pattern({64, 160});
    OperationLog log;
    log.previewSize = {32, 80};
    describeFileCapture(capture, original, log);
    Operation rotate;
    rotate.type = Operation::Type::RotateClockwise;
    Operation cut;
    cut.type = Operation::Type::Cut;
    cut.cut = {Qt::Vertical, 16, 24, 8, 12};
    log.ops = {rotate, cut};
    cut.cut = {Qt::Vertical, 1, 151, 0, 76};
    log.ops.push_back(cut);
    log.index = log.ops.size();
    const QString path = directory.filePath(QStringLiteral("near-full-cut.json"));
    OperationLog saved;
    if (!saveOperationLog(path, log, error) ||
        !loadOperationLog(path, saved, error))
      return false;
    CaptureEditor reopened(capture, Mode::File, QuickOutputMode::None, saved);
    reopened.setSuppressSnapshots(true);
    if (!check(settled(reopened) && !reopened.rotationLoading_,
               "Reopening an oriented document with near-full cut stalled"))
      return false;

    const auto raster = reopened.rotationWatcher_.future().result();
    const QImage expected = removeBand(
        removeBand(turned(original), Qt::Vertical, 16, 24),
        Qt::Vertical, 1, 151);
    // Recomposition would allocate a different QImage even with identical pixels.
    if (!check(raster.composed.cacheKey() == reopened.capture_.source.cacheKey(),
               "Replaying a near-full cut replaced the worker's raster") ||
        !check(raster.cuts == reopened.cuts_ &&
                   reopened.capture_.previewSize == QSize(1, 32) &&
                   reopened.renderCurrentOutput() == expected &&
                   reopened.operationLog() == log.ops,
               "Near-full cut did not retain the pixels, logical size or saved history"))
      return false;
  }

  for (const bool nativeCapture : {false, true}) {
    const QSize logical(80, 60);
    const QImage original = pattern(nativeCapture ? QSize(120, 90) : QSize(121, 91));
    OperationLog log;
    log.previewSize = logical;
    describeFileCapture(capture, original, log);
    capture.preserveSourceResolution = !nativeCapture;
    CaptureEditor editor(capture, nativeCapture ? Mode::Fullscreen : Mode::File);
    editor.setSuppressSnapshots(true);
    showEditor(editor);
    editor.commitCrop(QRectF(9, 7, 30, 26));
    const QImage before = editor.renderCurrentOutput();
    click(editor, kRotate);
    if (!check(settled(editor) && editor.currentSelection() == QRectF(27, 9, 26, 30) &&
                   editor.capture_.previewSize == logical.transposed() &&
                   editor.renderCurrentOutput() == turned(before),
               "Rotating a scaled capture changed the selected pixels"))
      return false;
    const QImage rotated = editor.renderCurrentOutput();

    const auto heldOff = [&](const QString &tooltip) {
      const auto blocked = toolbarState(editor);
      const int beforeClick = editor.operationIndex();
      click(editor, kRotate);
      return !blocked.enabled && !blocked.rect.isEmpty() && blocked.tooltip == tooltip &&
             editor.operationIndex() == beforeClick && !editor.busy_;
    };
    editor.beginText(QPointF(5, 5));
    auto *draft = editor.findChild<QPlainTextEdit *>();
    if (!check(draft != nullptr, "Could not open the inline text draft"))
      return false;
    draft->setPlainText(QStringLiteral("Draft"));
    click(editor, kRotate);
    if (!check(editor.annotationCountForTest() == 1 &&
                   editor.operationLog().constLast().type == Operation::Type::Annotate &&
                   heldOff(QStringLiteral("Remove annotations to rotate")),
               "Rotation ignored an active text draft or annotation"))
      return false;
    editor.commitDelete({0});
    if (!check(toolbarState(editor).enabled, "Deleting the last annotation did not enable rotation"))
      return false;

    Annotation redaction;
    redaction.kind = Annotation::Kind::Redaction;
    redaction.redactionStyle = RedactionStyle::Solid;
    redaction.start = QPointF(2, 2);
    redaction.end = QPointF(14, 14);
    editor.commitAnnotate(redaction);
    const QImage redacted = editor.renderCurrentOutput();
    if (!check(heldOff(QStringLiteral("Remove annotations to rotate")) &&
                   redacted.pixelColor(8, 8) == QColor(QStringLiteral("#121216")) &&
                   editor.renderCurrentOutput() == redacted,
               "Rotation was allowed over a redaction or changed its coverage"))
      return false;
    auto invalid = editor.currentOperationLog();
    Operation rotate;
    rotate.type = Operation::Type::RotateClockwise;
    invalid.ops.push_back(rotate); // The invalid operation is in the redo branch.
    const QString invalidPath = directory.filePath(QStringLiteral("invalid.json"));
    OperationLog rejected;
    QString rejectedError;
    if (!check(saveOperationLog(invalidPath, invalid, error) &&
                   !loadOperationLog(invalidPath, rejected, rejectedError) &&
                   rejectedError.contains(QStringLiteral("active annotations or cuts")),
               "A rotation over a redaction was accepted in the redo branch"))
      return false;
    invalid.index++;
    CaptureEditor invalidEditor(capture, Mode::File, QuickOutputMode::None, invalid);
    if (!check(invalidEditor.renderCurrentOutput().isNull(),
               "Invalid rotated history exposed the working source"))
      return false;
    click(editor, QStringLiteral("undo"));
    if (!check(toolbarState(editor).enabled && editor.renderCurrentOutput() == rotated,
               "Undoing a redaction did not restore the rotated source"))
      return false;

    const QImage full = editor.composedSourceForTest();
    const CutOp cut{Qt::Horizontal, 20, 23, 13, 15};
    editor.applyCutForTest(cut);
    if (!check(heldOff(QStringLiteral("Undo cuts to rotate")) &&
                   editor.composedSourceForTest() == applyCutOp(full, cut),
               "A cut used the old axes or did not disable rotation"))
      return false;
    click(editor, QStringLiteral("undo"));
    if (!check(toolbarState(editor).enabled && editor.renderCurrentOutput() == rotated,
               "Undoing a cut did not restore the rotated source"))
      return false;
    click(editor, kRotate); // A new edit discards the undone cut.
    if (!check(settled(editor) && editor.renderCurrentOutput() == turned(rotated) &&
                   editor.operationIndex() == editor.operationLog().size(),
               "Rotating after undo did not discard the cut redo branch"))
      return false;
  }

  {
    // Exercise all eight orientations, including a flip in the displayed
    // axes after a turn. Compute the expected pixels independently of Qt's
    // transform matrix, starting with the fractional crop's native edges.
    const QImage source = pattern({39, 36});
    OperationLog initial;
    initial.previewSize = {26, 28};
    describeFileCapture(capture, source, initial);
    CaptureEditor editor(capture, Mode::File);
    editor.setSuppressSnapshots(true);
    showEditor(editor);
    const QRectF crop(2.25, 7, 17.5, 16);
    editor.commitCrop(crop);
    QImage expected = source.copy(3, 9, 27, 21);
    const auto button = editor.toolbarButtonCenterForTest(kRotate);
    const int firstIndex = editor.operationIndex();
    QTest::mouseClick(&editor, Qt::LeftButton, Qt::ControlModifier | Qt::ShiftModifier, button);
    if (!check(!editor.busy_ && editor.operationIndex() == firstIndex,
               "An unsupported modifier chord changed the orientation"))
      return false;
    for (const auto modifier : {Qt::NoModifier, Qt::NoModifier, Qt::NoModifier,
                                Qt::ControlModifier, Qt::ShiftModifier,
                                Qt::ShiftModifier, Qt::ShiftModifier,
                                Qt::AltModifier, Qt::ControlModifier, Qt::ControlModifier,
                                Qt::AltModifier, Qt::AltModifier, Qt::ControlModifier,
                                Qt::NoModifier}) {
      const QImage previous = expected;
      if (modifier == Qt::NoModifier)
        expected = turned(previous);
      else if (modifier == Qt::ShiftModifier)
        expected = turned(turned(turned(previous)));
      else {
        const bool horizontal = modifier == Qt::ControlModifier;
        for (int y = 0; y < previous.height(); ++y)
          for (int x = 0; x < previous.width(); ++x)
            expected.setPixel(horizontal ? previous.width() - x - 1 : x,
                              horizontal ? y : previous.height() - y - 1,
                              previous.pixel(x, y));
      }
      const int index = editor.operationIndex();
      QTest::mouseClick(&editor, Qt::LeftButton, modifier, button);
      if (!check(settled(editor) && editor.operationIndex() == index + 1 &&
                     editor.renderCurrentOutput() == expected &&
                     editor.selectionInOriginalOrientation() == crop,
                 "A turn or flip moved the crop or changed its native pixels"))
        return false;
      editor.undoEdit();
      if (!check(settled(editor) && editor.renderCurrentOutput() == previous,
                 "Undo lost the previous orientation"))
        return false;
      editor.redoEdit();
      if (!check(settled(editor) && editor.renderCurrentOutput() == expected,
                 "Redo lost the edited orientation"))
        return false;
    }
    const QString path = directory.filePath(QStringLiteral("flips.json"));
    OperationLog saved;
    if (!saveOperationLog(path, editor.currentOperationLog(), error) ||
        !loadOperationLog(path, saved, error))
      return false;
    CaptureEditor reopened(capture, Mode::File, QuickOutputMode::None, saved);
    reopened.setSuppressSnapshots(true);
    if (!check(settled(reopened) && reopened.renderCurrentOutput() == expected,
               "Restoring combined flips and turns changed the crop"))
      return false;
    // The sequence ended with a horizontal flip followed by a clockwise
    // turn. Queue both inverse actions before processing worker completion.
    const int prior = editor.operationIndex();
    QTest::mouseClick(&editor, Qt::LeftButton, Qt::ShiftModifier, button);
    QTest::mouseClick(&editor, Qt::LeftButton, Qt::ControlModifier, button);
    if (!check(settled(editor) && editor.operationIndex() == prior + 2 &&
                   editor.renderCurrentOutput() == source.copy(3, 9, 27, 21),
               "Queued orientation changes lost the order or an undo step"))
      return false;
    for (const auto type : {Operation::Type::FlipHorizontal,
                            Operation::Type::FlipVertical,
                            Operation::Type::RotateCounterclockwise}) {
      Operation forbidden;
      forbidden.type = type;
      Operation cut;
      cut.type = Operation::Type::Cut;
      Operation marked;
      Annotation protectedArea;
      protectedArea.kind = Annotation::Kind::Redaction;
      protectedArea.id = 1;
      marked.annotations = {protectedArea};
      if (!check(!validRotationHistory({cut, forbidden}) &&
                     !validRotationHistory({marked, forbidden}),
                 "An orientation change after a cut or redaction was accepted"))
        return false;
    }
  }

  {
    // At fractional scale the first cut leaves nine native pixels in the
    // exact crop, while rounding the new logical crop would count ten.
    struct Fixture {
      Qt::KeyboardModifier modifier;
      QSize logicalSize;
      QRectF crop;
      Qt::Orientation cutAxis;
    };
    const std::array<Fixture, 4> fixtures{{
        {Qt::NoModifier, {28, 26}, {4, 13, 20, 12}, Qt::Vertical},
        {Qt::ShiftModifier, {26, 28}, {13, 4, 12, 20}, Qt::Horizontal},
        {Qt::ControlModifier, {26, 28}, {13, 4, 12, 20}, Qt::Vertical},
        {Qt::AltModifier, {28, 26}, {4, 13, 20, 12}, Qt::Horizontal},
    }};
    for (const Fixture &fixture : fixtures) {
      OperationLog initial;
      initial.previewSize = fixture.logicalSize;
      const QSize nativeSize = fixture.logicalSize.width() == 26
                                   ? QSize(39, 36) : QSize(36, 39);
      describeFileCapture(capture, pattern(nativeSize), initial);
      CaptureEditor editor(capture, Mode::File);
      editor.setSuppressSnapshots(true);
      editor.setWindowedPresentation(true);
      showEditor(editor);
      editor.commitCrop(fixture.crop);
      QTest::mouseClick(&editor, Qt::LeftButton, fixture.modifier,
                        editor.toolbarButtonCenterForTest(kRotate));
      if (!check(settled(editor) && editor.operationIndex() == 2,
                 "Cut guard fixture did not change orientation"))
        return false;

      const bool rows = fixture.cutAxis == Qt::Horizontal;
      const auto drag = [&](qreal from, qreal to, int start, int end) {
        QTest::keyClick(&editor, Qt::Key_X);
        const auto send = [&](QEvent::Type type, qreal coordinate,
                              Qt::MouseButton button, Qt::MouseButtons buttons) {
          const QRectF selection = editor.currentSelection();
          const QPointF point = rows
              ? QPointF(selection.width() / 2, coordinate - selection.top())
              : QPointF(coordinate - selection.left(), selection.height() / 2);
          const QPointF position = editor.annotationPointToWidgetForTest(point);
          QMouseEvent event(type, position, editor.mapToGlobal(position), button,
                            buttons, Qt::NoModifier);
          QCoreApplication::sendEvent(&editor, &event);
        };
        send(QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton);
        send(QEvent::MouseMove, to, Qt::NoButton, Qt::LeftButton);
        const bool gotBand = editor.cutDragActive_ &&
                             editor.liveCut_.orientation == fixture.cutAxis &&
                             editor.liveCut_.sourceStart == start &&
                             editor.liveCut_.sourceEnd == end;
        send(QEvent::MouseButtonRelease, to, Qt::LeftButton, Qt::NoButton);
        return check(gotBand, "Cut guard fixture did not drag the expected native band");
      };
      const QImage originalCrop = editor.renderCurrentOutput();
      const QImage first = removeBand(originalCrop, fixture.cutAxis, 3, 13);
      if (!drag(3.1, 8.75, 4, 14) ||
          !check(editor.operationIndex() == 3 && editor.renderCurrentOutput() == first,
                 "First cut did not retain the expected native crop"))
        return false;

      // [1, 10) erases the exact crop. [1, 8) leaves two native pixels.
      const QImage second = removeBand(first, fixture.cutAxis, 0, 7);
      if (!drag(1.25, 6.75, 1, 10) ||
          !check(editor.operationIndex() == 3 && editor.renderCurrentOutput() == first,
                 "Second cut was allowed to erase the exact native crop") ||
          !drag(1.25, 5.25, 1, 8) ||
          !check(editor.operationIndex() == 4 && editor.renderCurrentOutput() == second,
                 "A second cut with surviving native pixels did not commit"))
        return false;

      editor.undoEdit();
      const OperationLog undone = editor.currentOperationLog();
      if (!drag(1.25, 6.75, 1, 10) ||
          !check(editor.currentOperationLog() == undone &&
                     editor.renderCurrentOutput() == first,
                 "Rejecting a cut changed the crop or discarded redo history"))
        return false;
      editor.redoEdit();
      const QString path = directory.filePath(QStringLiteral("cut-guard.json"));
      OperationLog saved;
      if (!check(editor.renderCurrentOutput() == second,
                 "Redo did not retain the second valid cut") ||
          !saveOperationLog(path, editor.currentOperationLog(), error) ||
          !loadOperationLog(path, saved, error))
        return false;
      CaptureEditor reopened(capture, Mode::File, QuickOutputMode::None, saved);
      reopened.setSuppressSnapshots(true);
      if (!check(settled(reopened) && reopened.renderCurrentOutput() == second,
                 "Reopening after two cuts did not retain the exact native crop"))
        return false;
    }
  }

  {
    // The mask crosses both cuts and extends below the unrotated source.
    // Sampling the original axes would pick different colors or read past it.
    const QImage original = pattern({210, 120});
    describeFileCapture(capture, original, {});
    CaptureEditor editor(capture, Mode::File);
    editor.setSuppressSnapshots(true);
    showEditor(editor);
    editor.commitCrop(QRectF(15, 10, 180, 100));
    click(editor, kRotate);
    if (!check(settled(editor), "Mosaic fixture rotation stalled"))
      return false;
    Annotation mask;
    mask.kind = Annotation::Kind::Redaction;
    mask.redactionStyle = RedactionStyle::Pixelate;
    mask.redactionSeed = 42;
    mask.start = QPointF(4, 32);
    mask.end = QPointF(94, 164);
    editor.commitAnnotate(mask);
    const QImage masked = editor.renderCurrentOutput();
    const QImage rows = removeBand(masked, Qt::Horizontal, 55, 73);
    const QImage expected = removeBand(rows, Qt::Vertical, 23, 34);
    editor.applyCutForTest({Qt::Horizontal, 70, 88, 70, 88});
    editor.applyCutForTest({Qt::Vertical, 33, 44, 33, 44});
    if (!check(masked != turned(original.copy(15, 10, 180, 100)) &&
                   editor.renderCurrentOutput() == expected,
               "Cut replay changed a rotated mosaic's palette or bounds"))
      return false;
    editor.undoEdit();
    if (!check(editor.renderCurrentOutput() == rows,
               "Undo changed a rotated mosaic after a cut"))
      return false;
    editor.redoEdit();
    CaptureEditor reopened(capture, Mode::File, QuickOutputMode::None,
                           editor.currentOperationLog());
    reopened.setSuppressSnapshots(true);
    if (!check(settled(reopened) && reopened.renderCurrentOutput() == expected,
               "Reopening changed a rotated mosaic after two cuts"))
      return false;
  }

  {
    const QImage original = pattern({120, 80});
    OperationLog initial;
    initial.previewSize = {60, 40};
    describeFileCapture(capture, original, initial);
    CaptureEditor editor(capture, Mode::File);
    editor.setSuppressSnapshots(true);
    showEditor(editor);
    editor.commitCrop(QRectF(5, 3, 40, 30));
    for (int i = 0; i < 99; ++i)
      editor.commitBackground(BackgroundStyle::Off, true);
    click(editor, kRotate);
    if (!check(settled(editor), "Historical rotation did not finish"))
      return false;
    const QImage rotated = editor.renderCurrentOutput();
    for (int i = 0; i < 4; ++i)
      editor.commitBackground(BackgroundStyle::Off, true);
    editor.undoEdit();
    editor.undoEdit();
    const int savedIndex = editor.operationIndex();
    editor.setSuppressSnapshots(false);
    editor.scheduleSnapshot();
    OperationLog saved;
    if (!check(editor.waitForSnapshot() &&
                   loadOperationLog(editor.workingLogPath(), saved, error) &&
                   saved.undoFloor == 5 && saved.index == savedIndex &&
                   saved.ops.size() == 105 &&
                   QImage(editor.workingSourcePath()).convertToFormat(original.format()) == original,
               "Snapshot lost the original, undo floor or redo tail"))
      return false;
    CaptureEditor reopened(capture, Mode::File, QuickOutputMode::None, saved);
    reopened.setSuppressSnapshots(true);
    if (!check(settled(reopened) && reopened.renderCurrentOutput() == rotated,
               "Reopening changed the rotated crop"))
      return false;
    while (reopened.operationIndex() > 5) {
      reopened.undoEdit();
      if (!settled(reopened)) {
        error = QStringLiteral("History replay stalled before reaching its undo floor");
        return false;
      }
    }
    reopened.undoEdit();
    if (!check(reopened.operationIndex() == 5, "Reopen allowed undo into the replay base"))
      return false;
    reopened.commitBackground(BackgroundStyle::Off, true);
    const auto branch = reopened.currentOperationLog();
    if (!check(branch.index == 6 && branch.ops.size() == 6 && branch.undoFloor == 5,
               "Discarding a redo branch changed the undo floor"))
      return false;
    const QString branchPath = directory.filePath(QStringLiteral("branch.json"));
    if (!saveOperationLog(branchPath, branch, error) ||
        !loadOperationLog(branchPath, saved, error))
      return false;
    CaptureEditor reopenedBranch(capture, Mode::File, QuickOutputMode::None, saved);
    reopenedBranch.setSuppressSnapshots(true);
    reopenedBranch.undoEdit();
    reopenedBranch.undoEdit();
    if (!check(reopenedBranch.operationIndex() == 5,
               "A shortened history lost its persisted undo floor"))
      return false;
    QString preview;
    const auto cleanup = qScopeGuard([&] {
      if (!preview.isEmpty()) {
        const PinSnapshotFile owned(preview);
      }
    });
    editor.setProcessLauncherForTest([&](const QString &, const QStringList &args) {
      preview = args.value(1);
      return args.value(0) == QStringLiteral("--preview");
    });
    const QString savePath = directory.filePath(QStringLiteral("rotated.png"));
    editor.saveAsToPath(savePath);
    if (!check(settled(editor) && !editor.isVisible() &&
                   QImage(savePath).convertToFormat(rotated.format()) == rotated &&
                   pngLogicalSize(QImage(savePath)) == QSize(30, 40),
               "Save As exported the wrong rotated pixels or logical size"))
      return false;
  }
  return true;
}
