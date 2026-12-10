/** @fileoverview Tests clipboard image loading without a live compositor. */
#include "clipboard-smoke.hpp"

#include "capture.hpp"
#include "clipboard.hpp"
#include "png.hpp"

#include <QBuffer>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QPainter>
#include <QProcess>
#include <QScopeGuard>
#include <QStringList>
#include <QTemporaryDir>
#include <QtEndian>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <fcntl.h>
#include <poll.h>
#include <string>
#include <unistd.h>
#include <vector>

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

bool makePipe(int fds[2], QString &error) {
  if (::pipe(fds) != 0) {
    error = QStringLiteral("Could not create test pipe");
    return false;
  }
  const int flags = ::fcntl(fds[0], F_GETFL, 0);
  if (flags >= 0)
    static_cast<void>(::fcntl(fds[0], F_SETFL, flags | O_NONBLOCK));
  return true;
}

bool drainPipes(ClipboardTransferQueue &queue,
                const std::vector<int> &readFds,
                std::vector<QByteArray> &outputs, QString &error) {
  outputs.assign(readFds.size(), {});
  std::vector<bool> eof(readFds.size(), false);
  const auto start = std::chrono::steady_clock::now();
  queue.startPending(start);

  while (std::any_of(eof.begin(), eof.end(), [](bool done) { return !done; }) ||
         queue.hasActive()) {
    const auto now = std::chrono::steady_clock::now();
    if (now - start > std::chrono::seconds(5)) {
      error = QStringLiteral("Clipboard pipe transfer timed out");
      return false;
    }

    std::vector<pollfd> pollFds;
    std::vector<std::size_t> readerIndices;
    for (std::size_t i = 0; i < readFds.size(); ++i) {
      if (!eof[i]) {
        pollFds.push_back({readFds[i], POLLIN, 0});
        readerIndices.push_back(i);
      }
    }
    const std::size_t writerStart = pollFds.size();
    for (const auto &transfer : queue.active())
      pollFds.push_back({transfer.fd, POLLOUT, 0});
    if (pollFds.empty())
      break;

    const int ready =
        ::poll(pollFds.data(), static_cast<nfds_t>(pollFds.size()), 500);
    if (ready < 0) {
      if (errno == EINTR)
        continue;
      error = QStringLiteral("poll() failed during clipboard transfer check");
      return false;
    }

    for (std::size_t i = 0; i < writerStart; ++i) {
      if (pollFds[i].revents == 0)
        continue;
      const std::size_t idx = readerIndices[i];
      char buffer[16384];
      for (;;) {
        const ssize_t n = ::read(readFds[idx], buffer, sizeof(buffer));
        if (n > 0) {
          outputs[idx].append(buffer, static_cast<qsizetype>(n));
          continue;
        }
        if (n == 0) {
          eof[idx] = true;
          break;
        }
        if (errno == EINTR)
          continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
          break;
        error = QStringLiteral("Failed reading clipboard pipe");
        return false;
      }
    }

    const auto afterPoll = std::chrono::steady_clock::now();
    for (std::size_t i = writerStart; i < pollFds.size(); ++i) {
      if (pollFds[i].revents != 0)
        queue.advance(pollFds[i].fd, pollFds[i].revents, afterPoll);
    }
  }
  return true;
}

bool verifyValidBmpPayload(const QByteArray &bmp, const QImage &expected,
                           QString &error) {
  if (bmp.size() < 54 || bmp[0] != 'B' || bmp[1] != 'M') {
    error = QStringLiteral("BMP payload missing valid BM header");
    return false;
  }
  const auto fileSize = qFromLittleEndian<quint32>(bmp.constData() + 2);
  const auto dibSize = qFromLittleEndian<quint32>(bmp.constData() + 14);
  const auto bpp = qFromLittleEndian<quint16>(bmp.constData() + 28);
  const auto compression = qFromLittleEndian<quint32>(bmp.constData() + 30);
  if (static_cast<qsizetype>(fileSize) != bmp.size() || dibSize != 40 ||
      bpp != 24 || compression != 0) {
    error = QStringLiteral("BMP header had unexpected format (fileSize=%1/%2, "
                           "dibSize=%3, bpp=%4, compression=%5)")
                .arg(fileSize)
                .arg(bmp.size())
                .arg(dibSize)
                .arg(bpp)
                .arg(compression);
    return false;
  }
  const QImage decoded = QImage::fromData(bmp, "BMP");
  if (decoded.isNull() || decoded.size() != expected.size()) {
    error = QStringLiteral("BMP payload failed to decode to expected size");
    return false;
  }
  for (int y = 0; y < expected.height(); ++y) {
    for (int x = 0; x < expected.width(); ++x) {
      const QColor want = expected.pixelColor(x, y);
      const QColor got = decoded.pixelColor(x, y);
      if (got.red() != want.red() || got.green() != want.green() ||
          got.blue() != want.blue()) {
        error = QStringLiteral("BMP pixel mismatch at (%1,%2)").arg(x).arg(y);
        return false;
      }
    }
  }
  return true;
}

