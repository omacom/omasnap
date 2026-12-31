/** @fileoverview Lossless PNG output tuned for screenshot latency. */
#pragma once

class QImage;
class QIODevice;
class QSize;

/** Store/read the capture's logical dimensions without changing its pixels.
 *  PNG text survives file moves and clipboard transfers without a sidecar. */
void setPngLogicalSize(QImage &image, const QSize &size);
/** Set PNG pHYs density for fresh captures using a 72 DPI baseline at 1x
 *  (2835 px/m at 1x, 5669 px/m / 144 DPI at 2x) so every scale prints at the
 *  same physical size. */
void setPngCaptureDensity(QImage &image, const QSize &logicalSize);
[[nodiscard]] QSize pngLogicalSize(const QImage &image);
/** True when `pixels` shown at `logical` means a display scale of 1 to 4 on
 *  both axes, the only scales a tag or operation log may claim. */
[[nodiscard]] bool logicalScaleAllowed(const QSize &pixels, const QSize &logical);

/** Encode on a worker. Preserves pixels and image metadata; does not close
 *  or commit the device. Returns false on encoding or write failure. */
[[nodiscard]] bool writePng(const QImage &image, QIODevice &device);
