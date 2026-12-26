/** @fileoverview Save As atomically exports PNG and returns a saved preview. */
#include "save-as-smoke.hpp"
#include "capture.hpp"
#include "editor.hpp"
#include "recent-snaps.hpp"
#include "pin-file.hpp"

#include <QApplication>
#include <QCloseEvent>
#include <QColor>
#include <QCoreApplication>
#include <QEvent>
#include <QFutureWatcher>
#include <QGuiApplication>
#include <QImage>
#include <QMetaObject>
#include <QObject>
#include <QRectF>
#include <QScopeGuard>
#include <QString>
#include <QStringList>
#include <QWidget>
#include <QWindow>
#include <QElapsedTimer>
#include <QDir>
#include <QFile>
#include <QFileDevice>
#include <QFileDialog>
#include <QFileInfo>
#include <QIODevice>
#include <QPlainTextEdit>
#include <QLineEdit>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QSignalSpy>
#include <QThread>
#include <Qt>
#include <QtTypes>
#include <QtCore/qtenvironmentvariables.h>
#include <QtTest/qtestkeyboard.h>

#include <memory>
#include <unistd.h>

namespace {
template <typename Predicate> bool waitUntil(Predicate ready) {
  QElapsedTimer timer;
  timer.start();
  while (!ready() && timer.elapsed() < 3000) {
    QCoreApplication::processEvents();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QThread::msleep(1);
  }
  return ready();
}
QFileDialog *saveDialog() {
  for (QWidget *widget : QApplication::topLevelWidgets()) {
    if (widget->objectName() == QStringLiteral("omasnap-save-as"))
      return qobject_cast<QFileDialog *>(widget);
  }
  return nullptr;
}
} // namespace