bool runClipboardBmpEncodingCheck(QString &error) {
  QImage opaque(5, 4, QImage::Format_RGB32);
  opaque.fill(QColor(24, 48, 72));
  opaque.setPixelColor(0, 0, QColor(250, 12, 34));
  opaque.setPixelColor(4, 3, QColor(12, 240, 180));
  QByteArray png;
  QBuffer buffer(&png);
  if (!buffer.open(QIODevice::WriteOnly) || !writePng(opaque, buffer)) {
    error = QStringLiteral("Could not encode opaque PNG fixture");
    return false;
  }
  const QByteArray bmp = encodePngAsBmp(png);
  if (!verifyValidBmpPayload(bmp, opaque, error))
    return false;

  QImage withAlpha(4, 3, QImage::Format_ARGB32);
  withAlpha.fill(QColor(10, 20, 30, 128));
  withAlpha.setPixelColor(0, 0, QColor(0, 0, 0, 0));
  withAlpha.setPixelColor(2, 1, QColor(200, 100, 50, 255));
  QByteArray alphaPng;
  QBuffer alphaBuffer(&alphaPng);
  if (!alphaBuffer.open(QIODevice::WriteOnly) ||
      !writePng(withAlpha, alphaBuffer)) {
    error = QStringLiteral("Could not encode alpha PNG fixture");
    return false;
  }
  QImage expectedAlphaFlat(withAlpha.size(), QImage::Format_RGB32);
  expectedAlphaFlat.fill(Qt::white);
  {
    QPainter painter(&expectedAlphaFlat);
    painter.drawImage(0, 0, withAlpha);
  }
  const QByteArray alphaBmp = encodePngAsBmp(alphaPng);
  if (!verifyValidBmpPayload(alphaBmp, expectedAlphaFlat, error))
    return false;
  const QImage decodedAlpha = QImage::fromData(alphaBmp, "BMP");
  if (decodedAlpha.pixelColor(0, 0) != QColor(255, 255, 255)) {
    error = QStringLiteral("Transparent pixel was not composited onto white");
    return false;
  }

  if (!encodePngAsBmp({}).isEmpty() ||
      !encodePngAsBmp(QByteArrayLiteral("not a png")).isEmpty()) {
    error = QStringLiteral("Invalid PNG input should not produce BMP bytes");
    return false;
  }
  return true;
}

