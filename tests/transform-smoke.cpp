/** @fileoverview Tests Wayland capture transforms and object cleanup. */
#include "transform-smoke.hpp"

#include "capture.hpp"
#include "editor.hpp"
#include "surface-capture-smoke.hpp"

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QImage>
#include <QMouseEvent>
#include <QTemporaryDir>
#include <QTransform>
#include <QVector>

#include <wayland-client-protocol.h>

namespace {
/** Writes an executable helper used to replace an external command. */
bool writeExecutable(const QString &path, const QByteArray &contents) {
  QFile file(path);
  if (!file.open(QIODevice::WriteOnly) ||
      file.write(contents) != contents.size())
    return false;
  file.close();
  return QFile::setPermissions(path, QFileDevice::ReadOwner |
                                         QFileDevice::WriteOwner |
                                         QFileDevice::ExeOwner);
}

/** Creates a small image whose red channel stores easy-to-check values. */
QImage indexedImage(const QVector<QVector<int>> &rows) {
  QImage image(rows.constFirst().size(), rows.size(), QImage::Format_RGB32);
  for (int y = 0; y < rows.size(); ++y) {
    for (int x = 0; x < rows.at(y).size(); ++x)
      image.setPixelColor(x, y, QColor(rows.at(y).at(x), 0, 0));
  }
  return image;
}

/** Smart drags on an offset portrait output use upright local coordinates. */
bool checkPortraitRegion(CaptureData capture, const QImage &upright,
                         QString &error) {
  // The PNG fixture bypasses the Wayland callback. Apply the buffer
  // transform once, at the same boundary as captureOutputSurface().
  capture.source =
      normalizeWaylandCapture(capture.source, WL_OUTPUT_TRANSFORM_270);
  const QRect output(2560, -226, 200, 300);
  if (capture.monitor.geometry != output ||
      capture.source.size() != output.size()) {
    error = QStringLiteral("Rotated monitor geometry or orientation changed");
    return false;
  }
  const QRect region(31, 43, 132, 221);
  const QImage expected = upright.copy(region);
  for (const bool moveFirst : {false, true}) {
    CaptureEditor editor(capture, CaptureEditor::CaptureMode::Smart);
    editor.setSuppressSnapshots(true);
    editor.setGeometry(output);
    const auto send = [&](QEvent::Type type, QPoint point,
                          Qt::MouseButtons held) {
      const auto button =
          type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton;
      QMouseEvent event(type, point, output.topLeft() + point, button, held,
                        Qt::NoModifier);
      QApplication::sendEvent(&editor, &event);
    };
    if (moveFirst)
      send(QEvent::MouseMove, region.topLeft(), Qt::NoButton);
    send(QEvent::MouseButtonPress, region.topLeft(), Qt::LeftButton);
    send(QEvent::MouseMove, region.center(), Qt::LeftButton);
    send(QEvent::MouseButtonRelease, region.bottomRight() + QPoint(1, 1),
         Qt::NoButton);
    if (!editor.editingForTest() ||
        editor.currentSelection() != QRectF(region) ||
        editor.renderCurrentOutput().convertToFormat(QImage::Format_RGB32) !=
            expected) {
      error = QStringLiteral("Rotated smart drag cropped the wrong pixels "
                             "(prior motion: %1)")
                  .arg(moveFirst);
      return false;
    }
  }
  return true;
}
} // namespace

