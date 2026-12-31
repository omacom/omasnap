/** @fileoverview Nonblocking Save As for overlay and windowed editors. */
#include "editor.hpp"
#include "capture.hpp"
#include "overlay-chrome.hpp"
#include "pin.hpp"
#include "recent-snaps.hpp"
#include "pin-file.hpp"

#include <LayerShellQt/Window>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QGuiApplication>
#include <QIODevice>
#include <QObject>
#include <QProcess>
#include <QPromise>
#include <QSaveFile>
#include <QStandardPaths>
#include <QString>
#include <QTimer>
#include <Qt>
#include <QtTypes>
#include <QtLogging>
#include <QtConcurrent/QtConcurrentRun>

#include <unistd.h>

namespace {
constexpr qint64 kMaxSaveAsStateBytes = 16 * 1024;

QString saveAsDirectoryStatePath() {
  const QString state =
      QStandardPaths::writableLocation(QStandardPaths::StateLocation);
  return state.isEmpty()
             ? QString()
             : QDir(state).filePath(QStringLiteral("save-as-directory"));
}

QString usableSaveAsDirectory(const QString &directory) {
  if (directory.isEmpty() || !QDir::isAbsolutePath(directory))
    return {};
  const QString clean = QDir::cleanPath(directory);
  const QFileInfo info(clean);
  if (!info.exists() || !info.isDir() || !info.isWritable())
    return {};
  const QByteArray encoded = QFile::encodeName(clean);
  if (::access(encoded.constData(), W_OK | X_OK) != 0)
    return {};
  return clean;
}

QString loadRememberedSaveAsDirectory() {
  const QString statePath = saveAsDirectoryStatePath();
  if (statePath.isEmpty())
    return {};
  QFile file(statePath);
  if (!file.open(QIODevice::ReadOnly))
    return {};
  QByteArray raw = file.read(kMaxSaveAsStateBytes + 1);
  if (raw.size() > kMaxSaveAsStateBytes || raw.contains('\0'))
    return {};
  if (raw.endsWith('\n')) {
    raw.chop(1);
    if (raw.endsWith('\r'))
      raw.chop(1);
  }
  return QString::fromUtf8(raw);
}

void rememberSaveAsDirectory(const QString &directory) {
  const QString clean = QDir::cleanPath(directory);
  if (clean.isEmpty() || !QDir::isAbsolutePath(clean))
    return;
  const QString statePath = saveAsDirectoryStatePath();
  if (statePath.isEmpty())
    return;
  const QString stateDirectory = QFileInfo(statePath).path();
  if (!QDir().mkpath(stateDirectory)) {
    qWarning("Could not create Save As state directory: %s",
             qPrintable(stateDirectory));
    return;
  }
  QSaveFile file(statePath);
  file.setDirectWriteFallback(false);
  const QByteArray payload = clean.toUtf8() + '\n';
  if (!file.open(QIODevice::WriteOnly) ||
      !file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)) {
    qWarning("Could not remember Save As directory: %s",
             qPrintable(file.errorString()));
    return;
  }
  if (file.write(payload) != payload.size()) {
    file.cancelWriting();
    qWarning("Could not remember Save As directory: %s",
             qPrintable(file.errorString()));
    return;
  }
  if (!file.commit()) {
    qWarning("Could not remember Save As directory: %s",
             qPrintable(file.errorString()));
  }
}

void prepareSaveAsWindow() {
  if (isNiriSession())
    return;
  // The overlay has no xdg-shell parent for its chooser. Without a rule,
  // Hyprland tiles the independent dialog and rearranges the user's windows.
  // Register before mapping, on the same worker that prepares the filename.
  QProcess process;
  process.start(QStringLiteral("hyprctl"),
                {QStringLiteral("eval"),
                 QStringLiteral("hl.window_rule({ name = \"omasnap-save-as\", "
                                "match = { class = \"^omasnap$\", "
                                "title = \"^Save screenshot as$\" }, "
                                "float = true, center = true, opacity = 1 })")});
  if (!process.waitForFinished(500)) {
    process.kill();
    process.waitForFinished(500);
    qWarning("Could not configure the floating Save As window");
  } else if (process.exitStatus() != QProcess::NormalExit ||
             process.exitCode() != 0 ||
             process.readAllStandardOutput().contains("error")) {
    qWarning("Could not configure the floating Save As window");
  }
}
} // namespace