bool runClipboardOfferAndTransferCheck(QString &error) {
  if (kClipboardImageMimeTypes.size() != 2 ||
      std::string(kClipboardImageMimeTypes[0]) != "image/png" ||
      std::string(kClipboardImageMimeTypes[1]) != "image/bmp") {
    error = QStringLiteral("Clipboard must advertise image/png then image/bmp");
    return false;
  }

  QImage expected(4, 3, QImage::Format_RGB32);
  expected.fill(QColor(30, 60, 90));
  expected.setPixelColor(1, 0, QColor(18, 52, 86));
  expected.setPixelColor(3, 2, QColor(171, 205, 239));
  QByteArray png;
  QBuffer pngBuffer(&png);
  if (!pngBuffer.open(QIODevice::WriteOnly) || !writePng(expected, pngBuffer)) {
    error = QStringLiteral("Could not encode PNG fixture for transfer check");
    return false;
  }

  ClipboardTransferQueue queue(png);
  if (queue.hasBmpEncoded() || queue.bmpEncodeCount() != 0) {
    error = QStringLiteral("BMP encoding must be lazy until image/bmp is requested");
    return false;
  }

  // Requesting image/png serves exact PNG bytes without triggering BMP encoding.
  {
    int fds[2]{-1, -1};
    if (!makePipe(fds, error))
      return false;
    const auto closeReader = qScopeGuard([&] { ::close(fds[0]); });
    queue.enqueue("image/png", fds[1]);
    std::vector<QByteArray> outputs;
    if (!drainPipes(queue, {fds[0]}, outputs, error))
      return false;
    if (outputs[0] != png ||
        !outputs[0].startsWith(QByteArrayLiteral("\x89PNG\r\n\x1a\n"))) {
      error = QStringLiteral("image/png transfer did not return exact PNG payload");
      return false;
    }
    if (queue.hasBmpEncoded() || queue.bmpEncodeCount() != 0) {
      error = QStringLiteral("image/png request unexpectedly encoded BMP");
      return false;
    }
  }

  // Unsupported MIME types close the transfer fd without writing data.
  {
    int fds[2]{-1, -1};
    if (!makePipe(fds, error))
      return false;
    const auto closeReader = qScopeGuard([&] { ::close(fds[0]); });
    queue.enqueue("text/plain", fds[1]);
    std::vector<QByteArray> outputs;
    if (!drainPipes(queue, {fds[0]}, outputs, error))
      return false;
    if (!outputs[0].isEmpty() || queue.hasBmpEncoded()) {
      error = QStringLiteral("Unsupported MIME type wrote bytes or encoded BMP");
      return false;
    }
  }

  // First image/bmp request lazily encodes valid BMP bytes.
  QByteArray firstBmp;
  {
    int fds[2]{-1, -1};
    if (!makePipe(fds, error))
      return false;
    const auto closeReader = qScopeGuard([&] { ::close(fds[0]); });
    queue.enqueue("image/bmp", fds[1]);
    std::vector<QByteArray> outputs;
    if (!drainPipes(queue, {fds[0]}, outputs, error))
      return false;
    firstBmp = outputs[0];
    if (!queue.hasBmpEncoded() || queue.bmpEncodeCount() != 1) {
      error = QStringLiteral("image/bmp request did not encode BMP once");
      return false;
    }
    if (!verifyValidBmpPayload(firstBmp, expected, error))
      return false;
  }

  // Repeated image/bmp requests reuse the cached BMP without re-encoding.
  {
    int fds[2]{-1, -1};
    if (!makePipe(fds, error))
      return false;
    const auto closeReader = qScopeGuard([&] { ::close(fds[0]); });
    queue.enqueue("image/bmp", fds[1]);
    std::vector<QByteArray> outputs;
    if (!drainPipes(queue, {fds[0]}, outputs, error))
      return false;
    if (queue.bmpEncodeCount() != 1 || outputs[0] != firstBmp) {
      error = QStringLiteral("Repeated image/bmp request did not reuse cached BMP");
      return false;
    }
  }

  return true;
}

