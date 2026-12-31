/** @fileoverview Final Copy/Save image sizing, after rendering and redaction.
 */
#pragma once

#include <QImage>

struct CaptureData;

/** Use the original display scale only for logical exports of editable
 *  documents. Native saves and ordinary imports keep their source density. */
[[nodiscard]] CaptureData captureForOutput(CaptureData capture, bool logicalSize);

/** Scale the complete, flattened render to its rendered logical dimensions
 *  when enabled. Run on the output worker, never on the working source. */
[[nodiscard]] QImage prepareOutputImage(const QImage &image, const QSize &size,
                                        bool enabled);
