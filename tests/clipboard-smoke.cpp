/** @fileoverview Tests clipboard image loading without a live compositor. */
#include "clipboard-smoke.hpp"

#include "capture.hpp"

#include <QDir>
#include <QFile>
#include <QImage>
#include <QImageReader>
#include <QScopeGuard>
#include <QTemporaryDir>

namespace {
/** Writes an executable fake command. */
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

/** Writes a 30x20 JPEG tagged to be turned a quarter clockwise. Qt turns the
 *  pixels instead of writing the tag, so it is put in here. */
bool writeSidewaysPhoto(const QString &path) {
  QImage photo(30, 20, QImage::Format_RGB32);
  photo.fill(Qt::red);
  if (!photo.save(path, "JPG"))
    return false;
  QFile file(path);
  if (!file.open(QIODevice::ReadWrite))
    return false;
  QByteArray jpeg = file.readAll();
  // An Exif segment with one entry: orientation (0x0112) = 6.
  jpeg.insert(2, QByteArray::fromHex("ffe10022457869660000"
                                     "49492a0008000000"
                                     "0100120103000100000006000000"
                                     "00000000"));
  return file.seek(0) && file.write(jpeg) == jpeg.size();
}

/** Checks that an offered PNG is decoded. */
bool runImageCheck(QString &error) {
  QImage image;
  if (!loadClipboardImage(image, error))
    return false;
  if (image.size() != QSize(3, 2) ||
      image.pixelColor(1, 0) != QColor(18, 52, 86) ||
      image.pixelColor(2, 1) != QColor(171, 205, 239)) {
    error = QStringLiteral("Clipboard image pixels were not preserved");
    return false;
  }
  return true;
}

/** Checks that a text-only clipboard reports a clear failure. */
bool runTextOnlyCheck(QString &error) {
  qputenv("OMASNAP_TEST_CLIPBOARD_TEXT_ONLY", "1");
  QImage image(1, 1, QImage::Format_ARGB32);
  QString clipboardError;
  if (loadClipboardImage(image, clipboardError) || !image.isNull() ||
      !clipboardError.contains(QStringLiteral("image"),
                               Qt::CaseInsensitive)) {
    error = QStringLiteral("Text-only clipboard was not rejected clearly");
    return false;
  }
  return true;
}

/** Checks that a failed image transfer keeps the wl-paste error. */
bool runReadFailureCheck(QString &error) {
  qunsetenv("OMASNAP_TEST_CLIPBOARD_TEXT_ONLY");
  qputenv("OMASNAP_TEST_CLIPBOARD_READ_FAILURE", "1");
  QImage image;
  QString clipboardError;
  if (loadClipboardImage(image, clipboardError) || !image.isNull() ||
      !clipboardError.contains(QStringLiteral("clipboard changed"),
                               Qt::CaseInsensitive)) {
    error = QStringLiteral("Clipboard transfer failure lost its cause");
    return false;
  }
  return true;
}
} // namespace

