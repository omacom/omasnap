/** @fileoverview Logical export sizing and real editor Copy/Save regression. */
#include "output-image-smoke.hpp"

#include "capture.hpp"
#include "editor.hpp"
#include "output-config.hpp"
#include "output-image.hpp"
#include "pin-file.hpp"
#include "png.hpp"
#include "recent-snaps.hpp"

#include <QApplication>
#include <QByteArray>
#include <QColor>
#include <QDir>
#include <QFile>
#include <QFileDevice>
#include <QImage>
#include <QScopeGuard>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QtCore/qnamespace.h>
#include <QtCore/qnumeric.h>
#include <QtCore/qtenvironmentvariables.h>
#include <QtCore/qtypes.h>
#include <QtTest/QTest>
#include <QtTest/qtestkeyboard.h>
#include <QtTest/qtestmouse.h>

#include <array>
#include <cstddef>
#include <utility>

namespace {
bool writeFile(const QString &path, const QByteArray &contents) {
  QFile file(path);
  return file.open(QIODevice::WriteOnly) &&
         file.write(contents) == contents.size();
}
} // namespace

bool runOutputImageSmoke(QApplication &application, const QString &outputRoot,
                         QString &error) {
  error = QStringLiteral("Logical output smoke failed");
  const QTemporaryDir directory;
  if (!directory.isValid())
    return false;
  const std::array variables = {"XDG_CONFIG_HOME", "OMASNAP_SCREENSHOT_DIR",
                                "OMASNAP_TEST_OUTPUT_PNG", "OMASNAP_RECENT_DIR",
                                "PATH"};
  std::array<QByteArray, variables.size()> previous;
  for (std::size_t i = 0; i < variables.size(); ++i)
    previous[i] = qgetenv(variables[i]);
  const auto restore = qScopeGuard([&] {
    for (std::size_t i = 0; i < variables.size(); ++i) {
      if (previous[i].isNull())
        qunsetenv(variables[i]);
      else
        qputenv(variables[i], previous[i]);
    }
  });
  qputenv("XDG_CONFIG_HOME", directory.path().toUtf8());
  if (!defaultConfigPath().startsWith(directory.path() + '/'))
    return false;
  QDir().mkpath(directory.filePath(QStringLiteral("omasnap")));
  QImage image(601, 303, QImage::Format_ARGB32_Premultiplied);
  image.fill(Qt::transparent);
  image.setPixelColor(200, 100, Qt::red);
  setPngLogicalSize(image, {301, 152});
  if (loadOutputConfig(defaultConfigPath()).logicalSize ||
      prepareOutputImage(image, {301, 152}, false) != image)
    return false;
  for (const QByteArray &value : {QByteArray("false"), QByteArray("invalid")}) {
    if (!writeFile(defaultConfigPath(),
                   "[output]\nlogical_size=" + value + '\n') ||
        loadOutputConfig(defaultConfigPath()).logicalSize)
      return false;
  }
  if (!writeFile(defaultConfigPath(), "[output]\nlogical_size=true\n") ||
      !loadOutputConfig(defaultConfigPath()).logicalSize)
    return false;
  // Downsampling must never reintroduce source positions hidden by redaction.
  // Mosaic intentionally keeps aggregate colors, so rearrange equal counts.
  for (const RedactionStyle style :
       {RedactionStyle::Solid, RedactionStyle::Pixelate}) {
    CaptureData capture;
    capture.monitor.scale = 1.5;
    capture.previewSize = QSize(80, 60);
    capture.source = QImage(120, 90, QImage::Format_RGB32);
    capture.source.fill(Qt::white);
    Annotation redact;
    redact.kind = Annotation::Kind::Redaction;
    redact.start = QPointF(10, 10);
    redact.end = QPointF(30, 30);
    redact.redactionStyle = style;
    redact.redactionSeed = 42;
    const QRectF selection(QPointF(), capture.previewSize);
    for (int y = 20; y < 40; ++y)
      for (int x = 20; x < 30; ++x)
        capture.source.setPixelColor(x, y, Qt::red);
    const QImage before = prepareOutputImage(
        renderCapture(capture, selection, {redact}, BackgroundStyle::None),
        capture.previewSize, true);
    for (int y = 20; y < 40; ++y)
      for (int x = 20; x < 40; ++x)
        capture.source.setPixelColor(x, y, x < 30 ? Qt::white : Qt::red);
    const QImage after = prepareOutputImage(
        renderCapture(capture, selection, {redact}, BackgroundStyle::None),
        capture.previewSize, true);
    if (before.size() != capture.previewSize || before != after) {
      error = QStringLiteral("Logical export leaked redacted source pixels");
      return false;
    }
  }
  // A standalone, untagged image has no capture scale, regardless of DPI.
  QImage imported(601, 303, QImage::Format_RGB32);
  imported.fill(Qt::white);
  imported.setDotsPerMeterX(11811);
  imported.setDotsPerMeterY(11811);
  CaptureData file;
  describeFileCapture(file, imported, {});
  if (file.previewSize != imported.size() ||
      prepareOutputImage(imported, file.previewSize, true) != imported)
    return false;

  // A 2× capture at 144 DPI must print at the same size after downsizing.
  QImage tagged(800, 600, QImage::Format_RGB32);
  tagged.fill(Qt::cyan);
  tagged.setDotsPerMeterX(5669);
  tagged.setDotsPerMeterY(5669);
  setPngLogicalSize(tagged, {400, 300});
  const QImage resized = prepareOutputImage(tagged, {400, 300}, true);
  if (resized.dotsPerMeterX() != 2835 || resized.dotsPerMeterY() != 2835 ||
      prepareOutputImage(resized, pngLogicalSize(resized), true).size() !=
          resized.size()) {
    error = QStringLiteral(
        "Logical export changed the print size or resized twice");
    return false;
  }

  // Exercise both destinations through the editor's actual asynchronous export.
  // Stubs keep the test independent of the user's clipboard and notifications.
  for (const auto &[name, script] : std::array{
           std::pair{"wl-copy",
                     "#!/bin/sh\ncat > \"$OMASNAP_TEST_OUTPUT_PNG\"\n"},
           std::pair{"wl-paste",
                     "#!/bin/sh\ncat \"$OMASNAP_TEST_OUTPUT_PNG\"\n"},
           std::pair{"omarchy-notification-send", "#!/bin/sh\nexit 0\n"}}) {
    const QString path = directory.filePath(QString::fromLatin1(name));
    if (!writeFile(path, script) ||
        !QFile::setPermissions(path, QFileDevice::ReadOwner |
                                         QFileDevice::WriteOwner |
                                         QFileDevice::ExeOwner))
      return false;
  }
  qputenv("PATH", directory.path().toUtf8() + ':' + qgetenv("PATH"));
  const QString clipboard = directory.filePath(QStringLiteral("clipboard.png"));
  qputenv("OMASNAP_TEST_OUTPUT_PNG", clipboard.toUtf8());
  // Quick output must resize the shared PNG without downsampling the
  // recent document or losing its logical size.
  // 601 px rounds to 150 at 4×. The untrusted PNG size validator must
  // still reject 601 / 150 even though this trusted capture can export it.
  if (logicalScaleAllowed(image.size(), {150, 76}))
    return false;
  for (const qreal scale : {1.5, 2.0, 4.0}) {
    const QString savedDir =
        directory.filePath(QStringLiteral("quick-%1").arg(scale));
    qputenv("OMASNAP_SCREENSHOT_DIR", savedDir.toUtf8());
    qputenv("OMASNAP_RECENT_DIR",
            (savedDir + QStringLiteral("/recents")).toUtf8());
    const QSize logical(qRound(image.width() / scale),
                        qRound(image.height() / scale));
    if (!quickOutput(image, QuickOutputMode::Both, error, logical))
      return false;
    const auto files =
        QDir(savedDir).entryList({QStringLiteral("*.png")}, QDir::Files);
    const auto recents = listRecentSnaps();
    OperationLog log;
    if (QImage(clipboard).size() != logical) {
      error =
          QStringLiteral("Quick copy ignored logical size at %1×").arg(scale);
      return false;
    }
    if (files.size() != 1 ||
        QImage(QDir(savedDir).filePath(files.first())) != QImage(clipboard) ||
        recents.size() != 1 ||
        !loadOperationLog(recents.first().logPath, log, error) ||
        log.previewSize != logical || log.recentId.isEmpty() ||
        QImage(recents.first().sourcePath)
                .convertToFormat(QImage::Format_ARGB32) !=
            image.convertToFormat(QImage::Format_ARGB32)) {
      error = QStringLiteral(
          "Logical quick output changed its native recent document");
      return false;
    }
  }
  QStringList previews;
  const auto cleanup = qScopeGuard([&] {
    for (const QString &path : previews) {
      const PinSnapshotFile owned(path);
    }
  });
  const auto preparePreview = [&](CaptureEditor &editor) {
    editor.setProcessLauncherForTest(
        [&](const QString &, const QStringList &args) {
          if (args.size() != 2 || args.first() != QStringLiteral("--preview"))
            return false;
          previews.push_back(args.last());
          return true;
        });
  };
  // A 904 px buffer at 1.5× is presented at 603 logical pixels. Using
  // 904/603 on reopen would round a 452 px crop to 302 instead of 301.
  {
    const QString folder = directory.filePath(QStringLiteral("roundtrip"));
    qputenv("OMASNAP_SCREENSHOT_DIR", folder.toUtf8());
    qputenv("OMASNAP_RECENT_DIR", (folder + "/recents").toUtf8());
    CaptureData capture;
    capture.monitor.scale = 1.5;
    capture.previewSize = {603, 400};
    capture.monitor.geometry = QRect(QPoint(), capture.previewSize);
    capture.source = QImage(904, 600, QImage::Format_RGB32);
    capture.source.fill(Qt::blue);
    capture.monitor.pixelSize = capture.source.size();
    CaptureEditor first(capture, CaptureEditor::CaptureMode::Region);
    preparePreview(first);
    first.resize(capture.previewSize);
    first.show();
    application.processEvents();
    QTest::mousePress(&first, Qt::LeftButton, Qt::NoModifier, {101, 140});
    QTest::mouseRelease(&first, Qt::LeftButton, Qt::NoModifier, {402, 260});
    QTest::keyClick(&first, Qt::Key_Return);
    first.waitForExport();
    const QImage original(clipboard);
    const auto recents = listRecentSnaps();
    OperationLog log;
    if (original.size() != QSize(301, 120) || recents.size() != 1 ||
        !loadOperationLog(recents.first().logPath, log, error)) {
      error = QStringLiteral("Unexpected first logical export %1 × %2")
                  .arg(original.width())
                  .arg(original.height());
      return false;
    }
    CaptureData reopened;
    describeFileCapture(reopened, QImage(recents.first().sourcePath), log);
    if (!captureForOutput(reopened, false).preserveSourceResolution ||
        captureForOutput(reopened, true).monitor.scale != 1.5) {
      error = QStringLiteral("Original scale escaped the logical export path");
      return false;
    }
    for (const qreal invalid : {0.0, 1.25, 5.0}) {
      OperationLog modified = log;
      modified.captureScale = invalid;
      CaptureData untrusted;
      describeFileCapture(untrusted, reopened.source, modified);
      if (!captureForOutput(untrusted, true).preserveSourceResolution) {
        error = QStringLiteral("Accepted an inconsistent saved display scale");
        return false;
      }
    }
    CaptureEditor second(reopened, CaptureEditor::CaptureMode::File,
                         QuickOutputMode::None, log);
    preparePreview(second);
    second.resize(capture.previewSize);
    second.show();
    application.processEvents();
    QFile::remove(clipboard);
    QTest::keyClick(&second, Qt::Key_Return);
    second.waitForExport();
    const QImage repeated(clipboard);
    if (repeated != original) {
      error = QStringLiteral(
                  "Reopening changed logical export from %1 × %2 to %3 × %4")
                  .arg(original.width())
                  .arg(original.height())
                  .arg(repeated.width())
                  .arg(repeated.height());
      return false;
    }
  }
  for (const qreal scale : {1.0, 1.25, 1.5, 2.0}) {
    const QString savedDir = directory.filePath(QString::number(scale));
    qputenv("OMASNAP_SCREENSHOT_DIR", savedDir.toUtf8());
    CaptureData capture;
    capture.previewSize = QSize(400, 300);
    capture.monitor.geometry = QRect(QPoint(), capture.previewSize);
    capture.monitor.scale = scale;
    capture.source = QImage(qRound(400 * scale), qRound(300 * scale),
                            QImage::Format_ARGB32_Premultiplied);
    capture.source.fill(QColor(QStringLiteral("#345678")));
    capture.monitor.pixelSize = capture.source.size();
    CaptureEditor editor(capture, CaptureEditor::CaptureMode::File);
    preparePreview(editor);
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
    QTest::keyClick(&editor, Qt::Key_R);
    const QPoint start =
        editor.annotationPointToWidgetForTest(QPointF(80, 80)).toPoint();
    const QPoint end =
        editor.annotationPointToWidgetForTest(QPointF(180, 160)).toPoint();
    QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, start);
    QTest::mouseMove(&editor, end);
    QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, end);
    if (editor.currentAnnotationsForTest().size() != 1)
      return false;
    const QImage native = editor.renderCurrentOutput();
    const QImage expected = native.scaled(
        qRound(native.width() / scale), qRound(native.height() / scale),
        Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    QTest::keyClick(&editor, Qt::Key_Return);
    editor.waitForExport();
    const auto files =
        QDir(savedDir).entryList({QStringLiteral("*.png")}, QDir::Files);
    if (editor.isVisible() || files.size() != 1 ||
        editor.captureData().source != capture.source) {
      error =
          QStringLiteral("Logical export failed or changed the working source");
      return false;
    }
    const QImage saved(QDir(savedDir).filePath(files.constFirst()));
    if (saved.convertToFormat(QImage::Format_ARGB32) !=
            expected.convertToFormat(QImage::Format_ARGB32) ||
        saved != QImage(clipboard) || pngLogicalSize(saved) != saved.size() ||
        previews.isEmpty() || QImage(previews.last()).size() != native.size()) {
      error = QStringLiteral(
          "Logical Copy/Save pixels differ from rendered output");
      return false;
    }
    if (scale == 2.0 &&
        (!savePngFile(native, outputRoot + QStringLiteral("-native-output.png"),
                      error) ||
         !savePngFile(saved, outputRoot + QStringLiteral("-logical-output.png"),
                      error)))
      return false;
  }
  // An unsaved scroll still gets a clipboard copy and a timed preview.
  if (!writeFile(defaultConfigPath(),
                 "[output]\nlogical_size=true\nautosave=false\n"))
    return false;
  for (const bool scrolling : {false, true}) {
    qputenv(
        "OMASNAP_RECENT_DIR",
        directory.filePath(QStringLiteral("preview-recents-%1").arg(scrolling))
            .toUtf8());
    CaptureData capture;
    capture.monitor.name = QStringLiteral("TEST");
    capture.monitor.scale = 2.0;
    capture.previewSize = {400, 300};
    capture.monitor.geometry = QRect(QPoint(), capture.previewSize);
    capture.monitor.pixelSize = {800, 600};
    capture.source = QImage(800, 600, QImage::Format_RGB32);
    capture.source.fill(Qt::cyan);
    CaptureEditor editor(capture,
                         scrolling ? CaptureEditor::CaptureMode::Scroll
                                   : CaptureEditor::CaptureMode::Fullscreen,
                         QuickOutputMode::CopyAndPreview);
    const auto count = previews.size();
    preparePreview(editor);
    editor.resize(800, 600);
    editor.show();
    QImage native = capture.source;
    if (scrolling) {
      native = QImage(603, 1203, QImage::Format_RGB32);
      native.fill(Qt::cyan);
      editor.adoptStitchedForTest(native);
    }
    editor.waitForExport();
    const QSize expected = (QSizeF(native.size()) / 2).toSize();
    OperationLog log;
    if (previews.size() != count + 1 || editor.isVisible() ||
        QImage(previews.last()).size() != native.size() ||
        QImage(clipboard).size() != expected ||
        !loadOperationLog(operationLogPath(previews.last()), log, error) ||
        log.previewSize != expected || !log.savedPath.isEmpty()) {
      error = QStringLiteral(
          "Logical clipboard output changed the unsaved preview");
      return false;
    }
    const auto recents = listRecentSnaps();
    OperationLog recentLog;
    if (recents.size() != 1 || log.recentId.isEmpty() ||
        !loadOperationLog(recents.first().logPath, recentLog, error) ||
        recentLog.recentId != log.recentId ||
        QImage(recents.first().sourcePath).size() != native.size()) {
      error = QStringLiteral(
          "Logical preview lost its native recent document or identity");
      return false;
    }
  }
  return true;
}
