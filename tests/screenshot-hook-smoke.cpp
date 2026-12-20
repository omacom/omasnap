/** @fileoverview Verifies omarchy-hook screenshot-saved across all save paths. */
#include "screenshot-hook-smoke.hpp"

#include "capture.hpp"
#include "editor.hpp"
#include "output-config.hpp"
#include "pin-file.hpp"

#include <QByteArray>
#include <QColor>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QPoint>
#include <QRect>
#include <QScopeGuard>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>
#include <QVector>
#include <Qt>
#include <QtCore/qtenvironmentvariables.h>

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

bool writeExecutable(const QString &path, const QByteArray &script) {
  QFile file(path);
  if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
      file.write(script) != script.size())
    return false;
  file.close();
  return file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                             QFileDevice::ExeOwner);
}

QVector<QStringList> readHookCalls(const QString &callsDir) {
  QVector<QStringList> calls;
  const QFileInfoList entries = QDir(callsDir).entryInfoList(
      {QStringLiteral("call-*")}, QDir::Files, QDir::Name);
  for (const QFileInfo &entry : entries) {
    QFile file(entry.absoluteFilePath());
    if (!file.open(QIODevice::ReadOnly))
      continue;
    QByteArray raw = file.readAll();
    if (raw.endsWith('\0'))
      raw.chop(1);
    QStringList args;
    for (const QByteArray &part : raw.split('\0'))
      args.push_back(QString::fromUtf8(part));
    calls.push_back(std::move(args));
  }
  return calls;
}

void clearHookCalls(const QString &callsDir) {
  const QFileInfoList entries =
      QDir(callsDir).entryInfoList({QStringLiteral("call-*")}, QDir::Files);
  for (const QFileInfo &entry : entries)
    QFile::remove(entry.absoluteFilePath());
}

QStringList pngFiles(const QString &dir) {
  return QDir(dir).entryList({QStringLiteral("*.png")}, QDir::Files);
}
} // namespace