bool runClipboardSmoke(QString &error) {
  QTemporaryDir directory;
  if (!directory.isValid()) {
    error = QStringLiteral("Could not create clipboard-test directory");
    return false;
  }

  const QString imagePath =
      QDir(directory.path()).filePath(QStringLiteral("clipboard.png"));
  QImage expected(3, 2, QImage::Format_ARGB32);
  expected.fill(Qt::transparent);
  expected.setPixelColor(1, 0, QColor(18, 52, 86));
  expected.setPixelColor(2, 1, QColor(171, 205, 239));
  if (!expected.save(imagePath, "PNG")) {
    error = QStringLiteral("Could not create clipboard-test image");
    return false;
  }

  const QString fakeWlPaste =
      QDir(directory.path()).filePath(QStringLiteral("wl-paste"));
  const QByteArray script = QByteArrayLiteral(
      "#!/usr/bin/env bash\n"
      "set -euo pipefail\n"
      "if [[ \"${1:-}\" == \"--list-types\" ]]; then\n"
      "  if [[ -n \"${OMASNAP_TEST_CLIPBOARD_TEXT_ONLY:-}\" ]]; then\n"
      "    printf 'text/plain;charset=utf-8\\n'\n"
      "  else\n"
      "    printf 'text/plain\\nimage/png\\n'\n"
      "  fi\n"
      "  exit 0\n"
      "fi\n"
      "if [[ \"${1:-}\" == \"--no-newline\" && \"${2:-}\" == \"--type\" "
      "&& \"${3:-}\" == \"image/png\" ]]; then\n"
      "  if [[ -n \"${OMASNAP_TEST_CLIPBOARD_READ_FAILURE:-}\" ]]; then\n"
      "    printf 'clipboard changed before image transfer\\n' >&2\n"
      "    exit 1\n"
      "  fi\n"
      "  cat -- \"$OMASNAP_TEST_CLIPBOARD_IMAGE\"\n"
      "  exit 0\n"
      "fi\n"
      "exit 1\n");
  if (!writeExecutable(fakeWlPaste, script)) {
    error = QStringLiteral("Could not create fake wl-paste command");
    return false;
  }

  const bool pathWasSet = qEnvironmentVariableIsSet("PATH");
  const QByteArray oldPath = qgetenv("PATH");
  const bool imageWasSet =
      qEnvironmentVariableIsSet("OMASNAP_TEST_CLIPBOARD_IMAGE");
  const QByteArray oldImage = qgetenv("OMASNAP_TEST_CLIPBOARD_IMAGE");
  const bool textOnlyWasSet =
      qEnvironmentVariableIsSet("OMASNAP_TEST_CLIPBOARD_TEXT_ONLY");
  const QByteArray oldTextOnly = qgetenv("OMASNAP_TEST_CLIPBOARD_TEXT_ONLY");
  const bool readFailureWasSet =
      qEnvironmentVariableIsSet("OMASNAP_TEST_CLIPBOARD_READ_FAILURE");
  const QByteArray oldReadFailure =
      qgetenv("OMASNAP_TEST_CLIPBOARD_READ_FAILURE");
  const auto restoreEnvironment = qScopeGuard([=] {
    pathWasSet ? qputenv("PATH", oldPath) : qunsetenv("PATH");
    imageWasSet ? qputenv("OMASNAP_TEST_CLIPBOARD_IMAGE", oldImage)
                : qunsetenv("OMASNAP_TEST_CLIPBOARD_IMAGE");
    textOnlyWasSet
        ? qputenv("OMASNAP_TEST_CLIPBOARD_TEXT_ONLY", oldTextOnly)
        : qunsetenv("OMASNAP_TEST_CLIPBOARD_TEXT_ONLY");
    readFailureWasSet
        ? qputenv("OMASNAP_TEST_CLIPBOARD_READ_FAILURE", oldReadFailure)
        : qunsetenv("OMASNAP_TEST_CLIPBOARD_READ_FAILURE");
  });
  qputenv("PATH", directory.path().toUtf8() + ':' + oldPath);
  qputenv("OMASNAP_TEST_CLIPBOARD_IMAGE", imagePath.toUtf8());
  qunsetenv("OMASNAP_TEST_CLIPBOARD_TEXT_ONLY");
  qunsetenv("OMASNAP_TEST_CLIPBOARD_READ_FAILURE");

  return runImageCheck(error) && runTextOnlyCheck(error) &&
         runReadFailureCheck(error);
}