void CaptureEditor::cancelSaveAs() {
  // QObject stays alive after close(), and destruction can drain queued events.
  // Invalidate every continuation before closing the independent chooser.
  ++saveAsRequest_;
  if (saveAsActive_) {
    saveAsActive_ = false;
    busy_ = false;
  }
  if (saveAsDialog_) {
    saveAsDialog_->reject();
    saveAsDialog_->deleteLater();
    saveAsDialog_.clear();
  }
}

void CaptureEditor::saveAs() {
  if (busy_ || dragging_ || panning_ || configuredCustomDefaultPending_ ||
      phase_ != Phase::Edit || selection_.isEmpty())
    return;
  busy_ = true;
  saveAsActive_ = true;
  const quint64 request = ++saveAsRequest_;
  setStatus(QStringLiteral("Choosing a save destination…"));
  const QString appSlug =
      appFilenameSlug(dominantAppClass(capture_.windows, selection_));
  auto *watcher = new QFutureWatcher<QString>(this);
  connect(watcher, &QFutureWatcher<QString>::finished, this, [this, watcher, request] {
    const QString suggested = watcher->result();
    watcher->deleteLater();
    if (request == saveAsRequest_)
      showSaveAsDialog(suggested);
  });
  const bool wayland = QGuiApplication::platformName() == QStringLiteral("wayland");
  watcher->setFuture(QtConcurrent::run([appSlug, directory = saveAsDirectory_, wayland] {
    if (wayland)
      prepareSaveAsWindow();
    const QString suggested = suggestedScreenshotPath(appSlug);
    QString targetDirectory = usableSaveAsDirectory(directory);
    if (targetDirectory.isEmpty())
      targetDirectory = usableSaveAsDirectory(loadRememberedSaveAsDirectory());
    return targetDirectory.isEmpty()
               ? suggested
               : QDir(targetDirectory).filePath(QFileInfo(suggested).fileName());
  }));
}

void CaptureEditor::showSaveAsDialog(const QString &suggested) {
  // A normal dialog cannot appear above an exclusive layer-shell overlay.
  // Keep it independent of that hidden widget so Wayland can map/focus it.
  auto *dialog = new QFileDialog(windowedPresentation_ ? this : nullptr,
                                 QStringLiteral("Save screenshot as"), suggested,
                                 QStringLiteral("PNG image (*.png)"));
  saveAsDialog_ = dialog;
  const quint64 request = saveAsRequest_;
  dialog->setObjectName(QStringLiteral("omasnap-save-as"));
  dialog->setScreen(screen());
  dialog->setFont(chromeFont(13));
  dialog->resize(760, 520);
  dialog->setAttribute(Qt::WA_DeleteOnClose);
  // The overlay is hidden until the chooser has finished closing.
  dialog->setAttribute(Qt::WA_QuitOnClose, false);
  dialog->setOption(QFileDialog::DontUseNativeDialog);
  dialog->setAcceptMode(QFileDialog::AcceptSave);
  dialog->setFileMode(QFileDialog::AnyFile);
  dialog->setDefaultSuffix(QStringLiteral("png"));
  dialog->setWindowModality(Qt::ApplicationModal);
  connect(this, &QObject::destroyed, dialog, &QObject::deleteLater);
  connect(dialog, &QDialog::finished, this, [this, dialog, request](int result) {
    if (request != saveAsRequest_)
      return;
    const QString path = result == QDialog::Accepted
                             ? dialog->selectedFiles().value(0)
                             : QString();
    // The chooser's xdg-shell unmap and modal focus teardown must complete
    // before the exclusive layer returns, otherwise Hyprland can hand focus
    // back to the underlying client after the overlay has already mapped.
    connect(dialog, &QObject::destroyed, this, [this, path, request] {
      QTimer::singleShot(0, this, [this, path, request] {
        if (request != saveAsRequest_)
          return;
        if (!windowedPresentation_) {
          if (layer_)
            layer_->setKeyboardInteractivity(
                LayerShellQt::Window::KeyboardInteractivityExclusive);
          show();
        }
        raise();
        activateWindow();
        restoreSaveAsFocus();
        if (path.isEmpty()) {
          saveAsActive_ = false;
          busy_ = false;
          setStatus(QStringLiteral("Save As cancelled"));
          return;
        }
        // The chooser's filter/default suffix does not prevent an explicit
        // .jpg name. Never write PNG bytes under another format's extension.
        if (QFileInfo(path).suffix().compare(QStringLiteral("png"),
                                            Qt::CaseInsensitive) != 0) {
          saveAsActive_ = false;
          busy_ = false;
          setStatus(QStringLiteral("Save As only writes PNG; choose a .png filename"));
          return;
        }
        // Only accepting output commits a text draft; cancelling the chooser
        // preserves both its content and the operation-log cursor.
        if (textEditing())
          acceptText();
        saveAsToPath(path);
      });
    });
    dialog->deleteLater();
  });
  if (!windowedPresentation_) {
    if (layer_)
      layer_->setKeyboardInteractivity(
          LayerShellQt::Window::KeyboardInteractivityNone);
    hide();
  }
  dialog->open();
}

