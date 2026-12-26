/** @fileoverview Independently decode PNG output and verify lossless pixels. */
#include "png-smoke.hpp"

#include "capture.hpp"
#include "png.hpp"
#include "recent-snaps.hpp"

#include <QBuffer>
#include <QByteArray>
#include <QColor>
#include <QColorSpace>
#include <QImage>
#include <QImageWriter>
#include <QIODevice>
#include <QPoint>
#include <QRandomGenerator>
#include <QRectF>
#include <QScopeGuard>
#include <QSize>
#include <QString>
#include <QTemporaryDir>
#include <Qt>
#include <QtCore/qtenvironmentvariables.h>
#include <QtTypes>
#include <QtEndian>
#include <QtMinMax>

namespace {
QByteArray imageData(const QByteArray &png) {
  QByteArray data;
  for (qsizetype offset = 8; offset + 12 <= png.size();) {
    const quint32 size = qFromBigEndian<quint32>(png.constData() + offset);
    if (size > png.size() - offset - 12)
      return {};
    if (png.mid(offset + 4, 4) == "IDAT")
      data.append(png.constData() + offset + 8, size);
    offset += size + 12;
  }
  return data;
}

bool roundTrip(const QImage &source, QString &error) {
  QByteArray bytes;
  QBuffer buffer(&bytes);
  if (!buffer.open(QIODevice::WriteOnly) || !writePng(source, buffer)) {
    error = QStringLiteral("Could not encode PNG format %1").arg(source.format());
    return false;
  }
  // Qt/libpng is an independent reader. Compare with Qt's own PNG writer
  // too, including premultiplied-alpha rounding and high-bit-depth pixels.
  QByteArray reference;
  QBuffer referenceBuffer(&reference);
  if (!referenceBuffer.open(QIODevice::WriteOnly) || !source.save(&referenceBuffer, "PNG"))
    return false;
  const QImage decoded = QImage::fromData(bytes, "PNG");
  const QImage expected = QImage::fromData(reference, "PNG");
  if (decoded.isNull() || expected.isNull() ||
      decoded.convertToFormat(QImage::Format_RGBA64) !=
          expected.convertToFormat(QImage::Format_RGBA64) ||
      decoded.dotsPerMeterX() != expected.dotsPerMeterX() ||
      decoded.dotsPerMeterY() != expected.dotsPerMeterY() ||
      decoded.offset() != expected.offset() ||
      decoded.colorSpace() != expected.colorSpace() ||
      decoded.text() != expected.text()) {
    error = QStringLiteral("PNG pixels or metadata changed for format %1").arg(source.format());
    return false;
  }
  return true;
}

class FailingDevice : public QIODevice {
public:
  explicit FailingDevice(qint64 budget) : remaining_(budget) { open(QIODevice::WriteOnly); }
protected:
  qint64 readData(char *, qint64) override { return -1; }
  qint64 writeData(const char *, qint64 size) override {
    if (size > remaining_)
      return -1;
    remaining_ -= size;
    return size;
  }
private:
  qint64 remaining_;
};
} // namespace