bool runClipboardLargeConcurrentTransferCheck(QString &error) {
  // 256x256 non-uniform image: ~192 KiB BMP + >100 KiB PNG (exceeds the 64 KiB
  // Linux pipe buffer) to exercise non-blocking multi-chunk streaming.
  QImage large(256, 256, QImage::Format_RGB32);
  for (int y = 0; y < large.height(); ++y) {
    auto *row = reinterpret_cast<QRgb *>(large.scanLine(y));
    for (int x = 0; x < large.width(); ++x) {
      const int r = (x * 7 + y * 13) & 0xFF;
      const int g = (x * 19 + y * 3) & 0xFF;
      const int b = ((x ^ y) * 11) & 0xFF;
      row[x] = qRgb(r, g, b);
    }
  }
  QByteArray png;
  QBuffer pngBuffer(&png);
  if (!pngBuffer.open(QIODevice::WriteOnly) || !writePng(large, pngBuffer)) {
    error = QStringLiteral("Could not encode large PNG fixture");
    return false;
  }

  const auto previousSigpipe = std::signal(SIGPIPE, SIG_IGN);
  const auto restoreSigpipe =
      qScopeGuard([&] { std::signal(SIGPIPE, previousSigpipe); });

  ClipboardTransferQueue queue(png);

  // Concurrent PNG and BMP transfers must complete without deadlocking.
  {
    int pngPipe[2]{-1, -1};
    int bmpPipe[2]{-1, -1};
    if (!makePipe(pngPipe, error))
      return false;
    const auto closePngReader = qScopeGuard([&] { ::close(pngPipe[0]); });
    if (!makePipe(bmpPipe, error)) {
      ::close(pngPipe[1]);
      return false;
    }
    const auto closeBmpReader = qScopeGuard([&] { ::close(bmpPipe[0]); });

    queue.enqueue("image/png", pngPipe[1]);
    queue.enqueue("image/bmp", bmpPipe[1]);
    std::vector<QByteArray> outputs;
    if (!drainPipes(queue, {pngPipe[0], bmpPipe[0]}, outputs, error))
      return false;
    if (outputs[0] != png) {
      error = QStringLiteral("Concurrent large PNG transfer was corrupted");
      return false;
    }
    if (outputs[1].size() <= 65536 ||
        !verifyValidBmpPayload(outputs[1], large, error)) {
      if (error.isEmpty())
        error = QStringLiteral("Concurrent large BMP transfer was too small");
      return false;
    }
  }

  // Early reader close (EPIPE) must not crash or break subsequent transfers.
  {
    int brokenPipe[2]{-1, -1};
    if (!makePipe(brokenPipe, error))
      return false;
    ::close(brokenPipe[0]);
    queue.enqueue("image/bmp", brokenPipe[1]);
    queue.startPending(std::chrono::steady_clock::now());
    if (queue.hasActive()) {
      error = QStringLiteral("Broken pipe transfer stayed active after EPIPE");
      return false;
    }
  }

  // A stalled receiver that never drains its pipe is pruned on timeout.
  {
    int stalledPipe[2]{-1, -1};
    if (!makePipe(stalledPipe, error))
      return false;
    const auto closeStalledReader =
        qScopeGuard([&] { ::close(stalledPipe[0]); });
    const auto t0 = std::chrono::steady_clock::now();
    queue.enqueue("image/bmp", stalledPipe[1]);
    queue.startPending(t0);
    if (!queue.hasActive()) {
      error = QStringLiteral("Expected large BMP transfer to stay active while pipe is full");
      return false;
    }
    queue.pruneStalled(t0 + std::chrono::seconds(11), std::chrono::seconds(10));
    if (queue.hasActive()) {
      error = QStringLiteral("Stalled clipboard transfer was not pruned");
      return false;
    }
  }

  return true;
}

bool runClipboardServerSubprocessCheck(QString &error) {
  const QString omasnap = QDir(QCoreApplication::applicationDirPath())
                              .filePath(QStringLiteral("omasnap"));
  if (!QFileInfo::exists(omasnap))
    return true;

  QTemporaryDir emptyRuntime;
  if (!emptyRuntime.isValid()) {
    error = QStringLiteral("Could not create temporary runtime directory");
    return false;
  }

  QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
  environment.remove(QStringLiteral("WAYLAND_DISPLAY"));
  environment.remove(QStringLiteral("WAYLAND_SOCKET"));
  environment.insert(QStringLiteral("XDG_RUNTIME_DIR"), emptyRuntime.path());

  // With valid PNG input and no Wayland display, the helper signals fallback.
  QImage pixel(2, 2, QImage::Format_RGB32);
  pixel.fill(Qt::green);
  QByteArray png;
  QBuffer buffer(&png);
  if (!buffer.open(QIODevice::WriteOnly) || !writePng(pixel, buffer)) {
    error = QStringLiteral("Could not encode PNG for server subprocess check");
    return false;
  }

  QProcess server;
  server.setProcessEnvironment(environment);
  server.start(omasnap, {QStringLiteral("--serve-clipboard")});
  if (!server.waitForStarted(2000)) {
    error = QStringLiteral("Could not start omasnap --serve-clipboard");
    return false;
  }
  server.write(png);
  server.closeWriteChannel();
  if (!server.waitForFinished(5000) ||
      server.exitStatus() != QProcess::NormalExit ||
      server.exitCode() != kClipboardProtocolUnavailableExitCode) {
    error = QStringLiteral(
                "omasnap --serve-clipboard did not signal protocol unavailable "
                "(exitCode=%1, stderr=%2)")
                .arg(server.exitCode())
                .arg(QString::fromUtf8(server.readAllStandardError()).trimmed());
    return false;
  }

  // Empty stdin fails cleanly with exit code 1.
  QProcess emptyInput;
  emptyInput.setProcessEnvironment(environment);
  emptyInput.start(omasnap, {QStringLiteral("--serve-clipboard")});
  if (!emptyInput.waitForStarted(2000)) {
    error = QStringLiteral("Could not start omasnap --serve-clipboard for empty input");
    return false;
  }
  emptyInput.closeWriteChannel();
  if (!emptyInput.waitForFinished(5000) ||
      emptyInput.exitStatus() != QProcess::NormalExit ||
      emptyInput.exitCode() != 1) {
    error = QStringLiteral("omasnap --serve-clipboard accepted empty input");
    return false;
  }
  return true;
}