bool runSaveAsSmoke(QString &error) {
  const QTemporaryDir directory;
  if (!directory.isValid()) {
    error = QStringLiteral("Could not create Save As test directory");
    return false;
  }
  const QByteArray previousRecents = qgetenv("OMASNAP_RECENT_DIR");
  const auto restoreRecents = qScopeGuard([&] {
    if (previousRecents.isNull())
      qunsetenv("OMASNAP_RECENT_DIR");
    else
      qputenv("OMASNAP_RECENT_DIR", previousRecents);
  });
  qputenv("OMASNAP_RECENT_DIR", directory.filePath(QStringLiteral("recent")).toUtf8());
  const QByteArray previousStateHome = qgetenv("XDG_STATE_HOME");
  const auto restoreStateHome = qScopeGuard([&] {
    if (previousStateHome.isNull())
      qunsetenv("XDG_STATE_HOME");
    else
      qputenv("XDG_STATE_HOME", previousStateHome);
  });
  qputenv("XDG_STATE_HOME", directory.filePath(QStringLiteral("state")).toUtf8());
  const QString target = directory.filePath(QStringLiteral("chosen.png"));
  QImage original(100, 80, QImage::Format_ARGB32);
  original.fill(Qt::red);
  if (!savePngFile(original, target, error))
    return false;
  QImage replacement(100, 80, QImage::Format_ARGB32);
  replacement.fill(Qt::blue);
  if (!savePngFile(replacement, target, error) || QImage(target).convertToFormat(QImage::Format_ARGB32) != replacement) {
    error = QStringLiteral("Save As did not atomically replace existing PNG");
    return false;
  }
  if (savePngFile({}, target, error) || error.isEmpty() ||
      QImage(target).convertToFormat(QImage::Format_ARGB32) != replacement) {
    error = QStringLiteral("Failed Save As damaged the existing file");
    return false;
  }
  if (savePngFile(original, directory.path(), error) || error.isEmpty()) {
    error = QStringLiteral("Save As accepted a directory as its destination");
    return false;
  }
  error.clear();

  QStringList previews;
  const auto cleanupPreviews = qScopeGuard([&] {
    for (const QString &path : previews) {
      const PinSnapshotFile owned(path);
    }
  });
  const auto preparePreview = [&](CaptureEditor &editor) {
    editor.setProcessLauncherForTest([&](const QString &, const QStringList &args) {
      if (args.size() != 2 || args.first() != QStringLiteral("--preview"))
        return false;
      previews.push_back(args.last());
      return true;
    });
  };
  CaptureData capture;
  capture.monitor.geometry = QRect(0, 0, 800, 600);
  capture.monitor.pixelSize = QSize(1600, 1200);
  capture.monitor.scale = 2;
  capture.source = QImage(1600, 1200, QImage::Format_ARGB32);
  capture.source.fill(QColor(QStringLiteral("#354f68")));
  capture.previewSize = capture.monitor.geometry.size();
  for (const bool windowed : {false, true}) {
    CaptureEditor editor(capture, CaptureEditor::CaptureMode::File);
    preparePreview(editor);
    editor.setWindowedPresentation(windowed);
    editor.resize(800, 600);
    editor.show();
    QCoreApplication::processEvents();
    editor.beginText(QPointF(120, 160));
    auto *textEditor = editor.findChild<QPlainTextEdit *>();
    if (!textEditor) {
      error = QStringLiteral("Save As fixture has no text editor");
      return false;
    }
    textEditor->setPlainText(QStringLiteral("Keep this draft"));
    textEditor->setFocus();
    const int before = editor.operationIndex();
    const QRectF selection = editor.currentSelection();
    const qreal zoom = editor.viewZoom_;
    const QSignalSpy closed(qApp, &QGuiApplication::lastWindowClosed);
    QTest::keyClick(textEditor, Qt::Key_S,
                     Qt::ControlModifier | Qt::ShiftModifier);
    if (!waitUntil([] { return saveDialog() != nullptr; })) {
      error = QStringLiteral("Ctrl+Shift+S did not open the save chooser");
      return false;
    }
    auto *dialog = saveDialog();
    if (editor.isVisible() != windowed || !editor.busy_) {
      error = QStringLiteral("Save As did not suspend the correct presentation");
      dialog->reject();
      return false;
    }
    dialog->reject();
    if (!waitUntil([&] {
          return !editor.busy_ && editor.isVisible() && textEditor->hasFocus();
        }) ||
        closed.count() != 0 || !editor.textEditing() ||
        textEditor->toPlainText() != QStringLiteral("Keep this draft") ||
        editor.operationIndex() != before || editor.currentSelection() != selection ||
        editor.viewZoom_ != zoom) {
      error = QStringLiteral("Cancelling Save As changed the draft or document");
      return false;
    }
    // Drain deletion before looking for the next dialog.
    if (!waitUntil([] { return saveDialog() == nullptr; })) {
      error = QStringLiteral("Cancelled save chooser was not disposed");
      return false;
    }
    // QFileDialog accepts explicit non-PNG suffixes despite its name filter.
    // Even an approved overwrite must not replace that file with PNG bytes.
    const QString wrongFormat = directory.filePath(QStringLiteral("keep.jpg"));
    QFile existing(wrongFormat);
    if (!existing.open(QIODevice::WriteOnly) || existing.write("keep original") != 13) {
      error = QStringLiteral("Could not prepare Save As format fixture");
      return false;
    }
    existing.close();
    editor.saveAs();
    if (!waitUntil([] { return saveDialog() != nullptr; })) {
      error = QStringLiteral("Format fixture could not open Save As");
      return false;
    }
    dialog = saveDialog();
    dialog->setOption(QFileDialog::DontConfirmOverwrite);
    dialog->findChild<QLineEdit *>(QStringLiteral("fileNameEdit"))->setText(wrongFormat);
    QMetaObject::invokeMethod(dialog, "accept", Qt::DirectConnection);
    if (!waitUntil([&] { return !editor.busy_; }) || !editor.textEditing() ||
        textEditor->toPlainText() != QStringLiteral("Keep this draft") ||
        editor.operationIndex() != before ||
        !editor.statusForTest().contains(QStringLiteral("choose a .png")) ||
        !existing.open(QIODevice::ReadOnly) || existing.readAll() != "keep original") {
      error = QStringLiteral("Non-PNG Save As changed its destination or draft");
      return false;
    }
    existing.close();
    QTest::keyClick(QApplication::focusWidget(), Qt::Key_S,
                     Qt::ControlModifier | Qt::ShiftModifier);
    if (!waitUntil([] { return saveDialog() != nullptr; })) {
      error = QStringLiteral("Second Save As did not open");
      return false;
    }
    dialog = saveDialog();
    const QString output = directory.filePath(
        windowed ? QStringLiteral("window.png") : QStringLiteral("overlay.PNG"));
    // Enter the path as a user does; selectFile() can leave the old name in
    // the visible chooser while its asynchronous directory model reloads.
    auto *filename = dialog->findChild<QLineEdit *>(QStringLiteral("fileNameEdit"));
    if (!filename) {
      error = QStringLiteral("Save chooser has no filename input");
      dialog->reject();
      return false;
    }
    filename->selectAll();
    QTest::keyClicks(filename, windowed ? output.chopped(4) : output);
    QMetaObject::invokeMethod(dialog, "accept", Qt::DirectConnection);
    if (!waitUntil([&] { return !editor.busy_; }) || editor.isVisible() ||
        editor.textEditing() || QImage(output).convertToFormat(QImage::Format_ARGB32) !=
            editor.renderCurrentOutput().convertToFormat(QImage::Format_ARGB32) ||
        editor.saveAsDirectory_ != directory.path()) {
      error = QStringLiteral("Save As did not export the draft and close: "
                             "visible=%1 draft=%2 busy=%3 output=%4x%5 directory=%6 status=%7")
                  .arg(editor.isVisible()).arg(editor.textEditing()).arg(editor.busy_)
                  .arg(QImage(output).width()).arg(QImage(output).height())
                  .arg(editor.saveAsDirectory_, editor.statusForTest());
      return false;
    }
    const int beforeNudge = editor.operationIndex();
    CaptureData reopened;
    describeFileCapture(reopened, QImage(output), {});
    if (reopened.previewSize != (QSizeF(reopened.source.size()) / 2).toSize()) {
      error = QStringLiteral("Save As lost the capture's logical size in its standalone PNG");
      return false;
    }
    const auto recent = findRecentSnap(editor.recentId_, &error);
    const qsizetype recentCount = listRecentSnaps(false).size();
    OperationLog savedLog;
    if (!recent || !loadOperationLog(recent->logPath, savedLog, error) ||
        savedLog.index != beforeNudge || savedLog.ops.size() != beforeNudge ||
        QImage(recent->sourcePath).convertToFormat(QImage::Format_ARGB32) != capture.source) {
      error = QStringLiteral("Save As did not retain its editable capture");
      return false;
    }
    OperationLog previewLog;
    if (previews.isEmpty() ||
        !loadOperationLog(operationLogPath(previews.last()), previewLog, error) ||
        previewLog.savedPath != output || previewLog.recentId != savedLog.recentId ||
        QImage(previews.last()) != QImage(output)) {
      error = QStringLiteral("Saved preview lost its file, pixels, or capture identity");
      return false;
    }
    editor.show();
    const auto document = copyPinDocument(previews.last(), error);
    if (!document)
      return false;
    editor.setPinDocument(document);
    editor.selectedAnnotation_ = 0;
    editor.selectedAnnotations_ = {0};
    editor.nudgeSelectedAnnotation(QPointF(3, 0));
    const QString nudged = directory.filePath(
        windowed ? QStringLiteral("window-nudged.png") : QStringLiteral("overlay-nudged.png"));
    editor.saveAsToPath(nudged);
    if (!waitUntil([&] { return !editor.busy_; }) ||
        editor.operationIndex() != beforeNudge + 1 ||
        QImage(nudged).convertToFormat(QImage::Format_ARGB32) !=
            editor.renderCurrentOutput().convertToFormat(QImage::Format_ARGB32)) {
      error = QStringLiteral("Save As did not commit an immediate nudge");
      return false;
    }
    const int savedIndex = editor.operationIndex();
    OperationLog completedDocument;
    if (!loadOperationLog(operationLogPath(document->path()), completedDocument, error) ||
        completedDocument.savedPath != nudged || editor.isVisible()) {
      error = QStringLiteral("Save As did not retire the originating preview and close");
      return false;
    }
    const auto updatedRecent = findRecentSnap(editor.recentId_, &error);
    if (!updatedRecent ||
        !loadOperationLog(updatedRecent->logPath, savedLog, error) ||
        savedLog.index != savedIndex || savedLog.recentId != editor.recentId_ ||
        listRecentSnaps(false).size() != recentCount || QFile::exists(recent->sourcePath)) {
      error = QStringLiteral("Repeated Save As did not update the same recent capture");
      return false;
    }
    editor.show();
    editor.setPinDocument({});
    editor.saveAsToPath(directory.filePath(QStringLiteral("missing/file.png")));
    if (!waitUntil([&] { return !editor.busy_; }) || !editor.isVisible() ||
        editor.operationIndex() != savedIndex ||
        editor.saveAsDirectory_ != directory.path() ||
        !editor.statusForTest().contains(QStringLiteral("Could not"))) {
      error = QStringLiteral("Failed Save As changed or closed the editor");
      return false;
    }
    editor.saveAsFuture_.waitForFinished();
    if (!QFile::exists(updatedRecent->sourcePath)) {
      error = QStringLiteral("Failed Save As evicted the retained recent capture");
      return false;
    }
    const QString failedPreview = directory.filePath(QStringLiteral("preview-failed.png"));
    editor.setProcessLauncherForTest([](const QString &, const QStringList &) { return false; });
    editor.saveAsToPath(failedPreview);
    if (!waitUntil([&] { return !editor.busy_; }) || !editor.isVisible() ||
        QImage(failedPreview).isNull() ||
        !editor.statusForTest().contains(QStringLiteral("could not show its preview"))) {
      error = QStringLiteral("A failed preview launch lost its saved PNG or closed the editor");
      return false;
    }
    editor.close();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
  }
  // Under --notify, Save As announces the chosen file instead of previewing it.
  {
    qputenv("OMASNAP_NOTIFY", "1");
    const auto restoreNotify = qScopeGuard([] { qunsetenv("OMASNAP_NOTIFY"); });
    // Keep the wording English whatever this desktop's language is.
    QFile i18n(directory.filePath(QStringLiteral("omarchy-i18n")));
    if (!i18n.open(QIODevice::WriteOnly) ||
        i18n.write("#!/bin/sh\nprintf '%s' \"$1\"\n") < 0 ||
        !i18n.setPermissions(QFileDevice::ReadOwner | QFileDevice::ExeOwner))
      return false;
    i18n.close();
    const QByteArray oldPath = qgetenv("PATH");
    const auto restorePath = qScopeGuard([&] { qputenv("PATH", oldPath); });
    qputenv("PATH", directory.path().toUtf8() + ':' + oldPath);
    CaptureEditor editor(capture, CaptureEditor::CaptureMode::File);
    QStringList toast;
    bool previewed = false;
    editor.setProcessLauncherForTest([&](const QString &program, const QStringList &args) {
      if (program == QStringLiteral("omarchy-notification-send"))
        toast = args;
      else
        previewed = true;
      return true;
    });
    editor.show();
    const QString output = directory.filePath(QStringLiteral("notified.png"));
    editor.saveAsToPath(output);
    if (!waitUntil([&] { return !editor.busy_; }) || editor.isVisible() || previewed ||
        toast.isEmpty() || toast.last() != output || QImage(output).isNull()) {
      error = QStringLiteral("Save As under --notify did not announce its file: %1")
                  .arg(toast.join(QStringLiteral(" | ")));
      return false;
    }
  }
  {
    CaptureEditor editor(capture, CaptureEditor::CaptureMode::File);
    editor.show();
    // A chooser must not steal the mouse release that commits a live gesture,
    // or export before the configured backdrop has established the document.
    for (bool *pending : {&editor.dragging_, &editor.panning_,
                          &editor.configuredCustomDefaultPending_}) {
      *pending = true;
      editor.saveAs();
      if (editor.busy_ || editor.saveAsActive_) {
        error = QStringLiteral("Save As interrupted an unfinished edit");
        return false;
      }
      *pending = false;
    }
    editor.close();
  }
  // A finished worker may still have its GUI completion queued when close
  // arrives. Closing must invalidate that completion, even without destruction.
  for (const bool windowed : {false, true}) {
    CaptureEditor editor(capture, CaptureEditor::CaptureMode::File);
    preparePreview(editor);
    editor.setWindowedPresentation(windowed);
    editor.show();
    editor.saveAs();
    for (auto *watcher : editor.findChildren<QFutureWatcherBase *>())
      watcher->waitForFinished();
    editor.close();
    QCoreApplication::processEvents();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    if (saveDialog() || editor.isVisible()) {
      if (auto *dialog = saveDialog())
        dialog->reject();
      error = QStringLiteral("Closing during Save As preparation reopened UI");
      return false;
    }
    // Close while the chooser is visible, then after its rejection but before
    // deferred deletion/restoration. Neither route may resurrect the editor.
    for (const bool rejectFirst : {false, true}) {
      editor.show();
      editor.saveAs();
      if (!waitUntil([] { return saveDialog() != nullptr; })) {
        error = QStringLiteral("Close-race fixture could not open Save As");
        return false;
      }
      if (rejectFirst)
        saveDialog()->reject();
      editor.close();
      if (!waitUntil([] { return saveDialog() == nullptr; })) {
        error = QStringLiteral("Closing editor left an orphan save chooser");
        return false;
      }
      QCoreApplication::processEvents();
      if (editor.isVisible()) {
        error = QStringLiteral("Closing during Save As cancellation reopened editor");
        return false;
      }
    }
  }
  // Compositor close now routes through the editor's dismissal path. It must
  // still cancel Save As before that path checks whether the editor is busy.
  {
    CaptureEditor editor(capture, CaptureEditor::CaptureMode::File);
    editor.setWindowedPresentation(true);
    editor.show();
    editor.saveAs();
    if (!waitUntil([] { return saveDialog() != nullptr; })) {
      error = QStringLiteral("Compositor-close fixture could not open Save As");
      return false;
    }
    QCloseEvent close;
    QCoreApplication::sendEvent(editor.windowHandle(), &close);
    if (!waitUntil([&] { return !editor.isVisible() && !saveDialog(); })) {
      error = QStringLiteral("Compositor close left Save As or its editor open");
      return false;
    }
  }
  {
    auto editor = std::make_unique<CaptureEditor>(capture, CaptureEditor::CaptureMode::File);
    editor->show();
    editor->saveAs();
    for (auto *watcher : editor->findChildren<QFutureWatcherBase *>())
      watcher->waitForFinished();
    editor.reset();
    QCoreApplication::processEvents();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    if (saveDialog()) {
      saveDialog()->reject();
      error = QStringLiteral("Destroyed editor left a save chooser");
      return false;
    }
    // Accepted output owns copied pixels/state. Destruction drains it before
    // application teardown, even with its GUI completion still pending.
    editor = std::make_unique<CaptureEditor>(capture, CaptureEditor::CaptureMode::File);
    const QString output = directory.filePath(QStringLiteral("destroyed.png"));
    preparePreview(*editor);
    editor->saveAsToPath(output);
    editor.reset();
    if (QImage(output).isNull()) {
      error = QStringLiteral("Destroying editor interrupted accepted Save As output");
      return false;
    }
  }
  // Remember the last Save As folder across separate editor instances without
  // affecting regular Save, falling back to the default directory when the
  // remembered folder is removed or unwritable.
  {
    const QTemporaryDir persistenceRoot;
    if (!persistenceRoot.isValid()) {
      error = QStringLiteral("Could not create Save As persistence test directory");
      return false;
    }
    const QString stateHome = persistenceRoot.filePath(QStringLiteral("state"));
    const QString defaultDir =
        QDir::cleanPath(persistenceRoot.filePath(QStringLiteral("default-screenshots")));
    const QString customDir =
        QDir::cleanPath(persistenceRoot.filePath(QStringLiteral("custom-one")));
    const QString secondDir =
        QDir::cleanPath(persistenceRoot.filePath(QStringLiteral("custom-two")));
    if (!QDir().mkpath(defaultDir) || !QDir().mkpath(customDir) ||
        !QDir().mkpath(secondDir)) {
      error = QStringLiteral("Could not create Save As persistence fixture directories");
      return false;
    }
    const QByteArray savedStateHome = qgetenv("XDG_STATE_HOME");
    const auto restoreNestedState = qScopeGuard([&] {
      if (savedStateHome.isNull())
        qunsetenv("XDG_STATE_HOME");
      else
        qputenv("XDG_STATE_HOME", savedStateHome);
    });
    qputenv("XDG_STATE_HOME", stateHome.toUtf8());

    const QByteArray previousScreenshotDir = qgetenv("OMASNAP_SCREENSHOT_DIR");
    const auto restoreScreenshotDir = qScopeGuard([&] {
      if (previousScreenshotDir.isNull())
        qunsetenv("OMASNAP_SCREENSHOT_DIR");
      else
        qputenv("OMASNAP_SCREENSHOT_DIR", previousScreenshotDir);
    });
    qputenv("OMASNAP_SCREENSHOT_DIR", defaultDir.toUtf8());

    const auto openedSaveAsDirectory = [&](QString &openedDir,
                                           const QString &context) -> bool {
      CaptureEditor probe(capture, CaptureEditor::CaptureMode::File);
      probe.setSuppressSnapshots(true);
      probe.resize(800, 600);
      probe.show();
      QCoreApplication::processEvents();
      QTest::keyClick(&probe, Qt::Key_S, Qt::ControlModifier | Qt::ShiftModifier);
      QFileDialog *dialog = nullptr;
      if (!waitUntil([&] {
            dialog = saveDialog();
            return dialog != nullptr;
          })) {
        error = QStringLiteral("%1: Ctrl+Shift+S did not open Save As").arg(context);
        return false;
      }
      openedDir = QDir::cleanPath(dialog->directory().absolutePath());
      dialog->reject();
      if (!waitUntil([&] { return !probe.busy_ && saveDialog() == nullptr; })) {
        error = QStringLiteral("%1: Save As chooser did not close cleanly").arg(context);
        return false;
      }
      probe.close();
      QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
      return true;
    };

    QString opened;
    if (!openedSaveAsDirectory(opened, QStringLiteral("Initial Save As")))
      return false;
    if (opened != defaultDir) {
      error = QStringLiteral("Initial Save As opened %1 instead of default %2")
                  .arg(opened, defaultDir);
      return false;
    }

    const QString firstOutput = QDir(customDir).filePath(QStringLiteral("first.png"));
    {
      CaptureEditor first(capture, CaptureEditor::CaptureMode::File);
      first.setSuppressSnapshots(true);
      preparePreview(first);
      first.show();
      first.saveAsToPath(firstOutput);
      if (!waitUntil([&] { return !first.busy_; }) || first.isVisible() ||
          QImage(firstOutput).isNull() || first.saveAsDirectory_ != customDir) {
        error = QStringLiteral("Save As did not persist its first custom export");
        return false;
      }
    }

    const QString stateFile =
        QDir(QStandardPaths::writableLocation(QStandardPaths::StateLocation))
            .filePath(QStringLiteral("save-as-directory"));
    QFile recorded(stateFile);
    if (!recorded.open(QIODevice::ReadOnly) ||
        recorded.readAll() != customDir.toUtf8() + '\n') {
      error = QStringLiteral("Save As did not write its remembered directory state");
      return false;
    }
    recorded.close();

    if (!openedSaveAsDirectory(opened, QStringLiteral("Remembered Save As")))
      return false;
    if (opened != customDir) {
      error = QStringLiteral("Next CaptureEditor Save As opened %1 instead of %2")
                  .arg(opened, customDir);
      return false;
    }

    // A failed Save As must not replace the remembered folder.
    {
      CaptureEditor failed(capture, CaptureEditor::CaptureMode::File);
      failed.setSuppressSnapshots(true);
      preparePreview(failed);
      failed.show();
      failed.saveAsToPath(persistenceRoot.filePath(QStringLiteral("missing/fail.png")));
      if (!waitUntil([&] { return !failed.busy_; }) || !failed.isVisible()) {
        error = QStringLiteral("Failed Save As did not remain open");
        return false;
      }
      failed.close();
    }
    if (!openedSaveAsDirectory(opened, QStringLiteral("After failed Save As")))
      return false;
    if (opened != customDir) {
      error = QStringLiteral("Failed Save As overwrote remembered directory: %1")
                  .arg(opened);
      return false;
    }

    // Regular Save (Ctrl+S) still writes to OMASNAP_SCREENSHOT_DIR and does not
    // overwrite or reset the remembered Save As folder.
    {
      CaptureEditor regular(capture, CaptureEditor::CaptureMode::File);
      regular.setSuppressSnapshots(true);
      preparePreview(regular);
      regular.resize(800, 600);
      regular.show();
      QCoreApplication::processEvents();
      QTest::keyClick(&regular, Qt::Key_S, Qt::ControlModifier);
      regular.waitForExport();
      if (regular.isVisible()) {
        error = QStringLiteral("Regular Ctrl+S did not complete and close");
        return false;
      }
    }
    const QStringList defaultFiles =
        QDir(defaultDir).entryList({QStringLiteral("*.png")}, QDir::Files);
    const QStringList customFiles =
        QDir(customDir).entryList({QStringLiteral("*.png")}, QDir::Files);
    if (defaultFiles.size() != 1 || customFiles != QStringList{QStringLiteral("first.png")}) {
      error = QStringLiteral("Save As affected regular Save directory: default=%1 custom=%2")
                  .arg(defaultFiles.size())
                  .arg(customFiles.size());
      return false;
    }
    if (!openedSaveAsDirectory(opened, QStringLiteral("After regular Save")))
      return false;
    if (opened != customDir) {
      error = QStringLiteral("Regular Save changed remembered Save As directory to %1")
                  .arg(opened);
      return false;
    }

    // Folder names with trailing spaces round-trip across captures instead of
    // resolving to an untrimmed sibling or falling back.
    const QString siblingDir =
        QDir::cleanPath(persistenceRoot.filePath(QStringLiteral("project")));
    const QString trailingSpaceDir =
        QDir::cleanPath(persistenceRoot.filePath(QStringLiteral("project ")));
    if (!QDir().mkpath(siblingDir) || !QDir().mkpath(trailingSpaceDir)) {
      error = QStringLiteral("Could not create trailing-space Save As directory fixtures");
      return false;
    }
    const QString spacedOutput =
        QDir(trailingSpaceDir).filePath(QStringLiteral("spaced.png"));
    {
      CaptureEditor spaced(capture, CaptureEditor::CaptureMode::File);
      spaced.setSuppressSnapshots(true);
      preparePreview(spaced);
      spaced.show();
      spaced.saveAsToPath(spacedOutput);
      if (!waitUntil([&] { return !spaced.busy_; }) || spaced.isVisible() ||
          QImage(spacedOutput).isNull() ||
          spaced.saveAsDirectory_ != trailingSpaceDir) {
        error = QStringLiteral("Save As did not persist a directory with a trailing space");
        return false;
      }
    }
    {
      QFile recordedSpace(stateFile);
      if (!recordedSpace.open(QIODevice::ReadOnly) ||
          recordedSpace.readAll() != trailingSpaceDir.toUtf8() + '\n') {
        error = QStringLiteral("Save As did not preserve trailing space in state file");
        return false;
      }
    }
    if (!openedSaveAsDirectory(opened, QStringLiteral("Trailing-space Save As")))
      return false;
    if (opened != trailingSpaceDir) {
      error = QStringLiteral("Trailing-space Save As opened '%1' instead of '%2'")
                  .arg(opened, trailingSpaceDir);
      return false;
    }

    // CRLF line endings strip only the newline, preserving trailing spaces.
    {
      QFile crlfState(stateFile);
      const QByteArray bytes = trailingSpaceDir.toUtf8() + "\r\n";
      if (!crlfState.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
          crlfState.write(bytes) != bytes.size()) {
        error = QStringLiteral("Could not write CRLF trailing-space state fixture");
        return false;
      }
    }
    if (!openedSaveAsDirectory(opened, QStringLiteral("CRLF trailing-space state file")))
      return false;
    if (opened != trailingSpaceDir) {
      error = QStringLiteral("CRLF trailing-space state file opened '%1' instead of '%2'")
                  .arg(opened, trailingSpaceDir);
      return false;
    }

    // Empty and whitespace-only state files fall back to the default directory.
    for (const QByteArray &blank : {QByteArray(), QByteArray("\n"), QByteArray("   \n")}) {
      {
        QFile blankState(stateFile);
        if (!blankState.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
            blankState.write(blank) != blank.size()) {
          error = QStringLiteral("Could not write blank Save As state fixture");
          return false;
        }
      }
      if (!openedSaveAsDirectory(opened, QStringLiteral("Blank state file")))
        return false;
      if (opened != defaultDir) {
        error = QStringLiteral("Blank state file opened '%1' instead of '%2'")
                    .arg(opened, defaultDir);
        return false;
      }
    }

    // Record secondDir with a CRLF ending, verify it opens, then delete it to
    // verify fallback to the default directory.
    {
      QFile secondState(stateFile);
      const QByteArray bytes = secondDir.toUtf8() + "\r\n";
      if (!secondState.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
          secondState.write(bytes) != bytes.size()) {
        error = QStringLiteral("Could not write secondDir Save As state fixture");
        return false;
      }
    }
    if (!openedSaveAsDirectory(opened, QStringLiteral("Second remembered directory")))
      return false;
    if (opened != secondDir) {
      error = QStringLiteral("Second remembered state file opened %1 instead of %2")
                  .arg(opened, secondDir);
      return false;
    }

    // Deleting the remembered folder falls back to the default directory.
    if (!QDir(secondDir).removeRecursively()) {
      error = QStringLiteral("Could not remove remembered Save As directory fixture");
      return false;
    }
    if (!openedSaveAsDirectory(opened, QStringLiteral("Removed directory fallback")))
      return false;
    if (opened != defaultDir) {
      error = QStringLiteral("Removed remembered directory opened %1 instead of %2")
                  .arg(opened, defaultDir);
      return false;
    }

    // A regular file recorded in state also falls back to the default directory.
    const QString notADir = persistenceRoot.filePath(QStringLiteral("not-a-dir"));
    {
      QFile plainFile(notADir);
      if (!plainFile.open(QIODevice::WriteOnly) || plainFile.write("x") != 1) {
        error = QStringLiteral("Could not create non-directory fixture");
        return false;
      }
      QFile stateWriter(stateFile);
      const QByteArray bytes = notADir.toUtf8() + '\n';
      if (!stateWriter.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
          stateWriter.write(bytes) != bytes.size()) {
        error = QStringLiteral("Could not write non-directory state fixture");
        return false;
      }
    }
    if (!openedSaveAsDirectory(opened, QStringLiteral("Non-directory fallback")))
      return false;
    if (opened != defaultDir) {
      error = QStringLiteral("Non-directory state path opened %1 instead of %2")
                  .arg(opened, defaultDir);
      return false;
    }

    if (::geteuid() != 0) {
      // An unwritable remembered directory falls back to the default directory.
      const QString lockedDir =
          QDir::cleanPath(persistenceRoot.filePath(QStringLiteral("locked")));
      if (!QDir().mkpath(lockedDir)) {
        error = QStringLiteral("Could not create locked directory fixture");
        return false;
      }
      const auto restoreLockedDir = qScopeGuard([&] {
        static_cast<void>(QFile::setPermissions(
            lockedDir, QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                           QFileDevice::ExeOwner));
      });
      {
        CaptureEditor lockedEditor(capture, CaptureEditor::CaptureMode::File);
        lockedEditor.setSuppressSnapshots(true);
        preparePreview(lockedEditor);
        lockedEditor.show();
        const QString lockedOutput =
            QDir(lockedDir).filePath(QStringLiteral("before-lock.png"));
        lockedEditor.saveAsToPath(lockedOutput);
        if (!waitUntil([&] { return !lockedEditor.busy_; }) ||
            lockedEditor.isVisible() || QImage(lockedOutput).isNull()) {
          error = QStringLiteral("Could not save to locked directory fixture before chmod");
          return false;
        }
      }
      if (!QFile::setPermissions(lockedDir,
                                 QFileDevice::ReadOwner | QFileDevice::ExeOwner)) {
        error = QStringLiteral("Could not make remembered directory read-only");
        return false;
      }
      if (!openedSaveAsDirectory(opened, QStringLiteral("Unwritable directory fallback")))
        return false;
      if (opened != defaultDir) {
        error = QStringLiteral("Unwritable remembered directory opened %1 instead of %2")
                    .arg(opened, defaultDir);
        return false;
      }

      // A read-only state directory must not break Save As.
      const QString readOnlyState =
          persistenceRoot.filePath(QStringLiteral("read-only-state"));
      if (!QDir().mkpath(readOnlyState) ||
          !QFile::setPermissions(readOnlyState,
                                 QFileDevice::ReadOwner | QFileDevice::ExeOwner)) {
        error = QStringLiteral("Could not create read-only state directory fixture");
        return false;
      }
      const auto restoreReadOnlyState = qScopeGuard([&] {
        static_cast<void>(QFile::setPermissions(
            readOnlyState, QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                               QFileDevice::ExeOwner));
        qputenv("XDG_STATE_HOME", stateHome.toUtf8());
      });
      qputenv("XDG_STATE_HOME", readOnlyState.toUtf8());
      const QString readOnlyOutput =
          QDir(customDir).filePath(QStringLiteral("read-only-state.png"));
      CaptureEditor readOnlyEditor(capture, CaptureEditor::CaptureMode::File);
      readOnlyEditor.setSuppressSnapshots(true);
      preparePreview(readOnlyEditor);
      readOnlyEditor.show();
      readOnlyEditor.saveAsToPath(readOnlyOutput);
      if (!waitUntil([&] { return !readOnlyEditor.busy_; }) ||
          readOnlyEditor.isVisible() || QImage(readOnlyOutput).isNull() ||
          readOnlyEditor.saveAsDirectory_ != customDir) {
        error = QStringLiteral("Read-only state directory caused Save As to fail");
        return false;
      }
    }
  }
  return true;
}