bool runScreenshotHookSmoke(QString &error) {
  const QTemporaryDir directory;
  if (!directory.isValid()) {
    error = QStringLiteral("Could not create screenshot hook test directory");
    return false;
  }

  const QByteArray oldPath = qgetenv("PATH");
  const QByteArray oldScreenshots = qgetenv("OMASNAP_SCREENSHOT_DIR");
  const QByteArray oldRecents = qgetenv("OMASNAP_RECENT_DIR");
  const QByteArray oldConfigHome = qgetenv("XDG_CONFIG_HOME");
  const QByteArray oldClipboard = qgetenv("OMASNAP_TEST_HOOK_CLIPBOARD");
  const QByteArray oldCopyFail = qgetenv("OMASNAP_TEST_COPY_FAIL");
  QStringList previews;
  const auto restore = qScopeGuard([&] {
    for (const QString &path : previews) {
      const PinSnapshotFile owned(path);
    }
    for (const auto &entry : {
             qMakePair("PATH", oldPath),
             qMakePair("OMASNAP_SCREENSHOT_DIR", oldScreenshots),
             qMakePair("OMASNAP_RECENT_DIR", oldRecents),
             qMakePair("XDG_CONFIG_HOME", oldConfigHome),
             qMakePair("OMASNAP_TEST_HOOK_CLIPBOARD", oldClipboard),
             qMakePair("OMASNAP_TEST_COPY_FAIL", oldCopyFail)}) {
      if (entry.second.isNull())
        qunsetenv(entry.first);
      else
        qputenv(entry.first, entry.second);
    }
  });

  const QString recentDir = directory.filePath(QStringLiteral("recent"));
  const QString configHome = directory.filePath(QStringLiteral("config"));
  const QString clipboardPath = directory.filePath(QStringLiteral("clipboard.png"));
  const QString emptyBinDir = directory.filePath(QStringLiteral("empty-bin"));
  const QString fakeBinDir = directory.filePath(QStringLiteral("bin"));
  const QString callsDir = QDir(fakeBinDir).filePath(QStringLiteral("hook-calls"));
  if (!QDir().mkpath(emptyBinDir) || !QDir().mkpath(fakeBinDir)) {
    error = QStringLiteral("Could not prepare isolated PATH directories");
    return false;
  }
  qputenv("OMASNAP_RECENT_DIR", recentDir.toUtf8());
  qputenv("XDG_CONFIG_HOME", configHome.toUtf8());
  qputenv("OMASNAP_TEST_HOOK_CLIPBOARD", clipboardPath.toUtf8());
  qunsetenv("OMASNAP_TEST_COPY_FAIL");

  // Direct helper checks: empty path is ignored, non-empty passes exact argv.
  {
    int calls = 0;
    QString launchedProgram;
    QStringList launchedArgs;
    const auto recorder = [&](const QString &program, const QStringList &args) {
      ++calls;
      launchedProgram = program;
      launchedArgs = args;
      return true;
    };
    runScreenshotSavedHook({}, recorder);
    const QString sample = directory.filePath(QStringLiteral("shots # ' ü/direct.png"));
    runScreenshotSavedHook(sample, recorder);
    if (calls != 1 || launchedProgram != QStringLiteral("omarchy-hook") ||
        launchedArgs != QStringList{QStringLiteral("screenshot-saved"), sample}) {
      error = QStringLiteral("runScreenshotSavedHook passed unexpected argv");
      return false;
    }
  }

  QImage small(32, 24, QImage::Format_ARGB32_Premultiplied);
  small.fill(QColor(QStringLiteral("#345678")));

  // When omarchy-hook is not installed, saves succeed silently.
  {
    if (!writeExecutable(
            QDir(emptyBinDir).filePath(QStringLiteral("omarchy-notification-send")),
            QByteArrayLiteral("#!/bin/sh\n"))) {
      error = QStringLiteral("Could not create notification stub");
      return false;
    }
    const QString missingHookDir = directory.filePath(QStringLiteral("missing-hook"));
    qputenv("PATH", emptyBinDir.toUtf8());
    qputenv("OMASNAP_SCREENSHOT_DIR", missingHookDir.toUtf8());
    runScreenshotSavedHook(directory.filePath(QStringLiteral("unused.png")));
    QString outputError;
    if (!quickOutput(small, QuickOutputMode::Save, outputError) ||
        !outputError.isEmpty() || pngFiles(missingHookDir).size() != 1) {
      error = QStringLiteral("Saving failed when omarchy-hook was absent: %1").arg(outputError);
      return false;
    }
  }

  if (!writeExecutable(
          QDir(fakeBinDir).filePath(QStringLiteral("omarchy-hook")),
          QByteArrayLiteral(
              "#!/bin/sh\n"
              "dir=\"${0%/*}/hook-calls\"\n"
              "/bin/mkdir -p \"$dir\"\n"
              "tmp=\"$dir/.tmp-$$\"\n"
              "printf '%s\\0' \"$@\" > \"$tmp\"\n"
              "n=0\n"
              "while ! /bin/ln \"$tmp\" \"$dir/call-$$-$n\" 2>/dev/null; do n=$((n + 1)); done\n"
              "/bin/rm -f \"$tmp\"\n")) ||
      !writeExecutable(
          QDir(fakeBinDir).filePath(QStringLiteral("wl-copy")),
          QByteArrayLiteral(
              "#!/bin/sh\n"
              "if [ -n \"$OMASNAP_TEST_COPY_FAIL\" ]; then echo unavailable >&2; exit 1; fi\n"
              "/bin/cat > \"$OMASNAP_TEST_HOOK_CLIPBOARD\"\n")) ||
      !writeExecutable(
          QDir(fakeBinDir).filePath(QStringLiteral("wl-paste")),
          QByteArrayLiteral("#!/bin/sh\n/bin/cat \"$OMASNAP_TEST_HOOK_CLIPBOARD\"\n")) ||
      !writeExecutable(
          QDir(fakeBinDir).filePath(QStringLiteral("omarchy-notification-send")),
          QByteArrayLiteral("#!/bin/sh\n"))) {
    error = QStringLiteral("Could not create isolated hook test commands");
    return false;
  }
  qputenv("PATH", fakeBinDir.toUtf8());

  const auto expectSingleHook = [&](const QString &expectedPath,
                                    const QString &context) {
    if (!QTest::qWaitFor([&] { return !readHookCalls(callsDir).isEmpty(); }, 3000)) {
      error = QStringLiteral("%1 did not run omarchy-hook").arg(context);
      return false;
    }
    QTest::qWait(60);
    const QVector<QStringList> calls = readHookCalls(callsDir);
    clearHookCalls(callsDir);
    const QStringList expected{QStringLiteral("screenshot-saved"), expectedPath};
    if (calls.size() != 1 || calls.constFirst() != expected) {
      error = QStringLiteral("%1 ran omarchy-hook %2 times (expected 1 for %3)")
                  .arg(context)
                  .arg(calls.size())
                  .arg(expectedPath);
      return false;
    }
    return true;
  };
  const auto expectNoHook = [&](const QString &context) {
    QTest::qWait(80);
    const QVector<QStringList> calls = readHookCalls(callsDir);
    if (!calls.isEmpty()) {
      clearHookCalls(callsDir);
      error = QStringLiteral("%1 unexpectedly ran omarchy-hook (%2 calls)")
                  .arg(context)
                  .arg(calls.size());
      return false;
    }
    return true;
  };

  // quickOutput: Copy and failed outputs never fire; Save and Both fire once.
  {
    const QString dir = directory.filePath(QStringLiteral("quick-copy"));
    qputenv("OMASNAP_SCREENSHOT_DIR", dir.toUtf8());
    QString outputError;
    if (!quickOutput(small, QuickOutputMode::Copy, outputError) ||
        !pngFiles(dir).isEmpty() ||
        !expectNoHook(QStringLiteral("quickOutput(Copy)")))
      return false;
    if (quickOutput({}, QuickOutputMode::Save, outputError) ||
        !expectNoHook(QStringLiteral("quickOutput(empty)")))
      return false;
    qputenv("OMASNAP_TEST_COPY_FAIL", "1");
    const bool failedBoth = quickOutput(small, QuickOutputMode::Both, outputError);
    qunsetenv("OMASNAP_TEST_COPY_FAIL");
    if (failedBoth || !pngFiles(dir).isEmpty() ||
        !expectNoHook(QStringLiteral("Failed quickOutput(Both)")))
      return false;
  }
  for (const QuickOutputMode mode : {QuickOutputMode::Save, QuickOutputMode::Both}) {
    const QString dir = directory.filePath(
        mode == QuickOutputMode::Save ? QStringLiteral("quick-save")
                                      : QStringLiteral("quick-both"));
    qputenv("OMASNAP_SCREENSHOT_DIR", dir.toUtf8());
    QString outputError;
    if (!quickOutput(small, mode, outputError) || !outputError.isEmpty()) {
      error = QStringLiteral("quickOutput failed: %1").arg(outputError);
      return false;
    }
    const QStringList files = pngFiles(dir);
    if (files.size() != 1) {
      error = QStringLiteral("quickOutput did not write exactly one PNG");
      return false;
    }
    if (!expectSingleHook(QDir(dir).filePath(files.constFirst()),
                          mode == QuickOutputMode::Save
                              ? QStringLiteral("quickOutput(Save)")
                              : QStringLiteral("quickOutput(Both)")))
      return false;
  }

  CaptureData capture;
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#354f68")));
  capture.previewSize = {800, 600};

  const auto attachLauncher = [&](CaptureEditor &editor) {
    editor.setProcessLauncherForTest(
        [&](const QString &program, const QStringList &args) {
          if (args.size() == 2 &&
              (args.first() == QStringLiteral("--preview") ||
               args.first() == QStringLiteral("--pin"))) {
            previews.push_back(args.last());
            return true;
          }
          return program == QStringLiteral("omarchy-notification-send");
        });
  };
  const auto selectRegion = [](CaptureEditor &editor) {
    editor.resize(800, 600);
    editor.show();
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, {100, 100});
    QTest::mouseMove(&editor, {400, 300});
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, {400, 300});
    editor.waitForExport();
  };

  // Fresh capture autosave ON fires once; autosave OFF does not fire.
  {
    const QString dir = directory.filePath(QStringLiteral("autosave-on"));
    qputenv("OMASNAP_SCREENSHOT_DIR", dir.toUtf8());
    {
      CaptureEditor editor(capture, CaptureEditor::CaptureMode::Region,
                           QuickOutputMode::CopyAndPreview);
      attachLauncher(editor);
      selectRegion(editor);
    }
    const QStringList files = pngFiles(dir);
    if (files.size() != 1) {
      error = QStringLiteral("Autosave capture did not save exactly one PNG");
      return false;
    }
    if (!expectSingleHook(QDir(dir).filePath(files.constFirst()),
                          QStringLiteral("Autosave capture")))
      return false;
  }
  {
    const QString dir = directory.filePath(QStringLiteral("autosave-off"));
    qputenv("OMASNAP_SCREENSHOT_DIR", dir.toUtf8());
    const QString configPath = defaultConfigPath();
    if (!QDir().mkpath(QFileInfo(configPath).absolutePath()))
      return false;
    QFile config(configPath);
    if (!config.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
        config.write("[output]\nautosave = false\n") < 0)
      return false;
    config.close();
    const auto removeConfig = qScopeGuard([&] { QFile::remove(configPath); });
    {
      CaptureEditor editor(capture, CaptureEditor::CaptureMode::Region,
                           QuickOutputMode::CopyAndPreview);
      attachLauncher(editor);
      selectRegion(editor);
    }
    if (!pngFiles(dir).isEmpty() ||
        !expectNoHook(QStringLiteral("Autosave-off capture")))
      return false;
  }

  // Explicit quick capture modes through CaptureEditor.
  for (const QuickOutputMode mode : {QuickOutputMode::Copy,
                                     QuickOutputMode::Save,
                                     QuickOutputMode::Both}) {
    const QString dir = directory.filePath(
        QStringLiteral("editor-quick-%1").arg(static_cast<int>(mode)));
    qputenv("OMASNAP_SCREENSHOT_DIR", dir.toUtf8());
    {
      CaptureEditor editor(capture, CaptureEditor::CaptureMode::Region, mode);
      attachLauncher(editor);
      selectRegion(editor);
    }
    const QStringList files = pngFiles(dir);
    if (mode == QuickOutputMode::Copy) {
      if (!files.isEmpty() || !expectNoHook(QStringLiteral("Quick --copy capture")))
        return false;
    } else {
      if (files.size() != 1) {
        error = QStringLiteral("Quick editor save mode did not write one PNG");
        return false;
      }
      if (!expectSingleHook(QDir(dir).filePath(files.constFirst()),
                            mode == QuickOutputMode::Save
                                ? QStringLiteral("Quick --save capture")
                                : QStringLiteral("Quick --copy --save capture")))
        return false;
    }
  }

  // Editor working snapshot, recents, Esc dismiss, Copy, and Pin never fire.
  {
    const QString dir = directory.filePath(QStringLiteral("editor-non-save"));
    qputenv("OMASNAP_SCREENSHOT_DIR", dir.toUtf8());
    {
      CaptureEditor editor(capture, CaptureEditor::CaptureMode::File);
      attachLauncher(editor);
      editor.resize(800, 600);
      editor.show();
      QCoreApplication::processEvents();
      if (!editor.waitForSnapshot()) {
        error = QStringLiteral("Working snapshot did not finish");
        return false;
      }
      QTest::keyClick(&editor, Qt::Key_Escape);
      if (!QTest::qWaitFor([&] { return !editor.isVisible(); }, 3000)) {
        error = QStringLiteral("Esc did not dismiss editor");
        return false;
      }
    }
    if (!expectNoHook(QStringLiteral("Working snapshot and Esc dismiss")))
      return false;

    {
      CaptureEditor editor(capture, CaptureEditor::CaptureMode::File);
      attachLauncher(editor);
      editor.resize(800, 600);
      editor.show();
      QCoreApplication::processEvents();
      QTest::keyClick(&editor, Qt::Key_C, Qt::ControlModifier);
      editor.waitForExport();
    }
    if (!pngFiles(dir).isEmpty() ||
        !expectNoHook(QStringLiteral("Editor Ctrl+C")))
      return false;

    {
      CaptureEditor editor(capture, CaptureEditor::CaptureMode::File);
      attachLauncher(editor);
      editor.resize(800, 600);
      editor.show();
      QCoreApplication::processEvents();
      QTest::keyClick(&editor, Qt::Key_P, Qt::ControlModifier);
      if (!QTest::qWaitFor([&] { return !editor.isVisible(); }, 3000)) {
        error = QStringLiteral("Ctrl+P did not pin and close editor");
        return false;
      }
    }
    if (!pngFiles(dir).isEmpty() ||
        !expectNoHook(QStringLiteral("Editor Ctrl+P")))
      return false;
  }

  // Editor Ctrl+S and Enter each fire once with the saved screenshot path.
  for (const Qt::Key key : {Qt::Key_S, Qt::Key_Return}) {
    const QString dir = directory.filePath(
        key == Qt::Key_S ? QStringLiteral("editor-save")
                         : QStringLiteral("editor-enter"));
    qputenv("OMASNAP_SCREENSHOT_DIR", dir.toUtf8());
    {
      CaptureEditor editor(capture, CaptureEditor::CaptureMode::File);
      attachLauncher(editor);
      editor.resize(800, 600);
      editor.show();
      QCoreApplication::processEvents();
      QTest::keyClick(&editor, key,
                      key == Qt::Key_S ? Qt::ControlModifier : Qt::NoModifier);
      editor.waitForExport();
    }
    const QStringList files = pngFiles(dir);
    if (files.size() != 1) {
      error = QStringLiteral("Editor save did not write exactly one PNG");
      return false;
    }
    if (!expectSingleHook(QDir(dir).filePath(files.constFirst()),
                          key == Qt::Key_S ? QStringLiteral("Editor Ctrl+S")
                                           : QStringLiteral("Editor Enter")))
      return false;
  }

  // Editor Save As fires once on success and never on failure.
  {
    const QString chosen = directory.filePath(QStringLiteral("save as # ' ü.png"));
    CaptureEditor editor(capture, CaptureEditor::CaptureMode::File);
    attachLauncher(editor);
    editor.resize(800, 600);
    editor.show();
    QCoreApplication::processEvents();
    editor.saveAsToPath(directory.filePath(QStringLiteral("missing/file.png")));
    if (!waitUntil([&] { return !editor.busy_; }) || !editor.isVisible()) {
      error = QStringLiteral("Failed Save As did not stay open");
      return false;
    }
    editor.saveAsFuture_.waitForFinished();
    if (!expectNoHook(QStringLiteral("Failed Save As")))
      return false;

    editor.saveAsToPath(chosen);
    if (!waitUntil([&] { return !editor.busy_; }) || editor.isVisible() ||
        QImage(chosen).isNull()) {
      error = QStringLiteral("Save As did not write its target PNG");
      return false;
    }
    editor.saveAsFuture_.waitForFinished();
    if (!expectSingleHook(chosen, QStringLiteral("Editor Save As")))
      return false;
  }

  return true;
}