bool runTransformSmoke(QString &error) {
  if (!runWaylandCleanupChecks()) {
    error =
        QStringLiteral("Wayland capture objects were not released in order");
    return false;
  }
  QTemporaryDir fakeCommands;
  if (!fakeCommands.isValid()) {
    error = QStringLiteral("Could not create transform-test directory");
    return false;
  }
  const QString fakeHyprctl =
      QDir(fakeCommands.path()).filePath(QStringLiteral("hyprctl"));
  const QByteArray hyprctlScript = QByteArrayLiteral(
      "#!/usr/bin/env bash\n"
      "set -euo pipefail\n"
      "if [[ \"${1:-}\" == \"monitors\" ]]; then\n"
      "  printf '[{\"focused\":true,\"scale\":1.0,\"width\":300,"
      "\"height\":200,\"transform\":%s,\"name\":\"TEST-ROTATED\","
      "\"x\":2560,\"y\":-226,\"activeWorkspace\":{\"id\":7}}]\\n' "
      "\"$OMASNAP_TEST_TRANSFORM\"\n"
      "else\n"
      "  printf "
      "'[{\"workspace\":{\"id\":7},\"at\":[2560,-226],\"size\":[100,100],"
      "\"title\":\"Test window\",\"stableId\":\"w1\"}]\\n'\n"
      "fi\n");
  if (!writeExecutable(fakeHyprctl, hyprctlScript)) {
    error = QStringLiteral("Could not create transform-test commands");
    return false;
  }
  // Encode both coordinates so neither an offset nor a rotation can hide.
  QImage portrait(200, 300, QImage::Format_RGB32);
  for (int y = 0; y < portrait.height(); ++y)
    for (int x = 0; x < portrait.width(); ++x)
      portrait.setPixel(x, y, qRgb(x, y & 255, y >> 8));
  const QImage rotatedSource = portrait.transformed(QTransform().rotate(90));
  const QString capturePath =
      QDir(fakeCommands.path()).filePath(QStringLiteral("source.png"));
  if (!rotatedSource.save(capturePath, "PNG")) {
    error = QStringLiteral("Could not create transform-test capture");
    return false;
  }

  const QByteArray originalPath = qgetenv("PATH");
  qputenv("PATH", fakeCommands.path().toUtf8() + ':' + originalPath);
  qputenv("OMASNAP_TEST_CAPTURE", capturePath.toUtf8());
  const auto restoreEnvironment = [&originalPath] {
    qputenv("PATH", originalPath);
    qunsetenv("OMASNAP_TEST_CAPTURE");
    qunsetenv("OMASNAP_TEST_TRANSFORM");
  };
  for (const int transform : {1, 3, 5, 7}) {
    qputenv("OMASNAP_TEST_TRANSFORM", QByteArray::number(transform));
    CaptureData rotatedCapture;
    if (!captureFocusedMonitor(rotatedCapture, true, error) ||
        rotatedCapture.monitor.geometry.size() != QSize(200, 300) ||
        rotatedCapture.previewSize != QSize(200, 300) ||
        rotatedCapture.windows.size() != 1 ||
        (transform == 3 &&
         !checkPortraitRegion(rotatedCapture, portrait, error))) {
      if (error.isEmpty())
        error = QStringLiteral("Quarter-turn monitor geometry was not swapped");
      restoreEnvironment();
      return false;
    }
  }

  // Callers that never show the overlay skip window discovery entirely.
  qputenv("OMASNAP_TEST_TRANSFORM", QByteArrayLiteral("0"));
  CaptureData withoutWindows;
  if (!captureFocusedMonitor(withoutWindows, false, error) ||
      withoutWindows.source.size() != QSize(300, 200) ||
      withoutWindows.previewSize != QSize(300, 200) ||
      !withoutWindows.windows.isEmpty()) {
    if (error.isEmpty())
      error = QStringLiteral("Capture without window discovery was incorrect");
    restoreEnvironment();
    return false;
  }

  // Without a test capture, missing output-capture protocol must fail clearly.
  qunsetenv("OMASNAP_TEST_CAPTURE");
  CaptureData missingProtocol;
  QString protocolError;
  const bool captured =
      captureFocusedMonitor(missingProtocol, false, protocolError);
  if (captured || protocolError.isEmpty()) {
    error = QStringLiteral("Missing output capture did not report an error");
    restoreEnvironment();
    return false;
  }

  restoreEnvironment();

  const QImage upright = indexedImage({{1, 2}, {3, 4}, {5, 6}});
  const QVector<QPair<std::uint32_t, QImage>> transformedImages{
      {WL_OUTPUT_TRANSFORM_NORMAL, upright},
      {WL_OUTPUT_TRANSFORM_90, indexedImage({{2, 4, 6}, {1, 3, 5}})},
      {WL_OUTPUT_TRANSFORM_180, indexedImage({{6, 5}, {4, 3}, {2, 1}})},
      {WL_OUTPUT_TRANSFORM_270, indexedImage({{5, 3, 1}, {6, 4, 2}})},
      {WL_OUTPUT_TRANSFORM_FLIPPED, indexedImage({{2, 1}, {4, 3}, {6, 5}})},
      {WL_OUTPUT_TRANSFORM_FLIPPED_90, indexedImage({{1, 3, 5}, {2, 4, 6}})},
      {WL_OUTPUT_TRANSFORM_FLIPPED_180, indexedImage({{5, 6}, {3, 4}, {1, 2}})},
      {WL_OUTPUT_TRANSFORM_FLIPPED_270, indexedImage({{6, 4, 2}, {5, 3, 1}})},
  };
  for (const auto &[transform, transformed] : transformedImages) {
    if (normalizeWaylandCapture(transformed, transform) != upright) {
      error = QStringLiteral("Captured Wayland buffer was not upright");
      return false;
    }
  }
  return true;
}