bool runPngSmoke(QString &error) {
  QRandomGenerator random(71);
  for (const QSize size : {QSize(1, 1), QSize(3, 7), QSize(127, 65)}) {
    QImage source(size, QImage::Format_ARGB32);
    for (int y = 0; y < size.height(); ++y)
      for (int x = 0; x < size.width(); ++x)
        source.setPixel(x, y, random.generate());
    source.setDotsPerMeterX(3780);
    source.setDotsPerMeterY(7560);
    for (const auto format : {QImage::Format_RGB32, QImage::Format_RGB888,
                              QImage::Format_ARGB32, QImage::Format_ARGB32_Premultiplied,
                              QImage::Format_RGBA8888, QImage::Format_RGBA8888_Premultiplied,
                              QImage::Format_Grayscale8, QImage::Format_Indexed8,
                              QImage::Format_Mono, QImage::Format_Grayscale16,
                              QImage::Format_RGBA64}) {
      if (!roundTrip(source.convertToFormat(format), error))
        return false;
    }
    QByteArray ordinary;
    QBuffer ordinaryBuffer(&ordinary);
    ordinaryBuffer.open(QIODevice::WriteOnly);
    if (!writePng(source, ordinaryBuffer))
      return false;
    const QSize logical(qMax(1, size.width() / 2), qMax(1, size.height() / 2));
    setPngLogicalSize(source, logical);
    QByteArray tagged;
    QBuffer taggedBuffer(&tagged);
    taggedBuffer.open(QIODevice::WriteOnly);
    if (!writePng(source, taggedBuffer) || !roundTrip(source, error) ||
        pngLogicalSize(QImage::fromData(tagged, "PNG")) != logical ||
        imageData(ordinary).isEmpty() || imageData(ordinary) != imageData(tagged)) {
      error = QStringLiteral("Logical size metadata changed PNG pixels, scale, or fast compression");
      return false;
    }
    source.setColorSpace(QColorSpace(QColorSpace::DisplayP3));
    source.setOffset(QPoint(-12, 43));
    source.setText(QStringLiteral("Description"), QStringLiteral("Screenshot α with metadata"));
    if (!roundTrip(source, error))
      return false;
  }

  QImage precise(7, 3, QImage::Format_RGBA64);
  precise.fill(QColor::fromRgba64(111, 2222, 33333, 44444));
  for (const auto format : {QImage::Format_RGBA64, QImage::Format_RGB30,
                            QImage::Format_A2RGB30_Premultiplied,
                            QImage::Format_Grayscale16}) {
    if (!roundTrip(precise.convertToFormat(format), error))
      return false;
  }

  QImage image(13, 9, QImage::Format_RGBA8888);
  image.fill(Qt::transparent);
  for (const QString &invalid : {QString(), QStringLiteral("0x4"),
                                 QStringLiteral("4x0"), QStringLiteral("-1x4"),
                                 QStringLiteral("14x4"), QStringLiteral("4x10"),
                                 QStringLiteral("4x4x4"), QStringLiteral("4.5x4"),
                                 QStringLiteral("999999999999999999x4"),
                                 QStringLiteral("4x4α")}) {
    image.setText(QStringLiteral("Omasnap logical size"), invalid);
    if (!pngLogicalSize(image).isEmpty() || !roundTrip(image, error)) {
      error = QStringLiteral("Malformed logical size was accepted or damaged PNG metadata");
      return false;
    }
  }
  setPngLogicalSize(image, QSize(6, 4));
  QBuffer closed;
  if (writePng(image, closed)) {
    error = QStringLiteral("PNG output accepted a closed device");
    return false;
  }
  for (const int budget : {0, 8, 33, 55, 70, 90}) {
    FailingDevice failed(budget);
    if (writePng(image, failed) || writePng({}, failed)) {
      error = QStringLiteral("PNG output ignored a write failure or empty image");
      return false;
    }
  }
  // A long scroll exercises the streaming path, above the bounded encoder's
  // scratch budget. Sparse contents keep this regression inexpensive.
  QImage scroll(1024, 33000, QImage::Format_ARGB32);
  scroll.fill(Qt::white);
  scroll.setPixelColor(23, 32999, Qt::red);
  setPngLogicalSize(scroll, QSize(512, 16500));
  QByteArray bytes;
  QBuffer buffer(&bytes);
  if (!buffer.open(QIODevice::WriteOnly) || !writePng(scroll, buffer) ||
      QImage::fromData(bytes, "PNG").convertToFormat(scroll.format()) != scroll ||
      pngLogicalSize(QImage::fromData(bytes, "PNG")) != QSize(512, 16500)) {
    error = QStringLiteral("A long scrolling capture lost pixels in PNG output");
    return false;
  }

  // Synthetic ICC profiles with inconsistent lengths (such as camera JPEGs
  // carrying trailing padding bytes beyond the ICC header's declared length)
  // must still save as PNG while preserving wide-gamut color metadata and pixels.
  const QColorSpace cleanP3(QColorSpace::DisplayP3);
  const QByteArray cleanP3Icc = cleanP3.iccProfile();
  if (cleanP3Icc.size() < 132) {
    error = QStringLiteral("Could not build Display P3 reference ICC profile");
    return false;
  }
  const auto checkMismatchedIcc = [&](const QColorSpace &expectedSpace,
                                      const QByteArray &expectedCleanIcc,
                                      const QByteArray &rawIcc,
                                      bool expectExactCleanBytes,
                                      const QString &label) {
    const QColorSpace mismatched = QColorSpace::fromIccProfile(rawIcc);
    if (!mismatched.isValid() || mismatched.iccProfile().size() != rawIcc.size()) {
      error = QStringLiteral("Synthetic %1 fixture was not kept verbatim by Qt")
                  .arg(label);
      return false;
    }
    QImage wide(19, 13, QImage::Format_ARGB32);
    for (int y = 0; y < wide.height(); ++y)
      for (int x = 0; x < wide.width(); ++x)
        wide.setPixel(x, y, random.generate());
    wide.setDotsPerMeterX(3780);
    wide.setDotsPerMeterY(7560);
    wide.setOffset(QPoint(-7, 11));
    const QSize logical(9, 6);
    setPngLogicalSize(wide, logical);
    wide.setText(QStringLiteral("Description"), QStringLiteral("Wide-gamut fixture"));
    wide.setColorSpace(mismatched);

    QByteArray encoded;
    QBuffer out(&encoded);
    if (!out.open(QIODevice::WriteOnly) || !writePng(wide, out)) {
      error = QStringLiteral("PNG output failed for %1 ICC profile").arg(label);
      return false;
    }
    const QImage decoded = QImage::fromData(encoded, "PNG");
    if (decoded.isNull() ||
        decoded.convertToFormat(QImage::Format_RGBA64) !=
            wide.convertToFormat(QImage::Format_RGBA64) ||
        !decoded.colorSpace().isValid() ||
        decoded.colorSpace() != expectedSpace ||
        decoded.colorSpace().primaries() != expectedSpace.primaries() ||
        (expectExactCleanBytes &&
         decoded.colorSpace().iccProfile() != expectedCleanIcc) ||
        decoded.dotsPerMeterX() != wide.dotsPerMeterX() ||
        decoded.dotsPerMeterY() != wide.dotsPerMeterY() ||
        decoded.offset() != wide.offset() ||
        decoded.text() != wide.text() ||
        pngLogicalSize(decoded) != logical) {
      error = QStringLiteral("PNG output altered pixels or metadata for %1 ICC profile")
                  .arg(label);
      return false;
    }
    FailingDevice failed(24);
    if (writePng(wide, failed)) {
      error = QStringLiteral("PNG output masked a write failure for %1 ICC profile")
                  .arg(label);
      return false;
    }
    return true;
  };
  const QColorSpace cleanSrgb(QColorSpace::SRgb);
  const QByteArray cleanSrgbIcc = cleanSrgb.iccProfile();
  if (!checkMismatchedIcc(cleanP3, cleanP3Icc,
                          cleanP3Icc + QByteArray("\0\0", 2), true,
                          QStringLiteral("DisplayP3-trailing-2-byte")) ||
      !checkMismatchedIcc(cleanP3, cleanP3Icc,
                          cleanP3Icc + QByteArray(4, '\0'), true,
                          QStringLiteral("DisplayP3-trailing-4-byte")) ||
      !checkMismatchedIcc(cleanSrgb, cleanSrgbIcc,
                          cleanSrgbIcc + QByteArray("\0\0", 2), true,
                          QStringLiteral("sRGB-trailing-2-byte"))) {
    return false;
  }
  QByteArray unalignedHeader = cleanP3Icc + QByteArray("\0\0", 2);
  qToBigEndian(static_cast<quint32>(unalignedHeader.size()),
               unalignedHeader.data());
  if (!checkMismatchedIcc(cleanP3, cleanP3Icc, unalignedHeader, false,
                          QStringLiteral("DisplayP3-non-4-byte-aligned-declared"))) {
    return false;
  }
  QByteArray version2Icc = unalignedHeader;
  version2Icc[8] = 2;
  version2Icc[9] = 0x20;
  if (!checkMismatchedIcc(cleanP3, version2Icc,
                          version2Icc + QByteArray(2, '\0'), true,
                          QStringLiteral("DisplayP3-v2-trailing-2-byte"))) {
    return false;
  }

  QByteArray invalidIcc = cleanP3Icc + QByteArray(2, '\0');
  invalidIcc[36] = 'x'; // Break the ICC signature so Qt retains an invalid profile.

  QByteArray opaqueIcc = cleanP3Icc;
  const qsizetype redTransferTag = opaqueIcc.indexOf("rTRC", 132);
  if (redTransferTag < 0) {
    error = QStringLiteral("Could not find the reference ICC red transfer tag");
    return false;
  }
  // A missing red transfer tag prevents Qt from interpreting the space.
  opaqueIcc[redTransferTag] = 'x';

  const auto checkInvalidIcc = [&](const QImage &tagged, const QImage &reference,
                                   const QByteArray &rawIcc) {
    if (tagged.colorSpace().isValid() || tagged.colorSpace().iccProfile() != rawIcc) {
      error = QStringLiteral("Qt did not retain the invalid ICC fixture");
      return false;
    }
    QByteArray encoded;
    QBuffer output(&encoded);
    if (!output.open(QIODevice::WriteOnly) || !writePng(tagged, output)) {
      error = QStringLiteral("PNG output failed with an invalid ICC profile");
      return false;
    }
    const QImage decoded = QImage::fromData(encoded, "PNG");
    const QByteArray expectedIcc = rawIcc == opaqueIcc ? opaqueIcc : QByteArray();
    QImage pixels = decoded.convertToFormat(QImage::Format_RGB32);
    pixels.setColorSpace(QColorSpace());
    if (pixels != reference || decoded.colorSpace().iccProfile() != expectedIcc ||
        decoded.text() != tagged.text()) {
      error = QStringLiteral("PNG output altered pixels, text, or writable ICC data");
      return false;
    }
    return true;
  };

  QImage reference(19, 13, QImage::Format_RGB32);
  reference.fill(QColor(220, 48, 72));
  reference.setPixel(3, 2, qRgb(200, 10, 10));
  for (const QByteArray &rawIcc : {invalidIcc, opaqueIcc}) {
    QImage tagged = reference;
    tagged.setColorSpace(QColorSpace::fromIccProfile(rawIcc));
    tagged.setText(QStringLiteral("Description"), QStringLiteral("ICC fixture"));
    if (!checkInvalidIcc(tagged, reference, rawIcc))
      return false;
  }

  // The opposite mismatch: the header claims more bytes than the JPEG carries.
  QByteArray shortIcc = cleanSrgbIcc;
  qToBigEndian(static_cast<quint32>(shortIcc.size() + 16), shortIcc.data());
  QImage source = reference;
  source.setColorSpace(QColorSpace::fromIccProfile(shortIcc));
  QByteArray jpeg;
  QBuffer jpegBuffer(&jpeg);
  if (!jpegBuffer.open(QIODevice::WriteOnly) || !source.save(&jpegBuffer, "JPEG")) {
    error = QStringLiteral("Could not write the short ICC JPEG fixture");
    return false;
  }
  QImage photo = QImage::fromData(jpeg, "JPEG");
  if (photo.isNull() || !photo.textKeys().isEmpty()) {
    error = QStringLiteral("Could not load a short ICC JPEG without text");
    return false;
  }
  QImage photoPixels = photo.convertToFormat(QImage::Format_RGB32);
  photoPixels.setColorSpace(QColorSpace());
  if (!checkInvalidIcc(photo, photoPixels, shortIcc))
    return false;
  photo.setText(QStringLiteral("Description"), QStringLiteral("Force Qt PNG writer"));
  if (!checkInvalidIcc(photo, photoPixels, shortIcc))
    return false;

  // Exercise the file-open -> render -> save + recent-snap path with a
  // disposable JPEG carrying the odd-length Display P3 ICC profile.
  const QTemporaryDir fixtureDir;
  if (!fixtureDir.isValid()) {
    error = QStringLiteral("Could not create disposable ICC JPEG directory");
    return false;
  }
  const QByteArray previousRecents = qgetenv("OMASNAP_RECENT_DIR");
  const auto restoreRecents = qScopeGuard([&] {
    if (previousRecents.isNull())
      qunsetenv("OMASNAP_RECENT_DIR");
    else
      qputenv("OMASNAP_RECENT_DIR", previousRecents);
  });
  qputenv("OMASNAP_RECENT_DIR",
          fixtureDir.filePath(QStringLiteral("recent")).toUtf8());
  const QByteArray oddP3Icc = cleanP3Icc + QByteArray("\0\0", 2);
  QImage jpegSource(32, 24, QImage::Format_RGB32);
  jpegSource.fill(QColor(220, 48, 72));
  jpegSource.setColorSpace(QColorSpace::fromIccProfile(oddP3Icc));
  const QString jpegPath = fixtureDir.filePath(QStringLiteral("odd-icc.jpg"));
  {
    QImageWriter jpegWriter(jpegPath, "JPEG");
    if (!jpegWriter.write(jpegSource)) {
      error = QStringLiteral("Could not create disposable odd-ICC JPEG fixture");
      return false;
    }
  }
  const QImage loaded(jpegPath);
  if (loaded.isNull() || !loaded.colorSpace().isValid() ||
      loaded.colorSpace().iccProfile().size() != oddP3Icc.size()) {
    error = QStringLiteral("Disposable JPEG fixture did not retain odd-length ICC");
    return false;
  }
  CaptureData capture;
  describeFileCapture(capture, loaded, {});
  const QImage rendered = renderCapture(
      capture, QRectF(QPointF(), capture.previewSize), {}, BackgroundStyle::None);
  const QString savedPath = fixtureDir.filePath(QStringLiteral("saved.png"));
  QString saveError;
  if (!savePngFile(rendered, savedPath, saveError)) {
    error = QStringLiteral("savePngFile failed on odd-ICC JPEG: %1").arg(saveError);
    return false;
  }
  OperationLog log;
  log.previewSize = capture.previewSize;
  QString recentError;
  if (!recordRecentSnap(loaded, log, rendered, recentError)) {
    error = QStringLiteral("recordRecentSnap failed on odd-ICC JPEG: %1")
                .arg(recentError);
    return false;
  }
  const QImage reloadedSaved(savedPath);
  const auto recents = listRecentSnaps();
  if (reloadedSaved.isNull() ||
      reloadedSaved.convertToFormat(QImage::Format_ARGB32) !=
          loaded.convertToFormat(QImage::Format_ARGB32) ||
      reloadedSaved.colorSpace() != cleanP3 ||
      recents.size() != 1) {
    error = QStringLiteral("Saved PNG or recent snap lost pixels or Display P3 profile");
    return false;
  }
  const QImage reloadedRecent(recents.constFirst().sourcePath);
  if (reloadedRecent.isNull() ||
      reloadedRecent.convertToFormat(QImage::Format_ARGB32) !=
          loaded.convertToFormat(QImage::Format_ARGB32) ||
      reloadedRecent.colorSpace() != cleanP3) {
    error = QStringLiteral("Recorded recent source PNG lost pixels or Display P3 profile");
    return false;
  }
  return true;
}