bool runClipboardSizeLimitSmoke(QString &error) {
  // The production limit stays 256 MiB; the stop-early check below uses a small
  // one so it never has to push that much data through a pipe.
  static_assert(kMaxClipboardImageBytes == qint64(256) * 1024 * 1024);
  constexpr qint64 kTestLimitBytes = qint64(1) * 1024 * 1024;
  const QTemporaryDir directory;
  if (!directory.isValid()) {
    error = QStringLiteral("Could not create clipboard-limit directory");
    return false;
  }
  // The clipboard owner decides how many bytes wl-paste delivers. This one
  // offers a PNG signature followed by 4 MiB, well past the 1 MiB test limit,
  // then leaves a marker once everything was written: the read must stop at
  // the limit (stopping wl-paste) rather than buffer the whole stream before
  // refusing it. The pipe holds only about 64 KiB, so wl-paste can run only
  // that far ahead of the reader and never reaches the marker, however slow
  // the machine is.
  const QString served =
      QDir(directory.path()).filePath(QStringLiteral("served"));
  const QByteArray script = QByteArrayLiteral(
      "#!/usr/bin/env bash\n"
      "set -euo pipefail\n"
      "if [[ \"${1:-}\" == \"--list-types\" ]]; then\n"
      "  printf 'image/png\\n'\n"
      "  [[ -z \"${OMASNAP_TEST_CLIPBOARD_BMP:-}\" ]] || printf 'image/bmp\\n'\n"
      "  exit 0\n"
      "fi\n"
      "if [[ \"${1:-}\" == \"--no-newline\" && \"${2:-}\" == \"--type\" "
      "&& \"${3:-}\" == \"image/png\" ]]; then\n"
      "  printf '\\x89PNG\\r\\n\\x1a\\n'\n"
      "  head -c 4194304 /dev/zero\n"
      "  : > \"$OMASNAP_TEST_CLIPBOARD_SERVED\"\n"
      "  exit 0\n"
      "fi\n"
      "if [[ \"${3:-}\" == \"image/bmp\" ]]; then\n"
      "  cat \"$OMASNAP_TEST_CLIPBOARD_BMP\"\n"
      "  exit 0\n"
      "fi\n"
      "exit 1\n");
  if (!writeExecutable(
          QDir(directory.path()).filePath(QStringLiteral("wl-paste")),
          script)) {
    error = QStringLiteral("Could not create fake wl-paste command");
    return false;
  }
  const QByteArray oldPath = qgetenv("PATH");
  const auto restoreEnvironment = qScopeGuard([oldPath] {
    qputenv("PATH", oldPath);
    qunsetenv("OMASNAP_TEST_CLIPBOARD_SERVED");
    qunsetenv("OMASNAP_TEST_CLIPBOARD_BMP");
  });
  qputenv("PATH", directory.path().toUtf8() + ':' + oldPath);
  qputenv("OMASNAP_TEST_CLIPBOARD_SERVED", QFile::encodeName(served));

  QImage image;
  QString clipboardError;
  const bool loaded =
      loadClipboardImage(image, clipboardError, kTestLimitBytes);
  if (loaded || !image.isNull() ||
      !clipboardError.contains(QStringLiteral("too large"),
                               Qt::CaseInsensitive) ||
      QFile::exists(served)) {
    error = QStringLiteral("An oversized clipboard image was read in full "
                           "before it was refused (loaded: %1, wl-paste "
                           "finished: %2, error: %3)")
                .arg(loaded ? QStringLiteral("yes") : QStringLiteral("no"),
                     QFile::exists(served) ? QStringLiteral("yes")
                                           : QStringLiteral("no"),
                     clipboardError);
    return false;
  }

  // An oversized format is skipped, not fatal: a smaller one offered beside
  // it still opens.
  const QString bmp =
      QDir(directory.path()).filePath(QStringLiteral("small.bmp"));
  QImage small(3, 2, QImage::Format_RGB32);
  small.fill(Qt::blue);
  if (!small.save(bmp, "BMP")) {
    error = QStringLiteral("Could not write the fallback clipboard image");
    return false;
  }
  qputenv("OMASNAP_TEST_CLIPBOARD_BMP", QFile::encodeName(bmp));
  if (!loadClipboardImage(image, clipboardError, kTestLimitBytes) ||
      image.size() != QSize(3, 2)) {
    error = QStringLiteral("An oversized clipboard format stopped a smaller "
                           "one from opening (error: %1)")
                .arg(clipboardError);
    return false;
  }

  // A photo stored sideways with a rotation tag opens upright, from the
  // clipboard as well as from a file.
  const QString photo =
      QDir(directory.path()).filePath(QStringLiteral("photo.jpg"));
  if (!writeSidewaysPhoto(photo)) {
    error = QStringLiteral("Could not write the sideways photo");
    return false;
  }
  qputenv("OMASNAP_TEST_CLIPBOARD_BMP", QFile::encodeName(photo));
  if (!loadClipboardImage(image, clipboardError, kTestLimitBytes) ||
      image.size() != QSize(20, 30) ||
      readUprightImage(QImageReader(photo)).size() != QSize(20, 30)) {
    error = QStringLiteral("A photo with a rotation tag opened sideways");
    return false;
  }
  return true;
}