void CaptureEditor::saveAsToPath(const QString &path) {
  if (dragging_ || panning_ || configuredCustomDefaultPending_)
    return;
  endNudgeRun();
  busy_ = true;
  saveAsActive_ = true;
  const quint64 request = saveAsRequest_;
  setStatus(QStringLiteral("Saving screenshot…"));
  auto *watcher = new QFutureWatcher<SaveAsResult>(this);
  connect(watcher, &QFutureWatcher<SaveAsResult>::resultReadyAt, this,
          [this, watcher, request] {
    const SaveAsResult result = watcher->result();
    watcher->deleteLater();
    if (request != saveAsRequest_)
      return;
    saveAsActive_ = false;
    busy_ = false;
    if (result.saved)
      saveAsDirectory_ = result.directory;
    if (!result.error.isEmpty()) {
      setStatus(result.error);
      return;
    }
    close();
  });
  saveAsFuture_ = QtConcurrent::run(
      [capture = capture_, selection = selection_, annotations = annotations_,
       background = backgroundStyle_, shadow = imageShadow_,
       boundary = canvasBoundaryMode_, backdrop = customBackdrop_,
       source = pristineSource_, log = currentOperationLog(),
       previous = editingRecent_, document = pinDocument_,
       launcher = processLauncher_, path](QPromise<SaveAsResult> &completion) {
    RecentSnapWriter recent(log.recentId);
    const QImage image = renderCapture(capture, selection, annotations,
                                       background, shadow, boundary, backdrop);
    SaveAsResult result;
    result.saved = savePngFile(image, path, result.error);
    if (result.saved) {
      result.directory = QFileInfo(path).absolutePath();
      rememberSaveAsDirectory(result.directory);
      // Without --notify, the saved file keeps its timed preview.
      bool announced = true;
      if (notifySavedCaptures()) {
        sendCaptureNotification(QStringLiteral("Screenshot saved"), path,
                                log.recentId, launcher);
      } else if (launchPinnedCapture(
                     image, renderedCaptureLogicalSize(capture, image.size()), false,
                     PinLifetime::Timed, result.error, launcher, log.recentId, path)
                     .isEmpty()) {
        announced = false;
        result.error = QStringLiteral("Saved to %1, but could not show its preview: %2")
                           .arg(path, result.error);
      }
      if (announced && document)
        document->finishSavedPreview(log, path);
    }
    // Close as soon as the file is announced; retain the editable source and
    // log afterward, just as other completed captures do. Skip retention when
    // writing the file failed so an earlier recent entry is not evicted while
    // the editor stays open for retry.
    completion.addResult(result);
    if (!result.saved)
      return;
    QString recentError;
    if (!recent.record(source, log, image, recentError,
                       previous ? &*previous : nullptr))
      qWarning("Could not retain Save As capture: %s", qPrintable(recentError));
  });
  watcher->setFuture(saveAsFuture_);
}