bool runPngLogicalSizeBoundsSmoke(QString &error) {
  // Real display scales, a long scroll capture included, are believed.
  struct Kept {
    QSize pixels;
    QSize logical;
  };
  for (const Kept &kept : {Kept{{2000, 2000}, {2000, 2000}},
                           Kept{{2000, 2000}, {1000, 1000}},
                           Kept{{3200, 2000}, {2560, 1600}},
                           Kept{{2000, 2000}, {500, 500}},
                           Kept{{1024, 33000}, {512, 16500}}}) {
    QImage image(kept.pixels, QImage::Format_RGB32);
    setPngLogicalSize(image, kept.logical);
    if (pngLogicalSize(image) != kept.logical) {
      error = QStringLiteral("A %1x%2 logical size on %3x%4 pixels was refused")
                  .arg(kept.logical.width())
                  .arg(kept.logical.height())
                  .arg(kept.pixels.width())
                  .arg(kept.pixels.height());
      return false;
    }
  }
  // A tag from a PNG anyone can hand to --file is not believed when it
  // claims an impossible scale: it would multiply the frame drawn around
  // the export (and the editor's view) by that factor.
  // An opened file keeps its pixels, so its output scale per axis is the
  // source size over the logical size (what renderCapture multiplies by).
  const auto outputScale = [](const CaptureData &capture) {
    return QSizeF(capture.source.width() / qreal(capture.previewSize.width()),
                  capture.source.height() / qreal(capture.previewSize.height()));
  };
  QImage small(400, 400, QImage::Format_RGB32);
  small.fill(Qt::white);
  for (const char *tag : {"40x40", "99x99", "1x1", "400x10"}) {
    small.setText(QStringLiteral("Omasnap logical size"), QString::fromLatin1(tag));
    CaptureData capture;
    describeFileCapture(capture, small, {});
    const QSizeF scale = outputScale(capture);
    if (scale.width() > 4.0 || scale.height() > 4.0) {
      const QImage framed =
          renderCapture(capture, QRectF(QPointF(), capture.previewSize), {},
                        BackgroundStyle::Slate, false, CanvasBoundaryMode::Framed);
      error = QStringLiteral("Logical size tag %1 on a 400x400 PNG was believed: "
                             "scale %2x%3, framed export %4x%5")
                  .arg(QString::fromLatin1(tag))
                  .arg(scale.width())
                  .arg(scale.height())
                  .arg(framed.width())
                  .arg(framed.height());
      return false;
    }
  }
  // An edit log's preview size sets the same scale and obeys the same bound.
  small.setText(QStringLiteral("Omasnap logical size"), QString());
  OperationLog log;
  log.previewSize = {40, 40};
  CaptureData capture;
  describeFileCapture(capture, small, log);
  const QSizeF scale = outputScale(capture);
  if (scale.width() > 4.0 || scale.height() > 4.0) {
    error = QStringLiteral("An operation log's 40x40 preview size on a 400x400 "
                           "image was believed: scale %1x%2")
                .arg(scale.width())
                .arg(scale.height());
    return false;
  }
  return true;
}