bool runClipboardCopyCallerCheck(QString &error) {
  static_assert(kClipboardProtocolUnavailableExitCode == 75);

  QTemporaryDir directory;
  if (!directory.isValid()) {
    error = QStringLiteral("Could not create clipboard caller test directory");
    return false;
  }
  const QDir root(directory.path());

  QImage fixture(4, 3, QImage::Format_RGB32);
  fixture.fill(QColor(22, 44, 66));
  fixture.setPixelColor(1, 0, QColor(200, 80, 40));
  fixture.setPixelColor(3, 2, QColor(40, 180, 220));

  QByteArray expectedPng;
  QBuffer pngBuffer(&expectedPng);
  if (!pngBuffer.open(QIODevice::WriteOnly) || !writePng(fixture, pngBuffer)) {
    error = QStringLiteral("Could not encode PNG fixture for caller check");
    return false;
  }
  const QString pngPath = root.filePath(QStringLiteral("fixture.png"));
  {
    QFile pngFile(pngPath);
    if (!pngFile.open(QIODevice::WriteOnly) ||
        pngFile.write(expectedPng) != expectedPng.size()) {
      error = QStringLiteral("Could not write PNG fixture for caller check");
      return false;
    }
  }

  const QString fakeHelper = root.filePath(QStringLiteral("fake-helper"));
  const QByteArray helperScript = QByteArrayLiteral(
      "#!/usr/bin/env bash\n"
      "set -euo pipefail\n"
      "state=\"$OMASNAP_TEST_CLIPBOARD_STATE\"\n"
      "printf '%s\\n' \"$*\" >> \"$state/helper.calls\"\n"
      "cat > \"$state/helper.stdin\"\n"
      "if [[ $# -ne 1 || \"$1\" != \"--serve-clipboard\" ]]; then\n"
      "  exit 99\n"
      "fi\n"
      "calls=$(wc -l < \"$state/helper.calls\")\n"
      "case \"${OMASNAP_TEST_HELPER_MODE:-}\" in\n"
      "  ok)\n"
      "    cp -- \"$state/helper.stdin\" \"$state/clipboard.bin\"\n"
      "    exit 0\n"
      "    ;;\n"
      "  unavailable)\n"
      "    exit 75\n"
      "    ;;\n"
      "  fail)\n"
      "    printf 'simulated helper failure\\n' >&2\n"
      "    exit 1\n"
      "    ;;\n"
      "  mismatch-once)\n"
      "    if (( calls == 1 )); then\n"
      "      printf 'corrupt-png-bytes' > \"$state/clipboard.bin\"\n"
      "    else\n"
      "      cp -- \"$state/helper.stdin\" \"$state/clipboard.bin\"\n"
      "    fi\n"
      "    exit 0\n"
      "    ;;\n"
      "  mismatch-always)\n"
      "    printf 'corrupt-png-bytes' > \"$state/clipboard.bin\"\n"
      "    exit 0\n"
      "    ;;\n"
      "  *)\n"
      "    exit 98\n"
      "    ;;\n"
      "esac\n");
  const QByteArray wlCopyScript = QByteArrayLiteral(
      "#!/usr/bin/env bash\n"
      "set -euo pipefail\n"
      "state=\"$OMASNAP_TEST_CLIPBOARD_STATE\"\n"
      "printf '%s\\n' \"$*\" >> \"$state/wl-copy.calls\"\n"
      "if [[ $# -ne 2 || \"$1\" != \"--type\" || \"$2\" != \"image/png\" ]]; then\n"
      "  exit 99\n"
      "fi\n"
      "cat > \"$state/clipboard.bin\"\n"
      "exit 0\n");
  const QByteArray wlPasteScript = QByteArrayLiteral(
      "#!/usr/bin/env bash\n"
      "set -euo pipefail\n"
      "state=\"$OMASNAP_TEST_CLIPBOARD_STATE\"\n"
      "printf '%s\\n' \"$*\" >> \"$state/wl-paste.calls\"\n"
      "if [[ $# -ne 3 || \"$1\" != \"--no-newline\" || \"$2\" != \"--type\" "
      "|| \"$3\" != \"image/png\" ]]; then\n"
      "  exit 99\n"
      "fi\n"
      "if [[ ! -f \"$state/clipboard.bin\" ]]; then\n"
      "  printf 'clipboard empty\\n' >&2\n"
      "  exit 1\n"
      "fi\n"
      "cat -- \"$state/clipboard.bin\"\n"
      "exit 0\n");
  if (!writeExecutable(fakeHelper, helperScript) ||
      !writeExecutable(root.filePath(QStringLiteral("wl-copy")),
                       wlCopyScript) ||
      !writeExecutable(root.filePath(QStringLiteral("wl-paste")),
                       wlPasteScript)) {
    error = QStringLiteral("Could not create fake clipboard caller scripts");
    return false;
  }

  const bool pathWasSet = qEnvironmentVariableIsSet("PATH");
  const QByteArray oldPath = qgetenv("PATH");
  const bool stateWasSet =
      qEnvironmentVariableIsSet("OMASNAP_TEST_CLIPBOARD_STATE");
  const QByteArray oldState = qgetenv("OMASNAP_TEST_CLIPBOARD_STATE");
  const bool modeWasSet = qEnvironmentVariableIsSet("OMASNAP_TEST_HELPER_MODE");
  const QByteArray oldMode = qgetenv("OMASNAP_TEST_HELPER_MODE");
  const auto restore = qScopeGuard([=] {
    setClipboardHelperProgramForTest({});
    pathWasSet ? qputenv("PATH", oldPath) : qunsetenv("PATH");
    stateWasSet ? qputenv("OMASNAP_TEST_CLIPBOARD_STATE", oldState)
                : qunsetenv("OMASNAP_TEST_CLIPBOARD_STATE");
    modeWasSet ? qputenv("OMASNAP_TEST_HELPER_MODE", oldMode)
               : qunsetenv("OMASNAP_TEST_HELPER_MODE");
  });

  qputenv("PATH", QFile::encodeName(directory.path()) + ':' + oldPath);
  qputenv("OMASNAP_TEST_CLIPBOARD_STATE", QFile::encodeName(directory.path()));
  setClipboardHelperProgramForTest(fakeHelper);

  const QString helperCallsPath = root.filePath(QStringLiteral("helper.calls"));
  const QString helperStdinPath = root.filePath(QStringLiteral("helper.stdin"));
  const QString wlCopyCallsPath =
      root.filePath(QStringLiteral("wl-copy.calls"));
  const QString wlPasteCallsPath =
      root.filePath(QStringLiteral("wl-paste.calls"));
  const QString clipboardBinPath =
      root.filePath(QStringLiteral("clipboard.bin"));

  const auto resetState = [&] {
    QFile::remove(helperCallsPath);
    QFile::remove(helperStdinPath);
    QFile::remove(wlCopyCallsPath);
    QFile::remove(wlPasteCallsPath);
    QFile::remove(clipboardBinPath);
  };
  const auto readBytes = [](const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
  };
  const auto readLines = [&](const QString &path) {
    const QString text = QString::fromUtf8(readBytes(path));
    return text.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
  };

  const QString kServeArg = QStringLiteral("--serve-clipboard");
  const QString kWlCopyArgs = QStringLiteral("--type image/png");
  const QString kWlPasteArgs = QStringLiteral("--no-newline --type image/png");

  // 1. Helper succeeds and wl-paste returns matching PNG: succeeds on attempt 1
  //    without calling wl-copy.
  resetState();
  qputenv("OMASNAP_TEST_HELPER_MODE", "ok");
  QString copyError;
  if (!copyImageToClipboard(fixture, copyError)) {
    error = QStringLiteral("Helper success path failed: %1").arg(copyError);
    return false;
  }
  if (readLines(helperCallsPath) != QStringList{kServeArg} ||
      readBytes(helperStdinPath) != expectedPng ||
      readLines(wlPasteCallsPath) != QStringList{kWlPasteArgs} ||
      !readLines(wlCopyCallsPath).isEmpty() ||
      readBytes(clipboardBinPath) != expectedPng) {
    error = QStringLiteral(
        "Helper success path did not verify on attempt 1 without wl-copy");
    return false;
  }

  // 2. Helper returns exit 75 (protocol unavailable): immediately falls back to
  //    wl-copy --type image/png without retrying the helper.
  resetState();
  qputenv("OMASNAP_TEST_HELPER_MODE", "unavailable");
  copyError.clear();
  if (!copyPngFileToClipboard(pngPath, copyError)) {
    error =
        QStringLiteral("Protocol-unavailable fallback failed: %1")
            .arg(copyError);
    return false;
  }
  if (readLines(helperCallsPath) != QStringList{kServeArg} ||
      readLines(wlCopyCallsPath) != QStringList{kWlCopyArgs} ||
      readLines(wlPasteCallsPath) != QStringList{kWlPasteArgs} ||
      readBytes(clipboardBinPath) != expectedPng) {
    error = QStringLiteral(
        "Protocol-unavailable exit 75 did not immediately fall back to wl-copy");
    return false;
  }

  // 3. Helper fails with exit 1: retries once, then falls back to wl-copy.
  resetState();
  qputenv("OMASNAP_TEST_HELPER_MODE", "fail");
  copyError.clear();
  if (!copyPngFileToClipboard(pngPath, copyError)) {
    error = QStringLiteral("Helper failure fallback failed: %1").arg(copyError);
    return false;
  }
  if (readLines(helperCallsPath) != QStringList{kServeArg, kServeArg} ||
      readLines(wlCopyCallsPath) != QStringList{kWlCopyArgs} ||
      readLines(wlPasteCallsPath) != QStringList{kWlPasteArgs} ||
      readBytes(clipboardBinPath) != expectedPng) {
    error = QStringLiteral(
        "Helper failure did not retry once before falling back to wl-copy");
    return false;
  }

  // 4a. Helper succeeds, wl-paste returns mismatched PNG on attempt 1 and
  //     matching PNG on attempt 2: retries and succeeds without wl-copy.
  resetState();
  qputenv("OMASNAP_TEST_HELPER_MODE", "mismatch-once");
  copyError.clear();
  if (!copyPngFileToClipboard(pngPath, copyError)) {
    error = QStringLiteral("Mismatch-once retry failed: %1").arg(copyError);
    return false;
  }
  if (readLines(helperCallsPath) != QStringList{kServeArg, kServeArg} ||
      readLines(wlPasteCallsPath) != QStringList{kWlPasteArgs, kWlPasteArgs} ||
      !readLines(wlCopyCallsPath).isEmpty() ||
      readBytes(clipboardBinPath) != expectedPng) {
    error = QStringLiteral(
        "Mismatched first verification did not retry and succeed via helper");
    return false;
  }

  // 4b. Helper succeeds, wl-paste returns mismatched PNG on both attempts:
  //     falls back to wl-copy --type image/png and succeeds.
  resetState();
  qputenv("OMASNAP_TEST_HELPER_MODE", "mismatch-always");
  copyError.clear();
  if (!copyPngFileToClipboard(pngPath, copyError)) {
    error = QStringLiteral("Mismatch-always fallback failed: %1").arg(copyError);
    return false;
  }
  if (readLines(helperCallsPath) != QStringList{kServeArg, kServeArg} ||
      readLines(wlPasteCallsPath) !=
          QStringList{kWlPasteArgs, kWlPasteArgs, kWlPasteArgs} ||
      readLines(wlCopyCallsPath) != QStringList{kWlCopyArgs} ||
      readBytes(clipboardBinPath) != expectedPng) {
    error = QStringLiteral(
        "Persistent verification mismatch did not fall back to wl-copy");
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
         runReadFailureCheck(error) && runClipboardBmpEncodingCheck(error) &&
         runClipboardOfferAndTransferCheck(error) &&
         runClipboardLargeConcurrentTransferCheck(error) &&
         runClipboardServerSubprocessCheck(error) &&
         runClipboardCopyCallerCheck(error);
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
  return true;
}
