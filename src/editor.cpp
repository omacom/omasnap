/** @fileoverview Handles screenshot selection, annotation, and editor drawing.
 */
#include "editor.hpp"
#include "shortcut-guide.hpp"
#include "chrome-theme.hpp"
#include "card-stack.hpp"
#include "pin-file.hpp"

#include "stitch.hpp"
#include "icons.hpp"
#include "eyedropper.hpp"
#include "output-config.hpp"
#include "overlay-chrome.hpp"
#include "palette-config.hpp"
#include "png.hpp"
#include "recent-snaps.hpp"
#include "scroll-capture.hpp"
#include "startup-timing.hpp"
#include "state-marker.hpp"
#include "text-band.hpp"

#include <QtConcurrent/QtConcurrentRun>

#include <QApplication>
#include <QUuid>
#include <QSignalBlocker>
#include <QClipboard>
#include <QCloseEvent>
#include <QCursor>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QEnterEvent>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QFontMetrics>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QLinearGradient>
#include <QRadialGradient>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPainterPathStroker>
#include <QProcess>
#include <QPromise>
#include <QRandomGenerator>
#include <QScreen>
#include <QScopeGuard>
#include <QScrollBar>
#include <QTextBlock>
#include <QTextLayout>
#include <QTextDocument>
#include <QThread>
#include <QTimer>
#include <QWheelEvent>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <utility>
#include <numbers>

/// The inline text editor: a multiline editor whose native caret is hidden (the
/// editor paints a shorter one over the active font's line box) and whose caret
/// rectangle is exposed for that. The caret is hidden through cursorWidth
/// because QPlainTextEdit never consults PM_TextCursorWidth, so a proxy style
/// zeroing that metric leaves the widget's own caret showing under the
/// painted one.
class InlineTextEdit final : public QPlainTextEdit {
public:
  explicit InlineTextEdit(QWidget *parent) : QPlainTextEdit(parent) {
    setCursorWidth(0);
    setFrameShape(QFrame::NoFrame);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    // Wrap like the committed text will: at word boundaries, anywhere within
    // a word too long to fit. The width clamp decides when wrapping bites.
    setLineWrapMode(QPlainTextEdit::NoWrap);
    document()->setDocumentMargin(0);
    // The box is always sized to its text, so it never has anywhere to scroll.
    // Qt does not know that: with wrapping laid out by hand it takes the draft
    // to be as wide as its longest paragraph unwrapped, which leaves the
    // hidden bars a range. Centring the caret at the end of a full line, or a
    // sideways swipe on a touchpad over the box, would then shift every line
    // out from under its pill, and nothing would bring them back.
    for (QScrollBar *bar : {horizontalScrollBar(), verticalScrollBar()}) {
      connect(bar, &QScrollBar::valueChanged, bar, [bar](int value) {
        if (value != 0)
          bar->setValue(0);
      });
    }
  }
  using QPlainTextEdit::cursorRect;
  using QPlainTextEdit::inputMethodQuery;
  using QPlainTextEdit::setViewportMargins;

  // The zero cursorWidth that hides the native caret also gives input methods
  // a zero-width cursor rectangle. QInputMethod only maps a valid rectangle
  // into window coordinates, so fcitx5's Qt plugin, which places its own
  // candidate window, opened it at the editor's top-left corner instead of
  // under the caret.
  QVariant inputMethodQuery(Qt::InputMethodQuery query) const override {
    QVariant value = QPlainTextEdit::inputMethodQuery(query);
    if (query == Qt::ImCursorRectangle) {
      QRectF caret = value.toRectF();
      caret.setWidth(std::max<qreal>(caret.width(), 1.0));
      value = caret;
    }
    return value;
  }

  void setLogicalWrap(Annotation annotation, qreal canvasWidth) {
    logicalText_ = std::move(annotation);
    canvasWidth_ = canvasWidth;
    applyLogicalWrap();
  }

protected:
  void resizeEvent(QResizeEvent *event) override {
    QPlainTextEdit::resizeEvent(event);
    applyLogicalWrap();
  }

private:
  void applyLogicalWrap() {
    if (!logicalText_ || applyingWrap_)
      return;
    applyingWrap_ = true;
    const QFontMetricsF metrics(font());
    auto *plainLayout = static_cast<QPlainTextDocumentLayout *>(document()->documentLayout());
    for (QTextBlock block = document()->begin(); block.isValid(); block = block.next()) {
      plainLayout->ensureBlockLayout(block);
      Annotation paragraph = *logicalText_;
      paragraph.text = block.text();
      const QStringList lines = annotationTextLines(paragraph, canvasWidth_);
      QTextLayout *layout = block.layout();
      QTextOption option = layout->textOption();
      option.setWrapMode(QTextOption::WrapAnywhere);
      layout->setTextOption(option);
      layout->beginLayout();
      int row = 0;
      for (const QString &text : lines) {
        QTextLine line = layout->createLine();
        if (!line.isValid())
          break;
        line.setNumColumns(text.size());
        line.setPosition(QPointF(0, row++ * metrics.lineSpacing()));
      }
      layout->endLayout();
      block.setLineCount(std::max(1, layout->lineCount()));
    }
    plainLayout->requestUpdate();
    applyingWrap_ = false;
  }

  std::optional<Annotation> logicalText_;
  qreal canvasWidth_ = 0;
  bool applyingWrap_ = false;
};

namespace {
constexpr std::array<qreal, 3> kTextSizes{2.0, 5.0, 9.0};
constexpr std::array<const char *, 3> kTextSizeNames{"S", "M", "L"};
constexpr qreal kToolbarWidth = 840;
// Toolbar row to the top of the image below it.
constexpr qreal kToolbarImageGap = 18.0;
// Preserve the editor's established top inset without capture-mode chrome.
constexpr qreal kToolbarTop = 39.0;
/// Extra spacing between toolbar groups (history / style / tools / actions),
/// so the row reads as clusters rather than one flat strip. Ordinary gaps are
/// tightened from 4px to 2.5px; across the 20 gaps that exactly pays for these
/// three 10px additions, keeping the existing 840px toolbar envelope and,
/// crucially, the canvas fit geometry derived from its scale.
constexpr qreal kToolbarGroupGap = 10;
constexpr qreal kMinimumRedactionExtent = 5.0;
constexpr int kBackdropDim = 143;
/// A press held this long without moving lifts the subject under it. Half a
/// second is past any click and short of a deliberate pause before a drag;
/// moving more than kLiftStillPx first leaves the press a click or drag.
/// Until a subject is up (while omalift reads, or once it found none), a hand
/// drifting less than kLiftDriftPx is still the same press; farther, it was a
/// pause before a drag. A subject that is up ends the press.
constexpr int kLiftHoldMs = 500;
constexpr qreal kLiftStillPx = 4.0;
constexpr qreal kLiftDriftPx = 16.0;
// The lift is drawn as Omaview's is (omaview src/LiftLayer.qml), and these
// are its numbers. While omalift reads, a soft patch of light breathes at the
// press (LiftLayer's `working`). When the answer lands, a band of light runs
// out from the press across the subject alone in 450 ms, lighting its edge as
// it passes (`light`, `run`), while the subject rises over a soft shadow
// (`raising`, `liftShadow`), and the picture dims behind it (`dimLevel`).
// Then it rests with a soft light on its edge (`outline`), and a pill comes
// in beside the hand (LiftPill's places).
/// The patch: 72 px out from the press, its breath stepped every 100 ms over
/// a 1.6 s cycle, coming in over 250 ms and going under the band in 200.
constexpr qreal kLiftPatchReach = 72.0;
constexpr int kLiftBreathStepMs = 100;
constexpr int kLiftBreathSteps = 16;
constexpr int kLiftPatchInMs = 250;
constexpr int kLiftPatchOutMs = 200;
/// The run, at an even pace, its front ending 1.17 of the way past the
/// farthest point; the rise, easing out (OutSine); the edge's light coming in
/// once the run is over (Omaview's liftEaseMs).
constexpr int kLiftRunMs = 450;
constexpr int kLiftRiseMs = 250;
constexpr int kLiftEaseMs = 230;
constexpr qreal kLiftRunPast = 1.17;
/// The raised subject's shadow: its silhouette at 0.31, blurred with a sigma
/// of 4.3% of the window's width (or the picture's, if smaller), straight
/// under it.
constexpr qreal kLiftShadowOpacity = 0.31;
constexpr qreal kLiftShadowSigma = 0.043;
constexpr qreal kLiftDim = 0.33;
constexpr qreal kLiftPillHeight = 34.0;
constexpr qreal kLiftPillMargin = 10.0;
/// More of the screen's pixels than this (a subject zoomed far in) are not
/// scaled ahead: the layer is drawn stretched.
constexpr qint64 kLiftRestPixels = 24LL * 1024 * 1024;
/// The light's grid reaches this far past the cutout (logical pixels), for
/// the edge's outer bands, and is no more than this many pixels across.
constexpr qreal kLiftLightPad = 16.0;
constexpr int kLiftLightGrid = 1024;
/// The run's distances from the press are kept in this many steps, so a
/// frame works out the band once per step rather than once per pixel.
constexpr int kLiftRunSteps = 4096;
constexpr int kLiftNoticeMs = 1600;

qreal smoothstep(qreal edge0, qreal edge1, qreal x) {
  const qreal t = std::clamp((x - edge0) / (edge1 - edge0), 0.0, 1.0);
  return t * t * (3.0 - 2.0 * t);
}

/// The run's front isn't a circle: a lumpy loop of one shape that only
/// grows, its radius at an angle as a share of the front's.
qreal liftLump(qreal a) {
  return 1.0 + 0.05 * std::cos(a + 0.6) + 0.16 * std::cos(2 * a + 2.1) +
         0.1 * std::cos(3 * a + 4) + 0.08 * std::cos(4 * a + 1.3) +
         0.06 * std::cos(5 * a + 5.2) + 0.04 * std::cos(6 * a + 3.3);
}

/// How bright the band is `behind` its front: a thin line at the front;
/// then a broad band a twelfth of the way across the subject at 0.2 of white;
/// then a wash at 0.075 out to two fifths of the way across, or 0.7 of the
/// front's radius while it's small, fading over its last two fifths.
qreal liftBandAt(qreal behind, qreal reach, qreal front) {
  const qreal w = std::max<qreal>(1.0, reach);
  const qreal u = behind / w;
  qreal line = 0.0;
  if (behind < 0.004 * w)
    line = 0.55 * std::max<qreal>(0.0, behind) / (0.004 * w);
  else if (behind < 0.012 * w)
    line = 0.55;
  else if (behind < 0.02 * w)
    line = 0.55 * (0.02 * w - behind) / (0.008 * w);
  qreal band = 0.075;
  if (u < 0)
    band = 0.0;
  else if (u < 0.04)
    band = 0.2 * u / 0.04;
  else if (u < 0.12)
    band = 0.2;
  else if (u < 0.2)
    band = 0.2 - 0.125 * (u - 0.12) / 0.08;
  const qreal wash = std::clamp(0.7 * front / w, 0.01, 0.42);
  return std::max(line,
                  band * std::clamp((wash - u) / (0.4 * wash), 0.0, 1.0));
}

/// The band's strength through the run: full a quarter of the way out, down
/// to half as it nears the far side, and gone just past it.
qreal liftRunStrength(qreal p) {
  if (p < 0.25)
    return p / 0.25;
  if (p < 0.5)
    return 1.0;
  if (p < 0.8)
    return 1.0 - 0.5 * (p - 0.5) / 0.3;
  if (p < 0.95)
    return 0.5;
  return 0.5 * std::max<qreal>(0.0, 1.0 - p) / 0.05;
}

/// A blur of an alpha image by three box passes, `radius` each way.
void boxBlurAlpha(std::vector<float> &alpha, int width, int height,
                  int radius) {
  std::vector<float> line;
  const auto pass = [&](int count, int length, auto at) {
    line.resize(static_cast<size_t>(length));
    for (int k = 0; k < count; ++k) {
      for (int i = 0; i < length; ++i)
        line[static_cast<size_t>(i)] = at(k, i);
      float sum = 0.0F;
      for (int i = -radius; i <= radius; ++i)
        sum += line[static_cast<size_t>(std::clamp(i, 0, length - 1))];
      for (int i = 0; i < length; ++i) {
        at(k, i) = sum / static_cast<float>(2 * radius + 1);
        sum += line[static_cast<size_t>(std::min(i + radius + 1, length - 1))] -
               line[static_cast<size_t>(std::max(i - radius, 0))];
      }
    }
  };
  for (int round = 0; round < 3; ++round) {
    pass(height, width, [&](int y, int x) -> float & {
      return alpha[static_cast<size_t>(y) * width + x];
    });
    pass(width, height, [&](int x, int y) -> float & {
      return alpha[static_cast<size_t>(y) * width + x];
    });
  }
}

/// How far each pixel is from the other side of the mask, in pixels: a
/// two-pass chamfer from the pixels where `from` is false.
std::vector<float> chamferDistance(const std::vector<bool> &from, int width,
                                   int height) {
  constexpr float kFar = 1e9F;
  constexpr float kDiagonal = 1.41421356F;
  std::vector<float> d(from.size());
  for (size_t i = 0; i < from.size(); ++i)
    d[i] = from[i] ? kFar : 0.0F;
  const auto at = [&](int x, int y) -> float & {
    return d[static_cast<size_t>(y) * width + x];
  };
  for (int y = 0; y < height; ++y)
    for (int x = 0; x < width; ++x) {
      float &v = at(x, y);
      if (x > 0) v = std::min(v, at(x - 1, y) + 1.0F);
      if (y > 0) {
        v = std::min(v, at(x, y - 1) + 1.0F);
        if (x > 0) v = std::min(v, at(x - 1, y - 1) + kDiagonal);
        if (x + 1 < width) v = std::min(v, at(x + 1, y - 1) + kDiagonal);
      }
    }
  for (int y = height - 1; y >= 0; --y)
    for (int x = width - 1; x >= 0; --x) {
      float &v = at(x, y);
      if (x + 1 < width) v = std::min(v, at(x + 1, y) + 1.0F);
      if (y + 1 < height) {
        v = std::min(v, at(x, y + 1) + 1.0F);
        if (x + 1 < width) v = std::min(v, at(x + 1, y + 1) + kDiagonal);
        if (x > 0) v = std::min(v, at(x - 1, y + 1) + kDiagonal);
      }
    }
  return d;
}

/// The lift's light and shadow from the cutout's alpha alone, on the worker.
/// `density` is cutout pixels per logical pixel, `press` the press in cutout
/// pixels, `turn` the lumpy front's angle, `shadowSigma` in logical pixels.
LiftLight liftLight(const QImage &cutout, qreal density, QPointF press,
                    qreal turn, qreal shadowSigma) {
  LiftLight light;
  if (cutout.isNull())
    return light;
  const qreal padCutout = kLiftLightPad * density;
  const QSizeF full = QSizeF(cutout.size()) + QSizeF(2 * padCutout, 2 * padCutout);
  light.scale = std::min<qreal>(
      1.0, kLiftLightGrid / std::max(full.width(), full.height()));
  light.pad = padCutout * light.scale;
  light.size = QSize(std::max(1, qRound(full.width() * light.scale)),
                     std::max(1, qRound(full.height() * light.scale)));
  const int width = light.size.width();
  const int height = light.size.height();
  const size_t count = static_cast<size_t>(width) * height;
  // Grid pixels per logical pixel: the edge's widths are Omaview's, in
  // logical pixels at any size.
  const qreal g = light.scale * density;

  QImage alphaImage(light.size, QImage::Format_ARGB32_Premultiplied);
  alphaImage.fill(Qt::transparent);
  {
    QPainter painter(&alphaImage);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    painter.drawImage(QRectF(light.pad, light.pad,
                             cutout.width() * light.scale,
                             cutout.height() * light.scale),
                      cutout);
  }
  std::vector<float> alpha(count);
  std::vector<bool> inside(count);
  std::vector<bool> outside(count);
  for (int y = 0; y < height; ++y) {
    const QRgb *row = reinterpret_cast<const QRgb *>(alphaImage.constScanLine(y));
    for (int x = 0; x < width; ++x) {
      const size_t i = static_cast<size_t>(y) * width + x;
      alpha[i] = qAlpha(row[x]) / 255.0F;
      inside[i] = alpha[i] >= 0.5F;
      outside[i] = !inside[i];
    }
  }
  // Signed distance to the edge in logical pixels, positive inside.
  const std::vector<float> in = chamferDistance(inside, width, height);
  const std::vector<float> out = chamferDistance(outside, width, height);
  std::vector<float> edgeDistance(count);
  for (size_t i = 0; i < count; ++i)
    edgeDistance[i] = static_cast<float>(
        (inside[i] ? in[i] - 0.5F : -(out[i] - 0.5F)) / g);

  // Coverage of a band `width` logical pixels wide lying wholly on one side
  // of the edge (`side` +1 inside, -1 outside), or centred on it (0).
  const auto band = [&](size_t i, qreal widthPx, int side) {
    const qreal d = edgeDistance[i];
    if (side == 0)
      return std::clamp((widthPx / 2.0 - std::abs(d)) * g + 0.5, 0.0, 1.0);
    const qreal s = side * d;
    return std::clamp(std::min(s * g + 0.5, (widthPx - s) * g + 0.5), 0.0, 1.0);
  };

  std::vector<quint16> lit(count);
  std::vector<float> fromPress(count, -1.0F);
  light.edge = QImage(light.size, QImage::Format_ARGB32_Premultiplied);
  const QPointF pressGrid = (press + QPointF(padCutout, padCutout)) * light.scale;
  // The edge at rest: a faint core on the edge melting some 12 px into the
  // subject, a hint of it just outside, and a faint shade beyond that so it
  // reads on a light subject too (LiftLayer's outline Bands, in order).
  struct Band { qreal width; int side; qreal alpha; bool white; };
  static constexpr std::array<Band, 7> kRest{{{12, -1, 0.04, false},
                                              {5, -1, 0.06, false},
                                              {1.5, -1, 0.12, true},
                                              {12, 1, 0.05, true},
                                              {6, 1, 0.09, true},
                                              {3, 1, 0.12, true},
                                              {1, 1, 0.22, true}}};
  // The edge the run lights: a soft line about 2.3 px across at half its
  // height and nearly white at its middle (LiftLayer's rim).
  static constexpr std::array<std::pair<qreal, qreal>, 3> kRim{
      {{8.0, 0.05}, {3.5, 0.16}, {1.5, 0.55}}};
  float reach = 0.0F;
  float farthest = 0.0F;
  for (int y = 0; y < height; ++y) {
    QRgb *row = reinterpret_cast<QRgb *>(light.edge.scanLine(y));
    for (int x = 0; x < width; ++x) {
      const size_t i = static_cast<size_t>(y) * width + x;
      // Omaview cuts the mask's soft edge at its middle.
      const int veil = qRound(255 * smoothstep(0.3, 0.7, alpha[i]));
      qreal rim = 0.0;
      for (const auto &[w, a] : kRim)
        rim = a * band(i, w, 0) + rim * (1.0 - a * band(i, w, 0));
      lit[i] = static_cast<quint16>(veil << 8 | qRound(255 * rim));
      qreal r = 0.0;
      qreal c = 0.0;
      for (const Band &b : kRest) {
        const qreal a = b.alpha * band(i, b.width, b.side);
        c = (b.white ? a : 0.0) + c * (1.0 - a);
        r = a + r * (1.0 - a);
      }
      const int ra = qRound(255 * r);
      const int rc = std::min(ra, static_cast<int>(qRound(255 * c)));
      row[x] = qRgba(rc, rc, rc, ra);
      if (lit[i] == 0)
        continue;
      const qreal dx = x + 0.5 - pressGrid.x();
      const qreal dy = y + 0.5 - pressGrid.y();
      const float from = static_cast<float>(
          std::hypot(dx, dy) / liftLump(std::atan2(dy, dx) - turn));
      fromPress[i] = from;
      farthest = std::max(farthest, from);
      if (inside[i])
        reach = std::max(reach, from);
    }
  }
  light.reach = std::max(1.0F, reach);
  // Each lit pixel's distance in steps, with what it lights, in one word.
  light.step = std::max(farthest, 1.0F) / (kLiftRunSteps - 1);
  light.run.assign(count, 0);
  light.rows.assign(static_cast<size_t>(height), {kLiftRunSteps, 0});
  for (int y = 0; y < height; ++y) {
    auto &[first, last] = light.rows[static_cast<size_t>(y)];
    for (int x = 0; x < width; ++x) {
      const size_t i = static_cast<size_t>(y) * width + x;
      if (lit[i] == 0)
        continue;
      const auto at = static_cast<quint16>(std::lround(fromPress[i] / light.step));
      light.run[i] = static_cast<quint32>(at) << 16 | lit[i];
      first = std::min(first, at);
      last = std::max(last, at);
    }
  }

  // The shadow: worked out small, where three box passes of radius 3 give a
  // sigma of about 3.5 pixels, and stretched back up when drawn.
  const qreal sigmaCutout = std::max<qreal>(1.0, shadowSigma * density);
  const qreal small = std::min<qreal>(1.0, 3.46 / sigmaCutout);
  light.shadowPad = 2.5 * sigmaCutout;
  const QSize shadowSize(
      std::max(1, qRound((cutout.width() + 2 * light.shadowPad) * small)),
      std::max(1, qRound((cutout.height() + 2 * light.shadowPad) * small)));
  QImage silhouette(shadowSize, QImage::Format_ARGB32_Premultiplied);
  silhouette.fill(Qt::transparent);
  {
    QPainter painter(&silhouette);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    painter.drawImage(QRectF(light.shadowPad * small, light.shadowPad * small,
                             cutout.width() * small, cutout.height() * small),
                      cutout);
  }
  const int sw = shadowSize.width();
  const int sh = shadowSize.height();
  std::vector<float> shade(static_cast<size_t>(sw) * sh);
  for (int y = 0; y < sh; ++y) {
    const QRgb *row = reinterpret_cast<const QRgb *>(silhouette.constScanLine(y));
    for (int x = 0; x < sw; ++x)
      shade[static_cast<size_t>(y) * sw + x] = qAlpha(row[x]) / 255.0F;
  }
  boxBlurAlpha(shade, sw, sh, 3);
  light.shadow = QImage(shadowSize, QImage::Format_ARGB32_Premultiplied);
  for (int y = 0; y < sh; ++y) {
    QRgb *row = reinterpret_cast<QRgb *>(light.shadow.scanLine(y));
    for (int x = 0; x < sw; ++x)
      row[x] = qRgba(0, 0, 0,
                     qRound(255 * std::clamp(shade[static_cast<size_t>(y) * sw + x],
                                             0.0F, 1.0F)));
  }
  return light;
}

/// How much a landed subject grows as it rises: about 2.2% of the picture
/// along the side it fills most of, so a large and a small subject come up
/// by about the same distance, and by no more than 12% of a small one.
qreal liftRaiseFor(const QRect &bounds, const QSize &source) {
  if (source.isEmpty() || bounds.isEmpty())
    return 1.0;
  const qreal share = std::max(bounds.width() / qreal(source.width()),
                               bounds.height() / qreal(source.height()));
  return std::min(1.12, 1.0 + 0.022 / std::max(0.05, share));
}

/// Where the cutout at `bounds` (in `source`'s pixels), its light's grid and
/// its shadow sit with the picture shown at `view`, in logical pixels,
/// raised about the cutout's middle by `rise`.
LiftFrame liftFrameFor(const QRect &bounds, const LiftLight &light,
                       const QSize &source, const QRectF &view, qreal rise) {
  if (source.isEmpty() || bounds.isEmpty())
    return {};
  const qreal scaleX = view.width() / source.width();
  const qreal scaleY = view.height() / source.height();
  const QRectF placed(view.x() + bounds.x() * scaleX, view.y() + bounds.y() * scaleY,
                      bounds.width() * scaleX, bounds.height() * scaleY);
  const QPointF centre = placed.center();
  const auto raised = [&](const QRectF &r) {
    return QRectF(centre + (r.topLeft() - centre) * rise, r.size() * rise);
  };
  const qreal gridPad = light.scale > 0 ? light.pad / light.scale : 0.0;
  const QRectF grid = placed.adjusted(-gridPad * scaleX, -gridPad * scaleY,
                                      gridPad * scaleX, gridPad * scaleY);
  const QRectF shadow = placed.adjusted(
      -light.shadowPad * scaleX, -light.shadowPad * scaleY,
      light.shadowPad * scaleX, light.shadowPad * scaleY);
  return {raised(placed), raised(grid), raised(shadow)};
}

/// The landed subject at rest, each layer scaled once to the screen's pixels
/// (`dpr` of them to a logical one), on the worker.
LiftRest liftRestFor(const SubjectLift &lift, const LiftLight &light,
                     const QSize &source, const QRectF &view, qreal dpr) {
  LiftRest rest;
  rest.frame = liftFrameFor(lift.bounds, light, source, view,
                            liftRaiseFor(lift.bounds, source));
  const auto scaled = [dpr](const QImage &image, const QRectF &rect) {
    const QSize size = (rect.size() * dpr).toSize();
    if (image.isNull() || size.isEmpty())
      return QImage();
    if (qint64(size.width()) * size.height() > kLiftRestPixels)
      return image;
    QImage shown = image.scaled(size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                       .convertToFormat(QImage::Format_ARGB32_Premultiplied);
    shown.setDevicePixelRatio(dpr);
    return shown;
  };
  rest.cutout = scaled(lift.cutout, rest.frame.cutout);
  // The shadow is a blur: it stays small, and is drawn stretched.
  rest.shadow = light.shadow;
  rest.edge = scaled(light.edge, rest.frame.grid);
  return rest;
}

qreal highlighterPreviewHeight(qreal annotationSize) {
  return std::max<qreal>(6.0, annotationSize * 3.0);
}

QRectF highlighterIBeamBounds(const QPointF &center, qreal height,
                              qreal scale) {
  const qreal safeScale = std::max<qreal>(scale, 0.01);
  const qreal serifHalfWidth =
      std::clamp(height * 0.18, 5.0 / safeScale, 9.0 / safeScale);
  return {center.x() - serifHalfWidth, center.y() - height / 2.0,
          serifHalfWidth * 2.0, height};
}

void paintHighlighterIBeam(QPainter &painter, const QPointF &center,
                           qreal height, qreal scale) {
  const qreal safeScale = std::max<qreal>(scale, 0.01);
  const QRectF bounds = highlighterIBeamBounds(center, height, safeScale);
  const qreal spineHalfWidth = 1.5 / safeScale;
  const qreal serifHeight = std::min(
      height / 2.0,
      std::clamp(height * 0.08, 2.0 / safeScale, 4.0 / safeScale));
  const qreal innerTop = bounds.top() + serifHeight;
  const qreal innerBottom = bounds.bottom() - serifHeight;

  QPainterPath beam;
  beam.moveTo(bounds.topLeft());
  beam.lineTo(bounds.topRight());
  beam.lineTo(bounds.right(), innerTop);
  beam.lineTo(center.x() + spineHalfWidth, innerTop);
  beam.lineTo(center.x() + spineHalfWidth, innerBottom);
  beam.lineTo(bounds.right(), innerBottom);
  beam.lineTo(bounds.bottomRight());
  beam.lineTo(bounds.bottomLeft());
  beam.lineTo(bounds.left(), innerBottom);
  beam.lineTo(center.x() - spineHalfWidth, innerBottom);
  beam.lineTo(center.x() - spineHalfWidth, innerTop);
  beam.lineTo(bounds.left(), innerTop);
  beam.closeSubpath();

  painter.save();
  painter.setRenderHint(QPainter::Antialiasing, true);
  painter.setBrush(QColor(255, 255, 255, 242));
  painter.setPen(QPen(QColor(0, 0, 0, 217), 1.6 / safeScale,
                      Qt::SolidLine, Qt::SquareCap, Qt::MiterJoin));
  painter.drawPath(beam);
  painter.restore();
}

/// Beside the snapshots and the instance lock, in the private runtime dir.
/// Session scratch, not configuration: gone at reboot, and a region only
/// means anything for the screen it was drawn on. Mirrors the scroll
/// capture's stored region; the two can share helpers once both are in.
QString storedCaptureRegionPath() {
  const QString runtime = secureRuntimeDirectory();
  if (runtime.isEmpty())
    return {};
  return QDir(runtime).filePath(QStringLiteral("capture-region"));
}

QString formatStoredRegion(const QString &monitor, const QSize &surface,
                           const QRect &region) {
  return QStringLiteral("%1 %2 %3 %4 %5 %6 %7")
      .arg(monitor.isEmpty() ? QStringLiteral("?") : monitor)
      .arg(surface.width())
      .arg(surface.height())
      .arg(region.x())
      .arg(region.y())
      .arg(region.width())
      .arg(region.height());
}

/// The region in `line`, or a null rect when it was written for a different
/// monitor or surface size, does not fit, or is not what we wrote. Anything
/// unreadable is simply not offered; there is nothing to migrate.
QRect parseStoredRegion(const QString &line, const QString &monitor,
                        const QSize &surface) {
  const QStringList fields = line.trimmed().split(QLatin1Char(' '));
  if (fields.size() != 7)
    return {};
  if (fields.at(0) != (monitor.isEmpty() ? QStringLiteral("?") : monitor))
    return {};
  bool ok = true;
  int values[6] = {};
  for (int index = 0; index < 6; ++index) {
    bool field = false;
    values[index] = fields.at(index + 1).toInt(&field);
    ok = ok && field;
  }
  if (!ok || QSize(values[0], values[1]) != surface)
    return {};
  const QRect region(values[2], values[3], values[4], values[5]);
  if (region.width() < 32 || region.height() < 32 ||
      !QRect(QPoint(), surface).contains(region))
    return {};
  return region;
}
constexpr qreal kNudgeStep = 1.0;
constexpr qreal kNudgeStepShift = 10.0;

/** Keeps a downward submenu alive while the pointer travels toward it. */
bool inDownwardSubmenuTriangle(const QPointF &origin, const QRectF &submenu,
                               const QPointF &pointer) {
  if (origin.isNull() || pointer.y() < origin.y() ||
      pointer.y() > submenu.bottom() + 6.0)
    return false;
  QPolygonF triangle;
  triangle << origin << submenu.bottomLeft() + QPointF(-8, 6)
           << submenu.bottomRight() + QPointF(8, 6);
  return triangle.containsPoint(pointer, Qt::OddEvenFill);
}
/// Arrow presses closer together than this share one undo entry, so a held
/// key reads as one move.
constexpr qint64 kNudgeCoalesceMs = 100;
/// How long after the last wheel notch the selection chrome stays faint. Long
/// enough to cover a run of notches, short enough that it is back before the
/// hand has left the wheel.
constexpr int kAdjustSettleMs = 400;
/// How long the recents shelf takes to fan out or fold back.
constexpr int kRecentsFanMs = 180;
/// Box a shelf card fits in (logical px): small enough to stay out of the way.
constexpr qreal kRecentCardWidth = 112.0;
constexpr qreal kRecentCardHeight = 84.0;
constexpr qreal kRecentCardGap = 10.0;
constexpr qreal kRecentEdgeMargin = 18.0;

qreal toolbarScale(qreal availableWidth) {
  constexpr qreal sideMargins = 16.0;
  return std::min<qreal>(
      1.0,
      std::max<qreal>(0.1, (availableWidth - sideMargins) / kToolbarWidth));
}
// A spotlight at 1x is not a failed zoom, it is a plain highlight: the dimming
// still isolates the region. Name that state so it reads as somewhere to stop
// rather than the bottom of a range.
/// The whole state of a spotlight in one line. Adjusting one of the three
/// settings still reports all three: they interact (a ring reads differently
/// at 3× than at 1×), and the two you are not touching should not have to be
/// remembered or re-discovered by pressing keys to find out.
QString spotlightStatus(SpotlightShape shape, qreal magnification,
                        qreal border) {
  const QString shapeName = shape == SpotlightShape::Ellipse
                                ? QStringLiteral("ellipse")
                            : shape == SpotlightShape::Rectangle
                                ? QStringLiteral("rectangle")
                                : QStringLiteral("rounded");
  const QString zoom =
      magnification <= 1.0
          ? QStringLiteral("no zoom")
          : QStringLiteral("%1×").arg(magnification, 0, 'f', 1);
  const QString ring = border <= 0.0
                           ? QStringLiteral("no border")
                           : QStringLiteral("border %1").arg(qRound(border));
  return QStringLiteral("Spotlight · %1 · %2 · %3 · S cycles shape · wheel "
                        "zooms · Alt+wheel border")
      .arg(shapeName, zoom, ring);
}

} // namespace

QString spotlightStatusForTest(SpotlightShape shape, qreal magnification,
                               qreal border) {
  return spotlightStatus(shape, magnification, border);
}

namespace {
bool hasEndpointHandles(Annotation::Kind kind) {
  return kind == Annotation::Kind::Arrow || kind == Annotation::Kind::Line ||
         kind == Annotation::Kind::Rectangle ||
         kind == Annotation::Kind::Ellipse ||
         kind == Annotation::Kind::Redaction ||
         kind == Annotation::Kind::Spotlight;
}

/// Any handle drag on a layer (as opposed to a move, or a capture crop).
bool isLayerResize(CaptureEditor::Interaction interaction) {
  return interaction >= CaptureEditor::Interaction::ResizeStart &&
         interaction <= CaptureEditor::Interaction::ResizeLeft;
}

/// The eight handles that reshape a box, as opposed to the two ends of a line.
bool isBoxResize(CaptureEditor::Interaction interaction) {
  return interaction >= CaptureEditor::Interaction::ResizeTopLeft &&
         interaction <= CaptureEditor::Interaction::ResizeLeft;
}

/// How far from an edge a press still counts as grabbing it: wide enough to
/// hit without aiming, since some layers are grabbable only by their border.
constexpr qreal kEdgeGrabTolerance = 12.0;

bool showsSelectionBounds(Annotation::Kind kind) {
  return kind != Annotation::Kind::Arrow && kind != Annotation::Kind::Line;
}

bool showsSpotlight(const QVector<Annotation> &annotations) {
  return std::any_of(annotations.cbegin(), annotations.cend(),
                     [](const Annotation &annotation) {
                       return annotation.kind == Annotation::Kind::Spotlight;
                     });
}

bool isStrokeKind(Annotation::Kind kind) {
  return kind == Annotation::Kind::Freehand ||
         kind == Annotation::Kind::Highlighter;
}

qreal strokeHitTolerance(const Annotation &annotation) {
  if (annotation.kind == Annotation::Kind::Highlighter)
    return std::max<qreal>(8.0, annotation.size * 3.0 + 4.0);
  return std::max<qreal>(8.0, annotation.size + 4.0);
}
void translateAnnotation(Annotation &annotation, const QPointF &delta) {
  annotation.start += delta;
  if (hasEndpointHandles(annotation.kind) || isStrokeKind(annotation.kind))
    annotation.end += delta;
  if (annotation.curveControl)
    *annotation.curveControl += delta;
  if (isStrokeKind(annotation.kind)) {
    for (QPointF &point : annotation.points)
      point += delta;
    if (annotation.kind == Annotation::Kind::Freehand) {
      for (QPointF &point : annotation.rawPoints)
        point += delta;
    }
  }
}

/// A redaction's mosaic seed; zero is reserved for "not yet seeded".
quint32 freshRedactionSeed() {
  const quint32 seed = QRandomGenerator::system()->generate();
  return seed == 0 ? 1 : seed;
}

/// Offset for a duplicated layer: down-left by default, flipped per axis
/// when that would push the copy off the canvas and the other way fits.
QPointF duplicateOffset(const QRectF &bounds, const QRectF &canvas) {
  constexpr qreal step = 100.0;
  qreal dx = -step;
  qreal dy = step;
  if (bounds.left() + dx < canvas.left() &&
      bounds.right() - dx <= canvas.right())
    dx = -dx;
  if (bounds.bottom() + dy > canvas.bottom() &&
      bounds.top() - dy >= canvas.top())
    dy = -dy;
  return {dx, dy};
}

/// Endpoint that keeps the original |dx|:|dy| ratio around the fixed
/// endpoint while a bounding-box shape is resized with Shift; the axis the
/// user has scaled more wins and the other follows.
QPointF aspectLockedEndpoint(const QPointF &fixed,
                             const QPointF &originalMoving,
                             const QPointF &candidate) {
  const QPointF original = originalMoving - fixed;
  if (qFuzzyIsNull(original.x()) || qFuzzyIsNull(original.y()))
    return candidate;
  const QPointF offset = candidate - fixed;
  const qreal scale = std::max(std::abs(offset.x()) / std::abs(original.x()),
                               std::abs(offset.y()) / std::abs(original.y()));
  const qreal signX = offset.x() < 0 ? -1.0 : 1.0;
  const qreal signY = offset.y() < 0 ? -1.0 : 1.0;
  return fixed + QPointF(signX * scale * std::abs(original.x()),
                         signY * scale * std::abs(original.y()));
}

/// Unit move for an arrow key; null for any other key.
QPointF arrowKeyDelta(int key, qreal step) {
  switch (key) {
  case Qt::Key_Left:
    return {-step, 0};
  case Qt::Key_Right:
    return {step, 0};
  case Qt::Key_Up:
    return {0, -step};
  case Qt::Key_Down:
    return {0, step};
  default:
    return {};
  }
}

bool supportsCreationConstraint(CaptureEditor::Tool tool) {
  return tool == CaptureEditor::Tool::Arrow ||
         tool == CaptureEditor::Tool::Line ||
         tool == CaptureEditor::Tool::Rectangle ||
         tool == CaptureEditor::Tool::Ellipse ||
         tool == CaptureEditor::Tool::Spotlight;
}

bool supportsCenteredCreation(CaptureEditor::Tool tool) {
  return tool == CaptureEditor::Tool::Rectangle ||
         tool == CaptureEditor::Tool::Ellipse ||
         tool == CaptureEditor::Tool::Spotlight;
}

bool supportsOffCanvasCreation(CaptureEditor::Tool tool) {
  switch (tool) {
  case CaptureEditor::Tool::Arrow:
  case CaptureEditor::Tool::Line:
  case CaptureEditor::Tool::Freehand:
  case CaptureEditor::Tool::Highlighter:
  case CaptureEditor::Tool::Spotlight:
  case CaptureEditor::Tool::Marker:
  case CaptureEditor::Tool::Rectangle:
  case CaptureEditor::Tool::Ellipse:
  case CaptureEditor::Tool::Text:
    return true;
  case CaptureEditor::Tool::Select:
  case CaptureEditor::Tool::Redact:
  case CaptureEditor::Tool::Cut:
  case CaptureEditor::Tool::Ocr:
  case CaptureEditor::Tool::Eyedropper:
    return false;
  }
  return false;
}

bool requiresSourcePixels(CaptureEditor::Tool tool) {
  return tool == CaptureEditor::Tool::Redact ||
         tool == CaptureEditor::Tool::Cut || tool == CaptureEditor::Tool::Ocr ||
         tool == CaptureEditor::Tool::Eyedropper;
}

QString toolAction(CaptureEditor::Tool tool) {
  switch (tool) {
  case CaptureEditor::Tool::Select:
    return QStringLiteral("tool-select");
  case CaptureEditor::Tool::Arrow:
    return QStringLiteral("tool-arrow");
  case CaptureEditor::Tool::Line:
    return QStringLiteral("tool-line");
  case CaptureEditor::Tool::Spotlight:
    return QStringLiteral("tool-spotlight");
  case CaptureEditor::Tool::Freehand:
    return QStringLiteral("tool-freehand");
  case CaptureEditor::Tool::Highlighter:
    return QStringLiteral("tool-highlighter");
  case CaptureEditor::Tool::Marker:
    return QStringLiteral("tool-marker");
  case CaptureEditor::Tool::Rectangle:
    return QStringLiteral("tool-rectangle");
  case CaptureEditor::Tool::Ellipse:
    return QStringLiteral("tool-ellipse");
  case CaptureEditor::Tool::Redact:
    return QStringLiteral("tool-redact");
  case CaptureEditor::Tool::Cut:
    return QStringLiteral("tool-cut");
  case CaptureEditor::Tool::Text:
    return QStringLiteral("tool-text");
  case CaptureEditor::Tool::Ocr:
    return QStringLiteral("tool-ocr");
  case CaptureEditor::Tool::Eyedropper:
    return QStringLiteral("tool-eyedropper");
  }
  return {};
}

// Annotation kind a drag-to-create tool previews and commits (OCR only
// previews its rectangle).
Annotation::Kind dragShapeKind(CaptureEditor::Tool tool) {
  switch (tool) {
  case CaptureEditor::Tool::Rectangle:
  case CaptureEditor::Tool::Ocr:
    return Annotation::Kind::Rectangle;
  case CaptureEditor::Tool::Ellipse:
    return Annotation::Kind::Ellipse;
  case CaptureEditor::Tool::Line:
    return Annotation::Kind::Line;
  case CaptureEditor::Tool::Arrow:
  default:
    return Annotation::Kind::Arrow;
  }
}

constexpr qreal kCornerRadiusStep = 2.0;
constexpr qreal kMaximumCornerRadius = 24.0;

QString fillName(bool filled) {
  return filled ? QStringLiteral("Filled") : QStringLiteral("Hollow");
}

QString cornerName(qreal radius) {
  return radius > 0.0 ? QStringLiteral("%1 px corners").arg(qRound(radius))
                      : QStringLiteral("square corners");
}

TextBackground nextTextBackground(TextBackground background) {
  switch (background) {
  case TextBackground::Pill:
    return TextBackground::Outline;
  case TextBackground::Outline:
    return TextBackground::Plain;
  case TextBackground::Plain:
    return TextBackground::Pill;
  }
  return TextBackground::Pill;
}

QString textBackgroundName(TextBackground background) {
  switch (background) {
  case TextBackground::Pill:
    return QStringLiteral("Pill");
  case TextBackground::Outline:
    return QStringLiteral("Outline");
  case TextBackground::Plain:
    return QStringLiteral("Plain");
  }
  return QStringLiteral("Pill");
}

TextFont nextTextFont(TextFont textFont) {
  switch (textFont) {
  case TextFont::Neucha:
    return TextFont::JetBrainsMono;
  case TextFont::JetBrainsMono:
    return TextFont::InterDisplay;
  case TextFont::InterDisplay:
    return TextFont::Neucha;
  }
  return TextFont::Neucha;
}

QString redactionStyleName(RedactionStyle style) {
  return style == RedactionStyle::Solid ? QStringLiteral("Solid")
                                        : QStringLiteral("Pixelate");
}

QString arrowStyleName(ArrowStyle style) {
  switch (style) {
  case ArrowStyle::Standard:
    return QStringLiteral("Standard");
  case ArrowStyle::Pointy:
    return QStringLiteral("Pointy");
  case ArrowStyle::Curved:
    return QStringLiteral("Curved");
  case ArrowStyle::Double:
    return QStringLiteral("Double");
  }
  return QStringLiteral("Standard");
}

QString arrowToolAction(ArrowStyle style) {
  switch (style) {
  case ArrowStyle::Standard:
    return QStringLiteral("tool-arrow-standard");
  case ArrowStyle::Pointy:
    return QStringLiteral("tool-arrow-pointy");
  case ArrowStyle::Curved:
    return QStringLiteral("tool-arrow-curved");
  case ArrowStyle::Double:
    return QStringLiteral("tool-arrow-double");
  }
  return QStringLiteral("tool-arrow-standard");
}

ArrowStyle nextArrowStyle(ArrowStyle style) {
  switch (style) {
  case ArrowStyle::Standard:
    return ArrowStyle::Pointy;
  case ArrowStyle::Pointy:
    return ArrowStyle::Curved;
  case ArrowStyle::Curved:
    return ArrowStyle::Double;
  case ArrowStyle::Double:
    return ArrowStyle::Standard;
  }
  return ArrowStyle::Standard;
}

qreal constrainedRedactionCoordinate(qreal candidate, qreal fixed,
                                     qreal original) {
  return original <= fixed
             ? std::min(candidate, fixed - kMinimumRedactionExtent)
             : std::max(candidate, fixed + kMinimumRedactionExtent);
}

QPointF constrainedRedactionEndpoint(const QPointF &candidate,
                                     const QPointF &fixed,
                                     const QPointF &original) {
  return {
      constrainedRedactionCoordinate(candidate.x(), fixed.x(), original.x()),
      constrainedRedactionCoordinate(candidate.y(), fixed.y(), original.y())};
}

/// One top-to-bottom pass of the OCR scan band.
constexpr qint64 kOcrSweepMs = 1200;

void drawInstantTooltip(QPainter &painter, const QRect &bounds,
                        const QRectF &anchor, const QString &text) {
  if (text.isEmpty())
    return;
  painter.setFont(chromeFont(12));
  const qreal width = painter.fontMetrics().horizontalAdvance(text) + 20;
  const qreal height = 28;
  qreal x = std::clamp(anchor.center().x() - width / 2.0, 8.0,
                       std::max(8.0, bounds.width() - width - 8.0));
  qreal y = anchor.top() - height - 7;
  if (y < 6)
    y = anchor.bottom() + 7;
  const QRectF pill(x, y, width, height);
  painter.setPen(QPen(chromeTheme().tooltipBorder, 1));
  painter.setBrush(chromeTheme().tooltipBackground);
  painter.drawRoundedRect(pill, 7, 7);
  painter.setPen(chromeTheme().tooltipText);
  painter.drawText(pill, Qt::AlignCenter, text);
}

/**
 * Formats a native pixel size for the measurement readout. The number is the
 * pixel count the export actually carries, which on a scaled monitor is not
 * the logical size the pointer moves through.
 */
QString formatPixelSize(const QSizeF &size) {
  return QStringLiteral("%1 × %2")
      .arg(qRound(size.width()))
      .arg(qRound(size.height()));
}

QString formatPixelPoint(const QPointF &point) {
  return QStringLiteral("%1, %2").arg(qRound(point.x())).arg(qRound(point.y()));
}

/**
 * Draws the measurement readout below-right of the pointer, flipping to the
 * opposite side instead of clipping at an overlay edge. Digits use the fixed
 * font so a live drag does not jitter the pill width per frame.
 */
/// Where drawMeasureBadge puts `text` by `cursor`, measured as it draws it.
QRectF measureBadgeRect(const QRect &bounds, const QPointF &cursor,
                        const QString &text, const QFontMetrics &metrics) {
  const qreal width = metrics.horizontalAdvance(text) + 16;
  constexpr qreal height = 22;
  constexpr qreal gap = 15;
  constexpr qreal margin = 6;
  qreal x = cursor.x() + gap;
  if (x + width > bounds.width() - margin)
    x = cursor.x() - gap - width;
  qreal y = cursor.y() + gap;
  if (y + height > bounds.height() - margin)
    y = cursor.y() - gap - height;
  return {
      std::clamp(x, margin, std::max(margin, bounds.width() - width - margin)),
      std::clamp(y, margin,
                 std::max(margin, bounds.height() - height - margin)),
      width, height};
}

void drawMeasureBadge(QPainter &painter, const QRect &bounds,
                      const QPointF &cursor, const QString &text) {
  if (text.isEmpty())
    return;
  painter.setFont(chromeMonoFont(12, true));
  const QRectF pill =
      measureBadgeRect(bounds, cursor, text, painter.fontMetrics());
  painter.setPen(QPen(chromeTheme().panelBorder.brush(pill), 1));
  painter.setBrush(chromeTheme().surface);
  painter.drawRoundedRect(pill, 6, 6);
  painter.setPen(chromeTheme().foreground);
  painter.drawText(pill, Qt::AlignCenter, text);
}

QString backgroundName(BackgroundStyle style) {
  switch (style) {
  case BackgroundStyle::None:
    return QStringLiteral("None");
  case BackgroundStyle::Off:
    return QStringLiteral("Off");
  case BackgroundStyle::Slate:
    return QStringLiteral("Window gray");
  case BackgroundStyle::Aurora:
    return QStringLiteral("Aurora");
  case BackgroundStyle::Sunset:
    return QStringLiteral("Sunset");
  case BackgroundStyle::Lagoon:
    return QStringLiteral("Lagoon");
  case BackgroundStyle::Violet:
    return QStringLiteral("Violet");
  case BackgroundStyle::Custom:
    return QStringLiteral("Custom");
  }
  return {};
}

QString canvasBoundaryName(CanvasBoundaryMode mode) {
  switch (mode) {
  case CanvasBoundaryMode::Framed:
    return QStringLiteral("Framed");
  case CanvasBoundaryMode::Overflow:
    return QStringLiteral("Overflow");
  case CanvasBoundaryMode::Image:
    return QStringLiteral("Image");
  }
  return {};
}
} // namespace

QPointF constrainedCreationEndpoint(CaptureEditor::Tool tool,
                                    const QPointF &start, const QPointF &end) {
  const QPointF delta = end - start;
  if (tool == CaptureEditor::Tool::Rectangle ||
      tool == CaptureEditor::Tool::Ellipse ||
      tool == CaptureEditor::Tool::Spotlight) {
    const qreal extent = std::max(std::abs(delta.x()), std::abs(delta.y()));
    if (qFuzzyIsNull(extent))
      return end;
    const qreal xDirection = delta.x() < 0 ? -1.0 : 1.0;
    const qreal yDirection = delta.y() < 0 ? -1.0 : 1.0;
    return start + QPointF(xDirection * extent, yDirection * extent);
  }
  if (tool == CaptureEditor::Tool::Arrow || tool == CaptureEditor::Tool::Line) {
    const qreal length = QLineF(start, end).length();
    if (qFuzzyIsNull(length))
      return end;
    constexpr qreal angleStep = std::numbers::pi_v<qreal> / 4.0;
    const qreal angle =
        std::round(std::atan2(delta.y(), delta.x()) / angleStep) * angleStep;
    return start + QPointF(std::cos(angle) * length, std::sin(angle) * length);
  }
  return end;
}

QPointF centeredCreationStart(CaptureEditor::Tool tool, const QPointF &center,
                              const QPointF &end) {
  if (!supportsCenteredCreation(tool))
    return center;
  return center * 2.0 - end;
}

namespace {
// Called only from output workers. History is independent of clipboard/save
// success and never takes ownership of the live preview or working snapshot.
bool rememberCapture(RecentSnapWriter &writer, const QImage &source,
                     const OperationLog &log,
                     const QImage &rendered,
                     const std::optional<RecentSnap> &previous) {
  QString error;
  if (writer.record(source, log, rendered, error, previous ? &*previous : nullptr))
    return true;
  qWarning().noquote() << error;
  return false;
}
} // namespace

CaptureEditor::CaptureEditor(CaptureData capture, CaptureMode mode,
                             QuickOutputMode quickOutput, OperationLog log,
                             QWidget *parent, bool windowedHandoff)
    : QWidget(parent), capture_(std::move(capture)),
      quickOutputMode_(quickOutput) {
  windowedHandoffOnEdit_ = windowedHandoff;
  startupTimingMark("CaptureEditor constructor entered");
  pristineSource_ = capture_.source;
  pristineLogicalSize_ = capture_.previewSize;
  recentId_ = log.recentId.isEmpty() ? QUuid::createUuid().toString(QUuid::Id128)
                                     : log.recentId;
  paletteConfig_ = loadPaletteConfig(defaultConfigPath());
  startupTimingMark("palette config loaded");
  customColor_ = paletteConfig_.custom;
  backgroundConfig_ = loadBackgroundConfig(defaultConfigPath());
  connect(&backdropWatcher_, &QFutureWatcher<QImage>::finished, this,
          [this] { completeBackdropLoad(); });
  connect(&highlighterProbeWatcher_,
          &QFutureWatcher<HighlighterProbeResult>::finished, this,
          [this] { completeHighlighterProbe(); });
  if (!backgroundConfig_.imagePath.isEmpty()) {
    const QString backdropPath = backgroundConfig_.imagePath;
    backdropWatcher_.setFuture(QtConcurrent::run([backdropPath] {
      QImage image;
      image.load(backdropPath);
      return image;
    }));
  }
  if (!log.ops.isEmpty()) {
    ops_ = std::move(log.ops);
    opIndex_ = std::clamp(log.index, 0, static_cast<int>(ops_.size()));
    nextAnnotationId_ = std::max<quint64>(log.nextId, 1);
    nextMarker_ = std::max(log.nextMarker, 1);
  } else {
    // A genuinely fresh capture seeds its configured backdrop as the first
    // undoable operation. Arbitrary custom images load on the worker pool;
    // built-in styles are available immediately.
    const BackgroundStyle defaultStyle = backgroundConfig_.defaultStyle;
    if (defaultStyle == BackgroundStyle::Custom) {
      configuredCustomDefaultPending_ =
          !backgroundConfig_.imagePath.isEmpty();
    } else {
      seedConfiguredBackground(defaultStyle);
    }
  }
  setWindowTitle(QStringLiteral("Omasnap"));
  setWindowFlags(Qt::Window | Qt::FramelessWindowHint |
                 Qt::WindowStaysOnTopHint);
  setAttribute(Qt::WA_TranslucentBackground);
  setFocusPolicy(Qt::StrongFocus);
  setMouseTracking(true);
  shortcutGuide_ = new ShortcutGuide(this);

  for (QScreen *screen : QGuiApplication::screens()) {
    if (screen->name() == capture_.monitor.name) {
      setGeometry(screen->geometry());
      break;
    }
  }
  if (geometry().isEmpty())
    setGeometry(QGuiApplication::primaryScreen()->geometry());
  cursor_ = mapFromGlobal(QCursor::pos());

  // Constructing QPlainTextEdit initializes substantial style/layout state.
  // Keep it off the launch path; beginText() creates it on first use.
  textCaretTimer_.setInterval(530);
  connect(&textCaretTimer_, &QTimer::timeout, this, [this] {
    if (!textEditor_)
      return;
    textCaretOn_ = !textCaretOn_;
    update(textEditor_->geometry().adjusted(-4, -4, 4, 4));
  });
  // A run of nudges persists once, shortly after the last key, instead of
  // re-rendering the snapshot on every auto-repeat.
  nudgePersistTimer_.setSingleShot(true);
  nudgePersistTimer_.setInterval(kNudgeCoalesceMs);
  connect(&nudgePersistTimer_, &QTimer::timeout, this,
          [this] { endNudgeRun(); });

  // Coalesce high-polling-rate pointer samples to one small damaged region per
  // display frame. QWidget's backing store keeps everything outside that
  // region; a 6K overlay must not repaint all 20 million pixels for a badge.
  pointerRepaintTimer_.setSingleShot(true);
  pointerRepaintTimer_.setInterval(16);
  connect(&pointerRepaintTimer_, &QTimer::timeout, this, [this] {
    const QRegion damage = std::exchange(pendingPointerDamage_, {});
    if (!damage.isEmpty())
      update(damage);
  });

  ocrAnimTimer_.setInterval(16);
  connect(&ocrAnimTimer_, &QTimer::timeout, this, [this] { update(); });
  ocrResultTimer_.setSingleShot(true);
  ocrResultTimer_.setInterval(6000);
  connect(&ocrResultTimer_, &QTimer::timeout, this,
          [this] { dismissOcrOverlay(); });
  connect(&ocrWatcher_, &QFutureWatcher<OcrResult>::finished, this, [this] {
    const OcrResult result = ocrWatcher_.result();
    busy_ = false;
    if (!result.error.isEmpty()) {
      dismissOcrOverlay();
      setStatus(result.error);
      return;
    }
    const QString shown = result.text.trimmed();
    if (shown.isEmpty()) {
      dismissOcrOverlay();
      setStatus(QStringLiteral("No text found in that area"));
      return;
    }
    setStatus(QStringLiteral("OCR copied to clipboard"));
    sendCaptureNotification(QStringLiteral("Copied text from screenshot"));
    // Let the scan band finish the sweep it is on (and always at least one
    // full pass) before the card appears: a result that pops up mid-sweep
    // reads as a glitch, however fast tesseract was.
    const qint64 elapsed = ocrClock_.elapsed();
    const qint64 sweeps =
        std::max<qint64>(1, (elapsed + kOcrSweepMs - 1) / kOcrSweepMs);
    const int wait = static_cast<int>(sweeps * kOcrSweepMs - elapsed);
    QTimer::singleShot(wait, this, [this, shown] {
      if (ocrRegion_.isEmpty() || ocrWatcher_.isRunning())
        return; // dismissed, or a newer OCR took over the region
      // The animation clock keeps ticking so the result card can fade out.
      ocrResultText_ = shown;
      ocrClock_.restart();
      ocrResultTimer_.start();
      update();
    });
  });

  connect(&finishWatcher_, &QFutureWatcher<FinishResult>::resultReadyAt, this,
          [this] { completeFinish(finishWatcher_.result()); });

  connect(&reopenWatcher_, &QFutureWatcher<ReopenResult>::finished, this,
          [this] { completeReopenRecent(reopenWatcher_.result()); });

  connect(&clipboardCopyWatcher_, &QFutureWatcher<void>::finished, this,
          [this] {
            clipboardCopyBusy_ = false;
            if (const auto failed = std::exchange(subjectCopyError_, nullptr);
                failed && !busy_)
              setStatus(failed->isEmpty()
                            ? QStringLiteral("Subject copied")
                            : QStringLiteral("Could not copy the subject: %1")
                                  .arg(*failed));
            startPendingClipboardCopy();
          });

  connect(&snapshotWatcher_, &QFutureWatcher<bool>::finished, this, [this] {
    snapshotBusy_ = false;
    snapshotWriteOk_ = snapshotWatcher_.result();
    if (snapshotWriteOk_)
      sourceWritten_ = snapshotSourceKey_ == pristineSource_.cacheKey() &&
                       QFile::exists(snapshotPath_);
    // Let the cut finish before chaining another snapshot so persistence sees
    // its final committed operation rather than an intermediate interaction.
    if (snapshotDirty_ && !cutDragActive_)
      startSnapshotRender();
  });

  connect(&captureWatcher_, &QFutureWatcher<CaptureJob>::finished, this,
          [this] {
            capturePending_ = false;
            const CaptureJob job = captureWatcher_.result();
            if (!job.ok) {
              setStatus(QStringLiteral("Screen capture failed"));
              emit captureReady(false, job.error);
              update();
              return;
            }
            capture_ = job.capture;
            liveMonitor_ = capture_.monitor;
            pristineSource_ = capture_.source;
            pristineLogicalSize_ = capture_.previewSize;
            cuts_.clear();
            redactionBaseStale_ = true;
            switch (pendingMode_) {
            case CaptureMode::Smart:
              smartMode_ = true;
              hoveredWindow_ = windowAt(cursor_);
              setStatus({});
              break;
            case CaptureMode::Fullscreen:
              selection_ = QRectF(QPointF(), capture_.previewSize);
              editedMode_ = CaptureMode::Fullscreen;
              enterSelectedCapture(QStringLiteral(
                  "Full screen selected · native resolution · outer handles "
                  "crop"));
              break;
            case CaptureMode::Window:
              windowMode_ = true;
              hoveredWindow_ = windowAt(cursor_);
              setStatus(QStringLiteral(
                  "Window mode · click or Super+Arrows then Enter"));
              break;
            case CaptureMode::Region:
              setStatus(QStringLiteral("Drag to select an area"));
              break;
            case CaptureMode::Scroll:
              scrollMode_ = true;
              setStatus(QStringLiteral("Drag to select a scrolling region · "
                                       "the page inside stays live"));
              break;
            case CaptureMode::File:
              break;
            }
            updatePointerCursor();
            update();
            emit captureReady(true, {});
          });

  connect(&pinWatcher_, &QFutureWatcher<PinResult>::resultReadyAt, this, [this] {
    pinPending_ = false;
    const PinResult result = pinWatcher_.result();
    if (result.path.isEmpty()) {
      setStatus(result.error.isEmpty()
                    ? QStringLiteral("Could not render pinned capture")
                    : result.error);
      return;
    }
    close();
  });

  captureMode_ = mode;
  smartMode_ = mode == CaptureMode::Smart;
  liveMonitor_ = capture_.monitor;
  if (capture_.source.isNull()) {
    // The pixel capture has not landed yet; the overlay shows a Capturing…
    // state until startCapture() completes.
    capturePending_ = true;
    pendingMode_ = mode;
    setStatus(QStringLiteral("Capturing screen…"));
  } else if (mode == CaptureMode::Fullscreen || mode == CaptureMode::File) {
    editedMode_ = CaptureMode::Fullscreen;
    if (ops_.isEmpty())
      selection_ = QRectF(QPointF(), capture_.previewSize);
    else
      replayLog();
    // A very long capture edits and saves here exactly as usual, so say what
    // actually differs: other software may refuse to open the file. Said once,
    // on opening, where it is useful, not as an alarm during capture.
    const bool veryLong =
        capture_.previewSize.width() > stitch::kWidelyOpenableEdge ||
        capture_.previewSize.height() > stitch::kWidelyOpenableEdge;
    const QString editStatus =
        veryLong
            ? QStringLiteral("Very long capture (%1 × %2) · edits and saves "
                             "here as usual, but many apps cannot open images "
                             "this large · crop it if you need it elsewhere")
                  .arg(capture_.previewSize.width())
                  .arg(capture_.previewSize.height())
        : mode == CaptureMode::File
            ? QStringLiteral("Editing image from file · Copy/Save to output")
            : QStringLiteral("Full screen selected · native resolution · "
                             "outer handles crop");
    if (mode == CaptureMode::File)
      enterEdit(editStatus);
    else
      enterSelectedCapture(editStatus);
  } else if (mode == CaptureMode::Smart) {
    hoveredWindow_ = windowAt(cursor_);
    setStatus({});
  } else if (mode == CaptureMode::Window) {
    windowMode_ = true;
    hoveredWindow_ = windowAt(cursor_);
    setStatus(QStringLiteral(
        "Window mode · click or Super+Arrows then Enter"));
  } else if (mode == CaptureMode::Scroll) {
    scrollMode_ = true;
    setStatus(QStringLiteral(
        "Drag to select a scrolling region · the page inside stays live"));
  }
  connect(&readAheadWatcher_, &QFutureWatcher<LiftReadAheadResult>::finished, this, [this] {
    if (liftWaitsForReading_ && liftState_ == LiftState::Working) {
      liftWaitsForReading_ = false;
      runLift();
    }
  });
  // omalift is optional, and being installed is not enough: `omalift
  // --check` says whether it can lift here (its model there too). Asked
  // once, off the UI thread; until it says yes a press is exactly what it
  // always was: no hold timer, no message.
  connect(&liftLookup_, &QFutureWatcher<QString>::finished, this, [this] {
    liftAvailable_ = liftLookup_.result().isEmpty();
    liftLookedUp_ = true;
    if (liftAvailable_)
      update();
  });
  liftLookup_.setFuture(QtConcurrent::run([] { return subjectLiftUnavailable(); }));
  liftHoldTimer_.setSingleShot(true);
  liftHoldTimer_.setInterval(kLiftHoldMs);
  connect(&liftHoldTimer_, &QTimer::timeout, this, [this] {
    if (liftState_ == LiftState::Holding && dragging_)
      startLift(liftPoint_);
  });
  // While omalift reads, the patch at the press: at frame rate while it
  // comes in, then a step of its breath every 100 ms, as Omaview steps it,
  // so drawing takes as little as it can from omalift's threads.
  connect(&liftBreathTimer_, &QTimer::timeout, this, [this] {
    if (liftState_ != LiftState::Working) {
      liftBreathTimer_.stop();
      return;
    }
    if (liftClock_.elapsed() >= kLiftPatchInMs)
      liftBreathTimer_.setInterval(kLiftBreathStepMs);
    update(liftPatchRect());
  });
  // Landed: the run and the rise at frame rate, then the edge's light comes
  // in; the frame stays still once it has.
  connect(&liftAnimTimer_, &QTimer::timeout, this, [this] {
    if (liftState_ != LiftState::Landed) {
      liftAnimTimer_.stop();
      return;
    }
    const qint64 elapsed = liftClock_.elapsed();
    if (elapsed < kLiftRunMs)
      renderLiftRun(elapsed / static_cast<qreal>(kLiftRunMs));
    else
      liftRun_ = {};
    // The whole picture dims as the subject rises.
    if (elapsed < kLiftRiseMs + 100)
      update();
    else
      update(liftPaintedRect().toAlignedRect());
    if (elapsed >= kLiftRunMs + kLiftEaseMs)
      liftAnimTimer_.stop();
  });
  liftNoticeTimer_.setSingleShot(true);
  liftNoticeTimer_.setInterval(kLiftNoticeMs);
  connect(&liftNoticeTimer_, &QTimer::timeout, this, [this] {
    if (liftState_ != LiftState::Nothing)
      return;
    liftState_ = LiftState::Idle;
    // The sign's rect is empty once the notice is: take it first.
    const QRect sign = liftSignRect();
    liftNotice_.clear();
    update(sign);
  });
  connect(&liftWatcher_, &QFutureWatcher<LiftJob>::finished, this, [this] {
    // A cancelled lift has already gone back to Idle; its result is moot.
    if (liftState_ != LiftState::Working || liftWatcher_.future().resultCount() == 0)
      return;
    LiftJob job = liftWatcher_.result();
    // A lift ends the press that started it; any other answer leaves it free
    // to become a marquee, and nothing else: letting go where it was selects
    // nothing.
    switch (job.lift.outcome) {
    case SubjectLift::Outcome::Lifted:
      dragging_ = false;
      liftJob_ = std::move(job);
      landLift();
      return;
    case SubjectLift::Outcome::Nothing:
      // Said by the pointer, where the eye is, for another try.
      liftState_ = LiftState::Nothing;
      liftNotice_ = QStringLiteral("No subject here");
      liftNoticeTimer_.start();
      setStatus(toolStatus());
      break;
    case SubjectLift::Outcome::Failed:
      // omalift is broken, not the picture: said in the status line.
      liftState_ = LiftState::Idle;
      setStatus(QStringLiteral("Subject lift failed: %1").arg(job.lift.message));
      // It would fail the same way again: a hold is an ordinary press for
      // the rest of this editor, and the guide stops offering it.
      liftAvailable_ = false;
      break;
    case SubjectLift::Outcome::Cancelled:
      liftState_ = LiftState::Idle;
      break;
    }
    updatePointerCursor();
    update();
  });
  adjustSettleTimer_.setSingleShot(true);
  adjustSettleTimer_.setInterval(kAdjustSettleMs);
  connect(&adjustSettleTimer_, &QTimer::timeout, this, [this] {
    adjustingSelection_ = false;
    update();
  });

  recentsAnimTimer_.setInterval(16);
  connect(&recentsAnimTimer_, &QTimer::timeout, this, [this] {
    const qreal t = std::min(
        1.0, recentsAnimClock_.elapsed() / static_cast<qreal>(kRecentsFanMs));
    const qreal eased = 1.0 - std::pow(1.0 - t, 3.0);
    const qreal target = recentsOpen_ ? 1.0 : 0.0;
    recentsFan_ = recentsFanFrom_ + (target - recentsFanFrom_) * eased;
    if (t >= 1.0)
      recentsAnimTimer_.stop();
    update();
  });
  connect(&recentsWatcher_, &QFutureWatcher<QVector<RecentSnap>>::finished,
          this, [this] {
            recentsLoading_ = false;
            recents_ = recentsWatcher_.result();
            if (phase_ == Phase::Select)
              update();
          });
  // Recents remain available during normal capture selection, including
  // copy-and-preview. Explicit quick output and file inputs do not load them.
  if (mode != CaptureMode::File &&
      (quickOutputMode_ == QuickOutputMode::None ||
       quickOutputMode_ == QuickOutputMode::CopyAndPreview)) {
    startupTimingMark("recent shelf load dispatch starting");
    recentsHidden_ = !stateMarkerSet(QStringLiteral("recents-shown"));
    loadRecents();
    startupTimingMark("recent shelf load dispatched");
  }
  updatePointerCursor();
}

CaptureEditor::~CaptureEditor() {
  cancelSaveAs();
  // Closing mid-lift kills omalift. The worker notices within about 100 ms
  // while omalift runs; a process slow to start or to die can hold it for up
  // to about two seconds more. The cutout's halo, once begun, runs to its
  // end: a fraction of a second for a whole screen's worth.
  disconnect(&liftWatcher_, nullptr, this, nullptr);
  disconnect(&liftLookup_, nullptr, this, nullptr);
  disconnect(&readAheadWatcher_, nullptr, this, nullptr);
  if (liftCancel_)
    liftCancel_->store(true);
  dropReadAhead();
  liftWatcher_.waitForFinished();
  liftLookup_.waitForFinished();
  // The reading's worker takes its file away as it ends.
  readAheadWatcher_.waitForFinished();
  // Output completion closes the window before history compression finishes.
  // Drain those value-only workers after the surface has gone; main releases
  // the instance lock first so another capture cannot terminate this save.
  disconnect(&finishWatcher_, nullptr, this, nullptr);
  disconnect(&pinWatcher_, nullptr, this, nullptr);
  disconnect(&clipboardCopyWatcher_, nullptr, this, nullptr);
  finishWatcher_.waitForFinished();
  pinWatcher_.waitForFinished();
  dismissFuture_.waitForFinished();
  clipboardCopyWatcher_.waitForFinished();
  if (!pendingClipboardHex_.isEmpty()) {
    QString clipboardError;
    static_cast<void>(copyTextToClipboard(
        std::exchange(pendingClipboardHex_, {}), clipboardError));
  }
  if (!pendingClipboardSubject_.isNull()) {
    QString clipboardError;
    static_cast<void>(copyImageToClipboard(
        std::exchange(pendingClipboardSubject_, {}), clipboardError));
  }
  // An accepted Save As owns its pixels. Finish it before application/static
  // teardown, after the editor surface and instance lock have been released.
  saveAsFuture_.waitForFinished();
  // Never remove the working snapshot under an in-flight write; drain the
  // current render (dropping any coalesced follow-up) before cleanup.
  snapshotDirty_ = false;
  snapshotWatcher_.future().waitForFinished();
  const QString runtime = secureRuntimeDirectory();
  const auto removeWorking = [&](const QString &path) {
    if (path.isEmpty() || !QFile::exists(path))
      return;
    if (!runtime.isEmpty() && QFileInfo(path).absolutePath() == runtime)
      QFile::remove(path);
  };
  removeWorking(snapshotPath_);
  removeWorking(workingLogPath());
}

bool CaptureEditor::eventFilter(QObject *watched, QEvent *event) {
  if (watched == textEditor_ && event->type() == QEvent::KeyPress) {
    auto *key = static_cast<QKeyEvent *>(event);
    if (key->matches(QKeySequence::SaveAs) ||
        (key->key() == Qt::Key_P && key->modifiers() == Qt::ControlModifier) ||
        (key->key() == Qt::Key_W && key->modifiers() == Qt::MetaModifier)) {
      keyPressEvent(key);
      return true;
    }
    if (key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter) {
      if (key->modifiers().testFlag(Qt::ControlModifier)) {
        acceptText();
        return true;
      }
      const int lineCount =
          std::max(1, static_cast<int>(textEditor_->document()->blockCount()));
      if (key->modifiers().testFlag(Qt::ShiftModifier)) {
        // Shift+Enter always makes room for one more line.
        textLineCapacity_ = std::max(textLineCapacity_, lineCount) + 1;
        textEditor_->insertPlainText(QStringLiteral("\n"));
        return true;
      }
      // Plain Enter fills the box line by line and commits on the last one.
      if (lineCount < textLineCapacity_) {
        textEditor_->insertPlainText(QStringLiteral("\n"));
        return true;
      }
      acceptText();
      return true;
    }
    if (key->key() == Qt::Key_Escape) {
      handleEscape();
      return true;
    }
  } else if (watched == textEditor_ && event->type() == QEvent::FocusOut &&
             !saveAsActive_) {
    QTimer::singleShot(0, this, [this] {
      if (textEditing() && !textEditor_->hasFocus() && !saveAsActive_)
        acceptText();
    });
  }
  return QWidget::eventFilter(watched, event);
}

QColor CaptureEditor::annotationColor() const {
  if (usingCustomColor_)
    return customColor_;
  return paletteConfig_.palette.at(static_cast<std::size_t>(colorIndex_));
}
QRectF CaptureEditor::annotationBounds(const Annotation &annotation) const {
  if (annotation.kind == Annotation::Kind::Marker) {
    const qreal diameter = std::max<qreal>(24.0, annotation.size * 6.0);
    return {annotation.start.x() - diameter / 2.0,
            annotation.start.y() - diameter / 2.0, diameter, diameter};
  }
  if (annotation.kind == Annotation::Kind::Text)
    return annotationTextBounds(annotation);
  if (annotation.kind == Annotation::Kind::Arrow)
    return arrowVisualBounds(annotation);
  if (isStrokeKind(annotation.kind)) {
    if (annotation.points.isEmpty())
      return {};
    qreal left = annotation.points.first().x();
    qreal right = left;
    qreal top = annotation.points.first().y();
    qreal bottom = top;
    for (const QPointF &point : annotation.points) {
      left = std::min(left, point.x());
      right = std::max(right, point.x());
      top = std::min(top, point.y());
      bottom = std::max(bottom, point.y());
    }
    return {QPointF(left, top), QPointF(right, bottom)};
  }
  return QRectF(annotation.start, annotation.end).normalized();
}
void CaptureEditor::selectAllAnnotations() {
  if (annotations_.isEmpty()) {
    setStatus(QStringLiteral("No layers to select"));
    return;
  }
  selectedAnnotations_.clear();
  for (int index = 0; index < annotations_.size(); ++index)
    selectedAnnotations_.push_back(index);
  selectedAnnotation_ = annotations_.size() - 1;
  tool_ = Tool::Select;
  setStatus(QStringLiteral("All %1 layers selected · Delete removes them")
                .arg(annotations_.size()));
}

bool CaptureEditor::annotationSelected(int index) const {
  return selectedAnnotations_.contains(index);
}

QVector<QPair<QPointF, CaptureEditor::Interaction>>
CaptureEditor::annotationHandles(const Annotation &annotation) const {
  if (annotation.kind == Annotation::Kind::Arrow) {
    QVector<QPair<QPointF, Interaction>> handles{
        {annotation.start, Interaction::ResizeStart},
        {annotation.end, Interaction::ResizeEnd}};
    if (annotation.arrowStyle == ArrowStyle::Curved ||
        annotation.arrowStyle == ArrowStyle::Double) {
      handles.push_back(
          {arrowCurveHandlePoint(annotation), Interaction::ResizeControl});
    }
    return handles;
  }
  if (annotation.kind == Annotation::Kind::Line) {
    return {{annotation.start, Interaction::ResizeStart},
            {annotation.end, Interaction::ResizeEnd}};
  }
  const QRectF bounds = annotationBounds(annotation);
  // A text's handle is its wrap width, not its size: one handle, on the edge
  // the wrapping actually moves.
  if (annotation.kind == Annotation::Kind::Text)
    return {{bounds.bottomRight(), Interaction::ResizeEnd}};
  // A counter is a disc: any corner sets its size, and sides would say
  // something about width and height that a disc cannot honour.
  if (annotation.kind == Annotation::Kind::Marker) {
    return {{bounds.topLeft(), Interaction::ResizeTopLeft},
            {bounds.topRight(), Interaction::ResizeTopRight},
            {bounds.bottomRight(), Interaction::ResizeBottomRight},
            {bounds.bottomLeft(), Interaction::ResizeBottomLeft}};
  }
  QVector<QPair<QPointF, Interaction>> handles{
      {bounds.topLeft(), Interaction::ResizeTopLeft},
      {bounds.topRight(), Interaction::ResizeTopRight},
      {bounds.bottomRight(), Interaction::ResizeBottomRight},
      {bounds.bottomLeft(), Interaction::ResizeBottomLeft}};
  // Side handles only where there is room for them: on a layer barely wider
  // than the handles themselves they would be a blob of overlapping dots.
  const qreal room = 34.0 / std::max<qreal>(editScale(), 0.01);
  if (bounds.width() >= room) {
    handles.push_back({QPointF(bounds.center().x(), bounds.top()),
                       Interaction::ResizeTop});
    handles.push_back({QPointF(bounds.center().x(), bounds.bottom()),
                       Interaction::ResizeBottom});
  }
  if (bounds.height() >= room) {
    handles.push_back({QPointF(bounds.right(), bounds.center().y()),
                       Interaction::ResizeRight});
    handles.push_back({QPointF(bounds.left(), bounds.center().y()),
                       Interaction::ResizeLeft});
  }
  return handles;
}

CaptureEditor::Interaction
CaptureEditor::selectedHandleAt(const QPointF &point) const {
  // The single answer to "is this press a resize?", shared by every tool. A
  // handle can sit well outside the layer it belongs to, a spotlight's corner
  // being out in the dimmed surround, so hit-testing the shape alone would
  // miss it and start a marquee or a new drawing instead.
  if (selectedAnnotation_ < 0 || selectedAnnotation_ >= annotations_.size())
    return Interaction::None;
  const Annotation &selected = annotations_.at(selectedAnnotation_);
  const bool curvedArrow =
      selected.kind == Annotation::Kind::Arrow &&
      (selected.arrowStyle == ArrowStyle::Curved ||
       selected.arrowStyle == ArrowStyle::Double);
  const qreal tolerance = (curvedArrow ? 18.0 : 9.0) /
                          std::max<qreal>(editScale(), 0.01);
  Interaction nearest = Interaction::None;
  qreal nearestDistance = tolerance;
  for (const auto &[position, handle] :
       annotationHandles(annotations_.at(selectedAnnotation_))) {
    const qreal distance = QLineF(point, position).length();
    if (distance <= nearestDistance) {
      nearestDistance = distance;
      nearest = handle;
    }
  }
  return nearest;
}

CaptureEditor::Interaction CaptureEditor::pointerHandle() const {
  if (!visibleEditImageRect().contains(cursor_))
    return Interaction::None;
  return selectedHandleAt(toAnnotationPoint(cursor_));
}

bool CaptureEditor::draggingPointHandle() const {
  if (!dragging_ || !isLayerResize(interaction_) || selectedAnnotation_ < 0 ||
      selectedAnnotation_ >= annotations_.size())
    return false;
  const Annotation::Kind kind = annotations_.at(selectedAnnotation_).kind;
  return kind == Annotation::Kind::Arrow || kind == Annotation::Kind::Line;
}

Qt::CursorShape CaptureEditor::handleCursorShape(Interaction handle) const {
  // Never the move cursor: the handle resizes, the body moves, and the pointer
  // should say which one, and which way, before the press.
  switch (handle) {
  case Interaction::ResizeStart:
  case Interaction::ResizeEnd:
    if (selectedAnnotation_ >= 0 && selectedAnnotation_ < annotations_.size() &&
        annotations_.at(selectedAnnotation_).kind == Annotation::Kind::Text)
      return Qt::SizeHorCursor;
    return Qt::PointingHandCursor;
  case Interaction::ResizeControl:
    return Qt::PointingHandCursor;
  case Interaction::ResizeTopLeft:
  case Interaction::ResizeBottomRight:
    return Qt::SizeFDiagCursor;
  case Interaction::ResizeTopRight:
  case Interaction::ResizeBottomLeft:
    return Qt::SizeBDiagCursor;
  case Interaction::ResizeTop:
  case Interaction::ResizeBottom:
    return Qt::SizeVerCursor;
  case Interaction::ResizeLeft:
  case Interaction::ResizeRight:
    return Qt::SizeHorCursor;
  default:
    return Qt::ArrowCursor;
  }
}

void CaptureEditor::applyBoxResize(Annotation &annotation, Interaction handle,
                                   const QPointF &point,
                                   const QRectF &original) {
  if (annotation.kind == Annotation::Kind::Marker) {
    annotation.size =
        std::clamp(QLineF(annotation.start, point).length() / 3.0, 2.0, 30.0);
    return;
  }
  const bool movesLeft = handle == Interaction::ResizeTopLeft ||
                         handle == Interaction::ResizeLeft ||
                         handle == Interaction::ResizeBottomLeft;
  const bool movesRight = handle == Interaction::ResizeTopRight ||
                          handle == Interaction::ResizeRight ||
                          handle == Interaction::ResizeBottomRight;
  const bool movesTop = handle == Interaction::ResizeTopLeft ||
                        handle == Interaction::ResizeTop ||
                        handle == Interaction::ResizeTopRight;
  const bool movesBottom = handle == Interaction::ResizeBottomLeft ||
                           handle == Interaction::ResizeBottom ||
                           handle == Interaction::ResizeBottomRight;
  QPointF target = point;
  if (resizeConstraintActive_ && (movesLeft || movesRight) &&
      (movesTop || movesBottom)) {
    // Shift keeps the proportions, measured against the corner that stays.
    const QPointF fixed(movesLeft ? original.right() : original.left(),
                        movesTop ? original.bottom() : original.top());
    const QPointF moving(movesLeft ? original.left() : original.right(),
                         movesTop ? original.top() : original.bottom());
    target = aspectLockedEndpoint(fixed, moving, point);
  }
  // An edge dragged past its opposite turns the layer inside out and keeps
  // following the pointer, the way every drawing tool behaves. Pulling the
  // right edge left across the shape gives a shape on the left, not a sliver
  // pinned at the crossing point.
  QRectF box = original;
  if (movesLeft)
    box.setLeft(target.x());
  if (movesRight)
    box.setRight(target.x());
  if (movesTop)
    box.setTop(target.y());
  if (movesBottom)
    box.setBottom(target.y());
  box = box.normalized();
  // A redaction still has a floor: it covers something, so it may not be
  // reduced to a line. The edge nearer where it started is the one that holds.
  const qreal minimum = annotation.kind == Annotation::Kind::Redaction
                            ? kMinimumRedactionExtent
                            : 0.0;
  if (minimum > 0.0) {
    const qreal fixedX = movesLeft ? original.right() : original.left();
    const qreal fixedY = movesTop ? original.bottom() : original.top();
    if (box.width() < minimum) {
      if (std::abs(box.left() - fixedX) <= std::abs(box.right() - fixedX))
        box.setRight(box.left() + minimum);
      else
        box.setLeft(box.right() - minimum);
    }
    if (box.height() < minimum) {
      if (std::abs(box.top() - fixedY) <= std::abs(box.bottom() - fixedY))
        box.setBottom(box.top() + minimum);
      else
        box.setTop(box.bottom() - minimum);
    }
  }

  if (isStrokeKind(annotation.kind)) {
    // Mirrored when the drag crossed over: the stroke flips with the box
    // rather than piling up against the edge it crossed.
    const bool flippedX = movesLeft ? target.x() > original.right()
                          : movesRight ? target.x() < original.left()
                                       : false;
    const bool flippedY = movesTop ? target.y() > original.bottom()
                          : movesBottom ? target.y() < original.top()
                                        : false;
    const qreal scaleX =
        (original.width() > 0 ? box.width() / original.width() : 1.0) *
        (flippedX ? -1.0 : 1.0);
    const qreal scaleY =
        (original.height() > 0 ? box.height() / original.height() : 1.0) *
        (flippedY ? -1.0 : 1.0);
    const QPointF anchor(scaleX < 0 ? box.right() : box.left(),
                         scaleY < 0 ? box.bottom() : box.top());
    const auto resizePoints = [&](QVector<QPointF> &resized,
                                  const QVector<QPointF> &source) {
      resized.resize(source.size());
      for (qsizetype index = 0; index < source.size(); ++index) {
        const QPointF relative = source.at(index) - original.topLeft();
        resized[index] =
            anchor + QPointF(relative.x() * scaleX, relative.y() * scaleY);
      }
    };
    resizePoints(annotation.points, originalAnnotation_.points);
    resizePoints(annotation.rawPoints, originalAnnotation_.rawPoints);
    if (!annotation.points.isEmpty()) {
      annotation.start = annotation.points.first();
      annotation.end = annotation.points.last();
    }
    return;
  }
  annotation.start = box.topLeft();
  annotation.end = box.bottomRight();
}

QString CaptureEditor::highlighterStatus() const {
  if (highlighterMode_ == HighlighterMode::Snap) {
    return QStringLiteral("Highlighter · Snap · text height automatic · wheel "
                          "sets off-text size %1 · H toggles Normal")
        .arg(qRound(annotationSize_));
  }
  return QStringLiteral("Highlighter · Normal · freehand size %1 · wheel / "
                        "Alt+wheel resizes · H toggles Snap")
      .arg(qRound(annotationSize_));
}

QString CaptureEditor::highlighterTooltip() const {
  if (highlighterMode_ == HighlighterMode::Snap) {
    return QStringLiteral("Highlighter · Snap · text height automatic · wheel "
                          "sets off-text size %1 · H / click again: Normal")
        .arg(qRound(annotationSize_));
  }
  return QStringLiteral("Highlighter · Normal · freehand · size %1 · wheel / "
                        "Alt+wheel · H / click again: Snap")
      .arg(qRound(annotationSize_));
}

void CaptureEditor::activateHighlighter() {
  if (tool_ == Tool::Highlighter) {
    highlighterMode_ = highlighterMode_ == HighlighterMode::Snap
                           ? HighlighterMode::Normal
                           : HighlighterMode::Snap;
  } else {
    tool_ = Tool::Highlighter;
  }
  highlighterLock_.reset();
  highlighterPreview_.reset();
  setStatus(highlighterStatus());
}

QString CaptureEditor::toolStatus() const {
  const int size = qRound(annotationSize_);
  switch (tool_) {
  case Tool::Select:
    return QStringLiteral("Select · drag moves layers · Ctrl+wheel zooms · "
                          "outer handles crop");
  case Tool::Spotlight:
    return spotlightStatus(spotlightShape_, spotlightMagnification_,
                           spotlightBorder_);
  case Tool::Redact:
    return QStringLiteral("Redact · %1 · D toggles style")
        .arg(redactionStyleName(redactionStyle_).toLower());
  case Tool::Text:
    return QStringLiteral("Text · %1 · size %2 · Shift+T cycles font · click "
                          "to type")
        .arg(annotationTextFontName(textFont_))
        .arg(QString::fromLatin1(
            kTextSizeNames.at(static_cast<std::size_t>(textSizeIndex_))));
  case Tool::Marker:
    return QStringLiteral("Marker · next %1 · size %2 · wheel resizes")
        .arg(nextMarker_)
        .arg(size);
  case Tool::Ocr:
    return QStringLiteral("Copy text · drag over the words to copy them");
  case Tool::Eyedropper:
    return QStringLiteral("Eyedropper · click to take a color from the "
                          "capture");
  case Tool::Rectangle:
    return QStringLiteral("Rectangle · size %1 · wheel resizes · Shift keeps "
                          "it square")
        .arg(size);
  case Tool::Ellipse:
    return QStringLiteral("Ellipse · size %1 · wheel resizes · Shift keeps "
                          "it circular")
        .arg(size);
  case Tool::Cut:
    return cutInsertHint()
               ? QStringLiteral("Insert a band · drag across")
               : QStringLiteral("Cut · drag a band to remove it");
  case Tool::Highlighter:
    return highlighterStatus();
  case Tool::Freehand:
    return QStringLiteral("Pen · size %1 · smoothing %2/%3 · wheel size · "
                          "Alt+wheel smoothing")
        .arg(size)
        .arg(freehandSmoothingLevel_)
        .arg(stroke::maximumSmoothingLevel);
  case Tool::Arrow:
    return QStringLiteral("Arrow · %1 · A cycles style · size %2 · wheel "
                          "resizes · Shift snaps 45° / centers bend")
        .arg(arrowStyleName(arrowStyle_))
        .arg(size);
  case Tool::Line:
    break;
  }
  const QString name = tool_ == Tool::Line     ? QStringLiteral("Line")
                       : tool_ == Tool::Freehand ? QStringLiteral("Pen")
                                                 : QStringLiteral("Highlighter");
  return QStringLiteral("%1 · size %2 · wheel resizes · Shift constrains")
      .arg(name)
      .arg(size);
}

bool CaptureEditor::annotationContains(const Annotation &annotation,
                                       const QPointF &point,
                                       bool edgeOnly) const {
    if (annotation.kind == Annotation::Kind::Arrow) {
      return arrowContainsPoint(
          annotation, point,
          std::max<qreal>(8.0, annotation.size + 4.0));
    }
    if (annotation.kind == Annotation::Kind::Line) {
      const QPointF delta = annotation.end - annotation.start;
      const qreal lengthSquared = delta.x() * delta.x() + delta.y() * delta.y();
      if (lengthSquared <= 0)
        return false;
      const QPointF fromStart = point - annotation.start;
      const qreal t =
          std::clamp((fromStart.x() * delta.x() + fromStart.y() * delta.y()) /
                         lengthSquared,
                     0.0, 1.0);
      const QPointF closest = annotation.start + delta * t;
      if (QLineF(point, closest).length() <=
          std::max<qreal>(8.0, annotation.size + 4.0))
        return true;
    } else if (isStrokeKind(annotation.kind)) {
      const qreal tolerance = strokeHitTolerance(annotation);
      for (int pointIndex = 1; pointIndex < annotation.points.size();
           ++pointIndex) {
        const QLineF segment(annotation.points.at(pointIndex - 1),
                             annotation.points.at(pointIndex));
        if (segment.length() <= 0)
          continue;
        const QPointF delta = segment.p2() - segment.p1();
        const QPointF fromStart = point - segment.p1();
        const qreal lengthSquared =
            delta.x() * delta.x() + delta.y() * delta.y();
        const qreal t =
            std::clamp((fromStart.x() * delta.x() + fromStart.y() * delta.y()) /
                           lengthSquared,
                       0.0, 1.0);
        const QPointF closest = segment.p1() + delta * t;
        if (QLineF(point, closest).length() <= tolerance)
          return true;
      }
    } else {
      const QRectF bounds = annotationBounds(annotation);
      if (annotation.kind == Annotation::Kind::Rectangle) {
        // Filled rectangles hit anywhere inside unless this is an edge-only
        // grab; hollow ones only on the stroke band.
        const qreal tolerance =
            std::max<qreal>(kEdgeGrabTolerance, annotation.size + 3.0);
        const QRectF outer =
            bounds.adjusted(-tolerance, -tolerance, tolerance, tolerance);
        if (!edgeOnly && annotation.filled)
          return outer.contains(point);
        const QRectF inner =
            bounds.adjusted(tolerance, tolerance, -tolerance, -tolerance);
        return outer.contains(point) &&
               (inner.isEmpty() || !inner.contains(point));
      }
      if (annotation.kind == Annotation::Kind::Ellipse) {
        // Same rule for ellipses: filled hits the silhouette unless this is
        // an edge-only grab; hollow only a band around the outline.
        const qreal tolerance =
            std::max<qreal>(kEdgeGrabTolerance, annotation.size + 3.0);
        QPainterPath outline;
        outline.addEllipse(bounds);
        QPainterPathStroker band;
        band.setWidth(tolerance * 2.0);
        return band.createStroke(outline).contains(point) ||
               (!edgeOnly && annotation.filled && outline.contains(point));
      }
      if (edgeOnly && annotation.kind == Annotation::Kind::Redaction) {
        const QRectF outer =
            bounds.adjusted(kEdgeGrabTolerance, kEdgeGrabTolerance,
                            -kEdgeGrabTolerance, -kEdgeGrabTolerance);
        return bounds
                   .adjusted(-kEdgeGrabTolerance, -kEdgeGrabTolerance,
                             kEdgeGrabTolerance, kEdgeGrabTolerance)
                   .contains(point) &&
               (outer.isEmpty() || !outer.contains(point));
      }
      if (bounds.adjusted(-7, -7, 7, 7).contains(point))
        return true;
    }
    return false;
}

int CaptureEditor::annotationAt(const QPointF &point) const {
  for (const int layer : {0, 1, 2, 3, 4}) {
    for (int index = annotations_.size() - 1; index >= 0; --index) {
      const Annotation &annotation = annotations_.at(index);
      const int annotationLayer =
          annotation.kind == Annotation::Kind::Marker      ? 0
          : annotation.kind == Annotation::Kind::Text      ? 1
          : annotation.kind == Annotation::Kind::Spotlight ? 3
          : annotation.kind == Annotation::Kind::Redaction ? 4
                                                           : 2;
      if (annotationLayer != layer)
        continue;
      if (layer == 3) {
        if (spotlightPath(annotation).contains(point))
          return index;
        continue;
      }
      if (annotationContains(annotation, point, false))
        return index;
    }
  }
  return -1;
}

bool CaptureEditor::toolGrabsLayer(int index) const {
  if (index < 0 || index >= annotations_.size())
    return false;
  // A counter is stamped over anything that is not a counter. It still picks
  // up its own kind: two that must overlap are placed apart and dragged
  // together.
  if (tool_ == Tool::Marker)
    return annotations_.at(index).kind == Annotation::Kind::Marker;
  return true;
}

bool CaptureEditor::pointerGrabsLayer() const {
  return visibleEditImageRect().contains(cursor_) &&
         toolGrabsLayer(annotationEdgeAt(toAnnotationPoint(cursor_)));
}

int CaptureEditor::annotationEdgeAt(const QPointF &point) const {
  for (const int layer : {0, 1, 2, 3, 4}) {
    for (int index = annotations_.size() - 1; index >= 0; --index) {
      const Annotation &annotation = annotations_.at(index);
      const int annotationLayer =
          annotation.kind == Annotation::Kind::Marker      ? 0
          : annotation.kind == Annotation::Kind::Text      ? 1
          : annotation.kind == Annotation::Kind::Spotlight ? 3
          : annotation.kind == Annotation::Kind::Redaction ? 4
                                                           : 2;
      if (annotationLayer != layer)
        continue;
      if (layer == 3) {
        const QPainterPath opening = spotlightPath(annotation);
        if (!opening.contains(point))
          continue;
        QPainterPathStroker band;
        band.setWidth(kEdgeGrabTolerance * 2.0);
        if (band.createStroke(opening).contains(point))
          return index;
        continue;
      }
      if (annotationContains(annotation, point, true))
        return index;
    }
  }
  return -1;
}

int CaptureEditor::hoveredSpotlightAt(const QPointF &position) const {
  if (dragging_ || !visibleEditImageRect().contains(position))
    return -1;
  const int index = annotationAt(toAnnotationPoint(position));
  if (index < 0 || annotations_.at(index).kind != Annotation::Kind::Spotlight)
    return -1;
  return index;
}
void CaptureEditor::duplicateSelectedAnnotation() {
  if (dragging_ || textEditing() || selectedAnnotation_ < 0 ||
      selectedAnnotation_ >= annotations_.size())
    return;
  endNudgeRun();
  Annotation copy = annotations_.at(selectedAnnotation_);
  copy.id = 0;
  translateAnnotation(
      copy, duplicateOffset(annotationBounds(copy), canvasRect_));
  if (copy.kind == Annotation::Kind::Marker)
    copy.number = nextMarker_;
  if (copy.kind == Annotation::Kind::Redaction) {
    // A copy must not share the original's mosaic; give it its own seed.
    copy.redactionSeed = freshRedactionSeed();
  }
  commitAnnotate(std::move(copy));
  if (!annotations_.isEmpty()) {
    selectedAnnotation_ = annotations_.size() - 1;
    selectedAnnotations_ = {selectedAnnotation_};
  }
  setStatus(QStringLiteral("Duplicated · Alt+D again offsets further"));
}

bool CaptureEditor::adjustSelectedAnnotationRing(int step) {
  // Alt+wheel is the secondary control, and with a layer selected it belongs
  // to that layer rather than to what the next one will look like. Kinds with
  // no second setting say so, and the wheel falls through to the armed tool.
  if (selectedAnnotation_ < 0 || selectedAnnotation_ >= annotations_.size())
    return false;
  Annotation &annotation = annotations_[selectedAnnotation_];
  if (annotation.kind == Annotation::Kind::Rectangle) {
    beginSelectionAdjust();
    // The selected rectangle's own corners, undoably; the armed tool's
    // default radius stays what it was.
    annotation.cornerRadius =
        std::clamp(annotation.cornerRadius + step * kCornerRadiusStep, 0.0,
                   kMaximumCornerRadius);
    setStatus(QStringLiteral("Rectangle · %1 · Alt+wheel adjusts")
                  .arg(cornerName(annotation.cornerRadius)));
    commitPatch({selectedAnnotation_});
    return true;
  }
  if (annotation.kind == Annotation::Kind::Spotlight) {
    beginSelectionAdjust();
    annotation.size =
        std::clamp(annotation.size + step * 2.0, 0.0, 12.0);
    setStatus(spotlightStatus(annotation.spotlightShape,
                              annotation.magnification, annotation.size));
    commitPatch({selectedAnnotation_});
    return true;
  }
  if (annotation.kind != Annotation::Kind::Freehand)
    return false;

  beginSelectionAdjust();
  if (annotation.rawPoints.isEmpty()) {
    setStatus(QStringLiteral("Pen stroke has no smoothing baseline"));
    return true;
  }
  const int next = std::clamp(annotation.smoothingLevel + step,
                              stroke::minimumSmoothingLevel,
                              stroke::maximumSmoothingLevel);
  setStatus(QStringLiteral("Pen smoothing %1/%2 · Alt+wheel adjusts · "
                           "Ctrl+Z undoes")
                .arg(next)
                .arg(stroke::maximumSmoothingLevel));
  if (next != annotation.smoothingLevel) {
    annotation.smoothingLevel = next;
    annotation.points =
        stroke::smoothFreehand(annotation.rawPoints, annotation.smoothingLevel);
    annotation.start = annotation.points.first();
    annotation.end = annotation.points.last();
    commitPatch({selectedAnnotation_});
  }
  return true;
}

void CaptureEditor::beginSelectionAdjust() {
  adjustingSelection_ = true;
  adjustSettleTimer_.start();
}

void CaptureEditor::adjustSelectedAnnotation(int step) {
  // The wheel is the weight control: a layer keeps the shape and the place it
  // was drawn in, and only gets heavier or lighter. How big it is belongs to
  // the corner handle, where Shift keeps the proportions: one gesture each,
  // so neither has to be undone to reach the other.
  beginSelectionAdjust();
  if (selectedAnnotation_ < 0 || selectedAnnotation_ >= annotations_.size())
    return;
  Annotation &annotation = annotations_[selectedAnnotation_];
  const auto weigh = [step](qreal size, qreal lowest, qreal highest) {
    return std::clamp(size + step, lowest, highest);
  };
  switch (annotation.kind) {
  case Annotation::Kind::Spotlight:
    annotation.magnification =
        std::clamp(annotation.magnification + step * 0.25, 1.0, 4.0);
    setStatus(spotlightStatus(annotation.spotlightShape,
                              annotation.magnification, annotation.size));
    commitPatch({selectedAnnotation_});
    return;
  case Annotation::Kind::Marker:
    // A counter has no stroke to weigh: its size is the counter itself.
    annotation.size = weigh(annotation.size, 2.0, 30.0);
    setStatus(QStringLiteral("Counter %1 · size %2 · wheel resizes")
                  .arg(annotation.number)
                  .arg(qRound(annotation.size)));
    commitPatch({selectedAnnotation_});
    return;
  case Annotation::Kind::Text:
    // Type has no stroke either; its weight is its size.
    annotation.size = weigh(annotation.size, 1.0, 24.0);
    setStatus(QStringLiteral("Selected text · size %1 · wheel resizes")
                  .arg(qRound(annotation.size)));
    commitPatch({selectedAnnotation_});
    return;
  case Annotation::Kind::Redaction: {
    // A cover-up is all fill, so the only thing its wheel can mean is how
    // much it covers.
    const qreal factor = step > 0 ? 1.1 : 1.0 / 1.1;
    const QRectF bounds = annotationBounds(annotation);
    const QPointF center = bounds.center();
    const qreal scale =
        bounds.width() > 0 && bounds.height() > 0
            ? std::max({factor, kMinimumRedactionExtent / bounds.width(),
                        kMinimumRedactionExtent / bounds.height()})
            : factor;
    annotation.start = center + (annotation.start - center) * scale;
    annotation.end = center + (annotation.end - center) * scale;
    setStatus(QStringLiteral("Redaction · %1%").arg(qRound(scale * 100)));
    commitPatch({selectedAnnotation_});
    return;
  }
  case Annotation::Kind::Arrow:
  case Annotation::Kind::Line:
  case Annotation::Kind::Freehand:
  case Annotation::Kind::Highlighter:
  case Annotation::Kind::Rectangle:
  case Annotation::Kind::Ellipse:
    break;
  }
  // A filled shape has no stroke showing, so weighing it would be a gesture
  // that does nothing visible: it grows instead, like the redaction above,
  // and says so.
  if (annotation.filled && (annotation.kind == Annotation::Kind::Rectangle ||
                            annotation.kind == Annotation::Kind::Ellipse)) {
    const qreal factor = step > 0 ? 1.1 : 1.0 / 1.1;
    const QRectF bounds = annotationBounds(annotation);
    const QPointF center = bounds.center();
    const qreal scale =
        bounds.width() > 0 && bounds.height() > 0
            ? std::max({factor, kMinimumRedactionExtent / bounds.width(),
                        kMinimumRedactionExtent / bounds.height()})
            : factor;
    annotation.start = center + (annotation.start - center) * scale;
    annotation.end = center + (annotation.end - center) * scale;
    const QRectF grown = annotationBounds(annotation);
    setStatus(QStringLiteral("Filled shape · %1 × %2 · R unfills it to set "
                             "a thickness")
                  .arg(qRound(grown.width()))
                  .arg(qRound(grown.height())));
    commitPatch({selectedAnnotation_});
    return;
  }
  annotation.size = weigh(annotation.size, 2.0, 30.0);
  setStatus(QStringLiteral("Selected layer · thickness %1 · handle resizes")
                .arg(qRound(annotation.size)));
  commitPatch({selectedAnnotation_});
}

QLineF CaptureEditor::creationSpan(const QPointF &rawEnd) const {
  const QPointF end =
      creationConstraintActive_
          ? constrainedCreationEndpoint(tool_, dragStart_, rawEnd)
          : rawEnd;
  const QPointF start = creationCenteredActive_
                            ? centeredCreationStart(tool_, dragStart_, end)
                            : dragStart_;
  return {start, end};
}

void CaptureEditor::toggleShapeFill() {
  fillShapes_ = !fillShapes_;
  selectedAnnotation_ = -1;
  setStatus(QStringLiteral("%1 shapes · %2 again toggles fill")
                .arg(fillName(fillShapes_))
                .arg(tool_ == Tool::Ellipse ? QStringLiteral("E")
                                            : QStringLiteral("R")));
}

void CaptureEditor::toggleTextBackground() {
  if (selectedAnnotation_ >= 0 && selectedAnnotation_ < annotations_.size() &&
      annotations_.at(selectedAnnotation_).kind == Annotation::Kind::Text) {
    Annotation &text = annotations_[selectedAnnotation_];
    text.textBackground = nextTextBackground(text.textBackground);
    setStatus(QStringLiteral("Selected text: %1 · T again cycles")
                  .arg(textBackgroundName(text.textBackground).toLower()));
    commitPatch({selectedAnnotation_});
    return;
  }
  textBackground_ = nextTextBackground(textBackground_);
  selectedAnnotation_ = -1;
  setStatus(QStringLiteral("Text: %1 · T again cycles")
                .arg(textBackgroundName(textBackground_).toLower()));
}

void CaptureEditor::cycleTextFont() {
  if (selectedAnnotation_ >= 0 && selectedAnnotation_ < annotations_.size() &&
      annotations_.at(selectedAnnotation_).kind == Annotation::Kind::Text) {
    Annotation &text = annotations_[selectedAnnotation_];
    text.textFont = nextTextFont(text.textFont);
    setStatus(QStringLiteral("Selected text: %1 · Shift+T cycles font")
                  .arg(annotationTextFontName(text.textFont)));
    commitPatch({selectedAnnotation_});
    return;
  }
  textFont_ = nextTextFont(textFont_);
  selectedAnnotation_ = -1;
  tool_ = Tool::Text;
  setStatus(QStringLiteral("Text: %1 · Shift+T cycles font")
                .arg(annotationTextFontName(textFont_)));
}

void CaptureEditor::cycleArrowStyle() {
  ArrowStyle seed = arrowStyle_;
  QVector<int> selectedLayers;
  for (const int index : selectedAnnotations_) {
    if (index >= 0 && index < annotations_.size() &&
        !selectedLayers.contains(index))
      selectedLayers.push_back(index);
  }
  if (selectedLayers.isEmpty() && selectedAnnotation_ >= 0 &&
      selectedAnnotation_ < annotations_.size())
    selectedLayers.push_back(selectedAnnotation_);

  QVector<int> arrows;
  for (const int index : selectedLayers) {
    if (annotations_.at(index).kind == Annotation::Kind::Arrow)
      arrows.push_back(index);
  }
  // A single selected arrow continues from its own style. A mixed/group
  // selection uses the current tool style as the common seed.
  if (selectedLayers.size() == 1 && arrows.size() == 1)
    seed = annotations_.at(arrows.constFirst()).arrowStyle;
  arrowStyle_ = nextArrowStyle(seed);
  if (!arrows.isEmpty()) {
    for (const int index : arrows)
      annotations_[index].arrowStyle = arrowStyle_;
    setStatus(arrows.size() == 1
                  ? QStringLiteral("Selected arrow: %1 · A cycles style")
                        .arg(arrowStyleName(arrowStyle_))
                  : QStringLiteral("%1 selected arrows: %2 · A cycles style")
                        .arg(arrows.size())
                        .arg(arrowStyleName(arrowStyle_)));
    commitPatch(arrows);
    return;
  }
  setStatus(toolStatus());
}

QPointF CaptureEditor::constrainedResizeEndpoint(
    const Annotation &annotation, const QPointF &candidate,
    const QPointF &fixed, const QPointF &originalMoving) const {
  QPointF point = candidate;
  if (resizeConstraintActive_) {
    if (annotation.kind == Annotation::Kind::Arrow ||
        annotation.kind == Annotation::Kind::Line) {
      point = constrainedCreationEndpoint(Tool::Line, fixed, candidate);
    } else {
      point = aspectLockedEndpoint(fixed, originalMoving, candidate);
    }
  }
  if (annotation.kind == Annotation::Kind::Redaction)
    return constrainedRedactionEndpoint(point, fixed, originalMoving);
  return point;
}

void CaptureEditor::nudgeSelectedAnnotation(const QPointF &delta) {
  if (selectedAnnotation_ < 0 || selectedAnnotation_ >= annotations_.size())
    return;
  // Presses in quick succession (a held key) share one undo entry and one
  // deferred snapshot.
  if (!nudgeTimer_.isValid() || nudgeTimer_.elapsed() > kNudgeCoalesceMs)
    endNudgeRun();
  nudgeTimer_.restart();
  translateAnnotation(annotations_[selectedAnnotation_], delta);
  // Keyboard geometry has no pointer-to-canvas feedback loop, so refit it
  // immediately. The coalescing timer still keeps the whole key run in one
  // undo/snapshot operation.
  refreshCanvasRect();
  setStatus(QStringLiteral("Nudged · arrows move 1 px · Shift 10 px"));
  nudgePersistTimer_.start();
}

void CaptureEditor::endNudgeRun() {
  const bool hadRun = nudgeTimer_.isValid();
  nudgeTimer_.invalidate();
  if (nudgePersistTimer_.isActive())
    nudgePersistTimer_.stop();
  if (hadRun && selectedAnnotation_ >= 0 &&
      selectedAnnotation_ < annotations_.size())
    commitPatch({selectedAnnotation_});
}

QRectF CaptureEditor::colorPaletteRect() const {
  const QRectF anchor = toolbarButtonRect(QStringLiteral("palette"));
  const qreal paletteWidth =
      8.0 + (static_cast<qreal>(paletteConfig_.palette.size()) + 2.0) * 28.0;
  const qreal x = std::clamp(anchor.center().x() - paletteWidth / 2.0, 8.0,
                             std::max(8.0, width() - paletteWidth - 8.0));
  return {x, anchor.bottom() + 4, paletteWidth, 36};
}

QRectF CaptureEditor::customColorPanelRect() const {
  QRectF panel(colorPaletteRect().left(), colorPaletteRect().bottom() + 6, 220,
               150);
  if (panel.right() > width() - 8)
    panel.moveRight(width() - 8);
  if (panel.bottom() > height() - 8)
    panel.moveBottom(height() - 8);
  return panel;
}

QRectF CaptureEditor::shapeMenuRect() const {
  QRectF anchor = toolbarButtonRect(QStringLiteral("tool-rectangle"));
  if (anchor.isEmpty())
    anchor = toolbarButtonRect(QStringLiteral("tool-ellipse"));
  return {anchor.center().x() - 58, anchor.bottom() + 4, 116, 36};
}

QRectF CaptureEditor::textSizePanelRect() const {
  const QRectF anchor = toolbarButtonRect(QStringLiteral("tool-text"));
  return {anchor.center().x() - 51, anchor.bottom() + 6, 102, 34};
}

void CaptureEditor::applyCustomColor(const QPointF &position) {
  const QRectF panel = customColorPanelRect();
  const QRectF field = panel.adjusted(12, 12, -36, -12);
  const QRectF hue(panel.right() - 26, panel.top() + 12, 14,
                   panel.height() - 24);
  qreal saturation = customColor_.hsvSaturationF();
  qreal value = customColor_.valueF();
  if (hue.contains(position)) {
    customHue_ =
        std::clamp((position.y() - hue.top()) / hue.height(), 0.0, 1.0);
  } else if (field.contains(position)) {
    saturation =
        std::clamp((position.x() - field.left()) / field.width(), 0.0, 1.0);
    value = 1.0 -
            std::clamp((position.y() - field.top()) / field.height(), 0.0, 1.0);
  } else {
    return;
  }
  customColor_ = QColor::fromHsvF(customHue_, saturation, value);
  usingCustomColor_ = true;
  if (selectedAnnotation_ >= 0 && selectedAnnotation_ < annotations_.size() &&
      annotations_.at(selectedAnnotation_).kind !=
          Annotation::Kind::Redaction) {
    annotations_[selectedAnnotation_].color = customColor_;
    commitPatch({selectedAnnotation_});
  }
  update();
}

namespace {
struct RegionAspect {
  const char *label;
  qreal width;
  qreal height;
};
// Tab cycles these in the select phase; a zero width means freeform.
constexpr std::array<RegionAspect, 4> kRegionAspects{{
    {"Free", 0, 0}, {"1:1", 1, 1}, {"3:4", 3, 4}, {"16:9", 16, 9}}};
} // namespace

QRectF CaptureEditor::normalizedSelection(const QPointF &first,
                                          const QPointF &second) const {
  const QRectF bounds(QPointF(), QSizeF(width(), height()));
  const QPointF a(std::clamp(first.x(), bounds.left(), bounds.right()),
                  std::clamp(first.y(), bounds.top(), bounds.bottom()));
  const RegionAspect &aspect = kRegionAspects.at(regionAspect_);
  if (aspect.width > 0 && !scrollMode_) {
    // Grow from the anchor toward the pointer along whichever axis reaches
    // further, then shrink until the locked frame fits the screen.
    const qreal ratio = aspect.width / aspect.height;
    const qreal dx = second.x() - a.x();
    const qreal dy = second.y() - a.y();
    const qreal maxWidth = dx < 0 ? a.x() - bounds.left() : bounds.right() - a.x();
    const qreal maxHeight = dy < 0 ? a.y() - bounds.top() : bounds.bottom() - a.y();
    const qreal w = std::min({std::max(std::abs(dx), std::abs(dy) * ratio),
                              maxWidth, maxHeight * ratio});
    const qreal h = w / ratio;
    return QRectF(a, QPointF(a.x() + (dx < 0 ? -w : w),
                             a.y() + (dy < 0 ? -h : h)))
        .normalized();
  }
  const QPointF b(std::clamp(second.x(), bounds.left(), bounds.right()),
                  std::clamp(second.y(), bounds.top(), bounds.bottom()));
  return QRectF(a, b).normalized();
}

QString CaptureEditor::regionAspectLabel() const {
  return QString::fromLatin1(kRegionAspects.at(regionAspect_).label);
}

void CaptureEditor::cycleRegionAspect(bool forward) {
  const int count = static_cast<int>(kRegionAspects.size());
  regionAspect_ = (regionAspect_ + (forward ? 1 : count - 1)) % count;
  if (dragging_)
    selection_ = normalizedSelection(dragStart_, cursor_);
  setStatus(regionAspect_ == 0
                ? QStringLiteral("Free area · Tab locks an aspect ratio")
                : QStringLiteral("%1 area · Tab cycles aspect ratios")
                      .arg(regionAspectLabel()));
  update();
}

bool CaptureEditor::focusNextPrevChild(bool next) {
  // Tab cycles region aspects while selecting; it never moves focus there.
  if (phase_ == Phase::Select)
    return false;
  return QWidget::focusNextPrevChild(next);
}

int CaptureEditor::windowLegendHeight(int windowWidth) const {
  if (!shortcutGuide_->expanded())
    return 0;
  // Chrome fonts are pinned in code; only available width changes layout.
  if (legendWidth_ != windowWidth) {
    legendWidth_ = windowWidth;
    legendHeight_ =
        hotkeyLegendAnchoredSize(editorHotkeyEntries(), windowWidth - 28.0)
            .height();
  }
  return legendHeight_;
}

qreal CaptureEditor::toolbarTop() const {
  if (windowedPresentation_)
    return 14 + windowLegendHeight(width()) + 42;
  return kToolbarTop;
}

qreal CaptureEditor::imageTopMargin() const {
  // The toolbar's own height (it scales with width, see toolbarScale) plus
  // the gap below it: the real, current height of everything stacked above
  // the image, not a guessed constant. The image shrinks to fit under it on
  // any window size, small ones included. Rounded to a whole pixel: a
  // fractional margin puts the image at a fractional offset even at scale 1,
  // which is needless sub-pixel blur for no visual benefit.
  return std::round(toolbarTop() + 36.0 * toolbarScale(width()) +
                    kToolbarImageGap);
}

qreal CaptureEditor::chromeAnchorTop() const {
  // Zoomed past fit the content fills the viewport band, so anchoring to the
  // centered fit rect would float the chrome over it. Anchor to the band.
  const qreal base = baseImageRect().top();
  return viewZoom_ > 1.0 ? std::min<qreal>(base, 68.0) : base;
}

qreal CaptureEditor::contentBandTop() const {
  if (!windowedPresentation_)
    return 60;
  return toolbarTop() + 36;
}

QRectF CaptureEditor::baseImageRect() const {
  if (selection_.isEmpty() || canvasRect_.isEmpty())
    return {};
  // A windowed editor stacks the key guide above the toolbar, so its top
  // band is as tall as the guide actually is at this width, plus the
  // toolbar, the row the color dropdown and its popover peers hang into,
  // and clearance for the selection's top handles; the capture keeps a
  // generous mat margin on the other three sides.
  const qreal top =
      windowedPresentation_ ? contentBandTop() + 54 : imageTopMargin();
  const qreal side = windowedPresentation_ ? 64 : 30;
  const qreal bottom = windowedPresentation_ ? 64 : 58;
  const QRectF available(side, top, std::max<qreal>(1, width() - 2 * side),
                         std::max<qreal>(1, height() - top - bottom));
  // Fit the full exported frame, while keeping image/layer coordinates tied
  // to the source. A grown canvas already includes its backdrop margin.
  const qreal margin = !canvasGrown() && hasCaptureBackground() &&
                               canvasBoundaryMode_ == CanvasBoundaryMode::Framed
                           ? kBackdropMargin
                           : 0.0;
  const QSizeF framedSize = canvasRect_.size() + QSizeF(2 * margin, 2 * margin);
  const qreal scale =
      std::min<qreal>({1.0, available.width() / framedSize.width(),
                       available.height() / framedSize.height()});
  const QSizeF shown = canvasRect_.size() * scale;
  // Snapped to the pixel grid: centering can land the origin on a half
  // pixel, which is needless blur at scale 1 (the common case, an
  // unscaled or lightly cropped capture) for no visual benefit.
  return {std::round(available.center().x() - shown.width() / 2.0),
          std::round(available.center().y() - shown.height() / 2.0),
          shown.width(), shown.height()};
}

QRectF CaptureEditor::editImageRect() const {
  if (dragging_ && interaction_ >= Interaction::CropTopLeft) {
    // Keep source pixels under the same screen coordinates until release.
    // Only the dragged edges move; refitting here would pull the content
    // toward the center as the top or left of the selection changes.
    const qreal scale = cropDragImageRect_.width() / originalSelection_.width();
    const QPointF origin =
        selection_.topLeft() - originalSelection_.topLeft() + canvasRect_.topLeft();
    return {cropDragImageRect_.topLeft() + origin * scale,
            canvasRect_.size() * scale};
  }
  const QRectF base = baseImageRect();
  if (base.isEmpty() || qFuzzyCompare(viewZoom_, 1.0))
    return base.translated(viewOffset_);
  const QSizeF shown = base.size() * viewZoom_;
  const QPointF center = base.center();
  return QRectF(center.x() - shown.width() / 2.0,
                center.y() - shown.height() / 2.0, shown.width(),
                shown.height())
      .translated(viewOffset_);
}

QRectF CaptureEditor::editViewportRect() const {
  const qreal top = windowedPresentation_ ? contentBandTop() : imageTopMargin();
  const qreal bottom = windowedPresentation_ ? 64 : 58;
  return {0, top, static_cast<qreal>(width()),
          std::max<qreal>(1, height() - top - bottom)};
}

QRectF CaptureEditor::visibleEditImageRect() const {
  return editImageRect().intersected(editViewportRect());
}

QRectF CaptureEditor::annotationWorkspaceRect() const {
  return editViewportRect();
}

bool CaptureEditor::canStartAnnotationAt(const QPointF &position) const {
  if (!annotationWorkspaceRect().contains(position))
    return false;
  // Popovers overlap the content band. Their buttons are handled before the
  // workspace, while their padding must remain chrome rather than canvas.
  if ((colorPaletteOpen_ && colorPaletteRect().contains(position)) ||
      (customColorPickerOpen_ && customColorPanelRect().contains(position)) ||
      (shapeMenuOpen_ && shapeMenuRect().contains(position)) ||
      (textSizeMenuOpen_ && textSizePanelRect().contains(position)))
    return false;
  if (requiresSourcePixels(tool_))
    return sourceFrameWidgetRect().contains(position);
  if (editImageRect().contains(position))
    return true;
  return canvasBoundaryMode_ != CanvasBoundaryMode::Image &&
         supportsOffCanvasCreation(tool_);
}

qreal CaptureEditor::maxViewZoom() const {
  const QRectF base = baseImageRect();
  if (base.isEmpty() || canvasRect_.width() <= 0)
    return 1.0;
  const qreal baseScale = base.width() / canvasRect_.width();
  return std::max<qreal>(1.0, 4.0 / std::max<qreal>(baseScale, 0.0001));
}

void CaptureEditor::clampViewOffset() {
  const QRectF base = baseImageRect();
  if (base.isEmpty())
    return;
  const QSizeF shown = base.size() * viewZoom_;
  QRectF available = editViewportRect();
  if (!windowedPresentation_)
    available.adjust(30, 0, -30, 0);
  const QRectF unpanned(base.center() - QPointF(shown.width(), shown.height()) / 2.0, shown);
  const auto clampAxis = [](qreal start, qreal end, qreal low, qreal high, qreal &offset) {
    offset = end - start <= high - low ? 0.0 : std::clamp(offset, high - end, low - start);
  };
  clampAxis(unpanned.left(), unpanned.right(), available.left(), available.right(), viewOffset_.rx());
  clampAxis(unpanned.top(), unpanned.bottom(), available.top(), available.bottom(), viewOffset_.ry());
}

void CaptureEditor::resizeEvent(QResizeEvent *event) {
  QWidget::resizeEvent(event);
  if (phase_ != Phase::Edit)
    return;
  if (liftState_ != LiftState::Idle)
    cancelLift();
  viewZoom_ = std::min(viewZoom_, maxViewZoom());
  clampViewOffset();
  if (textEditing())
    layoutTextEditor();
  updatePointerCursor();
  update();
}

void CaptureEditor::setViewZoom(qreal zoom, const QPointF &focus) {
  // Down to a tenth: an overview of a tall stitch or a large capture is
  // as legitimate as a closeup.
  const qreal clamped = std::clamp(zoom, 0.10, maxViewZoom());
  if (qFuzzyCompare(clamped, viewZoom_))
    return;
  const QRectF before = editImageRect();
  const qreal beforeScale =
      before.width() > 0 ? before.width() / canvasRect_.width() : 1.0;
  const QPointF imagePoint((focus.x() - before.left()) / std::max(beforeScale, 1e-6),
                           (focus.y() - before.top()) / std::max(beforeScale, 1e-6));
  viewZoom_ = clamped;
  clampViewOffset();
  const QRectF after = editImageRect();
  const qreal afterScale =
      after.width() > 0 ? after.width() / canvasRect_.width() : 1.0;
  const QPointF mappedFocus(after.left() + imagePoint.x() * afterScale,
                            after.top() + imagePoint.y() * afterScale);
  viewOffset_ += focus - mappedFocus;
  clampViewOffset();
  updatePointerCursor();
  update();
}

void CaptureEditor::panView(const QPointF &delta) {
  if (viewZoom_ <= 1.0)
    return;
  viewOffset_ += delta;
  clampViewOffset();
  update();
}

void CaptureEditor::resetView() {
  if (viewZoom_ == 1.0 && viewOffset_.isNull())
    return;
  viewZoom_ = 1.0;
  viewOffset_ = {};
  updatePointerCursor();
  update();
}

QVector<QRectF> CaptureEditor::cropHandleRects() const {
  const QRectF image = sourceFrameWidgetRect();
  const QRectF visible = image.intersected(visibleEditImageRect());
  if (visible.isEmpty())
    return {};
  constexpr qreal outside = 7;
  constexpr qreal size = 12;
  const qreal half = size / 2.0;
  const std::array<QPointF, 8> centers{
      image.topLeft() + QPointF(-outside, -outside),
      QPointF(image.center().x(), image.top() - outside),
      image.topRight() + QPointF(outside, -outside),
      QPointF(image.right() + outside, image.center().y()),
      image.bottomRight() + QPointF(outside, outside),
      QPointF(image.center().x(), image.bottom() + outside),
      image.bottomLeft() + QPointF(-outside, outside),
      QPointF(image.left() - outside, image.center().y())};
  const std::array<QPointF, 8> edges{
      image.topLeft(), QPointF(image.center().x(), image.top()), image.topRight(),
      QPointF(image.right(), image.center().y()), image.bottomRight(),
      QPointF(image.center().x(), image.bottom()), image.bottomLeft(),
      QPointF(image.left(), image.center().y())};
  QVector<QRectF> handles;
  handles.reserve(static_cast<qsizetype>(centers.size()));
  for (size_t index = 0; index < centers.size(); ++index) {
    const QPointF center = centers[index];
    // Keep handle indices stable, but never invent an edge at the viewport
    // boundary: dragging maps against the real, unclipped source rectangle.
    handles.push_back(visible.contains(edges[index])
                          ? QRectF(center.x() - half, center.y() - half, size, size)
                          : QRectF());
  }
  return handles;
}

int CaptureEditor::cropHandleAt(const QPointF &point) const {
  const QVector<QRectF> handles = cropHandleRects();
  for (int index = 0; index < handles.size(); ++index) {
    if (handles.at(index).contains(point))
      return index;
  }
  return -1;
}

qreal CaptureEditor::editScale() const {
  return canvasRect_.width() > 0 ? editImageRect().width() / canvasRect_.width()
                                : 1.0;
}

QRectF CaptureEditor::sourceFrameWidgetRect() const {
  const QRectF canvas = editImageRect();
  if (canvas.isEmpty() || canvasRect_.isEmpty())
    return {};
  const qreal scale = std::max<qreal>(editScale(), 0.001);
  return {canvas.left() - canvasRect_.left() * scale,
          canvas.top() - canvasRect_.top() * scale,
          selection_.width() * scale, selection_.height() * scale};
}

QPointF CaptureEditor::toAnnotationPoint(const QPointF &position) const {
  const QRectF image = editImageRect();
  const qreal scale = std::max<qreal>(editScale(), 0.001);
  return {std::clamp((position.x() - image.left()) / scale + canvasRect_.left(),
                     canvasRect_.left(), canvasRect_.right()),
          std::clamp((position.y() - image.top()) / scale + canvasRect_.top(),
                     canvasRect_.top(), canvasRect_.bottom())};
}

QPointF
CaptureEditor::toUnclampedAnnotationPoint(const QPointF &position) const {
  const QRectF image = editImageRect();
  const qreal scale = std::max<qreal>(editScale(), 0.001);
  return {(position.x() - image.left()) / scale + canvasRect_.left(),
          (position.y() - image.top()) / scale + canvasRect_.top()};
}

QPointF CaptureEditor::markerPlacementPoint(const QPointF &position) const {
  constexpr qreal kPointerLead = 9.0;
  const qreal lead = kPointerLead / std::max<qreal>(editScale(), 0.001);
  const QPointF point = editImageRect().contains(position)
                            ? toAnnotationPoint(position)
                            : toUnclampedAnnotationPoint(position);
  return point - QPointF(lead, lead);
}

bool CaptureEditor::selectedLayerAcceptsPoint(const QPointF &point) const {
  if (selectedAnnotation_ < 0 || selectedAnnotation_ >= annotations_.size())
    return false;
  const Annotation &selected = annotations_.at(selectedAnnotation_);
  const qreal tolerance = 9.0 / std::max<qreal>(editScale(), 0.01);
  const QRectF bounds = annotationBounds(selected);
  const bool endpoints = hasEndpointHandles(selected.kind);
  const QPointF first = endpoints ? selected.start : bounds.topLeft();
  const QPointF last = endpoints ? selected.end : bounds.bottomRight();
  if (endpoints && QLineF(point, first).length() <= tolerance)
    return true;
  if (QLineF(point, last).length() <= tolerance)
    return true;
  return annotationAt(point) == selectedAnnotation_;
}

QRectF CaptureEditor::sourceRect(const QRectF &logicalRect) const {
  if (capture_.source.isNull() || capture_.previewSize.isEmpty())
    return {};
  const qreal scaleX =
      capture_.source.width() / static_cast<qreal>(capture_.previewSize.width());
  const qreal scaleY =
      capture_.source.height() / static_cast<qreal>(capture_.previewSize.height());
  return {logicalRect.x() * scaleX, logicalRect.y() * scaleY,
          logicalRect.width() * scaleX, logicalRect.height() * scaleY};
}

QPointF CaptureEditor::sourcePoint(const QPointF &logicalPoint) const {
  return sourceRect(QRectF(logicalPoint, QSizeF())).topLeft();
}

void CaptureEditor::scheduleHighlighterProbe(
    const QPointF &annotationPoint) {
  pendingHighlighterProbePoint_ = annotationPoint;
  if (capture_.source.isNull() || capture_.previewSize.isEmpty() ||
      !QRectF(QPointF(), selection_.size()).contains(annotationPoint)) {
    ++highlighterProbeGeneration_;
    pendingHighlighterProbePoint_.reset();
    highlighterPreview_.reset();
    highlighterPreviewPoint_.reset();
    return;
  }

  if (highlighterProbeWatcher_.isRunning())
    return;
  const QPointF probePoint = *pendingHighlighterProbePoint_;
  pendingHighlighterProbePoint_.reset();
  const quint64 generation = ++highlighterProbeGeneration_;
  const QImage source = capture_.source;
  const QSizeF sourceScale(
      source.width() / static_cast<qreal>(capture_.previewSize.width()),
      source.height() / static_cast<qreal>(capture_.previewSize.height()));
  const QRectF selection = selection_;
  const QPointF logicalPoint = selection.topLeft() + probePoint;
  const QPointF sourceProbe = sourcePoint(logicalPoint);
  highlighterProbeWatcher_.setFuture(QtConcurrent::run(
      [source, sourceScale, selection, sourceProbe, probePoint, generation] {
        HighlighterProbeResult result;
        result.generation = generation;
        result.annotationPoint = probePoint;
        const auto band = detectTextBand(source, sourceProbe, sourceScale);
        if (!band)
          return result;
        // Match the text-band padding used for the committed stroke.
        constexpr qreal padPerSide = 0.05;
        const qreal centerY =
            band->center() / sourceScale.height() - selection.top();
        const qreal highlightedHeight =
            band->height() * (1.0 + 2.0 * padPerSide) /
            sourceScale.height();
        result.lock = HighlighterLock{
            std::clamp(centerY, 0.0, selection.height()),
            highlightedHeight / 3.0};
        return result;
      }));
}

void CaptureEditor::completeHighlighterProbe() {
  const HighlighterProbeResult result = highlighterProbeWatcher_.result();
  if (result.generation == highlighterProbeGeneration_ &&
      phase_ == Phase::Edit && tool_ == Tool::Highlighter &&
      highlighterMode_ == HighlighterMode::Snap && !dragging_ &&
      sourceFrameWidgetRect().contains(cursor_)) {
    const QRegion oldVisual = pointerMotionRegion(cursor_);
    highlighterPreview_ = result.lock;
    highlighterPreviewPoint_ = result.annotationPoint;
    const Qt::CursorShape shape = highlighterPreview_ ? Qt::BlankCursor
                                                      : Qt::CrossCursor;
    if (cursor().shape() != shape)
      setCursor(shape);
    queuePointerRepaint(oldVisual | pointerMotionRegion(cursor_));
  }
  if (pendingHighlighterProbePoint_)
    scheduleHighlighterProbe(*pendingHighlighterProbePoint_);
}

QRectF CaptureEditor::highlighterPreviewRectForTest() const {
  if (!highlighterPreview_)
    return {};
  const qreal height =
      highlighterPreviewHeight(highlighterPreview_->annotationSize);
  const QPointF pointer = toAnnotationPoint(cursor_);
  const QPointF center(pointer.x(), dragging_ && highlighterLock_
                                        ? highlighterPreview_->centerY
                                        : pointer.y());
  return highlighterIBeamBounds(center, height, editScale());
}

QRectF CaptureEditor::highlighterToolbarRectForTest() const {
  for (const ToolbarButton &button : toolbarButtons()) {
    if (button.action == QStringLiteral("tool-highlighter"))
      return button.rect;
  }
  return {};
}

QRectF CaptureEditor::mapWidgetToPreview(const QRectF &widgetRect) const {
  const QSize widget = size();
  const QSize preview = capture_.previewSize;
  if (widget.isEmpty() || preview.isEmpty() || widget == preview)
    return widgetRect;
  const qreal scaleX = preview.width() / static_cast<qreal>(widget.width());
  const qreal scaleY = preview.height() / static_cast<qreal>(widget.height());
  return {widgetRect.x() * scaleX, widgetRect.y() * scaleY,
          widgetRect.width() * scaleX, widgetRect.height() * scaleY};
}

QRectF CaptureEditor::mapPreviewToWidget(const QRectF &previewRect) const {
  const QSize widget = size();
  const QSize preview = capture_.previewSize;
  if (widget.isEmpty() || preview.isEmpty() || widget == preview)
    return previewRect;
  const qreal scaleX = widget.width() / static_cast<qreal>(preview.width());
  const qreal scaleY = widget.height() / static_cast<qreal>(preview.height());
  return {previewRect.x() * scaleX, previewRect.y() * scaleY,
          previewRect.width() * scaleX, previewRect.height() * scaleY};
}

QString CaptureEditor::measurementText() const {
  if (capture_.source.isNull())
    return {};
  if (phase_ == Phase::Select) {
    if (recentsOpen_)
      return {};
    if (windowMode_ || (smartMode_ && !dragging_ && hoveredWindow_ >= 0)) {
      if (hoveredWindow_ < 0 || hoveredWindow_ >= capture_.windows.size())
        return {};
      return formatPixelSize(
          sourceRect(capture_.windows.at(hoveredWindow_).rect).size());
    }
    // A fresh drag reads 0 × 0 rather than falling back to the pointer
    // position: the number must track the frame the moment it starts.
    if (dragging_ || !selection_.isEmpty())
      return formatPixelSize(sourceRect(selection_).size());
    return formatPixelPoint(sourcePoint(cursor_));
  }
  if (tool_ == Tool::Select && dragging_ &&
      interaction_ >= Interaction::CropTopLeft)
    return formatPixelSize(sourceRect(selection_).size());
  return {};
}

int CaptureEditor::windowAt(const QPointF &position) const {
  const QPointF previewPoint =
      mapWidgetToPreview(QRectF(position, QSizeF())).topLeft();
  for (int index = capture_.windows.size() - 1; index >= 0; --index) {
    if (QRectF(capture_.windows.at(index).rect).contains(previewPoint))
      return index;
  }
  return -1;
}

int CaptureEditor::windowInDirection(int current, int key) const {
  if (capture_.windows.isEmpty())
    return -1;

  const QPointF origin = current >= 0 && current < capture_.windows.size()
                             ? QPointF(capture_.windows.at(current).rect.center())
                             : mapWidgetToPreview(QRectF(cursor_, QSizeF())).topLeft();
  int best = -1;
  qreal bestScore = std::numeric_limits<qreal>::max();
  for (int index = 0; index < capture_.windows.size(); ++index) {
    if (index == current)
      continue;
    const QPointF delta = capture_.windows.at(index).rect.center() - origin;
    qreal along = 0;
    qreal across = 0;
    if (key == Qt::Key_Left && delta.x() < 0) {
      along = -delta.x();
      across = std::abs(delta.y());
    } else if (key == Qt::Key_Right && delta.x() > 0) {
      along = delta.x();
      across = std::abs(delta.y());
    } else if (key == Qt::Key_Up && delta.y() < 0) {
      along = -delta.y();
      across = std::abs(delta.x());
    } else if (key == Qt::Key_Down && delta.y() > 0) {
      along = delta.y();
      across = std::abs(delta.x());
    } else {
      continue;
    }
    const qreal score = along + across * 1.75;
    if (score < bestScore) {
      best = index;
      bestScore = score;
    }
  }
  return best;
}

QVector<CaptureEditor::ToolbarButton>
CaptureEditor::toolbarButtons(QVector<qreal> *groupDividers,
                              bool includeSubmenus) const {
  QVector<ToolbarButton> buttons;
  const qreal scale = toolbarScale(width());
  const qreal height = 36 * scale;
  const qreal gap = 2.5 * scale;
  const qreal groupGap = kToolbarGroupGap * scale;
  const qreal total = kToolbarWidth * scale;
  qreal x = (width() - total) / 2.0;
  const qreal y = toolbarTop();
  auto add = [&](qreal buttonWidth, QString action, QString label,
                 QString tooltip, QColor color = {}) {
    const qreal scaledWidth = buttonWidth * scale;
    buttons.push_back({QRectF(x, y, scaledWidth, height), std::move(action),
                       std::move(label), std::move(tooltip), color});
    x += scaledWidth + gap;
  };
  /// Marks the end of a logical cluster: widens the trailing gap and, when
  /// the caller wants dividers drawn, records the gap's midpoint.
  auto endGroup = [&]() {
    if (groupDividers)
      groupDividers->push_back(x - gap + groupGap / 2.0);
    x += groupGap;
  };

  // History: undo/redo together, leading the bar.
  add(36, QStringLiteral("undo"), {}, QStringLiteral("Undo · Ctrl+Z"));
  add(36, QStringLiteral("redo"), {},
      QStringLiteral("Redo · Ctrl+Shift+Z / Ctrl+Y"));
  endGroup();

  // Style: canvas backdrop and annotation color.
  add(36, QStringLiteral("background"), {},
      QStringLiteral("Cycle backdrop · B"));
  add(36, QStringLiteral("palette"), {}, QStringLiteral("Annotation color"),
      annotationColor());
  endGroup();

  // Tools: everything that acts on the image via the cursor.
  add(36, QStringLiteral("tool-select"), {},
      liftAvailable_
          ? QStringLiteral("Select/move · V · Hold lifts a subject · Ctrl+wheel "
                           "zoom · outer handles crop")
          : QStringLiteral("Select/move · V · Ctrl+wheel zoom · outer handles crop"));
  add(36, arrowToolAction(arrowStyle_), {},
      QStringLiteral("Arrow · %1 · A cycles · Shift snaps 45° / centers "
                     "bend · Size %2 · Wheel")
          .arg(arrowStyleName(arrowStyle_))
          .arg(qRound(annotationSize_)));
  add(36, QStringLiteral("tool-line"), {},
      QStringLiteral("Line · L · Shift snaps 45° · Size %1 · Wheel")
          .arg(qRound(annotationSize_)));
  add(36, QStringLiteral("tool-freehand"), {},
      QStringLiteral("Freehand · F · Size %1 · Wheel · Smoothing %2/%3 · "
                     "Alt+Wheel")
          .arg(qRound(annotationSize_))
          .arg(freehandSmoothingLevel_)
          .arg(stroke::maximumSmoothingLevel));
  add(36, QStringLiteral("tool-highlighter"), {}, highlighterTooltip());
  add(36, QStringLiteral("tool-marker"), {},
      QStringLiteral("Number marker · C · Size %1 · Wheel")
          .arg(qRound(annotationSize_)));
  const QString fillHint = fillShapes_ ? QStringLiteral("filled") : QString();
  const bool ellipseSelected = tool_ == Tool::Ellipse;
  add(36, ellipseSelected ? QStringLiteral("tool-ellipse")
                          : QStringLiteral("tool-rectangle"),
      fillHint,
      QStringLiteral("Shapes · R rectangle · E ellipse · hover for fill"));
  add(36, QStringLiteral("tool-spotlight"), {},
      QStringLiteral("Spotlight · S · %1 · %2× · S cycles shape")
          .arg(spotlightShape_ == SpotlightShape::Ellipse
                   ? QStringLiteral("ellipse")
                   : spotlightShape_ == SpotlightShape::Rectangle
                         ? QStringLiteral("rectangle")
                         : QStringLiteral("rounded"))
          .arg(spotlightMagnification_, 0, 'f', 1));
  add(36, QStringLiteral("tool-redact"), {},
      QStringLiteral("Redact · D · %1 · D again toggles")
          .arg(redactionStyleName(redactionStyle_)));
  add(36, QStringLiteral("tool-cut"), {},
      cutInsertHint()
          ? QStringLiteral("Insert a band · drag across")
          : QStringLiteral("Cut out a band · X · drag across"));
  add(36, QStringLiteral("tool-text"), {},
      QStringLiteral("%1 text · T · %2 · %3 · T again cycles style · "
                     "Shift+T cycles font · Wheel")
          .arg(annotationTextFontName(textFont_))
          .arg(QString::fromLatin1(
              kTextSizeNames.at(static_cast<std::size_t>(textSizeIndex_))))
          .arg(textBackgroundName(textBackground_)));
  add(36, QStringLiteral("tool-ocr"), {},
      QStringLiteral("Copy all text in the image · O"));
  endGroup();

  // Actions: pin and finish/exit the capture.
  add(36, QStringLiteral("pin"), {},
      QStringLiteral("Keep on screen · Ctrl+P / P · Ctrl+C on the pin copies it"));
  add(36, QStringLiteral("copy"), {}, QStringLiteral("Copy only · Ctrl+C"));
  add(40, QStringLiteral("both"), {}, QStringLiteral("Copy and save · Enter"));
  add(36, QStringLiteral("save"), {}, QStringLiteral("Save only · Ctrl+S"));
  add(36, QStringLiteral("close"), {}, QStringLiteral("Close · Esc"));

  if (includeSubmenus && shapeMenuOpen_) {
    const QRectF menu = shapeMenuRect();
    buttons.push_back({{menu.left() + 4, menu.top() + 4, 32, 28},
                       QStringLiteral("shape-rectangle"), {},
                       QStringLiteral("Rectangle · R"), {}});
    buttons.push_back({{menu.left() + 40, menu.top() + 4, 32, 28},
                       QStringLiteral("shape-ellipse"), {},
                       QStringLiteral("Ellipse · E"), {}});
    buttons.push_back({{menu.left() + 76, menu.top() + 4, 32, 28},
                       QStringLiteral("shape-fill"),
                       fillShapes_ ? QStringLiteral("filled") : QString(),
                       QStringLiteral("Toggle filled or outlined shapes"), {}});
  }
  if (includeSubmenus && colorPaletteOpen_) {
    const QRectF palette = colorPaletteRect();
    const int presetCount = static_cast<int>(paletteConfig_.palette.size());
    for (int index = 0; index < presetCount; ++index) {
      buttons.push_back(
          {{palette.left() + 4 + index * 28, palette.top() + 4, 24, 28},
           QStringLiteral("color-%1").arg(index),
           {},
           QStringLiteral("Color · %1").arg(index + 1),
           paletteConfig_.palette.at(static_cast<std::size_t>(index))});
    }
    buttons.push_back({{palette.left() + 4 + presetCount * 28, palette.top() + 4,
                        24, 28},
                       QStringLiteral("custom-color"), {},
                       QStringLiteral("Custom color"), {}});
    buttons.push_back({{palette.left() + 4 + (presetCount + 1) * 28,
                        palette.top() + 4, 24, 28},
                       QStringLiteral("tool-eyedropper"), {},
                       QStringLiteral("Sample from image · I"), {}});
  }
  return buttons;
}

QRectF CaptureEditor::toolbarButtonRect(const QString &action) const {
  for (const ToolbarButton &button : toolbarButtons(nullptr, false)) {
    if (button.action == action)
      return button.rect;
  }
  return {};
}

void CaptureEditor::setStatus(QString status) {
  status_ = std::move(status);
  update();
}

CaptureEditor::EditState CaptureEditor::editState() const {
  return {annotations_,       backgroundStyle_,     imageShadow_,
          canvasBoundaryMode_, selection_,           selectedAnnotation_,
          selectedAnnotations_, nextMarker_,         cuts_,
          subjects_};
}

void CaptureEditor::refreshCanvasRect() {
  const QRectF next = selection_.isEmpty()
                          ? QRectF()
                          : captureCanvasRect(selection_.size(), annotations_,
                                              canvasBoundaryMode_);
  if (next == canvasRect_)
    return;
  canvasRect_ = next;
  redactionBaseStale_ = true;
  if (dragging_ && interaction_ >= Interaction::CropTopLeft)
    return;
  viewZoom_ = std::min(viewZoom_, maxViewZoom());
  clampViewOffset();
}

bool CaptureEditor::exceedsSourceFrame(const QRectF &canvas) const {
  if (selection_.isEmpty() || canvas.isEmpty())
    return false;
  const QRectF sourceFrame(QPointF(), selection_.size());
  return canvas.left() < sourceFrame.left() - 0.001 ||
         canvas.top() < sourceFrame.top() - 0.001 ||
         canvas.right() > sourceFrame.right() + 0.001 ||
         canvas.bottom() > sourceFrame.bottom() + 0.001;
}

bool CaptureEditor::canvasGrown() const {
  return exceedsSourceFrame(canvasRect_);
}

BackgroundStyle CaptureEditor::effectiveBackgroundStyle() const {
  const bool automaticFramedBackground =
      canvasBoundaryMode_ == CanvasBoundaryMode::Framed && canvasGrown() &&
      backgroundStyle_ == BackgroundStyle::None;
  return automaticFramedBackground ? BackgroundStyle::Slate
                                   : backgroundStyle_;
}

bool CaptureEditor::hasCaptureBackground() const {
  const BackgroundStyle background = effectiveBackgroundStyle();
  return background != BackgroundStyle::None &&
         background != BackgroundStyle::Off &&
         (background != BackgroundStyle::Custom || !customBackdrop_.isNull());
}

void CaptureEditor::applyEditState(const EditState &state) {
  annotations_ = state.annotations;
  backgroundStyle_ = state.backgroundStyle;
  imageShadow_ = state.imageShadow;
  canvasBoundaryMode_ = state.canvasBoundary;
  selection_ = state.selection;
  selectedAnnotation_ = std::clamp(state.selectedAnnotation, -1,
                                   static_cast<int>(annotations_.size()) - 1);
  selectedAnnotations_.clear();
  for (const int index : state.selectedAnnotations) {
    if (index >= 0 && index < annotations_.size() &&
        !selectedAnnotations_.contains(index))
      selectedAnnotations_.push_back(index);
  }
  if (selectedAnnotation_ >= 0 &&
      !selectedAnnotations_.contains(selectedAnnotation_))
    selectedAnnotations_.push_back(selectedAnnotation_);
  nextMarker_ = state.nextMarker;
  if (state.cuts != cuts_ || state.subjects != subjects_) {
    cuts_ = state.cuts;
    subjects_ = state.subjects;
    refreshComposedCapture();
  }
  refreshCanvasRect();
  editingAnnotation_ = -1;
  interaction_ = Interaction::None;
  freehandPoints_.clear();
  highlighterLock_.reset();
  if (textEditor_) {
    textEditor_->clear();
    textEditor_->hide();
  }
  textCaretTimer_.stop();
  setFocus(Qt::OtherFocusReason);
  updatePointerCursor();
  update();
}

void CaptureEditor::cancelActiveDragForHistory() {
  if (dragStartStateValid_)
    replayLog();
  dragging_ = false;
  creationConstraintActive_ = false;
  creationCenteredActive_ = false;
  resizeConstraintActive_ = false;
  interaction_ = Interaction::None;
  dragStartStateValid_ = false;
  dragChanged_ = false;
  freehandPoints_.clear();
  highlighterLock_.reset();
  if (cutDragActive_) {
    cutDragActive_ = false;
    refreshComposedCapture();
  }
  // Undo/redo can stop here when no history step is available. Restore the
  // pointer after clearing the drag even when there is nothing to replay.
  updatePointerCursor();
}

QString CaptureEditor::workingLogPath() const {
  return snapshotPath_.isEmpty() ? QString() : operationLogPath(snapshotPath_);
}

OperationLog CaptureEditor::currentOperationLog() const {
  OperationLog log{ops_, opIndex_, nextAnnotationId_, nextMarker_,
                   pristineLogicalSize_, recentId_};
  // Quick capture skips enterEdit(), where the initial crop is normally
  // committed. Retain that selection so the shelf reopens the captured area.
  if (phase_ == Phase::Export && !selection_.isEmpty() &&
      selection_ != QRectF(QPointF(), pristineLogicalSize_)) {
    log.ops.resize(log.index);
    Operation crop;
    crop.type = Operation::Type::Crop;
    crop.crop = selection_;
    log.ops.push_back(crop);
    log.index = log.ops.size();
  }
  return log;
}

bool CaptureEditor::restoreOperationLog(const QString &path, QString &error) {
  OperationLog log;
  if (!loadOperationLog(path, log, error))
    return false;
  if (!log.recentId.isEmpty())
    recentId_ = log.recentId;
  ops_ = std::move(log.ops);
  opIndex_ = std::clamp(log.index, 0, static_cast<int>(ops_.size()));
  nextAnnotationId_ = std::max<quint64>(log.nextId, 1);
  nextMarker_ = std::max(log.nextMarker, 1);
  replayLog();
  phase_ = Phase::Edit;
  scheduleSnapshot();
  return true;
}

void CaptureEditor::commitOp(Operation op) {
  if (opIndex_ < ops_.size())
    ops_.resize(opIndex_);
  ops_.push_back(std::move(op));
  constexpr qsizetype maximumOps = 100;
  while (ops_.size() > maximumOps) {
    // Replay starts at the full monitor; the first Crop is the selected
    // region/window. Dropping it leaves annotations in cropped space.
    // A kept subject stays too: without it what it took away would be back.
    // So do the cuts before one, whose picture its mask is placed in. When
    // only those are older, the log runs past the cap instead of dropping
    // the step just made.
    const auto kept = [this](qsizetype index) {
      const Operation::Type type = ops_.at(index).type;
      return type == Operation::Type::Subject ||
             (type == Operation::Type::Cut &&
              std::any_of(ops_.cbegin() + index + 1, ops_.cend(), [](const Operation &op) {
                return op.type == Operation::Type::Subject;
              }));
    };
    qsizetype oldest = ops_.constFirst().type == Operation::Type::Crop ? 1 : 0;
    while (oldest < ops_.size() - 1 && kept(oldest))
      ++oldest;
    if (oldest == ops_.size() - 1)
      break;
    ops_.removeAt(oldest);
    if (opIndex_ > 0)
      --opIndex_;
  }
  opIndex_ = ops_.size();
  replayLog();
  scheduleSnapshot();
}

void CaptureEditor::commitAnnotate(Annotation annotation) {
  if (annotation.id == 0)
    annotation.id = nextAnnotationId_++;
  annotation.redactionMosaic = {};
  Operation op;
  op.type = Operation::Type::Annotate;
  op.annotations = {std::move(annotation)};
  commitOp(std::move(op));
}

void CaptureEditor::commitPatch(const QVector<int> &indices) {
  Operation op;
  op.type = Operation::Type::Patch;
  for (const int index : indices) {
    if (index < 0 || index >= annotations_.size())
      continue;
    Annotation annotation = annotations_.at(index);
    if (annotation.id == 0)
      annotation.id = nextAnnotationId_++;
    annotation.redactionMosaic = {};
    op.annotations.push_back(std::move(annotation));
  }
  if (op.annotations.isEmpty())
    return;
  commitOp(std::move(op));
}

void CaptureEditor::commitDelete(const QVector<int> &indices) {
  Operation op;
  op.type = Operation::Type::Delete;
  for (const int index : indices) {
    if (index >= 0 && index < annotations_.size() &&
        annotations_.at(index).id != 0)
      op.ids.push_back(annotations_.at(index).id);
  }
  if (op.ids.isEmpty())
    return;
  commitOp(std::move(op));
}

void CaptureEditor::commitCrop(const QRectF &crop) {
  Operation op;
  op.type = Operation::Type::Crop;
  op.crop = crop;
  commitOp(std::move(op));
}

bool CaptureEditor::cutInsertHint() const {
  if (tool_ != Tool::Cut)
    return false;
  if (cutDragActive_)
    return liveCut_.insert;
  return QGuiApplication::queryKeyboardModifiers().testFlag(
      Qt::ControlModifier);
}

void CaptureEditor::commitCut(CutOp cut) {
  Operation op;
  op.type = Operation::Type::Cut;
  op.cut = std::move(cut);
  commitOp(std::move(op));
}

void CaptureEditor::commitBackground(BackgroundStyle style, bool imageShadow) {
  Operation op;
  op.type = Operation::Type::Background;
  op.background = style;
  op.imageShadow = imageShadow;
  commitOp(std::move(op));
}

void CaptureEditor::commitCanvasBoundary(CanvasBoundaryMode mode) {
  Operation op;
  op.type = Operation::Type::CanvasBoundary;
  op.canvasBoundary = mode;
  commitOp(std::move(op));
}

void CaptureEditor::cycleCanvasBoundary(bool reverse) {
  CanvasBoundaryMode next = CanvasBoundaryMode::Framed;
  if (reverse) {
    switch (canvasBoundaryMode_) {
    case CanvasBoundaryMode::Framed:
      next = CanvasBoundaryMode::Image;
      break;
    case CanvasBoundaryMode::Overflow:
      next = CanvasBoundaryMode::Framed;
      break;
    case CanvasBoundaryMode::Image:
      next = CanvasBoundaryMode::Overflow;
      break;
    }
  } else {
    switch (canvasBoundaryMode_) {
    case CanvasBoundaryMode::Framed:
      next = CanvasBoundaryMode::Overflow;
      break;
    case CanvasBoundaryMode::Overflow:
      next = CanvasBoundaryMode::Image;
      break;
    case CanvasBoundaryMode::Image:
      next = CanvasBoundaryMode::Framed;
      break;
    }
  }
  setStatus(QStringLiteral("Canvas: %1 · G cycles · Shift+G reverses")
                .arg(canvasBoundaryName(next)));
  commitCanvasBoundary(next);
}

void CaptureEditor::cycleBackground() {
  BackgroundStyle next = BackgroundStyle::None;
  bool nextShadow = true;
  switch (backgroundStyle_) {
  case BackgroundStyle::None:
  case BackgroundStyle::Off:
    next = BackgroundStyle::Aurora;
    break;
  case BackgroundStyle::Slate:
    if (imageShadow_) {
      next = BackgroundStyle::Slate;
      nextShadow = false;
    } else {
      next = BackgroundStyle::Off;
    }
    break;
  case BackgroundStyle::Aurora:
    next = BackgroundStyle::Sunset;
    break;
  case BackgroundStyle::Sunset:
    next = BackgroundStyle::Lagoon;
    break;
  case BackgroundStyle::Lagoon:
    next = BackgroundStyle::Violet;
    break;
  case BackgroundStyle::Violet:
    next = customBackdrop_.isNull() ? BackgroundStyle::Slate
                                    : BackgroundStyle::Custom;
    break;
  case BackgroundStyle::Custom:
    next = BackgroundStyle::Slate;
    break;
  }
  if (next == BackgroundStyle::Off) {
    setStatus(QStringLiteral("Backdrop: Off · B cycles"));
  } else {
    setStatus(QStringLiteral("Backdrop: %1 · shadow %2 · B cycles · Shift+B "
                             "toggles shadow")
                  .arg(backgroundName(next),
                       nextShadow ? QStringLiteral("on")
                                  : QStringLiteral("off")));
  }
  commitBackground(next, nextShadow);
}

void CaptureEditor::seedConfiguredBackground(BackgroundStyle style) {
  if (style == BackgroundStyle::None)
    return;
  Operation op;
  op.type = Operation::Type::Background;
  op.background = style;
  ops_.insert(ops_.cbegin(), std::move(op));
  ++opIndex_;
  if (phase_ == Phase::Select)
    backgroundStyle_ = style;
  else
    replayLog();
}

void CaptureEditor::completeBackdropLoad() {
  customBackdrop_ = backdropWatcher_.result();
  if (configuredCustomDefaultPending_) {
    configuredCustomDefaultPending_ = false;
    if (!customBackdrop_.isNull())
      seedConfiguredBackground(BackgroundStyle::Custom);
  }
  update();
  if (pendingSelectedCapture_) {
    QString status = std::move(*pendingSelectedCapture_);
    pendingSelectedCapture_.reset();
    enterSelectedCapture(std::move(status));
  }
}

void CaptureEditor::replayLog() {
  QVector<quint64> selectedIds;
  for (const int index : selectedAnnotations_) {
    if (index >= 0 && index < annotations_.size() &&
        annotations_.at(index).id != 0)
      selectedIds.push_back(annotations_.at(index).id);
  }
  const quint64 selectedId =
      selectedAnnotation_ >= 0 && selectedAnnotation_ < annotations_.size()
          ? annotations_.at(selectedAnnotation_).id
          : 0;

  const QSize startSize =
      pristineLogicalSize_.isEmpty() ? capture_.previewSize
                                     : pristineLogicalSize_;
  QSize logicalSize = startSize;
  QSize sourceSize = pristineSource_.size();
  QRectF selection{QPointF(), QSizeF(startSize)};
  BackgroundStyle background = BackgroundStyle::None;
  bool imageShadow = true;
  CanvasBoundaryMode canvasBoundary = CanvasBoundaryMode::Framed;
  QVector<Annotation> annotations;
  QVector<CutOp> cuts;
  QVector<SubjectOp> subjects;
  int nextMarker = 1;
  for (int index = 0; index < opIndex_ && index < ops_.size(); ++index) {
    const Operation &op = ops_.at(index);
    switch (op.type) {
    case Operation::Type::Subject:
      subjects.push_back(op.subject);
      subjects.last().afterCuts = static_cast<int>(cuts.size());
      // It crops to the subject too, as a crop of its own would.
      [[fallthrough]];
    case Operation::Type::Crop: {
      // Annotation coordinates are relative to the source frame. Preserve
      // their absolute capture position when a later crop moves that frame,
      // matching the live crop-handle preview and making undo/reload stable.
      const QPointF delta = selection.topLeft() - op.crop.topLeft();
      if (!delta.isNull()) {
        for (Annotation &annotation : annotations)
          translateAnnotation(annotation, delta);

      }
      selection = op.crop;
      break;
    }
    case Operation::Type::Background:
      background = op.background;
      imageShadow = op.imageShadow;
      break;
    case Operation::Type::CanvasBoundary:
      canvasBoundary = op.canvasBoundary;
      break;
    case Operation::Type::Annotate:
      for (const Annotation &annotation : op.annotations)
        annotations.push_back(annotation);
      break;
    case Operation::Type::Patch:
      // A patch is a pick-up: the layer you just changed comes to the top,
      // same as raiseAnnotation(), so a click-to-raise survives replay.
      for (const Annotation &annotation : op.annotations) {
        const auto match = std::ranges::find_if(
            annotations, [&](const Annotation &current) {
              return current.id != 0 && current.id == annotation.id;
            });
        if (match != annotations.end()) {
          Annotation updated = annotation;
          // Raising a layer or toggling its style keeps the clipped tiles.
          // Moving or resizing it samples the newly covered area instead.
          if (updated.start == match->start && updated.end == match->end &&
              updated.redactionSeed == match->redactionSeed)
            updated.redactionMosaic = match->redactionMosaic;
          annotations.erase(match);
          annotations.push_back(std::move(updated));
        }
      }
      break;
    case Operation::Type::Delete:
      annotations.erase(std::remove_if(annotations.begin(), annotations.end(),
                                       [&](const Annotation &annotation) {
                                         return op.ids.contains(annotation.id);
                                       }),
                        annotations.end());
      break;
    case Operation::Type::Cut: {
      const bool horizontal = op.cut.orientation == Qt::Horizontal;
      int &pixels = horizontal ? sourceSize.rheight() : sourceSize.rwidth();
      int &logical = horizontal ? logicalSize.rheight() : logicalSize.rwidth();
      const int pixelBand = op.cut.sourceEnd - op.cut.sourceStart;
      const int band = op.cut.logicalEnd - op.cut.logicalStart;
      if (pixelBand <= 0 || band <= 0 || (!op.cut.insert && pixelBand >= pixels))
        break;

      prepareRedactionMosaics(annotations, pristineSource_, sourceSize, logicalSize,
                              selection, cuts, &op.cut, subjects);
      // The drag rounds outwards independently in native and logical pixels.
      // Follow the exact source pixels so a fractional cut cannot discard a
      // redaction that still covers a surviving column or row.
      const qreal oldScale = static_cast<qreal>(pixels) / logical;
      // A near-full HiDPI cut can round out to the entire logical extent.
      // Keep one logical pixel for the surviving native rows or columns.
      const int delta = op.cut.insert ? band : -std::min(band, logical - 1);
      pixels += op.cut.insert ? pixelBand : -pixelBand;
      logical += delta;
      const qreal newScale = static_cast<qreal>(pixels) / logical;
      const qreal origin = horizontal ? selection.top() : selection.left();
      if (!op.cut.insert) {
        // Cuts address the whole capture. Layers are relative to this crop.
        const qreal lo = op.cut.sourceStart / oldScale - origin;
        const qreal hi = op.cut.sourceEnd / oldScale - origin;
        // Discard fully removed layers before clamping survivors to the seam.
        // A label or counter follows its single anchor point.
        annotations.removeIf([&](const Annotation &annotation) {
          if (annotation.kind == Annotation::Kind::Text ||
              annotation.kind == Annotation::Kind::Marker) {
            const qreal anchor = horizontal ? annotation.start.y()
                                            : annotation.start.x();
            return anchor >= lo && anchor < hi;
          }
          const QRectF bounds = annotationBounds(annotation);
          const qreal first = horizontal ? bounds.top() : bounds.left();
          const qreal last = horizontal ? bounds.bottom() : bounds.right();
          return first >= lo && first < hi && last <= hi;
        });
      }
      const auto shift = [&](QPointF &point) {
        qreal &value = horizontal ? point.ry() : point.rx();
        const qreal pixel = (value + origin) * oldScale;
        const qreal shifted =
            op.cut.insert
                ? shiftForInsert(pixel, op.cut.sourceStart, pixelBand)
                : shiftForCut(pixel, op.cut.sourceStart, op.cut.sourceEnd);
        if (shifted != pixel || oldScale != newScale)
          value = shifted / newScale - origin;
      };
      for (Annotation &annotation : annotations) {
        shift(annotation.start);
        shift(annotation.end);
        if (annotation.curveControl)
          shift(*annotation.curveControl);
        for (QPointF &point : annotation.points)
          shift(point);
        for (QPointF &point : annotation.rawPoints)
          shift(point);
      }
      if (horizontal)
        selection.setHeight(std::max<qreal>(1.0, selection.height() + delta));
      else
        selection.setWidth(std::max<qreal>(1.0, selection.width() + delta));
      CutOp applied = op.cut;
      applied.logicalEnd = applied.logicalStart + std::abs(delta);
      cuts.push_back(applied);
      break;
    }
    }
  }

  annotations_ = std::move(annotations);
  backgroundStyle_ = background;
  imageShadow_ = imageShadow;
  canvasBoundaryMode_ = canvasBoundary;
  if (cuts != cuts_ || subjects != subjects_) {
    cuts_ = std::move(cuts);
    subjects_ = std::move(subjects);
    refreshComposedCapture();
  }
  // Use the same native palette before the first cut as during cut replay.
  prepareRedactionMosaics(annotations_, capture_.source, sourceSize, logicalSize,
                          selection, {});
  if (!selection.isEmpty())
    selection_ = selection;
  refreshCanvasRect();
  nextMarker = 1;
  for (const Annotation &annotation : annotations_) {
    if (annotation.kind == Annotation::Kind::Marker)
      nextMarker = std::max(nextMarker, annotation.number + 1);
  }
  nextMarker_ = nextMarker;
  selectedAnnotations_.clear();
  selectedAnnotation_ = -1;
  for (int index = 0; index < annotations_.size(); ++index) {
    if (selectedIds.contains(annotations_.at(index).id))
      selectedAnnotations_.push_back(index);
    if (selectedId != 0 && annotations_.at(index).id == selectedId)
      selectedAnnotation_ = index;
  }
  if (selectedAnnotation_ < 0 && !selectedAnnotations_.isEmpty())
    selectedAnnotation_ = selectedAnnotations_.constLast();
  editingAnnotation_ = -1;
  redactionBaseStale_ = true;
  updatePointerCursor();
  update();
}

int CaptureEditor::raiseAnnotation(int index) {
  // Picking a layer up puts it on top of the ones it overlaps: the last thing
  // you touched is the thing you are working on. Text and counters are painted
  // above everything regardless, so this never buries a label or a callout.
  if (index < 0 || index >= annotations_.size() - 1)
    return index;
  Annotation raised = annotations_.takeAt(index);
  annotations_.push_back(std::move(raised));
  const int top = static_cast<int>(annotations_.size()) - 1;
  const auto remap = [index, top](int position) {
    if (position < 0)
      return position;
    if (position == index)
      return top;
    return position > index ? position - 1 : position;
  };
  selectedAnnotation_ = remap(selectedAnnotation_);
  for (int &position : selectedAnnotations_)
    position = remap(position);
  editingAnnotation_ = remap(editingAnnotation_);
  return top;
}

void CaptureEditor::undoEdit() {
  endNudgeRun();
  cancelActiveDragForHistory();
  if (opIndex_ <= 0) {
    setStatus(QStringLiteral("Nothing to undo"));
    return;
  }
  --opIndex_;
  replayLog();
  scheduleSnapshot();
  setStatus(QStringLiteral("Undo · Ctrl+Shift+Z or Ctrl+Y to redo"));
}

void CaptureEditor::redoEdit() {
  endNudgeRun();
  cancelActiveDragForHistory();
  if (opIndex_ >= ops_.size()) {
    setStatus(QStringLiteral("Nothing to redo"));
    return;
  }
  ++opIndex_;
  replayLog();
  scheduleSnapshot();
  setStatus(QStringLiteral("Redo · Ctrl+Z to undo"));
}

void CaptureEditor::scheduleSnapshot() {
  if (suppressSnapshots_ || capture_.source.isNull())
    return;
  if (snapshotPath_.isEmpty())
    snapshotPath_ = temporarySnapshotPath();
  if (snapshotBusy_) {
    snapshotDirty_ = true;
    return;
  }
  startSnapshotRender();
}

QImage CaptureEditor::renderCurrentOutput() const {
  return renderCapture(capture_, selection_, annotations_, backgroundStyle_,
                       imageShadow_, canvasBoundaryMode_, customBackdrop_);
}

void CaptureEditor::startSnapshotRender() {
  snapshotBusy_ = true;
  snapshotDirty_ = false;
  // A cut changes capture_.source; history must always replay over the original.
  const QImage source = pristineSource_;
  // A pending save may belong to the image that preceded an adopted document.
  sourceWritten_ = sourceWritten_ && snapshotSourceKey_ == source.cacheKey();
  snapshotSourceKey_ = source.cacheKey();
  const QString path = snapshotPath_;
  const QString logPath = operationLogPath(path);
  const OperationLog log = currentOperationLog();
  const bool writeSource = !sourceWritten_ || !QFile::exists(path);
  snapshotWatcher_.setFuture(QtConcurrent::run(
      [source, path, logPath, log, writeSource] {
        QString error;
        if (writeSource && !saveTemporarySnapshot(source, path, error))
          return false;
        return saveOperationLog(logPath, log, error);
      }));
}

bool CaptureEditor::waitForSnapshot() {
  // Drain in-flight and coalesced snapshot renders, letting the event loop
  // run so the watcher signals can chain the next render. Only smoke tests
  // use this; teardown and the export worker wait on futures instead.
  while (snapshotBusy_ || snapshotDirty_) {
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    QThread::yieldCurrentThread();
  }
  return snapshotWriteOk_;
}

void CaptureEditor::waitForExport() {
  QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
  // Wait for output and its subsequent history write, letting the queued
  // resultReadyAt() signal reach completeFinish() and close the editor first.
  while (finishWatcher_.isRunning()) {
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    QThread::yieldCurrentThread();
  }
  for (int pass = 0; pass < 3; ++pass)
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
}

void CaptureEditor::handOffEditor(bool toWindow) {
  if (busy_)
    return;
  endNudgeRun();
  acceptText();
  const bool snapshotsSuppressed = suppressSnapshots_;
  suppressSnapshots_ = true;
  snapshotDirty_ = false;
  QFuture<bool> pendingSnapshot = snapshotWatcher_.future();
  busy_ = true;
  setEnabled(false);
  setStatus(toWindow ? QStringLiteral("Preparing editor window…")
                     : QStringLiteral("Preparing editor overlay…"));
  // Persist a value snapshot directly: waiting for the autosave and copying
  // its files would block input and race later coalesced snapshot writes.
  const QImage source = pristineSource_;
  const OperationLog log = currentOperationLog();
  const QString program = QCoreApplication::applicationFilePath();
  const auto launcher = processLauncher_;
  const auto pinDocument = pinDocument_;
  const QString monitor = windowedPresentation_ && screen()
                              ? screen()->name() : capture_.monitor.name;
  auto *watcher = new QFutureWatcher<QString>(this);
  connect(watcher, &QFutureWatcher<QString>::finished, this, [this, watcher, snapshotsSuppressed] {
    const QString error = watcher->result();
    watcher->deleteLater();
    busy_ = false;
    setEnabled(true);
    if (error.isEmpty())
      close();
    else {
      suppressSnapshots_ = snapshotsSuppressed;
      scheduleSnapshot();
      setStatus(error);
    }
  });
  watcher->setFuture(QtConcurrent::run([source, log, program, toWindow, launcher, pendingSnapshot, monitor, pinDocument]() mutable {
    // A replacement process waits only briefly for the instance lock.
    // Finish existing persistence here, without blocking the GUI, before it
    // can ask this process to exit. Coalesced autosaves are suppressed above.
    pendingSnapshot.waitForFinished();
    pruneEditorHandoffs();
    const QString path = editorHandoffPath();
    if (path.isEmpty())
      return QStringLiteral("Could not create private runtime directory");
    QString error;
    const QString token = QUuid::createUuid().toString(QUuid::Id128);
    if (saveEditorHandoff(source, path, log, token, error)) {
      QStringList arguments{QStringLiteral("--file"), path,
                                   QStringLiteral("--editor"),
                                   toWindow ? QStringLiteral("window")
                                            : QStringLiteral("overlay"),
                                   QStringLiteral("--handoff-monitor"), monitor,
                                   QStringLiteral("--handoff-token"), token};
      if (pinDocument)
        arguments << QStringLiteral("--pin-document") << pinDocument->path();
      const bool launched = launcher ? launcher(program, arguments)
                                    : QProcess::startDetached(program, arguments);
      if (launched) {
        if (pinDocument)
          pinDocument->preserveForEditor();
        return QString();
      }
      error = QStringLiteral("Could not start omasnap");
    }
    QFile::remove(path);
    QFile::remove(operationLogPath(path));
    QFile::remove(path + QStringLiteral(".handoff"));
    return error;
  }));
}

void CaptureEditor::waitForReopen() {
  while (reopenWatcher_.isRunning()) {
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    QThread::yieldCurrentThread();
  }
  for (int pass = 0; pass < 3; ++pass)
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
}

void CaptureEditor::pinSnapshot() {
  if (busy_ || pinPending_ || selection_.isEmpty())
    return;

  if (pinDocument_) {
    handleEscape();
    return;
  }

  pinPending_ = true;
  setStatus(QStringLiteral("Preparing pinned capture…"));
  const CaptureData captureCopy = capture_;
  const QImage source = pristineSource_;
  const OperationLog log = currentOperationLog();
  const auto previous = editingRecent_;
  const QVector<Annotation> annotations = annotations_;
  const QRectF selection = selection_;
  const BackgroundStyle background = backgroundStyle_;
  const bool imageShadow = imageShadow_;
  const CanvasBoundaryMode canvasBoundary = canvasBoundaryMode_;
  const QImage backdrop = customBackdrop_;
  const auto launcher = processLauncher_;
  pinWatcher_.setFuture(QtConcurrent::run(
      [captureCopy, source, log, previous, annotations, selection, background,
       imageShadow, canvasBoundary, backdrop, launcher](QPromise<PinResult> &completion) {
        PinResult result;
        RecentSnapWriter recent(log.recentId);
        const QImage image =
            renderCapture(captureCopy, selection, annotations, background,
                          imageShadow, canvasBoundary, backdrop);
        result.path = launchPinnedCapture(
            image, renderedCaptureLogicalSize(captureCopy, image.size()),
            false, PinLifetime::Persistent, result.error, launcher, log.recentId);
        completion.addResult(result);
        rememberCapture(recent, source, log, image, previous);
      }));
}

void CaptureEditor::startCapture(CaptureMode mode, bool includeWindows) {
  if (captureStarted_ || !capture_.source.isNull())
    return;
  captureStarted_ = true;
  capturePending_ = true;
  pendingMode_ = mode;
  const MonitorInfo monitor = capture_.monitor;
  captureWatcher_.setFuture(QtConcurrent::run([monitor, includeWindows] {
    CaptureJob job;
    job.capture.monitor = monitor;
    job.ok =
        captureMonitorPixels(monitor, job.capture, includeWindows, job.error);
    return job;
  }));
}

void CaptureEditor::enterEdit(QString status) {
  phase_ = Phase::Edit;
  tool_ = Tool::Select;
  refreshCanvasRect();
  viewZoom_ = 1.0;
  viewOffset_ = {};
  setStatus(std::move(status));
  updatePointerCursor();
  const QRectF full(QPointF(), capture_.previewSize);
  const bool hasCrop = std::any_of(
      ops_.cbegin(),
      ops_.cbegin() + std::min(opIndex_, static_cast<int>(ops_.size())),
      [](const Operation &op) {
        return op.type == Operation::Type::Crop ||
               op.type == Operation::Type::Subject;
      });
  if (!hasCrop && !selection_.isEmpty() && selection_ != full)
    commitCrop(selection_);
  else
    scheduleSnapshot();
  if (windowedHandoffOnEdit_) {
    // Fullscreen can enter Edit in the constructor. Defer launching until
    // construction and the caller's surface setup have completed.
    QTimer::singleShot(0, this, [this] {
      if (windowedHandoffOnEdit_ && phase_ == Phase::Edit) {
        windowedHandoffOnEdit_ = false;
        handOffEditor(true);
      }
    });
  }
}

void CaptureEditor::enterSelectedCapture(QString editStatus) {
  // A capture is chosen: the reading of the last picture edited is of no use.
  dropReadAhead();
  if (quickOutputMode_ != QuickOutputMode::None) {
    if (configuredCustomDefaultPending_) {
      pendingSelectedCapture_ = std::move(editStatus);
      setStatus(QStringLiteral("Loading custom backdrop…"));
      return;
    }
    enterExport();
    return;
  }
  enterEdit(std::move(editStatus));
}

void CaptureEditor::enterExport() {
  if (selection_.isEmpty()) {
    phase_ = Phase::Select;
    setStatus(QStringLiteral("Could not output an empty selection"));
    updatePointerCursor();
    return;
  }
  phase_ = Phase::Export;
  dragging_ = false;
  windowMode_ = false;
  updatePointerCursor();
  const OutputMode output = quickOutputMode_ == QuickOutputMode::Copy
                                ? OutputMode::Copy
                            : quickOutputMode_ == QuickOutputMode::Save
                                ? OutputMode::Save
                            : quickOutputMode_ == QuickOutputMode::CopyAndPreview
                                ? OutputMode::CopyAndPreview
                                : OutputMode::Both;
  // Fullscreen can arrive here during construction; launch only after the
  // caller has finished setting up the surface and its event loop.
  QTimer::singleShot(0, this, [this, output] { finish(output); });
}

void CaptureEditor::handleEscape() {
  // Selecting: there is nothing to step back from, so one Esc closes (the
  // launch key then Esc is the quickest "never mind"). Only a drag in flight
  // is cancelled first. Editing: dismiss and return the document to its pin.
  if (phase_ == Phase::Select) {
    if (!dragging_) {
      close();
      return;
    }
    dragging_ = false;
    selection_ = {};
    if (smartMode_)
      hoveredWindow_ = windowAt(cursor_);
    if (smartMode_)
      setStatus({});
    else if (windowMode_)
      setStatus(
          QStringLiteral("Window mode · click or Super+Arrows then Enter"));
    else
      setStatus(QStringLiteral("Drag to select an area"));
    updatePointerCursor();
    update();
    return;
  }
  if (liftState_ != LiftState::Idle)
    cancelLift();
  endNudgeRun();
  acceptText(true);
  cancelEditInteraction();
  dismissEditor();
}

void CaptureEditor::cancelEditInteraction() {
  if (cutDragActive_) {
    cutDragActive_ = false;
    refreshComposedCapture();
  }
  if (dragStartStateValid_) {
    replayLog();
    scheduleSnapshot();
  }
  dragStartStateValid_ = false;
  dragChanged_ = false;
  creationConstraintActive_ = false;
  creationCenteredActive_ = false;
  resizeConstraintActive_ = false;
  dragging_ = false;
  interaction_ = Interaction::None;
  colorPaletteOpen_ = false;
  customColorPickerOpen_ = false;
  freehandPoints_.clear();
  highlighterLock_.reset();
  tool_ = Tool::Select;
  setStatus(QStringLiteral("Select/move · Esc to close"));
  setFocus(Qt::OtherFocusReason);
  updatePointerCursor();
  update();
}

void CaptureEditor::dismissEditor(bool remember) {
  if (!pinDocument_ && (!remember || phase_ != Phase::Edit || selection_.isEmpty())) {
    close();
    return;
  }
  // Keep the completed capture even if no Copy/Save action was used. An
  // originating pin also receives its preview and editable log as before.
  endNudgeRun();
  busy_ = true;
  setEnabled(false);
  setStatus(pinDocument_ ? QStringLiteral("Returning to pinned capture…")
                        : QStringLiteral("Keeping recent capture…"));
  const auto document = pinDocument_;
  const CaptureData capture = capture_;
  const QImage source = pristineSource_;
  const auto previous = editingRecent_;
  const QRectF selection = selection_;
  const auto annotations = annotations_;
  const auto background = backgroundStyle_;
  const bool shadow = imageShadow_;
  const auto boundary = canvasBoundaryMode_;
  const QImage backdrop = customBackdrop_;
  const OperationLog log = currentOperationLog();
  auto *watcher = new QFutureWatcher<QString>(this);
  connect(watcher, &QFutureWatcher<QString>::resultReadyAt, this, [this, watcher] {
    const QString error = watcher->result();
    watcher->deleteLater();
    busy_ = false;
    setEnabled(true);
    if (error.isEmpty())
      close();
    else
      setStatus(error);
  });
  dismissFuture_ = QtConcurrent::run(
      [document, capture, source, previous, remember, selection, annotations,
       background, shadow, boundary, backdrop, log](QPromise<QString> &completion) {
    QString error;
    // Reserve before updating the pin: an immediate Edit waits for its full
    // working document rather than opening an older or flattened version.
    std::optional<RecentSnapWriter> recent;
    if (remember)
      recent.emplace(log.recentId);
    const QImage image = renderCapture(capture, selection, annotations, background,
                                       shadow, boundary, backdrop);
    // Commit the log last: its atomic replacement tells the pin that both
    // the preview and the editable document are ready to read.
    if (document && savePinnedSnapshot(image, document->previewPath(),
                            renderedCaptureLogicalSize(capture, image.size()),
                            error, log.recentId))
      static_cast<void>(saveOperationLog(operationLogPath(document->path()), log, error));
    completion.addResult(error);
    if (recent)
      rememberCapture(*recent, source, log, image, previous);
  });
  watcher->setFuture(dismissFuture_);
}

void CaptureEditor::chooseWindow(int index) {
  if (index < 0 || index >= capture_.windows.size())
    return;
  selection_ = QRectF(capture_.windows.at(index).rect);
  redactionBaseStale_ = true;
  smartMode_ = false;
  windowMode_ = false;
  editedMode_ = CaptureMode::Window;
  enterSelectedCapture(QStringLiteral(
      "Window selected · Select moves layers · Ctrl+wheel zooms · outer handles "
      "crop"));
}

void CaptureEditor::ensureTextEditor() {
  if (textEditor_)
    return;
  textEditor_ = new InlineTextEdit(this);
  textEditor_->hide();
  textEditor_->setViewportMargins(0, 0, 0, 0);
  textEditor_->setStyleSheet(QStringLiteral(
      "QPlainTextEdit { color: #ff375f; background: transparent; "
      "border: none; padding: 0;"
      " }"));
  textEditor_->installEventFilter(this);
  connect(textEditor_, &QPlainTextEdit::cursorPositionChanged, this, [this] {
    textCaretOn_ = true;
    textCaretTimer_.start();
    update();
  });
  connect(textEditor_, &QPlainTextEdit::textChanged, this,
          &CaptureEditor::layoutTextEditor);
}

void CaptureEditor::layoutTextEditor() {
  const QString text = textEditor_->toPlainText();
  const QSignalBlocker blocker(textEditor_);
  const qreal scale = editScale();
  QFont displayFont = annotationTextFont(textSize_, textEditFont_);
  displayFont.setPointSizeF(displayFont.pixelSize() * scale * 72.0 / logicalDpiY());
  textEditor_->setFont(displayFont);
  const QFontMetrics metrics(displayFont);
  int widestLine = 0;
  const QStringList lines = text.split('\n');
  for (const QString &line : lines)
    widestLine = std::max(
        widestLine, metrics.horizontalAdvance(line + QStringLiteral("  ")));
  const int sidePadding =
      textEditPill_ ? qRound(std::max(4.0, metrics.height() * 0.18)) : 0;
  const QPointF position = sourceFrameWidgetRect().topLeft() + textPoint_ * scale;
  textEditor_->setViewportMargins(sidePadding, 0, sidePadding, 0);
  textEditor_->move(qRound(position.x()) - sidePadding, qRound(position.y()));
  const qreal remaining = canvasRect_.right() - textPoint_.x();
  const int desiredWidth = textEditWrapWidth_ > 0.0
      ? std::max(1, qRound(textEditWrapWidth_ * editScale())) + sidePadding * 2
      : std::max(48, widestLine + sidePadding * 2);
  // Match the committed layout's image-space minimum. A draft with too
  // little room stays unbounded and grows the canvas when committed.
  const int width = textEditWrapWidth_ <= 0.0 &&
                            remaining >= kMinimumTextWrapWidth
                        ? std::min(desiredWidth,
                                   qRound(remaining * editScale()) + sidePadding * 2)
                        : desiredWidth;
  textEditor_->resize(width, textEditor_->height());
  Annotation logical;
  logical.kind = Annotation::Kind::Text;
  logical.start = textPoint_;
  logical.size = textSize_;
  logical.textFont = textEditFont_;
  logical.textWidth = textEditWrapWidth_;
  textEditor_->setLogicalWrap(logical, canvasRect_.right());
  // QPlainTextEdit needs a little more than QFontMetrics::height(): its
  // block layout keeps leading/descent outside the nominal line box.
  // Wrapped lines are not the newline count either, so the laid-out
  // document is the only thing that knows how tall the draft is now.
  const int wrapped =
      std::max(1, qRound(textEditor_->document()->size().height()));
  const int desiredHeight =
      wrapped * metrics.lineSpacing() + metrics.descent() + 4;
  textEditor_->resize(width, desiredHeight);
  textEditor_->verticalScrollBar()->setValue(0);
  QTimer::singleShot(0, textEditor_, [editor = textEditor_] {
    editor->verticalScrollBar()->setValue(0);
  });
  update();
}

bool CaptureEditor::textEditing() const {
  return textEditor_ && textEditor_->isVisible();
}

Annotation CaptureEditor::draftTextAnnotation() const {
  Annotation draft;
  draft.kind = Annotation::Kind::Text;
  draft.size = textSize_;
  draft.textFont = textEditFont_;
  draft.text = textEditor_->toPlainText();
  draft.color = textColor_;
  draft.textBackground =
      textEditPill_ ? TextBackground::Pill
      : editingAnnotation_ >= 0 && editingAnnotation_ < annotations_.size()
          ? annotations_.at(editingAnnotation_).textBackground
          : textBackground_;
  const QFontMetricsF metrics(annotationTextFont(textSize_, textEditFont_));
  draft.start = textPoint_ + QPointF(0, metrics.ascent());
  // The width the draft wraps to now: its own, or the room left before the
  // settled canvas edge, which is the shape acceptText() freezes on commit.
  draft.textWidth = textEditWrapWidth_;
  draft.textWidth = annotationTextWrapWidth(draft, canvasRect_.right());
  return draft;
}

void CaptureEditor::beginText(const QPointF &point, int annotationIndex,
                              int lineCapacity) {
  ensureTextEditor();
  editingAnnotation_ = annotationIndex;
  QString existingText;
  if (annotationIndex >= 0 && annotationIndex < annotations_.size()) {
    const Annotation &annotation = annotations_.at(annotationIndex);
    textColor_ = annotation.color;
    textSize_ = annotation.size;
    textEditFont_ = annotation.textFont;
    textPoint_ =
        annotation.start -
        QPointF(0, QFontMetricsF(annotationTextFont(textSize_, textEditFont_))
                       .ascent());
    existingText = annotation.text;
    // An existing label has room for the lines it already has: Enter on its
    // last line commits, Shift+Enter adds one.
    lineCapacity = std::max(lineCapacity,
                            static_cast<int>(existingText.count('\n')) + 1);
  } else {
    textPoint_ = point;
    textColor_ = annotationColor();
    textSize_ = kTextSizes.at(static_cast<std::size_t>(textSizeIndex_));
    textEditFont_ = textFont_;
  }

  textLineCapacity_ = std::max(1, lineCapacity);
  // While typing, show the same cream pill the committed text will have.
  const TextBackground background =
      annotationIndex >= 0 && annotationIndex < annotations_.size()
          ? annotations_.at(annotationIndex).textBackground
          : textBackground_;
  const bool pill = background == TextBackground::Pill;
  textEditPill_ = pill;
  // Re-editing a wrapped layer keeps its width, so the draft breaks
  // exactly where the committed text did.
  textEditWrapWidth_ =
      annotationIndex >= 0 && annotationIndex < annotations_.size()
          ? annotations_.at(annotationIndex).textWidth
          : 0.0;
  textEditor_->setStyleSheet(
      QStringLiteral(
          "QPlainTextEdit { color: %1; background: transparent; "
          "border: none; margin: 0; padding: 0;"
          " }")
          .arg(textColor_.name()));
  textEditor_->setPlainText(existingText);
  layoutTextEditor();
  textEditor_->show();
  textEditor_->raise();
  shortcutGuide_->raise();
  textEditor_->setFocus(Qt::MouseFocusReason);
  if (!existingText.isEmpty())
    textEditor_->selectAll();
  textCaretOn_ = true;
  textCaretTimer_.start();
}

void CaptureEditor::acceptText(bool keepSelected) {
  if (!textEditor_)
    return;
  const QString text = textEditor_->toPlainText().trimmed();
  if (!text.isEmpty()) {
    Annotation annotation;
    annotation.kind = Annotation::Kind::Text;
    annotation.start =
        textPoint_ +
        QPointF(0, QFontMetricsF(annotationTextFont(textSize_, textEditFont_))
                       .ascent());
    annotation.text = text;
    annotation.color = textColor_;
    annotation.size = textSize_;
    annotation.textFont = textEditFont_;
    // Text that wrapped at the current canvas edge freezes that shape on
    // commit, as
    // tight as its widest line, so moving the layer later never reflows the
    // paragraph you just placed. The handle can still re-wrap it.
    annotation.textWidth = textEditWrapWidth_;
    if (annotation.textWidth <= 0.0) {
      const QStringList wrapped =
          annotationTextLines(annotation, canvasRect_.right());
      const qsizetype hardLineCount = annotation.text.count('\n') + 1;
      if (wrapped.size() > hardLineCount) {
        const QFontMetricsF metrics(
            annotationTextFont(annotation.size, annotation.textFont));
        qreal widest = 0.0;
        for (const QString &line : wrapped) {
          QString visible = line;
          while (!visible.isEmpty() && visible.back().isSpace())
            visible.chop(1);
          widest = std::max(widest, metrics.horizontalAdvance(visible));
        }
        annotation.textWidth = widest + 2.0;
      }
    }
    annotation.textBackground =
        editingAnnotation_ >= 0 && editingAnnotation_ < annotations_.size()
            ? annotations_.at(editingAnnotation_).textBackground
            : textBackground_;
    if (editingAnnotation_ >= 0 && editingAnnotation_ < annotations_.size()) {
      annotation.id = annotations_.at(editingAnnotation_).id;
      annotations_[editingAnnotation_] = annotation;
      selectedAnnotation_ = editingAnnotation_;
      selectedAnnotations_ = {editingAnnotation_};
      tool_ = Tool::Select;
      setStatus(QStringLiteral(
          "Text updated · Enter edits again · drag to move · handle resizes"));
      commitPatch({editingAnnotation_});
    } else {
      selectedAnnotation_ = -1;
      selectedAnnotations_.clear();
      setStatus(keepSelected
                    ? QStringLiteral(
                          "Text added · Backspace removes · Enter edits")
                    : QStringLiteral("Text added · V for select mode"));
      commitAnnotate(std::move(annotation));
      if (keepSelected && !annotations_.isEmpty()) {
        selectedAnnotation_ = annotations_.size() - 1;
        selectedAnnotations_ = {selectedAnnotation_};
        tool_ = Tool::Select;
      }
    }
  } else if (editingAnnotation_ >= 0 || keepSelected) {
    tool_ = Tool::Select;
  }
  editingAnnotation_ = -1;
  textEditor_->clear();
  textEditor_->hide();
  textCaretTimer_.stop();
  setFocus(Qt::OtherFocusReason);
  updatePointerCursor();
  update();
}

void CaptureEditor::selectWindowInDirection(int key) {
  int current = hoveredWindow_;
  if (current < 0)
    current = windowAt(cursor_);
  const int next = windowInDirection(current, key);
  if (next < 0)
    return;
  hoveredWindow_ = next;
  setStatus(QStringLiteral("%1 · Super+Arrows choose · Enter captures")
                .arg(capture_.windows.at(next).title));
}

void CaptureEditor::runOcr(const QRectF &localSelection) {
  if (busy_ || selection_.isEmpty())
    return;
  QRectF target = selection_;
  if (!localSelection.isEmpty()) {
    target = QRectF(selection_.topLeft() + localSelection.topLeft(),
                    localSelection.size())
                 .intersected(selection_);
  }
  if (target.width() < 2 || target.height() < 2)
    return;
  busy_ = true;
  ocrRegion_ = target.translated(-selection_.topLeft());
  ocrResultText_.clear();
  ocrResultTimer_.stop();
  ocrClock_.start();
  ocrAnimTimer_.start();
  setStatus(QStringLiteral("Reading selected text…"));

  QVector<Annotation> ocrAnnotations;
  const QPointF offset = selection_.topLeft() - target.topLeft();
  for (const Annotation &annotation : annotations_) {
    if (annotation.kind != Annotation::Kind::Redaction)
      continue;
    Annotation adjusted = annotation;
    adjusted.start += offset;
    adjusted.end += offset;
    for (QPointF &point : adjusted.points)
      point += offset;
    ocrAnnotations.push_back(std::move(adjusted));
  }

  // Render the OCR crop, recognize, and copy on the worker pool; both
  // tesseract and wl-copy/wl-paste would otherwise stall the GUI thread.
  // Clear any queued eyedropper copy and wait for an in-flight one so an older
  // sampled hex cannot overwrite the OCR text.
  pendingClipboardHex_.clear();
  pendingClipboardSubject_ = {};
  QFuture<void> pendingClipboardCopy = clipboardCopyWatcher_.future();
  const CaptureData captureCopy = capture_;
  ocrWatcher_.setFuture(QtConcurrent::run(
      [captureCopy, target, ocrAnnotations, pendingClipboardCopy]() mutable {
        OcrResult result;
        const QImage image = renderCapture(captureCopy, target, ocrAnnotations,
                                           BackgroundStyle::None);
        if (image.isNull()) {
          result.error = QStringLiteral("Could not prepare image for OCR");
          return result;
        }
        result.text = recognizeText(image, result.error);
        if (!result.error.isEmpty() || result.text.trimmed().isEmpty())
          return result;
        pendingClipboardCopy.waitForFinished();
        QString clipboardError;
        if (!copyTextToClipboard(result.text, clipboardError))
          result.error = clipboardError;
        return result;
      }));
}

void CaptureEditor::startPendingClipboardCopy() {
  if (clipboardCopyBusy_)
    return;
  if (!pendingClipboardSubject_.isNull()) {
    clipboardCopyBusy_ = true;
    subjectCopyError_ = std::make_shared<QString>();
    clipboardCopyWatcher_.setFuture(QtConcurrent::run(
        [subject = std::exchange(pendingClipboardSubject_, {}),
         failed = subjectCopyError_] {
          QString clipboardError;
          if (!copyImageToClipboard(subject, clipboardError))
            *failed = clipboardError.isEmpty() ? QStringLiteral("unknown error")
                                               : clipboardError;
        }));
    return;
  }
  if (pendingClipboardHex_.isEmpty())
    return;
  clipboardCopyBusy_ = true;
  const QString hex = std::exchange(pendingClipboardHex_, {});
  clipboardCopyWatcher_.setFuture(QtConcurrent::run([hex] {
    QString clipboardError;
    static_cast<void>(copyTextToClipboard(hex, clipboardError));
  }));
}

void CaptureEditor::dismissOcrOverlay() {
  ocrAnimTimer_.stop();
  ocrResultTimer_.stop();
  ocrRegion_ = QRectF();
  ocrResultText_.clear();
  update();
}

void CaptureEditor::paintOcrOverlay(QPainter &painter, const QRectF &image,
                                    qreal scale) {
  if (ocrRegion_.isEmpty())
    return;
  const QRectF region(image.topLeft() + ocrRegion_.topLeft() * scale,
                      ocrRegion_.size() * scale);
  const QColor accent = chromeTheme().accent;
  painter.save();
  if (ocrResultText_.isEmpty()) {
    // Scanning: a tinted box with a bright band sweeping top to bottom, the
    // way a flatbed reads a page. Purely decorative; tesseract sets the pace.
    const qreal t = std::fmod(static_cast<qreal>(ocrClock_.elapsed()),
                              qreal(kOcrSweepMs)) /
                    qreal(kOcrSweepMs);
    const qreal bandHeight = std::clamp(region.height() * 0.35, 18.0, 64.0);
    const qreal y = region.top() - bandHeight + t * (region.height() + bandHeight);
    painter.save();
    painter.setClipRect(region, Qt::IntersectClip);
    painter.fillRect(region, QColor(accent.red(), accent.green(), accent.blue(), 36));
    QLinearGradient gradient(0, y, 0, y + bandHeight);
    gradient.setColorAt(0.0, QColor(accent.red(), accent.green(), accent.blue(), 0));
    gradient.setColorAt(0.8, QColor(accent.red(), accent.green(), accent.blue(), 130));
    gradient.setColorAt(1.0, chromeAlpha(chromeTheme().foreground, 230));
    painter.fillRect(QRectF(region.left(), y, region.width(), bandHeight),
                     gradient);
    painter.restore();
    painter.setPen(QPen(accent, 1.5));
    painter.setBrush(Qt::NoBrush);
    painter.drawRect(region);
    painter.restore();
    return;
  }

  // Result: the recognized text on a card anchored to the region, fading out
  // over the last part of its display time.
  constexpr int kFadeMs = 450;
  const int remaining = ocrResultTimer_.remainingTime();
  const qreal opacity =
      remaining < 0 ? 1.0 : std::clamp(remaining / qreal(kFadeMs), 0.0, 1.0);
  painter.setOpacity(opacity);

  const QFont font = chromeFont(13);
  painter.setFont(font);
  const QFontMetricsF metrics(font);
  constexpr qreal kPad = 12.0;
  constexpr qreal kHeaderGap = 6.0;
  // The card sits beside the image, not over it: in the gap to the right of
  // the image when there is room, otherwise pinned to the right edge of the
  // screen so the capture stays readable underneath.
  constexpr qreal kMargin = 12.0;
  constexpr qreal kGap = 16.0;
  const qreal rightGap = width() - image.right() - kMargin - kGap;
  const bool besideImage = rightGap >= 220.0;
  const qreal cardWidth =
      besideImage ? std::min(rightGap, 460.0)
                  : std::clamp(width() * 0.3, 260.0,
                               std::max(260.0, width() - 2 * kMargin));
  const qreal textWidth = cardWidth - 2 * kPad;
  const qreal maxTextHeight =
      std::max(metrics.lineSpacing() * 2, height() - 128 - 2 * kPad);
  const int flags = Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap;
  QRectF textBounds = metrics.boundingRect(
      QRectF(0, 0, textWidth, maxTextHeight), flags, ocrResultText_);
  const bool truncated = textBounds.height() > maxTextHeight;
  textBounds.setHeight(std::min(textBounds.height(), maxTextHeight));

  QFont headerFont = font;
  headerFont.setPixelSize(11);
  const qreal headerHeight = QFontMetricsF(headerFont).height();
  const qreal cardHeight =
      kPad + headerHeight + kHeaderGap + textBounds.height() + kPad;
  const qreal x = besideImage ? image.right() + kGap
                              : width() - cardWidth - kMargin;
  qreal y = std::max(region.top(), 68.0);
  if (y + cardHeight > height() - 60)
    y = std::max(68.0, height() - 60 - cardHeight);
  const QRectF card(x, y, cardWidth, cardHeight);

  painter.setPen(QPen(chromeTheme().panelBorder.brush(card), 1));
  painter.setBrush(chromeTheme().surface);
  painter.drawRoundedRect(card, 10, 10);
  painter.setPen(QPen(accent, 1.5));
  painter.setBrush(Qt::NoBrush);
  painter.drawRect(region);

  painter.setFont(headerFont);
  painter.setPen(QColor(accent.red(), accent.green(), accent.blue(), 255));
  painter.drawText(QRectF(card.left() + kPad, card.top() + kPad, textWidth,
                          headerHeight),
                   Qt::AlignLeft | Qt::AlignVCenter,
                   truncated ? QStringLiteral("Copied to clipboard · shown in part")
                             : QStringLiteral("Copied to clipboard"));
  painter.setFont(font);
  painter.setPen(chromeTheme().foreground);
  const QRectF textRect(card.left() + kPad,
                        card.top() + kPad + headerHeight + kHeaderGap,
                        textWidth, textBounds.height());
  painter.setClipRect(textRect, Qt::IntersectClip);
  painter.drawText(textRect, flags, ocrResultText_);
  painter.restore();
}

void CaptureEditor::restoreSaveAsFocus() {
  if (textEditing())
    textEditor_->setFocus(Qt::OtherFocusReason);
  else
    setFocus(Qt::OtherFocusReason);
}

void CaptureEditor::finish(OutputMode mode) {
  // An unfinished gesture or default backdrop has not entered the log yet.
  // Wait for it before taking the immutable export/document snapshot.
  if (busy_ || dragging_ || configuredCustomDefaultPending_ ||
      selection_.isEmpty())
    return;
  endNudgeRun();
  busy_ = true;
  const bool snapshotsSuppressed = suppressSnapshots_;
  suppressSnapshots_ = true;
  snapshotDirty_ = false;
  QFuture<bool> pendingSnapshot = snapshotWatcher_.future();
  const QString workingSource = snapshotPath_;
  const QString workingLog = workingLogPath();
  setStatus(mode == OutputMode::Copy || mode == OutputMode::CopyAndPreview
                                     ? QStringLiteral("Copying screenshot…")
                                     : QStringLiteral("Saving screenshot…"));
  // Everything the export needs is copied out so the render, the PNG encode
  // and the wl-copy/wl-paste round trip can run on the worker pool. The
  // overlay keeps painting (and its status stays readable) while a tall
  // scroll capture grinds through libpng.
  const CaptureData captureCopy = capture_;
  const QImage source = pristineSource_;
  const OperationLog log = currentOperationLog();
  const auto previous = editingRecent_;
  const QRectF selection = selection_;
  const QVector<Annotation> annotations = annotations_;
  const BackgroundStyle background = backgroundStyle_;
  const bool imageShadow = imageShadow_;
  const CanvasBoundaryMode canvasBoundary = canvasBoundaryMode_;
  const QImage backdrop = customBackdrop_;
  const QString appSlug =
      appFilenameSlug(dominantAppClass(capture_.windows, selection_));
  const auto launcher = processLauncher_;
  const bool savedPreview = phase_ == Phase::Edit;
  QFuture<void> pendingClipboardCopy;
  if (mode != OutputMode::Save) {
    pendingClipboardHex_.clear();
    pendingClipboardSubject_ = {};
    pendingClipboardCopy = clipboardCopyWatcher_.future();
  }
  finishWatcher_.setFuture(QtConcurrent::run([captureCopy, source, log, previous, selection,
                                              annotations, background,
                                              imageShadow, canvasBoundary,
                                              backdrop, appSlug, mode, launcher, savedPreview,
                                              document = pinDocument_,
                                              snapshotsSuppressed, pendingSnapshot,
                                              pendingClipboardCopy,
                                              workingSource, workingLog](QPromise<FinishResult> &completion) mutable {
    FinishResult result;
    result.mode = mode;
    result.snapshotsSuppressed = snapshotsSuppressed;
    RecentSnapWriter recent(log.recentId);
    const auto cleanWorkingDocument = [&] {
      pendingSnapshot.waitForFinished();
      if (!workingLog.isEmpty())
        QFile::remove(workingLog);
      if (!workingSource.isEmpty())
        QFile::remove(workingSource);
    };
    const QImage image = renderCapture(captureCopy, selection, annotations,
                                       background, imageShadow,
                                       canvasBoundary, backdrop);
    const auto retainAfterOutput = qScopeGuard([&] {
      startupTimingMark("capture output ready");
      completion.addResult(result);
      const bool remembered = rememberCapture(recent, source, log, image, previous);
      // An unsuccessful shelf write must not delete the recovery document.
      if (remembered && result.error.isEmpty()) {
        cleanWorkingDocument();
      } else if (!remembered && result.error.isEmpty() &&
                 !workingSource.isEmpty()) {
        pendingSnapshot.waitForFinished();
        QString recoveryError;
        if (!saveTemporarySnapshot(source, workingSource, recoveryError) ||
            !saveOperationLog(workingLog, log, recoveryError))
          qWarning().noquote() << recoveryError;
      }
    });
    const bool autosave = mode == OutputMode::CopyAndPreview &&
                          loadOutputConfig(defaultConfigPath()).autosave;
    if (mode == OutputMode::CopyAndPreview && !autosave) {
      pendingClipboardCopy.waitForFinished();
      static_cast<void>(launchPinnedCapture(
          image, renderedCaptureLogicalSize(captureCopy, image.size()),
          true, PinLifetime::Timed, result.error, launcher, log.recentId));
      return;
    }
    const QString exportPath = temporaryExportPath();
    QString error;
    if (image.isNull() || exportPath.isEmpty() ||
        !saveTemporarySnapshot(image, exportPath, error)) {
      result.error = error.isEmpty()
                         ? QStringLiteral("Could not prepare screenshot snapshot")
                         : error;
      return;
    }
    if (mode == OutputMode::Copy || mode == OutputMode::Both || autosave) {
      pendingClipboardCopy.waitForFinished();
      if (!copyPngFileToClipboard(exportPath, error)) {
        QFile::remove(exportPath);
        result.error = error;
        return;
      }
    }
    if (mode == OutputMode::Save || mode == OutputMode::Both || autosave) {
      result.saved = moveSnapshotToScreenshots(exportPath, error, appSlug);
      if (result.saved.isEmpty()) {
        QFile::remove(exportPath);
        result.error = error;
        return;
      }
      // Under --notify, the toast is the completion UI for every saved
      // capture; otherwise a fresh or edited capture keeps its timed preview.
      const bool preview = (savedPreview || autosave) && !notifySavedCaptures();
      if (preview) {
        const QString pin = launchPinnedCapture(
            image, renderedCaptureLogicalSize(captureCopy, image.size()), false,
            PinLifetime::Timed, result.error, launcher, log.recentId, result.saved);
        if (pin.isEmpty()) {
          result.error = QStringLiteral("Saved to %1, but could not show its preview: %2")
                             .arg(result.saved, result.error);
          return;
        }
      } else {
        sendCaptureNotification(mode == OutputMode::Save
                                    ? QStringLiteral("Screenshot saved")
                                    : QStringLiteral("Screenshot saved and copied"),
                                result.saved, log.recentId, launcher);
      }
      if (savedPreview || autosave) {
        result.savedPreview = true;
        if (document)
          document->finishSavedPreview(log, result.saved);
      }
    } else {
      QFile::remove(exportPath);
    }
  }));
}

void CaptureEditor::completeFinish(const FinishResult &result) {
  if (!result.error.isEmpty()) {
    busy_ = false;
    suppressSnapshots_ = result.snapshotsSuppressed;
    if (phase_ == Phase::Export) {
      quickOutputMode_ = QuickOutputMode::None;
      enterEdit(result.error);
    } else {
      scheduleSnapshot();
      setStatus(result.error);
    }
    return;
  }
  snapshotPath_.clear();
  if (result.savedPreview) {
    // The worker's toast or saved preview is the completion UI, and the
    // originating preview already records the saved path.
    close();
    return;
  }
  // A copy-only preview's pin, or a saved capture's toast from the worker,
  // is the completion UI; only a plain copy still needs telling.
  if (result.mode == OutputMode::Copy)
    sendCaptureNotification(QStringLiteral("Screenshot copied to clipboard"));
  dismissEditor(false);
}

void CaptureEditor::handleToolbar(const QString &action) {
  const Tool toolBefore = tool_;
  const QString statusBefore = status_;
  if (action == QStringLiteral("tool-select"))
    tool_ = Tool::Select;
  else if (action.startsWith(QStringLiteral("tool-arrow-"))) {
    if (tool_ == Tool::Arrow)
      cycleArrowStyle();
    else
      tool_ = Tool::Arrow;
  }
  else if (action == QStringLiteral("tool-line"))
    tool_ = Tool::Line;
  else if (action == QStringLiteral("tool-freehand"))
    tool_ = Tool::Freehand;
  else if (action == QStringLiteral("tool-highlighter"))
    activateHighlighter();
  else if (action == QStringLiteral("tool-marker"))
    tool_ = Tool::Marker;
  else if (action == QStringLiteral("tool-rectangle") ||
           action == QStringLiteral("tool-ellipse") ||
           action == QStringLiteral("shape-rectangle") ||
           action == QStringLiteral("shape-ellipse")) {
    const Tool shape = action.endsWith(QStringLiteral("rectangle"))
                           ? Tool::Rectangle
                           : Tool::Ellipse;
    if (tool_ == shape && action.startsWith(QStringLiteral("tool-")))
      toggleShapeFill();
    else
      tool_ = shape;
  } else if (action == QStringLiteral("shape-fill")) {
    if (tool_ != Tool::Rectangle && tool_ != Tool::Ellipse)
      tool_ = Tool::Rectangle;
    toggleShapeFill();
  } else if (action == QStringLiteral("tool-spotlight")) {
    if (tool_ == Tool::Spotlight) {
      spotlightShape_ = spotlightShape_ == SpotlightShape::Ellipse
                            ? SpotlightShape::Rectangle
                            : spotlightShape_ == SpotlightShape::Rectangle
                                  ? SpotlightShape::RoundedRectangle
                                  : SpotlightShape::Ellipse;
      setStatus(toolStatus());
    } else {
      tool_ = Tool::Spotlight;
    }
    selectedAnnotation_ = -1;
  }
  else if (action == QStringLiteral("tool-redact")) {
    if (tool_ == Tool::Redact) {
      redactionStyle_ = redactionStyle_ == RedactionStyle::Solid
                            ? RedactionStyle::Pixelate
                            : RedactionStyle::Solid;
    } else {
      tool_ = Tool::Redact;
    }
    selectedAnnotation_ = -1;
    setStatus(QStringLiteral("Redact: %1 · drag sensitive content · D toggles")
                  .arg(redactionStyleName(redactionStyle_)));
  } else if (action == QStringLiteral("tool-cut")) {
    tool_ = Tool::Cut;
    selectedAnnotation_ = -1;
    setStatus(cutInsertHint()
                  ? QStringLiteral("Insert a band · drag across")
                  : QStringLiteral("Cut: drag across a band to remove it"));
  } else if (action == QStringLiteral("tool-text")) {
    if (tool_ == Tool::Text)
      toggleTextBackground();
    else
      tool_ = Tool::Text;
  } else if (action == QStringLiteral("tool-eyedropper")) {
    if (tool_ != Tool::Eyedropper)
      toolBeforeEyedropper_ = tool_;
    tool_ = Tool::Eyedropper;
    customColorPickerOpen_ = false;
  }
  else if (action == QStringLiteral("tool-ocr")) {
    runOcr();
    return;
  }
  else if (action == QStringLiteral("palette"))
    colorPaletteOpen_ = true;
  else if (action.startsWith(QStringLiteral("color-"))) {
    colorIndex_ = std::clamp(action.sliced(6).toInt(), 0,
                             static_cast<int>(paletteConfig_.palette.size()) - 1);
    usingCustomColor_ = false;
    customColorPickerOpen_ = false;
    if (selectedAnnotation_ >= 0 && selectedAnnotation_ < annotations_.size() &&
        annotations_.at(selectedAnnotation_).kind !=
            Annotation::Kind::Redaction) {
      annotations_[selectedAnnotation_].color = annotationColor();
      commitPatch({selectedAnnotation_});
    }
  } else if (action == QStringLiteral("custom-color")) {
    usingCustomColor_ = true;
    customColorPickerOpen_ = !customColorPickerOpen_;
  } else if (action == QStringLiteral("background"))
    cycleBackground();
  else if (action == QStringLiteral("undo")) {
    undoEdit();
  } else if (action == QStringLiteral("redo")) {
    redoEdit();
  } else if (action == QStringLiteral("pin"))
    pinSnapshot();
  else if (action == QStringLiteral("copy"))
    finish(OutputMode::Copy);
  else if (action == QStringLiteral("both"))
    finish(OutputMode::Both);
  else if (action == QStringLiteral("save"))
    finish(OutputMode::Save);
  else if (action == QStringLiteral("close"))
    handleEscape();
  if (tool_ != toolBefore && status_ == statusBefore)
    setStatus(toolStatus());
  updatePointerCursor();
  update();
}

void CaptureEditor::closeEvent(QCloseEvent *event) {
  cancelSaveAs();
  if (!event->spontaneous()) {
    dropReadAhead();
    QWidget::closeEvent(event);
    return;
  }
  // A compositor close of the normal editor window must return its edits to
  // the pin too. Wait until Qt has left its close handler before Escape can
  // call close() again; programmatic completion and handoff still close normally.
  event->ignore();
  QTimer::singleShot(0, this, [this] {
    // A lift goes back first: Esc alone would only do that.
    if (liftState_ != LiftState::Idle)
      cancelLift();
    QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    keyPressEvent(&escape);
  });
}

void CaptureEditor::keyPressEvent(QKeyEvent *event) {
  modifiersSeen_ = true;
  if (!ocrResultText_.isEmpty()) {
    const int key = event->key();
    const bool modifierOnly = key == Qt::Key_Shift || key == Qt::Key_Control ||
                              key == Qt::Key_Alt || key == Qt::Key_Meta;
    if (!modifierOnly)
      dismissOcrOverlay();
  }
  if (phase_ == Phase::Export || busy_) {
    event->accept();
    return;
  }
  const Tool toolBefore = tool_;
  const QString statusBefore = status_;
  const bool dismiss = event->key() == Qt::Key_Escape ||
      (event->key() == Qt::Key_W && event->modifiers() == Qt::MetaModifier);
  if (editLiftUp()) {
    const int key = event->key();
    if (dismiss) {
      cancelLift();
      if (key != Qt::Key_Escape)
        handleEscape();
      event->accept();
      return;
    }
    if (key == Qt::Key_Shift || key == Qt::Key_Control || key == Qt::Key_Alt ||
        key == Qt::Key_Meta) {
      event->accept();
      return;
    }
    if (event->matches(QKeySequence::Copy)) {
      copyLift();
      event->accept();
      return;
    }
    // Any other key means the picture: the subject goes back, and it does
    // what it always does.
    cancelLift();
  }
  if (liftState_ == LiftState::Working) {
    // Esc stops omalift and leaves the editor up; Super+W closes it, as it
    // does while a capture is pending.
    if (dismiss) {
      cancelLift();
      if (event->key() != Qt::Key_Escape)
        handleEscape();
    }
    event->accept();
    return;
  }
  if (capturePending_) {
    if (dismiss)
      handleEscape();
    event->accept();
    return;
  }
  // Shift is normally part of typing '?'; modifier chords and text drafts
  // keep their normal meaning. Toggling help never changes the active tool.
  if (event->key() == Qt::Key_Question &&
      !(event->modifiers() & (Qt::ControlModifier | Qt::AltModifier |
                              Qt::MetaModifier)) &&
      !textEditing() && shortcutGuideAllowed()) {
    if (!event->isAutoRepeat() &&
        !(windowedPresentation_ && (dragging_ || panning_))) {
      shortcutGuide_->setExpanded(!shortcutGuide_->expanded());
      if (windowedPresentation_) {
        viewZoom_ = std::min(viewZoom_, maxViewZoom());
        clampViewOffset();
        updatePointerCursor();
      }
    }
    event->accept();
    return;
  }
  if (phase_ == Phase::Edit && event->key() == Qt::Key_P &&
      event->modifiers() == Qt::ControlModifier) {
    if (textEditing())
      acceptText();
    pinSnapshot();
    return;
  }
  if (event->key() == Qt::Key_Shift && phase_ == Phase::Edit && dragging_) {
    // Shift pressed mid-drag constrains the drag: creation for drawing
    // tools, or handle resizing whether Select or a drawing tool is armed.
    const bool resizing =
        isLayerResize(interaction_);
    if (resizing)
      resizeConstraintActive_ = true;
    else if (supportsCreationConstraint(tool_))
      creationConstraintActive_ = true;
    if (resizing || supportsCreationConstraint(tool_)) {
      event->accept();
      update();
      return;
    }
  }
  if (event->key() == Qt::Key_Alt && phase_ == Phase::Edit && dragging_ &&
      supportsCenteredCreation(tool_)) {
    creationCenteredActive_ = true;
    event->accept();
    update();
    return;
  }
  if (dismiss) {
    handleEscape();
    return;
  }
  if (phase_ == Phase::Select) {
    if (event->matches(QKeySequence::SelectAll)) {
      selectFullscreen();
      return;
    }
    if ((event->key() == Qt::Key_E || event->key() == Qt::Key_A) &&
        !event->modifiers()) {
      if (!event->isAutoRepeat()) {
        if (quickOutputMode_ == QuickOutputMode::None) {
          quickOutputMode_ = captureOutputBeforeEdit_;
        } else {
          captureOutputBeforeEdit_ = quickOutputMode_;
          quickOutputMode_ = QuickOutputMode::None;
        }
        setStatus(quickOutputMode_ == QuickOutputMode::None
                      ? QStringLiteral("Annotate after capture enabled")
                      : QStringLiteral("Annotate after capture disabled"));
        update();
      }
      event->accept();
      return;
    }
    const bool directionalKey =
        event->key() == Qt::Key_Left || event->key() == Qt::Key_Right ||
        event->key() == Qt::Key_Up || event->key() == Qt::Key_Down;
    if ((windowMode_ || smartMode_) && directionalKey &&
        event->modifiers().testFlag(Qt::MetaModifier)) {
      selectWindowInDirection(event->key());
      event->accept();
      update();
      return;
    }
    if ((windowMode_ || smartMode_) &&
        (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter)) {
      if (smartMode_ && (hoveredWindow_ < 0 ||
                         event->modifiers().testFlag(Qt::ControlModifier)))
        selectFullscreen();
      else
        chooseWindow(hoveredWindow_);
      return;
    }
    if (!windowMode_ && !dragging_ && event->key() == Qt::Key_R &&
        !event->modifiers()) {
      // R brings back the last region drawn this session, written for this
      // monitor at this size; anything else in the file is simply ignored.
      const QString path = storedCaptureRegionPath();
      if (!path.isEmpty()) {
        QFile file(path);
        if (file.open(QIODevice::ReadOnly)) {
          const QRect region =
              parseStoredRegion(QString::fromUtf8(file.readLine(256)),
                                capture_.monitor.name, size());
          if (!region.isEmpty()) {
            commitRegion(QRectF(region),
                         QStringLiteral("Last area restored · Select moves "
                                        "layers · Ctrl+wheel zooms · outer handles "
                                        "crop"));
            update();
          }
        }
      }
      return;
    }
    if (event->key() == Qt::Key_S && !event->modifiers()) {
      setScrollMode(!scrollMode_);
      return;
    }
    if (event->key() == Qt::Key_Space && !event->modifiers()) {
      if (!event->isAutoRepeat() && !recents_.isEmpty()) {
        recentsHidden_ = !recentsHidden_;
        setStateMarker(QStringLiteral("recents-shown"), !recentsHidden_);
        if (recentsHidden_)
          setRecentsOpen(false);
        else
          trackRecentsHover();
        setStatus(recentsHidden_ ? QStringLiteral("Recent captures hidden")
                                 : QStringLiteral("Recent captures shown"));
        updatePointerCursor();
        update();
      }
      event->accept();
      return;
    }
    if ((event->key() == Qt::Key_Tab || event->key() == Qt::Key_Backtab) &&
        !windowMode_ && !scrollMode_) {
      cycleRegionAspect(event->key() == Qt::Key_Tab &&
                        !event->modifiers().testFlag(Qt::ShiftModifier));
      event->accept();
      return;
    }
    QWidget::keyPressEvent(event);
    return;
  }

  disarmLift();
  if (cutDragActive_) {
    // Any key here (Esc's own cancel already returned above) leaves the
    // A tool-switch key would otherwise leave the preview active because the
    // release no longer reaches the Cut branch. Cancel first, then handle
    // the key against the unchanged committed capture.
    cutDragActive_ = false;
    dragging_ = false;
    refreshComposedCapture();
    setStatus(QStringLiteral("Cut cancelled"));
  }

  const bool redoShortcut = event->matches(QKeySequence::Redo) ||
                            (event->key() == Qt::Key_Y &&
                             event->modifiers().testFlag(Qt::ControlModifier));
  // Zoom keys. The bare keys work in the edit phase too, so zoom never
  // depends on a modifier reaching us: a remote keyboard bridge may inject
  // the modifier in a way the compositor never publishes as xkb state.
  const bool zoomModifier =
      event->modifiers().testFlag(Qt::ControlModifier) || phase_ == Phase::Edit;
  if (event->matches(QKeySequence::ZoomIn) ||
      (zoomModifier &&
       (event->key() == Qt::Key_Plus || event->key() == Qt::Key_Equal))) {
    setViewZoom(viewZoom_ * 1.25, editImageRect().center());
    setStatus(QStringLiteral("Zoom %1% · + / - zoom · 0 fits · wheel scrolls")
                  .arg(qRound(viewZoom_ *
                              (baseImageRect().width() /
                               std::max<qreal>(canvasRect_.width(), 1)) *
                              100)));
    return;
  } else if (event->matches(QKeySequence::ZoomOut) ||
             (zoomModifier && (event->key() == Qt::Key_Minus ||
                               event->key() == Qt::Key_Underscore))) {
    setViewZoom(viewZoom_ / 1.25, editImageRect().center());
    setStatus(QStringLiteral("Zoom %1% · + / - zoom · 0 fits · wheel scrolls")
                  .arg(qRound(viewZoom_ *
                              (baseImageRect().width() /
                               std::max<qreal>(canvasRect_.width(), 1)) *
                              100)));
    return;
  } else if (zoomModifier && event->key() == Qt::Key_0) {
    resetView();
    return;
  }
  if (redoShortcut) {
    redoEdit();
  } else if (event->matches(QKeySequence::Undo)) {
    undoEdit();
  } else if (event->matches(QKeySequence::Copy)) {
    finish(OutputMode::Copy);
    return;
  } else if (event->matches(QKeySequence::SaveAs)) {
    saveAs();
    return;
  } else if (event->matches(QKeySequence::Save)) {
    finish(OutputMode::Save);
    return;
  } else if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
    // Enter on a selected label reopens it for editing; anywhere else it
    // finishes the capture.
    if (selectedAnnotation_ >= 0 && selectedAnnotation_ < annotations_.size() &&
        selectedAnnotations_.size() <= 1 &&
        annotations_.at(selectedAnnotation_).kind == Annotation::Kind::Text &&
        !dragging_ && !textEditing()) {
      tool_ = Tool::Select;
      beginText({}, selectedAnnotation_);
      update();
      return;
    }
    finish(OutputMode::Both);
    return;
  } else if (event->key() == Qt::Key_D &&
             event->modifiers() == Qt::AltModifier) {
    duplicateSelectedAnnotation();
  } else if (const QPointF nudge = arrowKeyDelta(
                 event->key(), heldModifiers(event->modifiers())
                                       .testFlag(Qt::ShiftModifier)
                                   ? kNudgeStepShift
                                   : kNudgeStep);
             !nudge.isNull() &&
             !heldModifiers(event->modifiers())
                  .testAnyFlags(Qt::ControlModifier | Qt::AltModifier |
                                Qt::MetaModifier) &&
             selectedAnnotation_ >= 0 &&
             selectedAnnotation_ < annotations_.size() && !dragging_ &&
             !textEditing()) {
    nudgeSelectedAnnotation(nudge);
  } else if (viewZoom_ > 1.0 && selectedAnnotation_ < 0 && !dragging_ &&
             !textEditing() &&
             !event->modifiers().testAnyFlags(Qt::ControlModifier |
                                              Qt::AltModifier |
                                              Qt::MetaModifier) &&
             (event->key() == Qt::Key_Left || event->key() == Qt::Key_Right ||
              event->key() == Qt::Key_Up || event->key() == Qt::Key_Down)) {
    // With nothing selected the arrows have nothing else to do, so they walk
    // the zoomed capture. It is the one way to reach the middle of a long
    // capture without a middle mouse button. Shift takes a page at a time.
    const qreal step =
        event->modifiers().testFlag(Qt::ShiftModifier) ? 240.0 : 60.0;
    const QPointF delta =
        event->key() == Qt::Key_Left    ? QPointF(step, 0)
        : event->key() == Qt::Key_Right ? QPointF(-step, 0)
        : event->key() == Qt::Key_Up    ? QPointF(0, step)
                                        : QPointF(0, -step);
    panView(delta);
    setStatus(QStringLiteral("Panning · arrows move, Shift jumps · middle-drag "
                             "pans · Ctrl+0 fits"));
  } else if ((event->key() == Qt::Key_Delete ||
              event->key() == Qt::Key_Backspace) &&
             !selectedAnnotations_.isEmpty()) {
    commitDelete(selectedAnnotations_);
    selectedAnnotations_.clear();
    selectedAnnotation_ = -1;
  } else if (event->key() == Qt::Key_V) {
    tool_ = Tool::Select;
  } else if (event->matches(QKeySequence::SelectAll)) {
    selectAllAnnotations();
  } else if (event->key() == Qt::Key_A) {
    if (tool_ == Tool::Arrow)
      cycleArrowStyle();
    else
      tool_ = Tool::Arrow;
  } else if (event->key() == Qt::Key_L) {
    tool_ = Tool::Line;
  } else if (event->key() == Qt::Key_F) {
    tool_ = Tool::Freehand;
  } else if (event->key() == Qt::Key_H) {
    activateHighlighter();
  } else if (event->key() == Qt::Key_C || event->key() == Qt::Key_M) {
    tool_ = Tool::Marker;
  } else if (event->key() == Qt::Key_R || event->key() == Qt::Key_E) {
    const bool rectangle = event->key() == Qt::Key_R;
    const Tool shape = rectangle ? Tool::Rectangle : Tool::Ellipse;
    if (!dragging_ && selectedAnnotation_ >= 0 &&
        selectedAnnotation_ < annotations_.size() &&
        annotations_.at(selectedAnnotation_).kind == dragShapeKind(shape)) {
      Annotation &selected = annotations_[selectedAnnotation_];
      selected.filled = !selected.filled;
      setStatus(
          QStringLiteral("Selected %1: %2 · %3 again toggles fill")
              .arg(rectangle ? QStringLiteral("rectangle")
                             : QStringLiteral("ellipse"))
              .arg(fillName(selected.filled).toLower())
              .arg(rectangle ? QStringLiteral("R") : QStringLiteral("E")));
      commitPatch({selectedAnnotation_});
    } else if (tool_ == shape) {
      toggleShapeFill();
    } else {
      tool_ = shape;
    }
  } else if (event->key() == Qt::Key_S) {
    if (tool_ == Tool::Spotlight) {
      spotlightShape_ = spotlightShape_ == SpotlightShape::Ellipse
                            ? SpotlightShape::Rectangle
                            : spotlightShape_ == SpotlightShape::Rectangle
                                  ? SpotlightShape::RoundedRectangle
                                  : SpotlightShape::Ellipse;
      setStatus(toolStatus());
    } else {
      tool_ = Tool::Spotlight;
    }
    selectedAnnotation_ = -1;
  } else if (event->key() == Qt::Key_D) {
    if (selectedAnnotation_ >= 0 && selectedAnnotation_ < annotations_.size() &&
        annotations_.at(selectedAnnotation_).kind ==
            Annotation::Kind::Redaction) {
      Annotation &redaction = annotations_[selectedAnnotation_];
      redaction.redactionStyle =
          redaction.redactionStyle == RedactionStyle::Solid
              ? RedactionStyle::Pixelate
              : RedactionStyle::Solid;
      setStatus(QStringLiteral("Selected redaction: %1 · D toggles")
                    .arg(redactionStyleName(redaction.redactionStyle)));
      commitPatch({selectedAnnotation_});
    } else {
      if (tool_ == Tool::Redact) {
        redactionStyle_ = redactionStyle_ == RedactionStyle::Solid
                              ? RedactionStyle::Pixelate
                              : RedactionStyle::Solid;
      } else {
        tool_ = Tool::Redact;
      }
      selectedAnnotation_ = -1;
      setStatus(
          QStringLiteral("Redact: %1 · drag sensitive content · D toggles")
              .arg(redactionStyleName(redactionStyle_)));
    }
  } else if (event->key() == Qt::Key_X) {
    tool_ = Tool::Cut;
    setStatus(heldModifiers(event->modifiers()).testFlag(Qt::ControlModifier)
                  ? QStringLiteral("Insert a band · drag across")
                  : QStringLiteral("Cut: drag across a band to remove it"));
  } else if (event->key() == Qt::Key_T &&
             event->modifiers() == Qt::ShiftModifier) {
    cycleTextFont();
  } else if (event->key() == Qt::Key_T) {
    const bool textSelected =
        selectedAnnotation_ >= 0 && selectedAnnotation_ < annotations_.size() &&
        annotations_.at(selectedAnnotation_).kind == Annotation::Kind::Text;
    if (tool_ == Tool::Text || textSelected)
      toggleTextBackground();
    else
      tool_ = Tool::Text;
  } else if (event->key() == Qt::Key_I) {
    if (tool_ != Tool::Eyedropper)
      toolBeforeEyedropper_ = tool_;
    tool_ = Tool::Eyedropper;
  } else if (event->key() == Qt::Key_O) {
    runOcr();
    return;
  } else if (event->key() == Qt::Key_P) {
    pinSnapshot();
    return;
  } else if (event->key() == Qt::Key_G) {
    cycleCanvasBoundary(
        event->modifiers().testFlag(Qt::ShiftModifier));
  } else if (event->key() == Qt::Key_W) {
    handOffEditor(!windowedPresentation_);
    return;
  } else if (event->key() == Qt::Key_B) {
    if (event->modifiers().testFlag(Qt::ShiftModifier)) {
      const bool next = !imageShadow_;
      setStatus(QStringLiteral("Drop shadow: %1 · Shift+B toggles")
                    .arg(next ? QStringLiteral("on") : QStringLiteral("off")));
      commitBackground(backgroundStyle_, next);
    } else
      cycleBackground();
  } else if (tool_ == Tool::Cut && event->key() == Qt::Key_Control) {
    setStatus(QStringLiteral("Insert a band · drag across"));
  } else if (event->key() >= Qt::Key_1 && event->key() <= Qt::Key_8) {
    colorIndex_ = event->key() - Qt::Key_1;
    usingCustomColor_ = false;
    if (selectedAnnotation_ >= 0 && selectedAnnotation_ < annotations_.size() &&
        annotations_.at(selectedAnnotation_).kind !=
            Annotation::Kind::Redaction) {
      annotations_[selectedAnnotation_].color = annotationColor();
      commitPatch({selectedAnnotation_});
    }
  } else {
    QWidget::keyPressEvent(event);
    return;
  }
  // Arming a tool says what it is set to, so its options are discoverable
  // without pressing keys to find out. Handlers that report something more
  // specific (a restyled layer, a toggled fill) have already set it.
  if (tool_ != toolBefore && status_ == statusBefore)
    setStatus(toolStatus());
  updatePointerCursor();
  update();
}

void CaptureEditor::keyReleaseEvent(QKeyEvent *event) {
  modifiersSeen_ = true;
  if (tool_ == Tool::Cut && event->key() == Qt::Key_Control &&
      !cutDragActive_) {
    setStatus(QStringLiteral("Cut: drag across a band to remove it"));
    QWidget::keyReleaseEvent(event);
    update();
    return;
  }
  if (event->key() == Qt::Key_Shift &&
      (creationConstraintActive_ || resizeConstraintActive_)) {
    creationConstraintActive_ = false;
    resizeConstraintActive_ = false;
    event->accept();
    update();
    return;
  }
  if (event->key() == Qt::Key_Alt && creationCenteredActive_) {
    creationCenteredActive_ = false;
    event->accept();
    update();
    return;
  }
  QWidget::keyReleaseEvent(event);
}

void CaptureEditor::enterEvent(QEnterEvent *event) {
  QWidget::enterEvent(event);
  if (phase_ != Phase::Select || dragging_)
    return;
  const QRegion oldVisual = pointerMotionRegion(cursor_);
  const int oldHoveredWindow = hoveredWindow_;
  // The constructor runs before Wayland gives the overlay pointer focus.
  // Entry carries the current local position, without needing a mouse move.
  cursor_ = event->position();
  if (capturePending_)
    return;
  trackRecentsHover();
  if (smartMode_ || windowMode_)
    hoveredWindow_ = recentsOpen_ ? -1 : windowAt(cursor_);
  updatePointerCursor();
  QRegion damage = oldVisual | pointerMotionRegion(cursor_);
  if ((smartMode_ || windowMode_) && oldHoveredWindow != hoveredWindow_)
    damage |= windowHoverDamage(oldHoveredWindow, hoveredWindow_);
  update(damage);
}

void CaptureEditor::leaveEvent(QEvent *event) {
  highlighterPreview_.reset();
  QWidget::leaveEvent(event);
  update();
}

CaptureEditor::LiveLayers
CaptureEditor::liveLayers(const QPointF &pointer) const {
  const bool markerPreview = tool_ == Tool::Marker && !dragging_ &&
                             canStartAnnotationAt(pointer) &&
                             !pointerGrabsLayer();
  LiveLayers live;
  live.annotations.reserve(annotations_.size() + 1);
  for (int index = 0; index < annotations_.size(); ++index) {
    if (index == editingAnnotation_)
      continue;
    if (annotationLayer(annotations_.at(index).kind) ==
        AnnotationLayer::Default)
      live.annotations.push_back(annotations_.at(index));
  }
  if (dragging_ && interaction_ == Interaction::None &&
      tool_ != Tool::Select && tool_ != Tool::Redact &&
      tool_ != Tool::Cut) {
    Annotation preview;
    if (tool_ == Tool::Freehand || tool_ == Tool::Highlighter) {
      preview.kind = tool_ == Tool::Highlighter ? Annotation::Kind::Highlighter
                                                : Annotation::Kind::Freehand;
      preview.points = freehandPoints_;
    } else {
      if (tool_ == Tool::Spotlight) {
        preview.kind = Annotation::Kind::Spotlight;
        preview.magnification = spotlightMagnification_;
        preview.spotlightShape = spotlightShape_;
      } else if (tool_ == Tool::Text) {
        // The box being dragged: its height is how many lines it will hold.
        preview.kind = Annotation::Kind::Rectangle;
        preview.cornerRadius = 2.0;
      } else {
        preview.kind = dragShapeKind(tool_);
        if (tool_ == Tool::Arrow)
          preview.arrowStyle = arrowStyle_;
        if (tool_ == Tool::Rectangle || tool_ == Tool::Ellipse)
          preview.filled = fillShapes_;
        if (tool_ == Tool::Rectangle)
          preview.cornerRadius = cornerRadius_;
      }
      const QLineF span =
          creationSpan(toUnclampedAnnotationPoint(pointer));
      preview.start = span.p1();
      preview.end = span.p2();
    }
    preview.color = tool_ == Tool::Ocr ? chromeTheme().accent : annotationColor();
    if (tool_ == Tool::Text)
      preview.color.setAlpha(150);
    preview.size = tool_ == Tool::Ocr         ? 2.0
                   : tool_ == Tool::Text      ? 1.0
                   : tool_ == Tool::Spotlight ? spotlightBorder_
                   : tool_ == Tool::Highlighter && highlighterLock_
                       ? highlighterLock_->annotationSize
                       : annotationSize_;
    live.preview = static_cast<int>(live.annotations.size());
    live.annotations.push_back(std::move(preview));
  } else if (markerPreview) {
    // The ghost counter shows where the next one would land, so it belongs
    // only where the press would actually place one: over another counter the
    // press moves that counter instead.
    Annotation preview;
    preview.kind = Annotation::Kind::Marker;
    preview.start = markerPlacementPoint(pointer);
    preview.number = nextMarker_;
    preview.color = annotationColor();
    preview.color.setAlpha(185);
    preview.size = annotationSize_;
    live.preview = static_cast<int>(live.annotations.size());
    live.annotations.push_back(std::move(preview));
  }
  live.carried =
      dragging_ || (markerPreview && !editImageRect().contains(pointer));
  return live;
}

CaptureEditor::LiveCanvas
CaptureEditor::liveCanvas(const LiveLayers &live) const {
  // A carried layer previews the canvas it would settle to, and a spotlight
  // dims and samples that canvas whether or not anything is carried.
  // Everything else paints against the settled canvas. Framed previews only
  // a layer being drawn or carried: its frame surrounds the whole image, and
  // a hovering counter ghost must not pop that in and out at the image edge.
  const bool layerDrag = dragging_ && interaction_ < Interaction::CropTopLeft &&
                         !marqueeSelecting_;
  // A label being typed is a layer in all but the log: the canvas makes room
  // the moment its caret lands outside and keeps pace with every keystroke,
  // rather than flashing away when the drag that placed it ends.
  const bool typing = textEditing();
  LiveCanvas canvas;
  canvas.previews = typing ||
                    (canvasBoundaryMode_ == CanvasBoundaryMode::Framed
                         ? layerDrag
                         : live.carried);
  if (canvas.previews || showsSpotlight(live.annotations)) {
    QVector<Annotation> layers = live.annotations;
    if (typing)
      layers.push_back(draftTextAnnotation());
    canvas.rect =
        captureCanvasRect(selection_.size(), layers, canvasBoundaryMode_);
  } else {
    canvas.rect = canvasRect_;
  }
  // Framed growth with no backdrop chosen gets the window-gray mat, as
  // effectiveBackgroundStyle() gives the canvas once it has settled. That
  // asks about the settled canvas, though, and this one may already be back
  // inside the image while the settled one is still grown: then the mat, and
  // the backing and card shadow that come with one, are gone here too.
  const bool automaticMat =
      canvasBoundaryMode_ == CanvasBoundaryMode::Framed &&
      backgroundStyle_ == BackgroundStyle::None &&
      exceedsSourceFrame(canvas.rect);
  canvas.backdrop = automaticMat ? BackgroundStyle::Slate : backgroundStyle_;
  canvas.dimmed = std::any_of(live.annotations.cbegin(),
                              live.annotations.cend(),
                              [&canvas](const Annotation &annotation) {
                                return spotlightOpens(annotation, canvas.rect);
                              });
  return canvas;
}

QRegion CaptureEditor::liveCanvasDamage(const LiveCanvas &before,
                                        const LiveCanvas &after) const {
  if (before == after)
    return {};
  // The mat is laid out against the live canvas, so a canvas that grows or
  // shrinks repaints all of it, not only the strip a carried layer happens to
  // cover. A spotlight's dimming spans the whole live canvas too: it arrives
  // with the first pixel of a lens being dragged out. Only the image itself
  // is sure to look the same under either canvas.
  const QRectF sourceFrame = sourceFrameWidgetRect();
  const qreal scale = std::max<qreal>(editScale(), 0.001);
  const auto widgetRect = [&](const QRectF &canvas) {
    return QRectF(sourceFrame.topLeft() + canvas.topLeft() * scale,
                  canvas.size() * scale);
  };
  QRegion damage(widgetRect(before.rect.united(after.rect))
                     .adjusted(-2, -2, 2, 2)
                     .toAlignedRect());
  // The image hides the mat except through the rounded corners it has while
  // framed at rest, so that much of its edge is never sure to be unchanged.
  const qreal corner = kCaptureImageRadius * scale + 2.0;
  const auto flat = [](BackgroundStyle style) {
    return style == BackgroundStyle::None || style == BackgroundStyle::Off ||
           style == BackgroundStyle::Slate;
  };
  const bool sameFlatFill =
      before.backdrop == after.backdrop && flat(after.backdrop);
  if (sameFlatFill && before.dimmed == after.dimmed) {
    // A flat mat, dimmed or not, looks the same wherever both canvases have
    // it, so only the strips between them repaint. Lenses are the exception:
    // what one magnifies is placed against the canvas it sits in.
    damage -= QRegion(widgetRect(before.rect.intersected(after.rect))
                          .adjusted(2, 2, -2, -2)
                          .toAlignedRect());
    if (after.dimmed) {
      for (const Annotation &annotation : annotations_) {
        if (annotation.kind == Annotation::Kind::Spotlight)
          damage |= QRegion(widgetRect(annotationPaintedBounds(annotation))
                                .adjusted(-2, -2, 2, 2)
                                .toAlignedRect());
      }
    }
  } else if (!before.dimmed && !after.dimmed) {
    // A gradient or picture is laid out afresh against the new canvas; only
    // what lies inside the image's corners is sure to be unchanged.
    damage -= QRegion(
        sourceFrame.adjusted(corner, corner, -corner, -corner).toAlignedRect());
  }
  // The dashed boundary runs right round the canvas, and its dashes fall
  // differently all the way round as soon as one side moves. It is drawn
  // around what the viewport shows of the canvas, so that is what repaints.
  for (const QRectF &outlined : {before.rect, after.rect}) {
    const QRectF outline = widgetRect(outlined)
                               .intersected(editViewportRect())
                               .adjusted(-1, -1, 1, 1);
    damage |= QRegion(outline.adjusted(-3, -3, 3, 3).toAlignedRect()) -
              QRegion(outline.adjusted(3, 3, -3, -3).toAlignedRect());
  }
  // Gaining or losing the mat also swaps what the image card sits on: its
  // frame and rounded corners at rest, its shadow, a windowed editor's halo.
  // None of them reaches further than the export frame around the source.
  if (exceedsSourceFrame(before.rect) != exceedsSourceFrame(after.rect)) {
    const qreal frame = kBackdropMargin * std::max<qreal>(scale, 1.0) + 2.0;
    damage |=
        QRegion(sourceFrame.adjusted(-frame, -frame, frame, frame + 20.0)
                    .toAlignedRect()) -
        QRegion(sourceFrame.adjusted(corner, corner, -corner, -corner)
                    .toAlignedRect());
  }
  return damage & QRegion(rect());
}

QRegion CaptureEditor::pointerMotionRegion(const QPointF &point,
                                           LiveCanvas *canvas) const {
  QRegion damage;
  const QRect widgetBounds = rect();
  const auto add = [&](const QRectF &area) {
    if (!area.isEmpty())
      damage |= QRegion(area.adjusted(-2, -2, 2, 2).toAlignedRect()) &
                QRegion(widgetBounds);
  };
  const auto addFrame = [&](const QRectF &frame, qreal width = 5.0) {
    if (frame.isEmpty())
      return;
    const QRegion outer(frame.adjusted(-width, -width, width, width)
                            .toAlignedRect());
    const QRegion inner(frame.adjusted(width, width, -width, -width)
                            .toAlignedRect());
    damage |= (outer.subtracted(inner) & QRegion(widgetBounds));
  };

  // The native-pixel badge flips around the pointer near screen edges. A
  // generous local box is cheaper than measuring fonts in an input handler
  // and still tiny beside a 6K surface.
  add(QRectF(point.x() - 230, point.y() - 70, 460, 140));

  if (phase_ == Phase::Select) {
    if (!windowMode_ && !dragging_ && !recentsOpen_) {
      add(QRectF(point.x() - 3, 0, 7, height()));
      add(QRectF(0, point.y() - 3, width(), 7));
    }
    if (!selection_.isEmpty())
      addFrame(selection_);
    if (recentsHotZone().contains(point))
      add(recentsHotZone());
    return damage;
  }
  if (phase_ != Phase::Edit)
    return damage;

  for (const ToolbarButton &button : toolbarButtons()) {
    if (button.rect.contains(point)) {
      // Includes the hover button and its longest tooltip above/below it.
      add(button.rect.adjusted(-260, -45, 260, 75));
      break;
    }
  }
  if (const QRectF pill = scrollPillRect(); pill.contains(point))
    add(pill.adjusted(-3, -3, 3, 3));

  const QRectF sourceFrame = sourceFrameWidgetRect();
  const qreal scale = std::max<qreal>(editScale(), 0.001);
  const auto widgetPoint = [&](const QPointF &annotationPoint) {
    return sourceFrame.topLeft() + annotationPoint * scale;
  };
  const auto widgetRect = [&](const QRectF &annotationRect) {
    return QRectF(widgetPoint(annotationRect.topLeft()),
                  annotationRect.size() * scale);
  };
  // Boxes short runs of an outline, each with its neighbours: a smoothed
  // stroke stays inside the hull of three consecutive points, and a long
  // diagonal no longer damages its whole bounding rectangle. Boxes cannot
  // leave the holes a filled polygon does where a stroke crosses itself.
  const auto addOutline = [&](const QVector<QPointF> &points, qreal pad) {
    constexpr qreal kRunLength = 64.0;
    qreal left = 0.0, top = 0.0, right = 0.0, bottom = 0.0, travelled = 0.0;
    bool open = false;
    const auto include = [&](qsizetype index) {
      const QPointF at = widgetPoint(points.at(index));
      if (!open) {
        left = right = at.x();
        top = bottom = at.y();
        open = true;
        return;
      }
      left = std::min(left, at.x());
      right = std::max(right, at.x());
      top = std::min(top, at.y());
      bottom = std::max(bottom, at.y());
    };
    for (qsizetype index = 0; index < points.size(); ++index) {
      if (!open && index > 0)
        include(index - 1);
      include(index);
      if (index + 1 < points.size()) {
        include(index + 1);
        travelled +=
            QLineF(points.at(index), points.at(index + 1)).length() * scale;
      }
      if (travelled >= kRunLength || index + 1 == points.size()) {
        add(QRectF(QPointF(left, top), QPointF(right, bottom))
                .adjusted(-pad, -pad, pad, pad));
        open = false;
        travelled = 0.0;
      }
    }
  };
  // Everything a layer repaints: its ink and, while it is selected, the dashed
  // bounds and handles around it. Ink extents are the ones that grow the
  // canvas, so a new pen cannot paint outside what gets damaged.
  const auto addLayer = [&](const Annotation &annotation, bool selected) {
    const qreal pen = annotationPenWidth(annotation) / 2.0 * scale + 1.0;
    const QRectF body = QRectF(annotation.start, annotation.end).normalized();
    const bool hollow = (annotation.kind == Annotation::Kind::Rectangle ||
                         annotation.kind == Annotation::Kind::Ellipse) &&
                        !annotation.filled;
    if (annotation.kind == Annotation::Kind::Arrow) {
      // The head is sized for the display, so ask for it at this scale.
      add(widgetRect(arrowVisualBounds(annotation, scale)));
    } else if (annotation.kind == Annotation::Kind::Line) {
      const int pieces = std::max(
          1, qCeil(QLineF(annotation.start, annotation.end).length() * scale /
                   48.0));
      QVector<QPointF> points;
      points.reserve(pieces + 1);
      for (int piece = 0; piece <= pieces; ++piece)
        points.push_back(annotation.start +
                         (annotation.end - annotation.start) *
                             (static_cast<qreal>(piece) / pieces));
      addOutline(points, pen);
    } else if (isStrokeKind(annotation.kind)) {
      addOutline(annotation.points, pen);
    } else if (hollow && annotation.kind == Annotation::Kind::Ellipse) {
      // An ellipse leaves its bounding rectangle everywhere but four points,
      // so follow the curve itself rather than the rectangle's edges. A
      // multiple of four samples lands one on each of those extremes.
      const int pieces =
          4 * std::clamp(qCeil((body.width() + body.height()) * scale / 96.0),
                         4, 64);
      QVector<QPointF> points;
      points.reserve(pieces + 1);
      for (int piece = 0; piece <= pieces; ++piece) {
        const qreal angle = 2.0 * std::numbers::pi_v<qreal> * piece / pieces;
        points.push_back(body.center() +
                         QPointF(std::cos(angle) * body.width() / 2.0,
                                 std::sin(angle) * body.height() / 2.0));
      }
      addOutline(points, pen + 1.0);
    } else if (hollow) {
      // Rounded corners cut inside the rectangle by up to 0.3 radii. The
      // half pixel keeps a box dragged flat from reading as no frame at all.
      addFrame(widgetRect(body).adjusted(-0.5, -0.5, 0.5, 0.5),
               pen + 0.3 * annotation.cornerRadius * scale + 2.5);
    } else if (annotation.kind == Annotation::Kind::Redaction) {
      add(widgetRect(body.adjusted(-1, -1, 1, 1)));
    } else {
      // Glyphs overhang their metrics box, and an outline halo adds to that.
      const qreal overhang =
          annotation.kind == Annotation::Kind::Text
              ? annotationTextFont(annotation.size, annotation.textFont)
                        .pixelSize() *
                    0.2 * scale
              : 0.0;
      add(widgetRect(annotationPaintedBounds(annotation))
              .adjusted(-overhang, -overhang, overhang, overhang));
    }
    if (!selected)
      return;
    const qreal reach = 4.0 * scale; // how far out the dashed bounds sit
    addFrame(widgetRect(annotationBounds(annotation))
                 .adjusted(-reach, -reach, reach, reach),
             8.0 + 0.3 * selectionBoundsRadius(annotation, 4.0) * scale);
    for (const auto &[position, handle] : annotationHandles(annotation))
      add(QRectF(widgetPoint(position) - QPointF(7, 7), QSizeF(14, 14)));
  };

  const LiveLayers live = liveLayers(point);
  if (canvas)
    *canvas = liveCanvas(live);
  if (live.preview >= 0)
    addLayer(live.annotations.at(live.preview), false);
  if (tool_ == Tool::Highlighter && highlighterPreview_) {
    const qreal height =
        highlighterPreviewHeight(highlighterPreview_->annotationSize);
    const QPointF annotationPoint = toAnnotationPoint(point);
    const QPointF center(annotationPoint.x(), dragging_ && highlighterLock_
                                                  ? highlighterPreview_->centerY
                                                  : annotationPoint.y());
    const QRectF beam = highlighterIBeamBounds(center, height, scale);
    add(QRectF(widgetPoint(beam.topLeft()), beam.size() * scale));
  }

  if (!dragging_)
    return damage;
  if (interaction_ >= Interaction::CropTopLeft) {
    damage |= QRegion(widgetBounds);
    return damage;
  }
  if (marqueeSelecting_) {
    add(QRectF(widgetPoint(marqueeRect_.topLeft()),
               marqueeRect_.size() * scale));
    return damage;
  }
  if ((interaction_ == Interaction::Move || isLayerResize(interaction_)) &&
      !selectedAnnotations_.isEmpty()) {
    for (const int index : selectedAnnotations_) {
      if (index >= 0 && index < annotations_.size())
        addLayer(annotations_.at(index), true);
    }
    return damage;
  }
  if (tool_ == Tool::Cut && cutDragActive_) {
    const QRectF band = liveCut_.orientation == Qt::Horizontal
                            ? QRectF(0, cutBandLo_, selection_.width(),
                                     cutBandHi_ - cutBandLo_)
                            : QRectF(cutBandLo_, 0, cutBandHi_ - cutBandLo_,
                                     selection_.height());
    add(QRectF(widgetPoint(band.topLeft()), band.size() * scale));
    return damage;
  }
  // A redaction in progress rewrites source pixels rather than adding a
  // layer, so it never appears among the live layers above.
  if (interaction_ == Interaction::None && tool_ == Tool::Redact)
    add(widgetRect(
        QRectF(dragStart_, toUnclampedAnnotationPoint(point)).normalized()));
  return damage;
}

QRegion CaptureEditor::windowHoverDamage(int oldIndex, int newIndex) const {
  const auto isWindow = [this](int index) {
    return index >= 0 && index < capture_.windows.size();
  };
  const bool oldIsWindow = isWindow(oldIndex);
  const bool newIsWindow = isWindow(newIndex);

  // Smart mode changes the meaning of every backdrop pixel when it crosses
  // between a window and fullscreen, so that transition needs one full paint.
  if (smartMode_ && oldIsWindow != newIsWindow)
    return QRegion(rect());

  QRegion damage;
  const auto addWindow = [this, &damage](int index) {
    if (index < 0 || index >= capture_.windows.size())
      return;
    // The antialiased 2 px outline straddles the target rectangle. Include
    // its outer pixels so the backing store cannot leave stale dark segments.
    damage |= QRegion(
        mapPreviewToWidget(QRectF(capture_.windows.at(index).rect))
            .adjusted(-3, -3, 3, 3)
            .toAlignedRect());
  };
  addWindow(oldIndex);
  addWindow(newIndex);
  return damage & QRegion(rect());
}

void CaptureEditor::queuePointerRepaint(const QRegion &damage) {
  pendingPointerDamage_ |= damage & QRegion(rect());
  if (!pendingPointerDamage_.isEmpty() && !pointerRepaintTimer_.isActive())
    pointerRepaintTimer_.start();
}

void CaptureEditor::mouseMoveEvent(QMouseEvent *event) {
  if (panning_) {
    panView(event->position() - panAnchor_);
    panAnchor_ = event->position();
    return;
  }
  LiveCanvas oldCanvas;
  const QRegion oldPointerVisual = pointerMotionRegion(cursor_, &oldCanvas);
  const QRectF oldSelection = selection_;
  const int oldHoveredWindow = hoveredWindow_;
  cursor_ = event->position();
  if (phase_ == Phase::Export)
    return;
  if (capturePending_)
    return;
  if (phase_ == Phase::Select) {
    if (!dragging_)
      trackRecentsHover();
    if (smartMode_) {
      if (dragging_)
        selection_ = normalizedSelection(dragStart_, cursor_);
      else
        hoveredWindow_ = recentsOpen_ ? -1 : windowAt(cursor_);
    } else if (windowMode_)
      hoveredWindow_ = recentsOpen_ ? -1 : windowAt(cursor_);
    else if (dragging_)
      selection_ = normalizedSelection(dragStart_, cursor_);
    if (!dragging_)
      updatePointerCursor();
  } else {
    const QPointF pressMoved = cursor_ - liftPoint_;
    const qreal pressMove = std::max(std::abs(pressMoved.x()), std::abs(pressMoved.y()));
    if (pressMove > kLiftStillPx)
      disarmLift();
    if (liftPressSpent_ && dragging_) {
      // A drifting hand is still the press that lifted, and one that moves
      // clearly turns back into the marquee it began.
      if (pressMove <= kLiftDriftPx)
        return;
      cancelLift();
      liftPressSpent_ = false;
      dragging_ = true;
      marqueeSelecting_ = true;
    } else if (liftState_ == LiftState::Working || editLiftUp()) {
      updatePointerCursor();
      if (editLiftUp())
        update(liftPillRect().adjusted(-2, -2, 2, 2).toAlignedRect());
      queuePointerRepaint(oldPointerVisual | pointerMotionRegion(cursor_));
      return;
    }
    if (tool_ == Tool::Select && marqueeSelecting_) {
      marqueeRect_ = QRectF(dragStart_, toAnnotationPoint(cursor_)).normalized();
      updatePointerCursor();
      queuePointerRepaint(oldPointerVisual | pointerMotionRegion(cursor_));
      return;
    }
    if (tool_ == Tool::Select && dragging_ &&
        interaction_ >= Interaction::CropTopLeft) {
      if (cropDragImageRect_.width() <= 0.0 ||
          cropDragImageRect_.height() <= 0.0)
        return;
      const int handle = static_cast<int>(interaction_) -
                         static_cast<int>(Interaction::CropTopLeft);
      const QSizeF previewSize = capture_.previewSize;
      if (previewSize.width() <= 0.0 || previewSize.height() <= 0.0)
        return;
      const qreal sourceX = originalSelection_.left() +
                            (cursor_.x() - cropDragImageRect_.left()) *
                                originalSelection_.width() /
                                cropDragImageRect_.width();
      const qreal sourceY =
          originalSelection_.top() + (cursor_.y() - cropDragImageRect_.top()) *
                                         originalSelection_.height() /
                                         cropDragImageRect_.height();
      constexpr qreal minimumCrop = 16;
      QRectF updated = originalSelection_;
      if (handle == 0 || handle == 6 || handle == 7) {
        const qreal maxLeft = std::clamp(
            originalSelection_.right() - minimumCrop, 0.0, previewSize.width());
        updated.setLeft(std::clamp(sourceX, 0.0, maxLeft));
      }
      if (handle == 2 || handle == 3 || handle == 4) {
        const qreal minRight = std::clamp(
            originalSelection_.left() + minimumCrop, 0.0, previewSize.width());
        updated.setRight(std::clamp(sourceX, minRight, previewSize.width()));
      }
      if (handle == 0 || handle == 1 || handle == 2) {
        const qreal maxTop = std::clamp(
            originalSelection_.bottom() - minimumCrop, 0.0, previewSize.height());
        updated.setTop(std::clamp(sourceY, 0.0, maxTop));
      }
      if (handle == 4 || handle == 5 || handle == 6) {
        const qreal minBottom = std::clamp(
            originalSelection_.top() + minimumCrop, 0.0, previewSize.height());
        updated.setBottom(
            std::clamp(sourceY, minBottom, previewSize.height()));
      }
      const QPointF annotationDelta = selection_.topLeft() - updated.topLeft();
      if (!annotationDelta.isNull()) {
        for (Annotation &annotation : annotations_)
          translateAnnotation(annotation, annotationDelta);
      }
      selection_ = updated;
      refreshCanvasRect();
      if (updated != originalSelection_)
        dragChanged_ = true;
    } else if ((tool_ == Tool::Select ||
                interaction_ == Interaction::Move ||
                isLayerResize(interaction_)) &&
               dragging_ && selectedAnnotation_ >= 0 &&
               selectedAnnotation_ < annotations_.size()) {
      // Keep the drag in the canvas mapping that existed at press time. The
      // canvas settles once on release; re-fitting it under the pointer on
      // every motion would feed the new scale back into the geometry and
      // make an edge drag jitter.
      const QPointF point = toUnclampedAnnotationPoint(cursor_);
      if (selectedAnnotations_.size() > 1 && interaction_ == Interaction::Move) {
        const QPointF delta = point - dragStart_;
        for (int position = 0;
             position < selectedAnnotations_.size() &&
             position < originalSelectedAnnotations_.size();
             ++position) {
          const int index = selectedAnnotations_.at(position);
          Annotation &annotation = annotations_[index];
          annotation = originalSelectedAnnotations_.at(position);
          translateAnnotation(annotation, delta);
          if (annotation.kind == Annotation::Kind::Redaction && !delta.isNull())
            annotation.redactionMosaic = {};
        }
        dragChanged_ = true;
      } else {
        Annotation &annotation = annotations_[selectedAnnotation_];
        annotation = originalAnnotation_;
      const QRectF originalBox = annotationBounds(originalAnnotation_);
      if (interaction_ == Interaction::Move) {
        translateAnnotation(annotation, point - dragStart_);
      } else if (isBoxResize(interaction_)) {
        applyBoxResize(annotation, interaction_, point, originalBox);
      } else if (interaction_ == Interaction::ResizeStart) {
        if (hasEndpointHandles(annotation.kind)) {
          annotation.start = constrainedResizeEndpoint(
              annotation, point, annotation.end, originalAnnotation_.start);
        }
      } else if (interaction_ == Interaction::ResizeEnd) {
        if (hasEndpointHandles(annotation.kind)) {
          annotation.end = constrainedResizeEndpoint(
              annotation, point, annotation.start, originalAnnotation_.end);
        } else if (isStrokeKind(annotation.kind)) {
          const QRectF originalBounds = annotationBounds(originalAnnotation_);
          const qreal scaleX =
              originalBounds.width() > 0
                  ? std::max<qreal>(0.05, (point.x() - originalBounds.left()) /
                                              originalBounds.width())
                  : 1.0;
          const qreal scaleY =
              originalBounds.height() > 0
                  ? std::max<qreal>(0.05, (point.y() - originalBounds.top()) /
                                              originalBounds.height())
                  : 1.0;
          const auto resizePoints = [&](QVector<QPointF> &resized,
                                        const QVector<QPointF> &source) {
            resized.resize(source.size());
            for (qsizetype index = 0; index < source.size(); ++index) {
              const QPointF relative =
                  source.at(index) - originalBounds.topLeft();
              resized[index] =
                  originalBounds.topLeft() +
                  QPointF(relative.x() * scaleX, relative.y() * scaleY);
            }
          };
          resizePoints(annotation.points, originalAnnotation_.points);
          resizePoints(annotation.rawPoints, originalAnnotation_.rawPoints);
          if (!annotation.points.isEmpty()) {
            annotation.start = annotation.points.first();
            annotation.end = annotation.points.last();
          }
        } else if (annotation.kind == Annotation::Kind::Marker) {
          annotation.size = std::clamp(
              QLineF(annotation.start, point).length() / 3.0, 2.0, 30.0);
        } else if (annotation.kind == Annotation::Kind::Text) {
          // The handle sets the wrap width, which is what its horizontal
          // cursor has always promised. Size belongs to the wheel, so the two
          // are one gesture each rather than both scaling the layer. Its
          // painted extent grows the canvas, so the handle remains reachable
          // without being clamped back to the source frame.
          const QRectF originalBounds = annotationBounds(originalAnnotation_);
          const QFontMetricsF metrics(annotationTextFont(
              annotation.size, annotation.textFont));
          const qreal padding = annotation.textBackground == TextBackground::Pill
                                    ? std::max<qreal>(4.0, metrics.height() * 0.18)
                                    : 0.0;
          annotation.textWidth = std::max<qreal>(
              kMinimumTextWrapWidth,
              originalAnnotation_.textWidth > 0.0
                  ? originalAnnotation_.textWidth + point.x() - dragStart_.x()
                  : originalBounds.width() - 2.0 * padding +
                        point.x() - dragStart_.x());
        }
      } else if (interaction_ == Interaction::ResizeControl &&
                 annotation.kind == Annotation::Kind::Arrow &&
                 (annotation.arrowStyle == ArrowStyle::Curved ||
                  annotation.arrowStyle == ArrowStyle::Double)) {
        QPointF handlePoint = point;
        if (resizeConstraintActive_) {
          // Keep the visible t=.5 handle centered along the chord while its
          // perpendicular distance remains under the pointer. This preserves
          // an adjustable, symmetric bend instead of flattening the arrow.
          const QPointF chord = annotation.end - annotation.start;
          const qreal chordLengthSquared = QPointF::dotProduct(chord, chord);
          if (!qFuzzyIsNull(chordLengthSquared)) {
            const QPointF midpoint =
                (annotation.start + annotation.end) * 0.5;
            handlePoint -=
                chord * (QPointF::dotProduct(handlePoint - midpoint, chord) /
                         chordLengthSquared);
          }
        }
        // The pointer owns the visible t=.5 point on the quadratic. Solve
        // M=.25*S+.5*C+.25*E for C so the handle tracks it exactly.
        annotation.curveControl =
            handlePoint * 2.0 - (annotation.start + annotation.end) * 0.5;
      }
      if (annotation.kind == Annotation::Kind::Redaction &&
          (annotation.start != originalAnnotation_.start ||
           annotation.end != originalAnnotation_.end))
        annotation.redactionMosaic = {};
      }
      dragChanged_ = true;
    }
    // Moving or resizing a layer owns the gesture, even while a tool stays
    // armed. Only a canvas drag may update that tool's in-progress action.
    const bool drawing = dragging_ && interaction_ == Interaction::None;
    if (tool_ == Tool::Cut && drawing) {
      QPointF point = toUnclampedAnnotationPoint(cursor_);
      point.setX(std::clamp(point.x(), 0.0, selection_.width()));
      point.setY(std::clamp(point.y(), 0.0, selection_.height()));
      const QPointF delta = point - cutDragStart_;
      if (!cutDragActive_ &&
          std::max(std::abs(delta.x()), std::abs(delta.y())) > 3.0) {
        cutDragActive_ = true;
        // Dominant vertical delta cuts a horizontal band (rows); dominant
        // horizontal delta cuts a vertical band (columns).
        liveCut_.orientation = std::abs(delta.y()) >= std::abs(delta.x())
                                    ? Qt::Horizontal
                                    : Qt::Vertical;
        liveCut_.insert =
            liveCut_.insert || heldModifiers(event->modifiers())
                                   .testFlag(Qt::ControlModifier);
        // Lock the source/preview mapping together with the drag axis. The
        // capture remains unchanged until this preview is committed.
        cutDragOriginOffset_ = liveCut_.orientation == Qt::Horizontal
                                    ? selection_.top()
                                    : selection_.left();
        cutDragRatio_ =
            liveCut_.orientation == Qt::Horizontal
                ? capture_.source.height() /
                      static_cast<qreal>(capture_.previewSize.height())
                : capture_.source.width() /
                      static_cast<qreal>(capture_.previewSize.width());
      }
      if (cutDragActive_) {
        const bool horizontal = liveCut_.orientation == Qt::Horizontal;
        const qreal a = horizontal ? cutDragStart_.y() : cutDragStart_.x();
        const qreal b = horizontal ? point.y() : point.x();
        const qreal lo = std::min(a, b);
        const qreal hi = std::max(a, b);
        cutBandLo_ = lo;
        cutBandHi_ = hi;
        // Annotation space is selection-relative logical px; map to
        // absolute logical, then to native source px via the cached ratio.
        // Floor the start and ceil the end so every pixel the drag covers
        // is in the half-open band — round() drops a trailing sliver when
        // the display scale is not 1 and the pointer sits on a pixel edge.
        liveCut_.sourceStart = static_cast<int>(
            std::floor((cutDragOriginOffset_ + lo) * cutDragRatio_));
        liveCut_.sourceEnd = static_cast<int>(
            std::ceil((cutDragOriginOffset_ + hi) * cutDragRatio_));
        liveCut_.logicalStart =
            static_cast<int>(std::floor(cutDragOriginOffset_ + lo));
        liveCut_.logicalEnd =
            static_cast<int>(std::ceil(cutDragOriginOffset_ + hi));
      }
    }
    if ((tool_ == Tool::Freehand || tool_ == Tool::Highlighter) && drawing) {
      QPointF point = toUnclampedAnnotationPoint(cursor_);
      if (tool_ == Tool::Highlighter && highlighterLock_)
        point.setY(highlighterLock_->centerY);
      if (freehandPoints_.isEmpty() ||
          QLineF(freehandPoints_.last(), point).length() >= 1.5)
        freehandPoints_.push_back(point);
    }
    bool overPaletteAnchor = false;
    bool overCustomAnchor = false;
    bool overShapeAnchor = false;
    bool overTextAnchor = false;
    for (const ToolbarButton &button : toolbarButtons()) {
      if (button.action == QStringLiteral("palette") &&
          button.rect.contains(cursor_)) {
        overPaletteAnchor = true;
        paletteIntentOrigin_ = cursor_;
      } else if (button.action == QStringLiteral("custom-color") &&
                 button.rect.contains(cursor_)) {
        overCustomAnchor = true;
        customColorIntentOrigin_ = cursor_;
      } else if ((button.action == QStringLiteral("tool-rectangle") ||
                  button.action == QStringLiteral("tool-ellipse")) &&
                 button.rect.contains(cursor_)) {
        overShapeAnchor = true;
        shapeIntentOrigin_ = cursor_;
      } else if (button.action == QStringLiteral("tool-text") &&
                 button.rect.contains(cursor_)) {
        overTextAnchor = true;
        textSizeIntentOrigin_ = cursor_;
      }
    }
    const bool overPalette =
        colorPaletteOpen_ &&
        colorPaletteRect().adjusted(0, -4, 0, 0).contains(cursor_);
    const bool overCustom =
        customColorPickerOpen_ && customColorPanelRect().contains(cursor_);
    const bool approachingPalette =
        colorPaletteOpen_ &&
        inDownwardSubmenuTriangle(paletteIntentOrigin_, colorPaletteRect(),
                                  cursor_);
    const bool approachingCustom =
        customColorPickerOpen_ &&
        inDownwardSubmenuTriangle(customColorIntentOrigin_,
                                  customColorPanelRect(), cursor_);
    const bool overShapes = shapeMenuOpen_ && shapeMenuRect().contains(cursor_);
    const bool approachingShapes =
        shapeMenuOpen_ &&
        inDownwardSubmenuTriangle(shapeIntentOrigin_, shapeMenuRect(), cursor_);
    shapeMenuOpen_ = overShapeAnchor || overShapes || approachingShapes;
    if (!shapeMenuOpen_)
      shapeIntentOrigin_ = {};
    const bool overTextSizes =
        textSizeMenuOpen_ && textSizePanelRect().contains(cursor_);
    const bool approachingTextSizes =
        textSizeMenuOpen_ &&
        inDownwardSubmenuTriangle(textSizeIntentOrigin_, textSizePanelRect(),
                                  cursor_);
    textSizeMenuOpen_ = overTextAnchor || overTextSizes || approachingTextSizes;
    if (!textSizeMenuOpen_)
      textSizeIntentOrigin_ = {};
    colorPaletteOpen_ = overPaletteAnchor || overPalette || overCustom ||
                        overCustomAnchor || approachingPalette ||
                        approachingCustom;
    if (!colorPaletteOpen_) {
      customColorPickerOpen_ = false;
      paletteIntentOrigin_ = {};
      customColorIntentOrigin_ = {};
    }
  }
  updatePointerCursor();
  LiveCanvas canvas;
  QRegion damage = oldPointerVisual | pointerMotionRegion(cursor_, &canvas);
  if (phase_ == Phase::Edit)
    damage |= liveCanvasDamage(oldCanvas, canvas);
  if (phase_ == Phase::Select && dragging_ && oldSelection != selection_) {
    const QRegion oldHole(oldSelection.normalized().toAlignedRect());
    const QRegion newHole(selection_.normalized().toAlignedRect());
    damage |= oldHole.xored(newHole);
  }
  if (phase_ == Phase::Select && (windowMode_ || smartMode_) &&
      oldHoveredWindow != hoveredWindow_) {
    damage |= windowHoverDamage(oldHoveredWindow, hoveredWindow_);
  }
  queuePointerRepaint(damage);
}

void CaptureEditor::mouseDoubleClickEvent(QMouseEvent *event) {
  if (phase_ != Phase::Edit || event->button() != Qt::LeftButton ||
      !visibleEditImageRect().contains(event->position()))
    return;
  const int index = annotationAt(toAnnotationPoint(event->position()));
  if (index < 0 || annotations_.at(index).kind != Annotation::Kind::Text)
    return;
  selectedAnnotation_ = index;
  tool_ = Tool::Select;
  beginText({}, index);
  event->accept();
  update();
}

void CaptureEditor::mousePressEvent(QMouseEvent *event) {
  if (phase_ == Phase::Export || busy_ || capturePending_)
    return;
  if (!ocrResultText_.isEmpty())
    dismissOcrOverlay();
  if (event->button() == Qt::RightButton) {
    if (phase_ == Phase::Select) {
      if (dragging_) {
        dragging_ = false;
        selection_ = {};
        if (smartMode_)
          hoveredWindow_ = windowAt(cursor_);
        update();
      }
    } else if (phase_ == Phase::Edit) {
      if (liftState_ == LiftState::Working || editLiftUp()) {
        // Right-click puts a lift back as Esc does, as it stops a drag.
        cancelLift();
        return;
      }
      disarmLift();
      if (textEditing())
        acceptText();
      if (dragging_) {
        cancelEditInteraction();
      } else if (tool_ != Tool::Select || selectedAnnotation_ >= 0) {
        tool_ = Tool::Select;
        selectedAnnotation_ = -1;
        setStatus(QStringLiteral("Select/move · Esc to close"));
        updatePointerCursor();
        update();
      }
    }
    return;
  }
  if (event->button() == Qt::MiddleButton) {
    if (phase_ == Phase::Edit && viewZoom_ > 1.0 &&
        liftState_ != LiftState::Working && !editLiftUp() &&
        editViewportRect().contains(event->position()) && !textEditing()) {
      panning_ = true;
      panAnchor_ = event->position();
      setCursor(Qt::ClosedHandCursor);
    }
    return;
  }
  if (event->button() != Qt::LeftButton)
    return;
  cursor_ = event->position();
  if (phase_ == Phase::Edit) {
    if (liftState_ == LiftState::Working)
      return;
    if (editLiftUp()) {
      switch (liftActionAt(cursor_)) {
      case LiftAction::Copy:
        copyLift();
        return;
      case LiftAction::RemoveBackground:
        removeLiftBackground();
        return;
      case LiftAction::None:
        break;
      }
      if (liftPillRect().contains(cursor_))
        return;
      // A press elsewhere puts the subject back and is a press: held still
      // in its turn, it lifts another.
      cancelLift();
    }
    liftPressSpent_ = false;
    if (liftState_ == LiftState::Nothing) {
      liftNoticeTimer_.stop();
      const QRect sign = liftSignRect();
      liftNotice_.clear();
      liftState_ = LiftState::Idle;
      update(sign);
    }
  }
  endNudgeRun();
  if (phase_ == Phase::Edit && scrollPillRect().contains(cursor_)) {
    if (textEditing())
      acceptText();
    const QRect region = selection_.toRect();
    returnToSelect();
    setScrollMode(true);
    startScrollCapture(region);
    return;
  }
  if (phase_ == Phase::Select) {
    trackRecentsHover();
    if (recentsOpen_) {
      if (const int recent = recentAt(cursor_); recent >= 0)
        reopenRecent(recent);
      return; // a click in the shelf's margin is not the start of a drag
    }
    if (windowMode_) {
      chooseWindow(windowAt(cursor_));
      return;
    }
    dragStart_ = cursor_;
    selection_ = {};
    dragging_ = true;
    if (smartMode_) {
      hoveredWindow_ = -1;
      // Starting a drag clears the inferred window/fullscreen target. This is
      // an infrequent semantic transition, so repaint once before pointer
      // motion returns to narrow damage regions.
      update();
    }
    return;
  }
  if (customColorPickerOpen_) {
    if (customColorPanelRect().contains(cursor_)) {
      applyCustomColor(cursor_);
      return;
    }
    customColorPickerOpen_ = false;
    if (!colorPaletteRect().contains(cursor_)) {
      update();
      return;
    }
  }
  if (textSizeMenuOpen_ && !colorPaletteOpen_ && !customColorPickerOpen_ &&
      textSizePanelRect().contains(cursor_)) {
    tool_ = Tool::Text;
    const qreal localX = cursor_.x() - textSizePanelRect().left();
    textSizeIndex_ = std::clamp(static_cast<int>(localX / 34.0), 0, 2);
    setStatus(QStringLiteral("%1 · size %2 · wheel changes size · Shift+T "
                             "cycles font")
                  .arg(annotationTextFontName(textFont_))
                  .arg(QString::fromLatin1(kTextSizeNames.at(
                      static_cast<std::size_t>(textSizeIndex_)))));
    update();
    return;
  }

  // Clicking away keeps whatever was typed; Enter belongs to multiline text.
  if (textEditing()) {
    const bool committed = !textEditor_->toPlainText().trimmed().isEmpty();
    acceptText();
    bool overToolbar = false;
    for (const ToolbarButton &button : toolbarButtons())
      overToolbar = overToolbar || button.rect.contains(cursor_);
    // Committing is the whole of that click: the text tool stays armed, but
    // the click that put one text down must not also open the next where it
    // landed. An empty editor committed nothing, so the click simply moves it.
    if (committed && !overToolbar)
      return;
  }

  for (const ToolbarButton &button : toolbarButtons()) {
    if (button.rect.contains(cursor_)) {
      handleToolbar(button.action);
      return;
    }
  }
  if (tool_ == Tool::Select && selectedAnnotations_.isEmpty()) {
    const int cropHandle = cropHandleAt(cursor_);
    if (cropHandle >= 0) {
      originalSelection_ = selection_;
      cropDragImageRect_ = sourceFrameWidgetRect();
      interaction_ = static_cast<Interaction>(
          static_cast<int>(Interaction::CropTopLeft) + cropHandle);
      dragStartState_ = editState();
      selectedAnnotation_ = -1;
      dragStartStateValid_ = true;
      dragChanged_ = false;
      dragging_ = true;
      setStatus(QStringLiteral("Cropping screenshot · drag outer handle"));
      updatePointerCursor();
      update();
      return;
    }
  }
  if (!editViewportRect().contains(cursor_))
    return;
  // A layer that ran off the capture keeps its handles and body live outside
  // the canvas, so it can be resized or dragged back in instead of being
  // stranded. Anything else outside the canvas stays inert.
  const bool insideImage = visibleEditImageRect().contains(cursor_);
  const QPointF point = insideImage ? toAnnotationPoint(cursor_)
                                    : toUnclampedAnnotationPoint(cursor_);
  if (tool_ == Tool::Select) {
    if (!insideImage && !selectedLayerAcceptsPoint(point))
      return;
  } else if (!canStartAnnotationAt(cursor_)) {
    // Drawing tools may still grab an existing layer edge in the surround;
    // only a new source-dependent operation is forbidden there.
    const Interaction handle = selectedHandleAt(point);
    const int edge = annotationEdgeAt(point);
    if (handle == Interaction::None && !toolGrabsLayer(edge))
      return;
  }
  if (tool_ == Tool::Eyedropper) {
    if (!sourceFrameWidgetRect().contains(cursor_))
      return;
    customColor_ = sampleSourceColor(capture_.source, capture_.previewSize,
                                     selection_, sourceFrameWidgetRect(),
                                     cursor_);
    usingCustomColor_ = true;
    if (customColor_.hsvHueF() >= 0)
      customHue_ = customColor_.hsvHueF();
    if (selectedAnnotation_ >= 0 && selectedAnnotation_ < annotations_.size() &&
        annotations_.at(selectedAnnotation_).kind !=
            Annotation::Kind::Redaction &&
        annotations_.at(selectedAnnotation_).kind !=
            Annotation::Kind::Spotlight) {
      annotations_[selectedAnnotation_].color = customColor_;
      commitPatch({selectedAnnotation_});
    }
    const QString hex = customColor_.name(QColor::HexRgb).toUpper();
    pendingClipboardHex_ = hex;
    pendingClipboardSubject_ = {};
    startPendingClipboardCopy();
    // Sampling a color is something you do in order to keep working: it
    // hands back the tool that was in hand, and leaves the layer it just
    // recolored selected so another color can be tried on it. Dropping both
    // meant that taking a color cost you your place twice over.
    tool_ = toolBeforeEyedropper_;
    setStatus(QStringLiteral("Sampled %1").arg(hex));
    updatePointerCursor();
    update();
    return;
  }
  if (tool_ == Tool::Select) {
    const bool additive =
        heldModifiers(event->modifiers()).testFlag(Qt::ControlModifier) ||
        heldModifiers(event->modifiers()).testFlag(Qt::MetaModifier);
    // A handle of the layer already selected is a resize wherever it sits:
    // a box's corner can lie well outside the shape it belongs to.
    const Interaction handle = selectedHandleAt(point);
    const int hit =
        handle != Interaction::None ? selectedAnnotation_ : annotationAt(point);
    if (additive) {
      if (hit >= 0) {
        if (selectedAnnotations_.contains(hit)) {
          selectedAnnotations_.removeAll(hit);
          if (selectedAnnotation_ == hit)
            selectedAnnotation_ = selectedAnnotations_.isEmpty()
                                      ? -1
                                      : selectedAnnotations_.constLast();
        } else {
          selectedAnnotations_.push_back(hit);
          selectedAnnotation_ = hit;
        }
      }
      interaction_ = Interaction::None;
      dragging_ = false;
      setStatus(selectedAnnotations_.isEmpty()
                    ? QStringLiteral("No layer selected")
                    : QStringLiteral("%1 layers selected · Ctrl-click toggles")
                          .arg(selectedAnnotations_.size()));
      updatePointerCursor();
      update();
      return;
    }

    if (hit < 0) {
      marqueeSelecting_ = true;
      marqueeAdditive_ = additive;
      marqueeRect_ = QRectF(point, point);
      dragStart_ = point;
      dragging_ = true;
      interaction_ = Interaction::None;
      setStatus(QStringLiteral("Drag to select layers"));
      armEditLift();
      update();
      return;
    } else {
      if (!selectedAnnotations_.contains(hit))
        selectedAnnotations_ = {hit};
      selectedAnnotation_ = hit;
      if (selectedAnnotations_.size() > 1) {
        interaction_ = Interaction::Move;
      } else {
        // selectedAnnotation_ is the layer under the press now, so this asks
        // about that layer's own handles.
        const Interaction onHit = selectedHandleAt(point);
        interaction_ = onHit != Interaction::None ? onHit : Interaction::Move;
      }
    }
    if (selectedAnnotation_ >= 0) {
      // Snapshot before the raise, so undo puts the order back too.
      dragStartState_ = editState();
      const int wasAt = selectedAnnotation_;
      const bool raised = selectedAnnotations_.size() == 1 &&
                          raiseAnnotation(selectedAnnotation_) != wasAt;
      originalAnnotation_ = annotations_.at(selectedAnnotation_);
      originalSelectedAnnotations_.clear();
      for (const int index : selectedAnnotations_)
        originalSelectedAnnotations_.push_back(annotations_.at(index));
      dragStartStateValid_ = true;
      dragChanged_ = raised;
      dragStart_ = point;
      dragging_ = true;
      resizeConstraintActive_ = isLayerResize(interaction_) &&
                                heldModifiers(event->modifiers())
                                    .testFlag(Qt::ShiftModifier);
      setStatus(selectedAnnotations_.size() > 1
                    ? QStringLiteral("%1 layers selected · drag to move")
                          .arg(selectedAnnotations_.size())
                    : QStringLiteral(
                          "Vector layer selected · drag to move · handles "
                          "resize · double-click text"));
    } else {
      dragStartStateValid_ = false;
      dragChanged_ = false;
      dragging_ = false;
      setStatus(QStringLiteral("No layer selected"));
    }
    updatePointerCursor();
    update();
    return;
  }
  // Edges move, interiors are canvas: with any tool armed, an edge under the
  // pointer grabs that layer and the tool is left alone.
  if (tool_ != Tool::Select && !dragging_) {
    // A handle of the layer already selected wins over grabbing anything, so
    // a selected layer can still be resized without switching to Select. The
    // text tool's wrap handle is the one that would otherwise be unreachable.
    int grabbed = annotationEdgeAt(point);
    if (!toolGrabsLayer(grabbed))
      grabbed = -1;
    Interaction grabInteraction = Interaction::Move;
    // Eight handles (and a text wrap handle) of the layer already selected
    // win over grabbing anything, so a selected layer can still be resized
    // without switching to Select.
    const Interaction handle = selectedHandleAt(point);
    if (handle != Interaction::None) {
      grabbed = selectedAnnotation_;
      grabInteraction = handle;
    }
    if (grabbed >= 0) {
      const EditState before = editState();
      selectedAnnotation_ = grabbed;
      selectedAnnotations_ = {grabbed};
      const bool raised = raiseAnnotation(grabbed) != grabbed;
      grabbed = selectedAnnotation_;
      originalAnnotation_ = annotations_.at(grabbed);
      originalSelectedAnnotations_.clear();
      originalSelectedAnnotations_.push_back(annotations_.at(grabbed));
      interaction_ = grabInteraction;
      resizeConstraintActive_ =
          isLayerResize(interaction_) &&
          heldModifiers(event->modifiers()).testFlag(Qt::ShiftModifier);
      dragStartState_ = before;
      dragStartStateValid_ = true;
      dragChanged_ = raised;
      dragStart_ = point;
      dragging_ = true;
      setStatus(QStringLiteral("Moving layer · release to keep drawing"));
      updatePointerCursor();
      update();
      return;
    }
    // Nothing under the pointer: put down whatever was selected. A click that
    // goes nowhere then only deselects, because a drag shorter than the commit
    // dead-zone draws nothing; a real drag still draws, so dismissing costs no
    // extra click.
    if (selectedAnnotation_ >= 0 || !selectedAnnotations_.isEmpty()) {
      selectedAnnotation_ = -1;
      selectedAnnotations_.clear();
      setStatus(QStringLiteral("No layer selected · drag to draw"));
      // Tools that place on press must not place on the click that was only
      // meant to put the last layer down. The tool stays armed, so the next
      // click starts the next one.
      if (tool_ == Tool::Text || tool_ == Tool::Marker) {
        updatePointerCursor();
        update();
        return;
      }
    }
  }
  if (tool_ == Tool::Marker) {
    Annotation annotation;
    annotation.kind = Annotation::Kind::Marker;
    annotation.start = markerPlacementPoint(cursor_);
    annotation.number = nextMarker_;
    annotation.color = annotationColor();
    annotation.size = annotationSize_;
    selectedAnnotation_ = -1;
    setStatus(QStringLiteral("Marker %1 added · V for select mode")
                  .arg(annotation.number));
    commitAnnotate(std::move(annotation));
    updatePointerCursor();
  } else if (tool_ == Tool::Text) {
    // A click places a one-line label; a drag draws a box whose height says
    // how many lines Enter may fill before it commits (see mouseReleaseEvent).
    dragStart_ = point;
    dragging_ = true;
    interaction_ = Interaction::None;
  } else if (tool_ == Tool::Cut) {
    // Activation waits for a dominant drag axis (see mouseMoveEvent); a
    // plain click never crosses that threshold and mouseReleaseEvent treats
    // it as a no-op. Ctrl at press arms insert; the 3px lock records it.
    cutDragStart_ = point;
    cutDragActive_ = false;
    liveCut_ = {};
    liveCut_.insert = heldModifiers(event->modifiers())
                          .testFlag(Qt::ControlModifier);
    dragging_ = true;
    interaction_ = Interaction::None;
  } else {
    dragStart_ = point;
    dragging_ = true;
    interaction_ = Interaction::None;
    creationConstraintActive_ = supportsCreationConstraint(tool_) &&
                                heldModifiers(event->modifiers()).testFlag(Qt::ShiftModifier);
    creationCenteredActive_ = supportsCenteredCreation(tool_) &&
                              heldModifiers(event->modifiers()).testFlag(Qt::AltModifier);
    if (tool_ == Tool::Redact)
      activeRedactionSeed_ = freshRedactionSeed();
    if (tool_ == Tool::Freehand || tool_ == Tool::Highlighter) {
      freehandPoints_.clear();
      freehandPoints_.reserve(256);
      highlighterLock_.reset();
      QPointF strokeStart = point;
      if (tool_ == Tool::Highlighter &&
          highlighterMode_ == HighlighterMode::Snap && highlighterPreview_ &&
          highlighterPreviewPoint_ && sourceFrameWidgetRect().contains(cursor_) &&
          QLineF(*highlighterPreviewPoint_, point).length() <= 24.0)
        highlighterLock_ = highlighterPreview_;
      if (highlighterLock_)
        strokeStart.setY(highlighterLock_->centerY);
      freehandPoints_.push_back(strokeStart);
      if (tool_ == Tool::Highlighter)
        updatePointerCursor();
    }
  }
  update();
}

void CaptureEditor::mouseReleaseEvent(QMouseEvent *event) {
  if (event->button() == Qt::MiddleButton && panning_) {
    panning_ = false;
    updatePointerCursor();
    return;
  }
  if (capturePending_ || event->button() != Qt::LeftButton || !dragging_)
    return;
  if (phase_ == Phase::Select) {
    selection_ = normalizedSelection(dragStart_, event->position());
    dragging_ = false;
    const qreal selectedArea = selection_.width() * selection_.height();
    if (smartMode_ && (selectedArea < 20.0 || selection_.width() < 2.0 ||
                       selection_.height() < 2.0)) {
      selection_ = {};
      const int window = windowAt(event->position());
      if (window >= 0)
        chooseWindow(window);
      else
        selectFullscreen();
      updatePointerCursor();
      update();
      return;
    }
    if (selection_.width() >= 2 && selection_.height() >= 2) {
      // Remember the drawn region for this session, so R can bring it back
      // on the next capture. A convenience, so failing to write is no error.
      const QString path = storedCaptureRegionPath();
      if (!path.isEmpty()) {
        QFile file(path);
        if (file.open(QIODevice::WriteOnly | QIODevice::Truncate))
          file.write(formatStoredRegion(capture_.monitor.name, size(),
                                        selection_.toRect())
                         .toUtf8());
      }
      commitRegion(selection_,
                   QStringLiteral("Area selected · Select moves layers · wheel "
                                  "zooms · outer handles crop"));
    }
    updatePointerCursor();
    update();
    return;
  }
  disarmLift();
  if (liftPressSpent_) {
    // The press became a lift; letting go selects nothing.
    dragging_ = false;
    updatePointerCursor();
    update();
    return;
  }
  if ((interaction_ == Interaction::Move || isLayerResize(interaction_)) &&
      tool_ != Tool::Select) {
    // A grab with a drawing tool armed: keep the move, keep the tool. It is
    // an edit like any other, so it takes its own undo step. Ctrl+Z after
    // nudging a layer must put that layer back, not remove the one before it.
    dragging_ = false;
    resizeConstraintActive_ = false;
    interaction_ = Interaction::None;
    if (dragStartStateValid_ && dragChanged_)
      commitPatch(selectedAnnotations_);
    dragStartStateValid_ = false;
    dragChanged_ = false;
    setStatus(QStringLiteral("Layer moved · keep drawing, or V to select"));
    updatePointerCursor();
    update();
    return;
  }
  if (tool_ == Tool::Select) {
    if (marqueeSelecting_) {
      const QRectF area = marqueeRect_.normalized();
      QVector<int> matches;
      if (area.width() >= 2.0 && area.height() >= 2.0) {
        for (int index = 0; index < annotations_.size(); ++index) {
          const QRectF bounds = annotationBounds(annotations_.at(index));
          if (!bounds.isEmpty() && area.contains(bounds))
            matches.push_back(index);
        }
      }
      if (!marqueeAdditive_)
        selectedAnnotations_.clear();
      for (const int index : matches) {
        if (!selectedAnnotations_.contains(index))
          selectedAnnotations_.push_back(index);
      }
      selectedAnnotation_ = selectedAnnotations_.isEmpty()
                                ? -1
                                : selectedAnnotations_.constLast();
      marqueeSelecting_ = false;
      marqueeRect_ = {};
      dragging_ = false;
      interaction_ = Interaction::None;
      setStatus(selectedAnnotations_.isEmpty()
                    ? QStringLiteral("No layers selected")
                    : QStringLiteral("%1 layers selected · drag to move")
                          .arg(selectedAnnotations_.size()));
      updatePointerCursor();
      update();
      return;
    }
    const bool cropped = interaction_ >= Interaction::CropTopLeft;
    const bool changed = dragStartStateValid_ && dragChanged_;
    if (changed) {
      if (cropped)
        commitCrop(selection_);
      else
        commitPatch(selectedAnnotations_);
    }
    dragStartStateValid_ = false;
    dragChanged_ = false;
    dragging_ = false;
    resizeConstraintActive_ = false;
    interaction_ = Interaction::None;
    if (cropped && changed) {
      viewZoom_ = std::min(viewZoom_, maxViewZoom());
      viewOffset_ = {};
    }
    if (cropped)
      setStatus(QStringLiteral(
          "Crop updated · Select moves layers · wheel zooms selected layer"));
    updatePointerCursor();
    update();
    return;
  }

  if (tool_ == Tool::Cut) {
    dragging_ = false;
    if (!cutDragActive_) {
      // Plain click: never crossed the activation threshold, no-op.
      update();
      return;
    }
    const qreal lo = cutBandLo_;
    const qreal hi = cutBandHi_;
    const bool horizontal = liveCut_.orientation == Qt::Horizontal;
    const qreal band = hi - lo;
    const qreal extent =
        horizontal ? selection_.height() : selection_.width();
    const bool coversSelection =
        liveCut_.sourceStart <= std::floor(cutDragOriginOffset_ * cutDragRatio_) &&
        liveCut_.sourceEnd >=
            std::ceil((cutDragOriginOffset_ + extent) * cutDragRatio_);
    if (band <= 0.0 || (!liveCut_.insert && (band >= extent || coversSelection))) {
      // Full-extent (or empty) remove is a no-op in removeBand(), so
      // applying it would still shrink composedLogicalSize/selection_
      // while the pixels stay put. Insert may grow past the current
      // extent. Empty always bails.
      cutDragActive_ = false;
      refreshComposedCapture();
      setStatus(liveCut_.insert ? QStringLiteral("Insert too small")
                                : QStringLiteral("Cut too large — nothing left"));
      updatePointerCursor();
      update();
      return;
    }
    cutDragActive_ = false;
    commitCut(liveCut_);
    setStatus(liveCut_.insert
                  ? QStringLiteral("Band inserted · Ctrl+Z to undo")
                  : QStringLiteral("Cut applied · Ctrl+Z to undo"));
    updatePointerCursor();
    update();
    return;
  }

  const QLineF span =
      creationSpan(toUnclampedAnnotationPoint(event->position()));
  const QPointF start = span.p1();
  QPointF end = span.p2();
  if (tool_ == Tool::Highlighter && highlighterLock_)
    end.setY(highlighterLock_->centerY);
  creationConstraintActive_ = false;
  creationCenteredActive_ = false;
  if (tool_ == Tool::Freehand || tool_ == Tool::Highlighter) {
    if (tool_ == Tool::Freehand) {
      if (freehandPoints_.isEmpty())
        freehandPoints_.push_back(end);
      else if (freehandPoints_.size() == 1 ||
               QLineF(freehandPoints_.last(), end).length() >= 0.001)
        freehandPoints_.push_back(end);
      else
        freehandPoints_.last() = end;
      // Live smoothing intentionally trails slow input. The post-stroke pass
      // starts from that cleaner trace, but the visible gesture must still
      // begin and finish exactly under the pointer.
      freehandPoints_.first() = dragStart_;
      freehandPoints_.last() = end;
    } else if (freehandPoints_.isEmpty() ||
               QLineF(freehandPoints_.last(), end).length() >= 1.0)
      freehandPoints_.push_back(end);
    qreal length = 0;
    for (int index = 1; index < freehandPoints_.size(); ++index)
      length += QLineF(freehandPoints_.at(index - 1), freehandPoints_.at(index))
                    .length();
    if (length > 4) {
      const bool highlighter = tool_ == Tool::Highlighter;
      Annotation annotation;
      annotation.kind = highlighter ? Annotation::Kind::Highlighter
                                    : Annotation::Kind::Freehand;
      annotation.start = freehandPoints_.first();
      annotation.end = freehandPoints_.last();
      annotation.color = annotationColor();
      annotation.size = highlighter && highlighterLock_
                            ? highlighterLock_->annotationSize
                            : annotationSize_;
      if (highlighter) {
        annotation.points = std::move(freehandPoints_);
      } else {
        // Preserve exact endpoints and raw intermediate samples so level zero
        // is truly unsmoothed and later level changes never compound.
        annotation.rawPoints = std::move(freehandPoints_);
        annotation.smoothingLevel = freehandSmoothingLevel_;
        annotation.points = stroke::smoothFreehand(annotation.rawPoints,
                                                    annotation.smoothingLevel);
        annotation.start = annotation.points.first();
        annotation.end = annotation.points.last();
      }
      selectedAnnotation_ = -1;
      setStatus(
          highlighter
              ? highlighterStatus()
              : QStringLiteral("Stroke added · smoothing %1/%2 · V for "
                               "select mode")
                    .arg(annotation.smoothingLevel)
                    .arg(stroke::maximumSmoothingLevel));
      commitAnnotate(std::move(annotation));
    }
    freehandPoints_.clear();
    highlighterLock_.reset();
    dragging_ = false;
    updatePointerCursor();
    update();
    return;
  }
  if (tool_ == Tool::Text) {
    dragging_ = false;
    const QRectF box = QRectF(dragStart_, end).normalized();
    if (QLineF(dragStart_, end).length() <= 4) {
      beginText(dragStart_);
    } else {
      const qreal size = kTextSizes.at(static_cast<std::size_t>(textSizeIndex_));
      const qreal lineHeight =
          QFontMetricsF(annotationTextFont(size, textFont_)).lineSpacing();
      const int lines = std::max(
          1, static_cast<int>(std::floor(box.height() / lineHeight + 0.25)));
      beginText(box.topLeft(), -1, lines);
    }
    update();
    return;
  }
  if (tool_ == Tool::Ocr) {
    const QRectF ocrRect(dragStart_, end);
    dragging_ = false;
    if (ocrRect.normalized().width() > 4 && ocrRect.normalized().height() > 4) {
      runOcr(ocrRect.normalized());
      tool_ = Tool::Select;
      updatePointerCursor();
    }
    update();
    return;
  }
  const QRectF draggedRect(start, end);
  const bool validRedaction =
      tool_ != Tool::Redact ||
      (draggedRect.normalized().width() >= kMinimumRedactionExtent &&
       draggedRect.normalized().height() >= kMinimumRedactionExtent);
  if (QLineF(dragStart_, end).length() > 4 && validRedaction) {
    Annotation annotation;
    if (tool_ == Tool::Redact) {
      annotation.kind = Annotation::Kind::Redaction;
      annotation.redactionStyle = redactionStyle_;
      annotation.redactionSeed = activeRedactionSeed_;
    } else if (tool_ == Tool::Spotlight) {
      annotation.kind = Annotation::Kind::Spotlight;
      annotation.magnification = spotlightMagnification_;
      annotation.spotlightShape = spotlightShape_;
    } else {
      annotation.kind = dragShapeKind(tool_);
      if (tool_ == Tool::Arrow)
        annotation.arrowStyle = arrowStyle_;
      if (tool_ == Tool::Rectangle || tool_ == Tool::Ellipse)
        annotation.filled = fillShapes_;
      if (tool_ == Tool::Rectangle)
        annotation.cornerRadius = cornerRadius_;
    }
    annotation.start = start;
    annotation.end = end;
    annotation.color = annotationColor();
    // A spotlight's size is its ring width, which is its own setting: it can
    // be zero, and it is not the stroke size the other tools share.
    annotation.size =
        tool_ == Tool::Spotlight ? spotlightBorder_ : annotationSize_;
    selectedAnnotation_ = -1;
    const bool redacted = tool_ == Tool::Redact;
    setStatus(redacted
                  ? QStringLiteral("%1 redaction added · V for select mode")
                        .arg(redactionStyleName(redactionStyle_))
                  : QStringLiteral("Layer added · V for select mode"));
    commitAnnotate(std::move(annotation));
    updatePointerCursor();
  } else if (tool_ == Tool::Redact) {
    setStatus(QStringLiteral(
        "Redaction needs both width and height · drag a rectangle"));
  }
  dragging_ = false;
  update();
}

void CaptureEditor::wheelEvent(QWheelEvent *event) {
  if (busy_) {
    event->accept();
    return;
  }
  if (phase_ != Phase::Edit) {
    QWidget::wheelEvent(event);
    return;
  }
  if (liftState_ == LiftState::Working || editLiftUp()) {
    // The lift is laid out for the view it was pressed in.
    event->accept();
    return;
  }
  if (textEditing()) {
    // The draft widget is laid out for the view it opened in; a zoom or pan
    // under it would leave the text adrift mid-edit. The view holds still
    // until the text commits.
    event->accept();
    return;
  }
  // High-resolution touchpads can arrive with an empty angleDelta and only a
  // pixelDelta; treat the two interchangeably, preferring the exact pixels
  // for panning and the notch units for discrete steps.
  const QPoint angle = event->angleDelta();
  const QPoint pixel = event->pixelDelta();
  const Qt::KeyboardModifiers modifiers = event->modifiers();
  const int vertical = angle.y() != 0 ? angle.y() : pixel.y();
  const int horizontal = angle.x() != 0 ? angle.x() : pixel.x();
  if (vertical == 0 && horizontal == 0) {
    event->accept();
    return; // scroll begin/end markers carry no delta
  }
  // Discrete steps follow whichever axis carried the notch. Alt+wheel often
  // arrives as a horizontal delta, so reading only the vertical one left every
  // Alt-adjusted setting able to rise and never fall.
  const int notch = vertical != 0 ? vertical : horizontal;
  const int step = notch > 0 ? 1 : -1;
  // A selected layer owns the plain wheel whatever tool is armed. Selecting a
  // layer to adjust it is the same gesture as selecting it to move it, and the
  // tool still in hand should not change the answer, and the color keys
  // already act on the selection this way. The spotlight tool keeps its own
  // wheel,
  // which deliberately follows the spotlight under the pointer.
  const bool layerSelected = selectedAnnotation_ >= 0 &&
                             selectedAnnotation_ < annotations_.size();
  const bool overLayer = layerSelected && tool_ != Tool::Spotlight &&
                         !modifiers.testFlag(Qt::AltModifier);
  const auto showZoom = [&] {
    setStatus(QStringLiteral("Zoom %1% · wheel scrolls · Ctrl+wheel zooms · "
                             "arrows and middle-drag pan · Shift+wheel goes "
                             "sideways · Ctrl+0 fits")
                  .arg(qRound(viewZoom_ *
                              (baseImageRect().width() /
                               std::max<qreal>(canvasRect_.width(), 1)) *
                              100)));
  };
  // One notch is one step; a touchpad's finer increments are a fraction of
  // one, so a swipe glides instead of leaping a quarter at a time.
  const auto zoomByNotch = [&](const QPointF &focus) {
    const qreal steps = std::clamp(qreal(notch) / 120.0, -1.0, 1.0);
    setViewZoom(viewZoom_ * std::pow(1.25, steps), focus);
    showZoom();
  };
  if (modifiers.testFlag(Qt::ControlModifier)) {
    zoomByNotch(event->position());
    event->accept();
    return;
  }
  // Pan by the actual delta on both axes: a touchpad's sideways swipe arrives
  // on x, and its fine increments must not each jump a step. Inert at fit.
  const QPointF scrollDelta(
      pixel.x() != 0 ? qreal(pixel.x()) : angle.x() * 0.75,
      pixel.y() != 0 ? qreal(pixel.y()) : angle.y() * 0.75);
  // Shift+wheel, or Alt+wheel, goes sideways across a wide stitch: the
  // classic mapping of a vertical wheel to horizontal scrolling.
  if (modifiers.testFlag(Qt::ShiftModifier) ||
      (tool_ == Tool::Select && !layerSelected &&
       modifiers.testFlag(Qt::AltModifier))) {
    if (viewZoom_ > 1.0)
      panView(QPointF(scrollDelta.y() + scrollDelta.x(), 0));
    event->accept();
    return;
  }
  // A plain wheel scrolls a zoomed capture like a document. Where only the
  // horizontal axis overflows, the vertical wheel scrolls that one rather
  // than doing nothing.
  if (tool_ == Tool::Select && !layerSelected) {
    if (viewZoom_ > 1.0) {
      const QSizeF shown = baseImageRect().size() * viewZoom_;
      const bool verticalSlack = shown.height() > editViewportRect().height();
      const bool horizontalSlack = shown.width() > editViewportRect().width();
      QPointF pan = scrollDelta;
      if (!verticalSlack && horizontalSlack && pan.x() == 0.0)
        pan = QPointF(pan.y(), 0);
      panView(pan);
    }
    event->accept();
    return;
  }
  // A selected layer owns Alt+wheel too: its ring, its corners.
  if (layerSelected && modifiers.testFlag(Qt::AltModifier) &&
      adjustSelectedAnnotationRing(step)) {
    event->accept();
    update();
    return;
  }
  if (overLayer) {
    adjustSelectedAnnotation(step);
  } else if (tool_ == Tool::Text) {
    textSizeIndex_ = std::clamp(textSizeIndex_ + step, 0, 2);
    setStatus(QStringLiteral("%1 · size %2 · wheel changes size · Shift+T "
                             "cycles font")
                  .arg(annotationTextFontName(textFont_))
                  .arg(QString::fromLatin1(kTextSizeNames.at(
                      static_cast<std::size_t>(textSizeIndex_)))));
  } else if (tool_ == Tool::Freehand && !layerSelected &&
             modifiers.testFlag(Qt::AltModifier)) {
    freehandSmoothingLevel_ =
        std::clamp(freehandSmoothingLevel_ + step,
                   stroke::minimumSmoothingLevel,
                   stroke::maximumSmoothingLevel);
    setStatus(toolStatus());
  } else if (tool_ == Tool::Spotlight &&
             event->modifiers().testFlag(Qt::AltModifier)) {
    // Alt+wheel is the spotlight's secondary control: the ring around the
    // opening, down to none for a clean spotlight. Independent of the zoom,
    // so a plain highlight can keep a ring and a loupe can go without one.
    const int hoveredRing = hoveredSpotlightAt(event->position());
    const qreal nextBorder =
        std::clamp((hoveredRing >= 0 ? annotations_.at(hoveredRing).size
                                     : spotlightBorder_) +
                       step * 2.0,
                   0.0, 12.0);
    if (hoveredRing >= 0) {
      annotations_[hoveredRing].size = nextBorder;
      commitPatch({hoveredRing});
    }
    spotlightBorder_ = nextBorder;
    setStatus(hoveredRing >= 0
                  ? spotlightStatus(annotations_.at(hoveredRing).spotlightShape,
                                    annotations_.at(hoveredRing).magnification,
                                    nextBorder)
                  : spotlightStatus(spotlightShape_, spotlightMagnification_,
                                    nextBorder));
  } else if (tool_ == Tool::Spotlight) {
    const qreal delta = step > 0 ? 0.25 : -0.25;
    const int hovered = hoveredSpotlightAt(event->position());
    if (hovered >= 0) {
      Annotation &annotation = annotations_[hovered];
      annotation.magnification =
          std::clamp(annotation.magnification + delta, 1.0, 4.0);
      spotlightMagnification_ = annotation.magnification;
      setStatus(spotlightStatus(annotation.spotlightShape,
                                annotation.magnification, annotation.size));
      commitPatch({hovered});
    } else {
      spotlightMagnification_ =
          std::clamp(spotlightMagnification_ + delta, 1.0, 4.0);
      setStatus(spotlightStatus(spotlightShape_, spotlightMagnification_,
                                spotlightBorder_));
    }
  } else if (tool_ == Tool::Rectangle &&
             event->modifiers().testFlag(Qt::AltModifier)) {
    // Alt+wheel is the rectangle's secondary control: corner rounding.
    cornerRadius_ = std::clamp(cornerRadius_ + step * kCornerRadiusStep, 0.0,
                               kMaximumCornerRadius);
    setStatus(QStringLiteral("Rectangle · %1 · Alt+wheel adjusts")
                  .arg(cornerName(cornerRadius_)));
  } else if (tool_ == Tool::Arrow || tool_ == Tool::Line ||
             tool_ == Tool::Freehand || tool_ == Tool::Highlighter ||
             tool_ == Tool::Marker || tool_ == Tool::Rectangle ||
             tool_ == Tool::Ellipse) {
    annotationSize_ = std::clamp(annotationSize_ + step, 2.0, 12.0);
    setStatus(tool_ == Tool::Highlighter
                  ? highlighterStatus()
                  : QStringLiteral("Size %1 · mouse wheel changes size")
                        .arg(qRound(annotationSize_)));
  } else {
    QWidget::wheelEvent(event);
    return;
  }
  event->accept();
  update();
}

void CaptureEditor::updatePointerCursor() {
  const auto applyCursor = [this](Qt::CursorShape shape) {
    // Avoid re-submitting the same cursor surface to Wayland for every mouse
    // sample. High-polling-rate mice can otherwise spend measurable UI-thread
    // time repeating a compositor request whose visible result is unchanged.
    if (cursor().shape() != shape)
      setCursor(shape);
  };
  const auto clearHighlighterPreview = [this] {
    highlighterPreview_.reset();
    highlighterPreviewPoint_.reset();
    pendingHighlighterProbePoint_.reset();
    ++highlighterProbeGeneration_; // invalidate an in-flight image probe
  };

  if (phase_ == Phase::Export) {
    clearHighlighterPreview();
    applyCursor(Qt::WaitCursor);
    return;
  }
  if (phase_ == Phase::Select) {
    clearHighlighterPreview();
    const bool pointing =
        windowMode_ || (recentsOpen_ && recentAt(cursor_) >= 0);
    applyCursor(pointing ? Qt::PointingHandCursor
                         : recentsOpen_ ? Qt::ArrowCursor : Qt::CrossCursor);
    return;
  }
  if (liftState_ == LiftState::Working || editLiftUp()) {
    clearHighlighterPreview();
    applyCursor(editLiftUp() && liftActionAt(cursor_) != LiftAction::None
                    ? Qt::PointingHandCursor
                    : Qt::ArrowCursor);
    return;
  }
  // The arrow tip, tail, or bend (and a line's endpoint) is the placement
  // cue during its drag. Keep the pointer out of the way until release.
  if (draggingPointHandle()) {
    clearHighlighterPreview();
    applyCursor(Qt::BlankCursor);
    return;
  }
  if (scrollPillRect().contains(cursor_)) {
    clearHighlighterPreview();
    applyCursor(Qt::PointingHandCursor);
    return;
  }
  if ((colorPaletteOpen_ && colorPaletteRect().contains(cursor_)) ||
      (customColorPickerOpen_ && customColorPanelRect().contains(cursor_)) ||
      (shapeMenuOpen_ && shapeMenuRect().contains(cursor_))) {
    clearHighlighterPreview();
    applyCursor(Qt::PointingHandCursor);
    return;
  }
  if (textSizeMenuOpen_ && !colorPaletteOpen_ && !customColorPickerOpen_ &&
      textSizePanelRect().contains(cursor_)) {
    clearHighlighterPreview();
    applyCursor(Qt::PointingHandCursor);
    return;
  }
  for (const ToolbarButton &button : toolbarButtons()) {
    if (button.rect.contains(cursor_)) {
      clearHighlighterPreview();
      applyCursor(Qt::PointingHandCursor);
      return;
    }
  }
  const bool resizing = dragging_ && isLayerResize(interaction_);
  const Interaction hoverHandle =
      !dragging_ ? pointerHandle() : Interaction::None;
  if (resizing || hoverHandle != Interaction::None) {
    clearHighlighterPreview();
    applyCursor(handleCursorShape(resizing ? interaction_ : hoverHandle));
    return;
  }
  if (tool_ == Tool::Select) {
    clearHighlighterPreview();
    int cropHandle =
        selectedAnnotations_.isEmpty() ? cropHandleAt(cursor_) : -1;
    if (dragging_ && interaction_ >= Interaction::CropTopLeft) {
      cropHandle = static_cast<int>(interaction_) -
                   static_cast<int>(Interaction::CropTopLeft);
    }
    if (cropHandle == 0 || cropHandle == 4)
      applyCursor(Qt::SizeFDiagCursor);
    else if (cropHandle == 2 || cropHandle == 6)
      applyCursor(Qt::SizeBDiagCursor);
    else if (cropHandle == 1 || cropHandle == 5)
      applyCursor(Qt::SizeVerCursor);
    else if (cropHandle == 3 || cropHandle == 7)
      applyCursor(Qt::SizeHorCursor);
    else
      applyCursor(Qt::ArrowCursor);
  } else if (interaction_ == Interaction::Move && dragging_) {
    clearHighlighterPreview();
    applyCursor(Qt::SizeAllCursor);
  } else if (!dragging_ && pointerGrabsLayer()) {
    clearHighlighterPreview();
    // An I-beam over committed text reads as edit, although the click moves it.
    applyCursor(Qt::SizeAllCursor);
  } else if (!dragging_ && !canStartAnnotationAt(cursor_)) {
    clearHighlighterPreview();
    applyCursor(Qt::ArrowCursor);
  } else if (tool_ == Tool::Marker) {
    clearHighlighterPreview();
    applyCursor(Qt::PointingHandCursor);
  } else if (tool_ == Tool::Text) {
    clearHighlighterPreview();
    applyCursor(Qt::IBeamCursor);
  } else if (tool_ == Tool::Cut) {
    clearHighlighterPreview();
    applyCursor(Qt::CrossCursor);
  } else if (tool_ == Tool::Highlighter) {
    if (highlighterMode_ == HighlighterMode::Snap) {
      if (dragging_) {
        highlighterPreview_ = highlighterLock_;
        highlighterPreviewPoint_.reset();
      } else if (editViewportRect().contains(cursor_) &&
                 sourceFrameWidgetRect().contains(cursor_)) {
        scheduleHighlighterProbe(toUnclampedAnnotationPoint(cursor_));
      } else {
        clearHighlighterPreview();
      }
    } else {
      clearHighlighterPreview();
    }
    // The measured I-beam is painted by the overlay; no image analysis runs
    // in this input handler.
    applyCursor(highlighterPreview_ ? Qt::BlankCursor : Qt::CrossCursor);
  } else {
    clearHighlighterPreview();
    applyCursor(Qt::CrossCursor);
  }
}

void CaptureEditor::refreshComposedCapture() {
  capture_.source = composeSource(pristineSource_, cuts_, subjects_);
  capture_.previewSize = composedLogicalSize(pristineLogicalSize_, cuts_);
  backdropKey_ = 0;           // force backdrop pixmap rebuild
  redactionBaseStale_ = true; // force redaction layer rebuild
  update();
}

void CaptureEditor::refreshBackdropCache() {
  const qreal ratio = devicePixelRatioF();
  const QSize deviceSize = (QSizeF(size()) * ratio).toSize();
  const qint64 sourceKey = capture_.source.cacheKey();
  const QColor scrim = chromeAlpha(chromeTheme().scrim, kBackdropDim);
  if (deviceSize.isEmpty()) {
    dimmedBackdrop_ = {};
    backdropSize_ = {};
    return;
  }
  if (!dimmedBackdrop_.isNull() && backdropSize_ == deviceSize &&
      backdropKey_ == sourceKey && backdropScrim_ == scrim &&
      qFuzzyCompare(backdropRatio_, ratio))
    return;

  StartupTimingScope timing("rebuild dimmed backdrop cache");
  backdropSize_ = deviceSize;
  backdropRatio_ = ratio;
  backdropKey_ = sourceKey;
  backdropScrim_ = scrim;
  dimmedBackdrop_ = QPixmap(deviceSize);
  dimmedBackdrop_.setDevicePixelRatio(ratio);
  {
    QPainter cache(&dimmedBackdrop_);
    cache.setRenderHint(QPainter::SmoothPixmapTransform,
                        deviceSize != capture_.source.size());
    cache.setCompositionMode(QPainter::CompositionMode_Source);
    {
      StartupTimingScope drawTiming("draw source into backdrop cache");
      cache.drawImage(QRectF(QPointF(), QSizeF(deviceSize) / ratio),
                      capture_.source);
    }
    cache.setCompositionMode(QPainter::CompositionMode_SourceOver);
    {
      StartupTimingScope dimTiming("dim backdrop cache");
      cache.fillRect(QRectF(QPointF(), QSizeF(deviceSize) / ratio),
                     scrim);
    }
  }
}

bool CaptureEditor::hasLiveScreen() const {
  return captureMode_ != CaptureMode::File && !liveMonitor_.name.isEmpty();
}

void CaptureEditor::setScrollMode(bool enabled) {
  smartMode_ = false;
  scrollMode_ = enabled;
  if (enabled)
    windowMode_ = false;
  dragging_ = false;
  selection_ = {};
  hoveredWindow_ = -1;
  setStatus(enabled ? QStringLiteral("Drag to select a scrolling region · the "
                                     "page inside stays live")
                    : QStringLiteral("Drag to select an area"));
  updatePointerCursor();
  update();
}

void CaptureEditor::commitRegion(const QRectF &region,
                                 const QString &editStatus) {
  smartMode_ = false;
  selection_ = region;
  if (scrollMode_) {
    startScrollCapture(region.toRect());
    return;
  }
  editedMode_ = CaptureMode::Region;
  enterSelectedCapture(editStatus);
}

void CaptureEditor::startScrollCapture(const QRect &region) {
  if (scrollPanel_ || liveMonitor_.name.isEmpty())
    return;
  phase_ = Phase::Select;
  scrollMode_ = true;
  windowMode_ = false;
  dragging_ = false;
  selection_ = {};
  auto *panel = new ScrollCapturePanel(liveMonitor_, layer_, this);
  scrollPanel_ = panel;
  connect(panel, &ScrollCapturePanel::stitched, this,
          [this](const QImage &image) {
            endScrollCapture();
            adoptStitched(image);
          });
  connect(panel, &ScrollCapturePanel::dismissed, this, [this] {
    endScrollCapture();
    setScrollMode(true);
  });
  panel->show();
  panel->raise();
  panel->setFocus(Qt::OtherFocusReason);
  panel->begin(region);
  update();
}

void CaptureEditor::endScrollCapture() {
  if (!scrollPanel_)
    return;
  // This runs from the panel's own signals (emitted inside its event
  // handlers), so the surface is handed back now but the object goes once
  // the stack has unwound.
  scrollPanel_->release();
  scrollPanel_->deleteLater();
  scrollPanel_ = nullptr;
  setFocus(Qt::OtherFocusReason);
  updatePointerCursor();
  update();
}

void CaptureEditor::adoptStitched(const QImage &image) {
  qInfo().noquote() << QStringLiteral("scroll: editing stitched %1x%2")
                           .arg(image.width())
                           .arg(image.height());
  if (image.isNull()) {
    setScrollMode(true);
    return;
  }
  const bool veryLong = image.width() > stitch::kWidelyOpenableEdge ||
                        image.height() > stitch::kWidelyOpenableEdge;
  // Stitching produces native pixels; retain the monitor's logical size
  // through the same document metadata used when reopening a pinned capture.
  OperationLog log;
  log.previewSize = (QSizeF(image.size()) / std::max<qreal>(1.0, liveMonitor_.scale)).toSize();
  adoptImage(image, std::move(log), CaptureMode::Scroll,
             veryLong
                 ? QStringLiteral("Very long capture (%1 × %2) · edits and "
                                  "saves here as usual, but many apps cannot "
                                  "open images this large · crop it if you "
                                  "need it elsewhere")
                       .arg(image.width())
                       .arg(image.height())
                 : QStringLiteral("Scroll capture stitched · Select moves "
                                  "layers · Ctrl+wheel zooms · outer handles "
                                  "crop"));
}

void CaptureEditor::startLift(const QPointF &point) {
  if (capture_.source.isNull() || capture_.previewSize.isEmpty())
    return;
  liftHoldTimer_.stop();
  liftNoticeTimer_.stop();
  liftNotice_.clear();
  liftPoint_ = point;
  liftPressSpent_ = true;
  liftState_ = LiftState::Working;
  // The press was the start of a marquee; it is a lift now.
  marqueeSelecting_ = false;
  marqueeRect_ = {};
  selectedAnnotation_ = -1;
  selectedAnnotations_.clear();
  liftPixels_ = capturePixels(capture_, selection_);
  liftPictureSize_ = liftPixels_.size();
  // Those are whole pixels, up to one past the crop on each side.
  const QRectF crop = sourceRect(selection_);
  const QRectF shown = sourceFrameWidgetRect();
  const qreal scaleX = shown.width() / std::max(crop.width(), 0.001);
  const qreal scaleY = shown.height() / std::max(crop.height(), 0.001);
  liftView_ = QRectF(shown.left() + (liftPixels_.left() - crop.left()) * scaleX,
                     shown.top() + (liftPixels_.top() - crop.top()) * scaleY,
                     liftPixels_.width() * scaleX, liftPixels_.height() * scaleY);
  readEditAhead();
  if (liftCancel_)
    liftCancel_->store(true);
  liftCancel_ = std::make_shared<std::atomic_bool>(false);
  // The reading still going: the lift runs from it once done.
  liftWaitsForReading_ = readAhead_ && !readAheadWatcher_.isFinished();
  if (!liftWaitsForReading_)
    runLift();
  // Nothing is said while it reads: the patch of light at the press is
  // the sign, and Esc still stops it.
  setStatus({});
  liftClock_.start();
  liftBreathTimer_.start(16);
  updatePointerCursor();
  update();
}

void CaptureEditor::runLift() {
  const QPointF point = liftPoint_;
  const QSize picture = liftPictureSize_;
  if (picture.isEmpty() || liftView_.isEmpty()) {
    cancelLift();
    return;
  }
  const QPointF at((point.x() - liftView_.left()) * picture.width() / liftView_.width(),
                   (point.y() - liftView_.top()) * picture.height() / liftView_.height());
  const QPoint pixel(std::clamp(qFloor(at.x()), 0, picture.width() - 1),
                     std::clamp(qFloor(at.y()), 0, picture.height() - 1));
  const qreal density = picture.width() / liftView_.width();
  // The front's turn comes from the press, as Omaview's does, so a press
  // lifts the same way twice and two presses don't look alike.
  const qreal turn =
      2.0 * std::numbers::pi *
      std::fmod(std::abs(std::sin(point.x() / std::max(1, width()) * 12.9898 +
                                  point.y() / std::max(1, height()) * 78.233) *
                         43758.5453),
                1.0);
  const qreal shadowSigma = kLiftShadowSigma * std::min<qreal>(width(), liftView_.width());
  const QRectF view = liftView_;
  const qreal dpr = devicePixelRatioF();
  // The picture encoded once, and its reading: the very bytes the reading is
  // of go to the lift.
  LiftReadAheadResult ahead;
  if (readAhead_ && readAheadWatcher_.isFinished() &&
      readAheadWatcher_.future().resultCount() > 0)
    ahead = readAheadWatcher_.result();
  const QString reading =
      ahead.reading.outcome == LiftReading::Outcome::Ready ? ahead.path : QString();
  liftWatcher_.setFuture(QtConcurrent::run(
      [capture = capture_, selection = selection_, annotations = annotations_,
       picture, pixel, density, turn, shadowSigma, view, dpr,
       frame = ahead.frame, reading, cancel = liftCancel_] {
        LiftJob job;
        if (cancel->load()) {
          job.lift.outcome = SubjectLift::Outcome::Cancelled;
          return job;
        }
        job.lift = liftSubject(
            !frame.png.isEmpty() ? frame
                                 : encodeLiftFrame(redactedCrop(capture, selection, annotations)),
            pixel, *cancel, reading);
        if (job.lift.outcome != SubjectLift::Outcome::Lifted || cancel->load())
          return job;
        job.light = liftLight(job.lift.cutout, density,
                              QPointF(pixel - job.lift.bounds.topLeft()) + QPointF(0.5, 0.5),
                              turn, shadowSigma);
        job.rest = liftRestFor(job.lift, job.light, picture, view, dpr);
        return job;
      }));
}

void CaptureEditor::cancelLift() {
  liftHoldTimer_.stop();
  liftWaitsForReading_ = false;
  liftBreathTimer_.stop();
  liftAnimTimer_.stop();
  liftNoticeTimer_.stop();
  liftNotice_.clear();
  if (liftCancel_)
    liftCancel_->store(true);
  liftState_ = LiftState::Idle;
  liftJob_ = {};
  liftRun_ = {};
  liftPressSpent_ = true;
  dragging_ = false;
  setStatus(toolStatus());
  updatePointerCursor();
  update();
}

void CaptureEditor::dropReadAhead() {
  if (!readAhead_)
    return;
  // Kills omalift if it is still reading; whichever of this and its worker
  // ends last takes the file away.
  readAhead_->cancel.store(true);
  if (readAhead_->released.exchange(true))
    removeLiftScratch(readAhead_->directory);
  readAhead_.reset();
  editReading_.reset();
}

void CaptureEditor::readEditAhead() {
  EditReading wanted{capture_.source.cacheKey(), selection_, {}};
  for (const Annotation &annotation : annotations_) {
    if (annotationLayer(annotation.kind) == AnnotationLayer::Redaction)
      wanted.redactions.push_back(annotation);
  }
  if (readAhead_ && editReading_ == wanted)
    return;
  dropReadAhead();
  editReading_ = wanted;
  auto ahead = std::make_shared<LiftReadAhead>();
  readAhead_ = ahead;
  readAheadWatcher_.setFuture(QtConcurrent::run(
      [ahead, capture = capture_, selection = selection_, redactions = wanted.redactions] {
        // Readings an editor that crashed or was killed left behind go first.
        sweepLiftScratch();
        LiftReadAheadResult result;
        result.reading.outcome = LiftReading::Outcome::Cancelled;
        if (!ahead->cancel.load()) {
          ahead->directory = createLiftScratch();
          // Encoded once, and the same bytes go to the lift.
          result.frame = encodeLiftFrame(redactedCrop(capture, selection, redactions));
        }
        if (!ahead->cancel.load() && !ahead->directory.isEmpty()) {
          result.path = QDir(ahead->directory).filePath(QStringLiteral("reading"));
          result.reading = saveLiftReading(result.frame, result.path, ahead->cancel);
        }
        if (ahead->released.exchange(true))
          removeLiftScratch(ahead->directory);
        return result;
      }));
}

bool CaptureEditor::editLiftUp() const {
  return phase_ == Phase::Edit && liftState_ == LiftState::Landed;
}

void CaptureEditor::armEditLift() {
  // Only a press on the picture itself: a layer under it is moved instead.
  if (!liftAvailable_ || !sourceFrameWidgetRect().contains(cursor_))
    return;
  liftState_ = LiftState::Holding;
  liftPoint_ = cursor_;
  liftHoldTimer_.start();
}

void CaptureEditor::disarmLift() {
  if (liftState_ != LiftState::Holding)
    return;
  liftHoldTimer_.stop();
  liftState_ = LiftState::Idle;
}

void CaptureEditor::copyLift() {
  if (!editLiftUp())
    return;
  QImage cutout = liftJob_.lift.cutout;
  const QSizeF logical(
      cutout.width() * capture_.previewSize.width() / qreal(capture_.source.width()),
      cutout.height() * capture_.previewSize.height() / qreal(capture_.source.height()));
  setPngLogicalSize(cutout, logical.toSize().expandedTo(QSize(1, 1)));
  cancelLift();
  // The last thing asked for is what is copied.
  pendingClipboardHex_.clear();
  pendingClipboardSubject_ = std::move(cutout);
  setStatus(QStringLiteral("Copying subject…"));
  startPendingClipboardCopy();
}

void CaptureEditor::removeLiftBackground() {
  if (!editLiftUp())
    return;
  const SubjectLift &lift = liftJob_.lift;
  Operation op;
  op.type = Operation::Type::Subject;
  op.subject.mask = lift.mask;
  op.subject.at = liftPixels_.topLeft() + lift.bounds.topLeft();
  const qreal scaleX =
      capture_.previewSize.width() / static_cast<qreal>(capture_.source.width());
  const qreal scaleY =
      capture_.previewSize.height() / static_cast<qreal>(capture_.source.height());
  op.crop = QRectF(op.subject.at.x() * scaleX, op.subject.at.y() * scaleY,
                   lift.bounds.width() * scaleX, lift.bounds.height() * scaleY);
  cancelLift();
  commitOp(std::move(op));
  viewZoom_ = 1.0;
  viewOffset_ = {};
  setStatus(QStringLiteral("Background removed · B adds a backdrop · Ctrl+Z undoes"));
  updatePointerCursor();
  update();
}

QRectF CaptureEditor::liftPillRect(LiftAction action) const {
  // Copy and Remove background in one pill, placed as Omaview's: just below and after the
  // pointer's tip, turned to the other side or above where it would leave
  // the picture's part of the window.
  const QFontMetricsF metrics(chromeFont(13));
  const qreal copy = metrics.horizontalAdvance(QStringLiteral("Copy")) + 49.0;
  const qreal remove = metrics.horizontalAdvance(QStringLiteral("Remove background")) + 49.0;
  const QSizeF size(copy + 1.0 + remove, kLiftPillHeight);
  const QRectF room = editViewportRect().adjusted(kLiftPillMargin, kLiftPillMargin,
                                                  -kLiftPillMargin, -kLiftPillMargin);
  qreal x = liftPoint_.x() + 14.0;
  if (x + size.width() > room.right())
    x = liftPoint_.x() - 14.0 - size.width();
  qreal y = liftPoint_.y() + 22.0;
  if (y + size.height() > room.bottom())
    y = liftPoint_.y() - 10.0 - size.height();
  x = std::max(room.left(), std::min(room.right() - size.width(), x));
  y = std::max(room.top(), std::min(room.bottom() - size.height(), y));
  const QRectF pill(QPointF(std::round(x), std::round(y)), size);
  switch (action) {
  case LiftAction::Copy:
    return {pill.topLeft(), QSizeF(copy, pill.height())};
  case LiftAction::RemoveBackground:
    return {pill.left() + copy + 1.0, pill.top(), remove, pill.height()};
  case LiftAction::None:
    break;
  }
  return pill;
}

CaptureEditor::LiftAction CaptureEditor::liftActionAt(const QPointF &point) const {
  // Not before it has come in: a hand letting go can't press what it has
  // not seen.
  if (!editLiftUp() || liftClock_.elapsed() < kLiftRunMs)
    return LiftAction::None;
  for (const LiftAction action : {LiftAction::Copy, LiftAction::RemoveBackground}) {
    if (liftPillRect(action).contains(point))
      return action;
  }
  return LiftAction::None;
}

void CaptureEditor::paintLiftPill(QPainter &painter) const {
  const qreal in = std::clamp(
      (liftClock_.elapsed() - kLiftRunMs) / static_cast<qreal>(kLiftEaseMs), 0.0, 1.0);
  if (in <= 0.0)
    return;
  const ChromeTheme &theme = chromeTheme();
  const QRectF pill = liftPillRect();
  const LiftAction hot = liftActionAt(cursor_);
  painter.save();
  painter.setOpacity(in);
  // Opaque, with a ring in the text's colour, so it reads over any picture.
  painter.setPen(QPen(chromeAlpha(theme.foreground, 90), 1));
  painter.setBrush(theme.surface);
  painter.drawRoundedRect(pill, 8, 8);
  painter.setFont(chromeFont(13));
  const auto part = [&](LiftAction action, const QString &icon, const QString &label) {
    const QRectF area = liftPillRect(action);
    if (hot == action) {
      QColor lit = theme.buttonHover;
      lit.setAlpha(255);
      painter.setPen(Qt::NoPen);
      painter.setBrush(lit);
      painter.drawRoundedRect(area.adjusted(3, 3, -3, -3), 5, 5);
    }
    // drawToolbarIcon draws on a 24 px grid; 14 px here, as Omaview's.
    painter.save();
    painter.translate(area.left() + 12.0, area.center().y() - 9.0);
    painter.scale(18.0 / 24.0, 18.0 / 24.0);
    drawToolbarIcon(painter, QRectF(0, 0, 24, 24), icon, {}, theme.foreground);
    painter.restore();
    painter.setPen(theme.foreground);
    painter.drawText(area.adjusted(36, 0, 0, 0), Qt::AlignVCenter | Qt::AlignLeft, label);
  };
  part(LiftAction::Copy, QStringLiteral("copy"), QStringLiteral("Copy"));
  part(LiftAction::RemoveBackground, QStringLiteral("remove-background"), QStringLiteral("Remove background"));
  const qreal divider = liftPillRect(LiftAction::RemoveBackground).left() - 0.5;
  painter.setPen(QPen(chromeAlpha(theme.foreground, 90), 1));
  painter.drawLine(QPointF(divider, pill.center().y() - 8),
                   QPointF(divider, pill.center().y() + 8));
  painter.restore();
}

void CaptureEditor::paintEditLift(QPainter &painter) {
  if (liftState_ == LiftState::Idle || liftState_ == LiftState::Holding)
    return;
  painter.save();
  painter.setClipRect(editViewportRect(), Qt::IntersectClip);
  if (liftState_ == LiftState::Landed) {
    const qreal t = std::min<qreal>(1.0, liftClock_.elapsed() / static_cast<qreal>(kLiftRiseMs));
    painter.setOpacity(kLiftDim * std::sin(t * std::numbers::pi / 2.0));
    painter.fillRect(sourceFrameWidgetRect(), Qt::black);
    painter.setOpacity(1.0);
  }
  paintLift(painter);
  painter.restore();
  if (liftState_ == LiftState::Landed)
    paintLiftPill(painter);
}

void CaptureEditor::landLift() {
  liftState_ = LiftState::Landed;
  liftBreathTimer_.stop();
  liftClock_.start();
  renderLiftRun(0.0);
  liftAnimTimer_.start(16);
  // It stays up until something is done with it.
  setStatus(QStringLiteral("Subject lifted · Ctrl+C copies it · Esc puts it back"));
  updatePointerCursor();
  update();
}

QRect CaptureEditor::liftSignRect() const {
  // What paintLift says by the pointer when nothing stands out, with its
  // border.
  if (liftNotice_.isEmpty())
    return {};
  const QFontMetrics metrics(chromeMonoFont(12, true), this);
  return measureBadgeRect(rect(), liftPoint_, liftNotice_, metrics)
             .toAlignedRect()
             .adjusted(-2, -2, 2, 2) &
         rect();
}

QRect CaptureEditor::liftPatchRect() const {
  const qreal reach = kLiftPatchReach + 2.0;
  return QRectF(liftPoint_ - QPointF(reach, reach), QSizeF(2 * reach, 2 * reach))
             .toAlignedRect() &
         rect();
}

void CaptureEditor::paintLiftPatch(QPainter &painter, qreal opacity) const {
  // A soft patch of light under the press, where the band will be born,
  // breathing slowly: not a ring or a spinner, the light the band is made
  // of, gathered before it runs. Its breath moves only its opacity and
  // scale, a step every 100 ms.
  const qint64 elapsed = liftState_ == LiftState::Working ? liftClock_.elapsed() : 0;
  const int step = static_cast<int>(elapsed / kLiftBreathStepMs) % kLiftBreathSteps;
  const qreal breath =
      0.775 + 0.225 * std::cos(2.0 * std::numbers::pi * step / kLiftBreathSteps);
  const qreal reach = kLiftPatchReach * (0.9 + 0.1 * breath);
  QRadialGradient gradient(liftPoint_, reach);
  gradient.setColorAt(0.0, QColor::fromRgbF(1, 1, 1, 0.34));
  gradient.setColorAt(0.35, QColor::fromRgbF(1, 1, 1, 0.2));
  gradient.setColorAt(0.7, QColor::fromRgbF(1, 1, 1, 0.06));
  gradient.setColorAt(1.0, QColor::fromRgbF(1, 1, 1, 0.0));
  painter.save();
  painter.setRenderHint(QPainter::Antialiasing);
  painter.setOpacity(opacity * (0.55 + 0.45 * breath));
  painter.setPen(Qt::NoPen);
  painter.setBrush(gradient);
  painter.drawEllipse(liftPoint_, reach, reach);
  painter.restore();
}

qreal CaptureEditor::liftRaiseTo() const {
  return liftRaiseFor(liftJob_.lift.bounds, liftPictureSize_);
}

LiftFrame CaptureEditor::liftFrame(qreal rise) const {
  if (liftJob_.lift.cutout.isNull())
    return {};
  return liftFrameFor(liftJob_.lift.bounds, liftJob_.light, liftPictureSize_,
                      liftView_, rise);
}

QRectF CaptureEditor::liftPaintedRect() const {
  const LiftFrame low = liftFrame(1.0);
  const LiftFrame high = liftFrame(liftRaiseTo());
  QRectF painted = low.grid | low.shadow | high.grid | high.shadow;
  // The patch going out under the band.
  if (liftState_ == LiftState::Landed && liftClock_.elapsed() < kLiftPatchOutMs + 20)
    painted |= QRectF(liftPatchRect());
  if (editLiftUp())
    painted |= liftPillRect();
  return painted.adjusted(-2, -2, 2, 2);
}

void CaptureEditor::renderLiftRun(qreal progress) {
  const LiftLight &light = liftJob_.light;
  const int width = light.size.width();
  const int height = light.size.height();
  if (light.run.size() != static_cast<size_t>(width) * height || light.run.empty()) {
    liftRun_ = {};
    return;
  }
  if (liftRun_.size() != light.size)
    liftRun_ = QImage(light.size, QImage::Format_ARGB32_Premultiplied);
  const qreal reach = light.reach;
  const qreal front = progress * reach * kLiftRunPast;
  const auto strength = static_cast<float>(liftRunStrength(progress));
  // The band depends on a pixel only through its distance from the press:
  // worked out once per step of that distance, it is then looked up.
  std::array<float, kLiftRunSteps> band{};
  std::array<float, kLiftRunSteps> edge{};
  int lit = kLiftRunSteps;
  int last = -1;
  for (int k = 0; k < kLiftRunSteps && strength > 0.0F; ++k) {
    const qreal b = liftBandAt(front - k * light.step, reach, front);
    band[static_cast<size_t>(k)] = static_cast<float>(b) / 255.0F;
    // The edge lit only where the band's front is, barely in its glow.
    edge[static_cast<size_t>(k)] = static_cast<float>(smoothstep(0.15, 0.6, b)) / 255.0F;
    if (b > 0.0) {
      lit = std::min(lit, k);
      last = k;
    }
  }
  for (int y = 0; y < height; ++y) {
    auto *row = reinterpret_cast<QRgb *>(liftRun_.scanLine(y));
    const auto [first, end] = light.rows[static_cast<size_t>(y)];
    if (first > last || end < lit) {
      std::fill_n(row, width, 0U);
      continue;
    }
    const quint32 *word = light.run.data() + static_cast<size_t>(y) * width;
    for (int x = 0; x < width; ++x) {
      // The band on the subject alone, and the edge where its front is.
      const quint32 w = word[x];
      const size_t at = w >> 16;
      const float e = static_cast<float>(w & 0xff) * edge[at];
      const float b = static_cast<float>((w >> 8) & 0xff) * band[at];
      const auto a = static_cast<quint32>(qRound(255.0F * strength * (e + b * (1.0F - e))));
      row[x] = a << 24 | a << 16 | a << 8 | a;
    }
  }
}

void CaptureEditor::paintLift(QPainter &painter) {
  if (liftState_ == LiftState::Nothing) {
    drawMeasureBadge(painter, rect(), liftPoint_, liftNotice_);
    return;
  }
  if (liftState_ == LiftState::Working) {
    const qreal in = std::min<qreal>(
        1.0, liftClock_.elapsed() / static_cast<qreal>(kLiftPatchInMs));
    paintLiftPatch(painter, 1.0 - (1.0 - in) * (1.0 - in));
    return;
  }
  const LiftRest &rest = liftJob_.rest;
  if (liftState_ != LiftState::Landed || rest.cutout.isNull())
    return;
  const qint64 elapsed = liftClock_.elapsed();
  // The patch goes out under the band, so the light only ever moves out.
  if (elapsed < kLiftPatchOutMs) {
    const qreal t = elapsed / static_cast<qreal>(kLiftPatchOutMs);
    paintLiftPatch(painter, (1.0 - t) * (1.0 - t));
  }
  // The subject rises about its middle over a quarter second, easing out,
  // over a soft shadow that comes with it; it comes up out of the dimmed
  // picture as the band's light reaches across it. Its layers were scaled for rest on
  // the worker: while it rises they are drawn a little smaller, then as they
  // are.
  const qreal riseT = std::min<qreal>(1.0, elapsed / static_cast<qreal>(kLiftRiseMs));
  const qreal risen = std::sin(riseT * std::numbers::pi / 2.0);
  const bool rising = riseT < 1.0;
  const LiftFrame frame =
      rising ? liftFrame(1.0 + (liftRaiseTo() - 1.0) * risen) : rest.frame;
  const qreal progress =
      std::min<qreal>(1.0, elapsed / static_cast<qreal>(kLiftRunMs));
  painter.save();
  painter.setRenderHint(QPainter::SmoothPixmapTransform);
  painter.setOpacity(kLiftShadowOpacity * risen);
  painter.drawImage(frame.shadow, rest.shadow);
  painter.setRenderHint(QPainter::SmoothPixmapTransform, rising);
  painter.setOpacity(std::min<qreal>(1.0, progress / 0.25));
  painter.drawImage(frame.cutout, rest.cutout);
  painter.setOpacity(1.0);
  if (!liftRun_.isNull() && progress < 1.0) {
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    painter.drawImage(frame.grid, liftRun_);
  }
  // At rest, the soft light on its edge comes in.
  if (elapsed > kLiftRunMs) {
    painter.setRenderHint(QPainter::SmoothPixmapTransform, false);
    painter.setOpacity(std::min<qreal>(
        1.0, (elapsed - kLiftRunMs) / static_cast<qreal>(kLiftEaseMs)));
    painter.drawImage(rest.frame.grid, rest.edge);
  }
  painter.restore();
}

void CaptureEditor::adoptImage(QImage image, OperationLog log, CaptureMode kind,
                               const QString &status) {
  // Another picture: the reading of the last one is of no use any more.
  dropReadAhead();
  // Another picture taken over (a reopened recent, a stitched scroll) while
  // omalift reads or a subject is up: its answer is of the last one, so it
  // is stopped.
  if (liftState_ != LiftState::Idle)
    cancelLift();
  pinDocument_.reset();
  recentId_ = log.recentId.isEmpty() ? QUuid::createUuid().toString(QUuid::Id128)
                                     : log.recentId;
  editingRecent_.reset();
  // The editor normally works on a region of the frozen screen. Here it is
  // handed an image instead (a stitched scroll, a shelved capture, a file)
  // and edits that: the image is the whole capture, at the scale its log was
  // written in, while retaining the live monitor identity for scroll capture.
  if (scrollPanel_)
    endScrollCapture();
  if (textEditing()) {
    textEditor_->clear();
    textEditor_->hide();
    textCaretTimer_.stop();
  }
  editingAnnotation_ = -1;
  dragging_ = false;
  interaction_ = Interaction::None;
  const MonitorInfo live = liveMonitor_;
  describeFileCapture(capture_, std::move(image), log);
  capture_.monitor.name = live.name;
  liveMonitor_ = live;
  pristineSource_ = capture_.source;
  pristineLogicalSize_ = capture_.previewSize;
  cuts_.clear();
  subjects_.clear();
  ops_ = std::move(log.ops);
  opIndex_ = std::clamp(log.index, 0, static_cast<int>(ops_.size()));
  nextAnnotationId_ = std::max<quint64>(log.nextId, 1);
  nextMarker_ = std::max(log.nextMarker, 1);
  redactionBaseStale_ = true;
  backdropKey_ = 0;
  scrollMode_ = false;
  smartMode_ = false;
  windowMode_ = false;
  hoveredWindow_ = -1;
  handedImage_ = true;
  editedMode_ = kind;
  selectedAnnotation_ = -1;
  selectedAnnotations_.clear();
  if (ops_.isEmpty())
    selection_ = QRectF(QPointF(), capture_.previewSize);
  else
    replayLog();
  // A fresh working document: the old snapshot belonged to the screen.
  snapshotPath_.clear();
  sourceWritten_ = false;
  enterSelectedCapture(status);
}

void CaptureEditor::returnToSelect() {
  pinDocument_.reset();
  editingRecent_.reset();
  recentId_ = QUuid::createUuid().toString(QUuid::Id128);
  if (textEditing()) {
    textEditor_->clear();
    textEditor_->hide();
    textCaretTimer_.stop();
  }
  editingAnnotation_ = -1;
  dragging_ = false;
  cutDragActive_ = false;
  marqueeSelecting_ = false;
  interaction_ = Interaction::None;
  colorPaletteOpen_ = false;
  customColorPickerOpen_ = false;
  shapeMenuOpen_ = false;
  textSizeMenuOpen_ = false;
  dismissOcrOverlay();
  // Everything edited derives from the op log; an empty log is the untouched
  // screen again.
  ops_.clear();
  opIndex_ = 0;
  replayLog();
  if (handedImage_) {
    // A stitched result is not the screen; take the monitor again so the
    // frozen backdrop behind the next selection is current.
    handedImage_ = false;
    capture_ = CaptureData();
    capture_.monitor = liveMonitor_;
    pristineSource_ = {};
    captureStarted_ = false;
    startCapture(CaptureMode::Region, true);
  }
  phase_ = Phase::Select;
  tool_ = Tool::Select;
  viewZoom_ = 1.0;
  viewOffset_ = {};
  selection_ = {};
  smartMode_ = false;
  windowMode_ = false;
  hoveredWindow_ = -1;
  redactionBaseStale_ = true;
  scheduleSnapshot();
  setStatus(QStringLiteral("Drag to select an area"));
  updatePointerCursor();
  update();
}

QRectF CaptureEditor::scrollPillRect() const {
  if (phase_ != Phase::Edit || !hasLiveScreen() || dragging_ ||
      capturePending_ || busy_)
    return {};
  const QRectF image = editImageRect();
  if (image.isEmpty())
    return {};
  QFont font(QStringLiteral("Noto Sans"));
  font.setPixelSize(11);
  font.setBold(true);
  const qreal width =
      QFontMetricsF(font).horizontalAdvance(QStringLiteral("SCROLL CAPTURE")) +
      28;
  constexpr qreal height = 22.0;
  // Just under the image, clear of the crop handles; inside the viewport if
  // the image reaches the bottom band.
  qreal y = image.bottom() + 14;
  if (y + height > this->height() - 60)
    y = image.bottom() - height - 10;
  return QRectF(image.center().x() - width / 2.0, y, width, height);
}

void CaptureEditor::loadRecents() {
  recentsLoading_ = true;
  recentsWatcher_.setFuture(
      QtConcurrent::run([] { return listRecentSnaps(true); }));
}

bool CaptureEditor::waitForRecents() {
  while (recentsLoading_) {
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    QThread::yieldCurrentThread();
  }
  return !recents_.isEmpty();
}

QVector<CaptureEditor::RecentCard>
CaptureEditor::recentCards(qreal fan) const {
  if (phase_ != Phase::Select || recentsHidden_ || recents_.isEmpty())
    return {};
  // Card 0 is the newest and sits on top of the stack; fanned, it is the
  // topmost of the column. Each keeps its own aspect inside the card box.
  QVector<QSizeF> sizes;
  qreal column = 0.0;
  for (const RecentSnap &snap : recents_) {
    QSizeF size(kRecentCardWidth, kRecentCardHeight);
    if (!snap.thumbnail.isNull()) {
      size = QSizeF(snap.thumbnail.size())
                 .scaled(kRecentCardWidth, kRecentCardHeight,
                         Qt::KeepAspectRatio);
      size.setWidth(std::max(size.width(), 36.0));
      size.setHeight(std::max(size.height(), 28.0));
    }
    sizes.push_back(size);
    column += size.height() + kRecentCardGap;
  }
  column -= kRecentCardGap;

  const qreal stackX = width() - kRecentEdgeMargin - kRecentCardWidth / 2.0;
  const qreal fanX = stackX - 8.0 * fan;
  const qreal stackY = height() / 2.0;
  // Column centred on the stack, kept clear of the legend at the top and the
  // status pill at the bottom.
  qreal top = stackY - column / 2.0;
  top = std::max(top, 170.0);
  top = std::min(top, std::max(170.0, height() - 70.0 - column));

  QVector<RecentCard> cards;
  qreal y = top;
  for (int index = 0; index < sizes.size(); ++index) {
    const QSizeF size = sizes.at(index);
    const QPointF stacked(stackX + index * 1.5, stackY + index * 3.0);
    const QPointF fanned(fanX, y + size.height() / 2.0);
    const QPointF centre = stacked + (fanned - stacked) * fan;
    RecentCard card;
    card.rect = QRectF(centre - QPointF(size.width() / 2.0, size.height() / 2.0),
                       size);
    card.rotation = stackCardTilt(index, fan);
    cards.push_back(card);
    y += size.height() + kRecentCardGap;
  }
  return cards;
}

QRectF CaptureEditor::recentsHotZone() const {
  const QVector<RecentCard> cards = recentCards(recentsOpen_ ? 1.0 : 0.0);
  if (cards.isEmpty())
    return {};
  QRectF zone = cards.constFirst().rect;
  for (const RecentCard &card : cards)
    zone = zone.united(card.rect);
  // Open, the zone reaches the screen edge and a little past the cards so
  // moving between them never folds the shelf; closed, it is tighter so the
  // crosshair can pass nearby without waking it.
  return recentsOpen_ ? QRectF(zone.left() - 28.0, zone.top() - 20.0,
                               width() - zone.left() + 28.0,
                               zone.height() + 40.0)
                      : zone.adjusted(-12.0, -22.0, 12.0, 26.0);
}

int CaptureEditor::recentAt(const QPointF &position) const {
  const QVector<RecentCard> cards = recentCards(1.0);
  for (int index = 0; index < cards.size(); ++index) {
    if (cards.at(index).rect.adjusted(-4.0, -kRecentCardGap / 2.0, 4.0,
                                      kRecentCardGap / 2.0)
            .contains(position))
      return index;
  }
  return -1;
}

QRectF CaptureEditor::recentCardRectForTest(int index) const {
  const QVector<RecentCard> cards = recentCards(recentsOpen_ ? 1.0 : 0.0);
  return index >= 0 && index < cards.size() ? cards.at(index).rect : QRectF();
}

void CaptureEditor::setRecentsOpen(bool open) {
  if (recentsOpen_ == open)
    return;
  recentsOpen_ = open;
  recentsFanFrom_ = recentsFan_;
  recentsAnimClock_.start();
  recentsAnimTimer_.start();
  if (!open)
    hoveredRecent_ = -1;
  update();
}

void CaptureEditor::trackRecentsHover() {
  if (recents_.isEmpty())
    return;
  setRecentsOpen(recentsHotZone().contains(cursor_));
  hoveredRecent_ = recentsOpen_ ? recentAt(cursor_) : -1;
}

namespace {
QString relativeAge(qint64 stampMs) {
  if (stampMs <= 0)
    return {};
  const qint64 seconds =
      std::max<qint64>(0, (QDateTime::currentMSecsSinceEpoch() - stampMs) /
                              1000);
  if (seconds < 60)
    return QStringLiteral("just now");
  if (seconds < 3600)
    return QStringLiteral("%1 min ago").arg(seconds / 60);
  if (seconds < 86400)
    return QStringLiteral("%1 h ago").arg(seconds / 3600);
  return QStringLiteral("%1 d ago").arg(seconds / 86400);
}
} // namespace

void CaptureEditor::paintRecents(QPainter &painter) {
  const QVector<RecentCard> cards = recentCards(recentsFan_);
  if (cards.isEmpty())
    return;
  painter.save();
  painter.setRenderHint(QPainter::Antialiasing);
  painter.setRenderHint(QPainter::SmoothPixmapTransform);
  // Bottom of the deck first so the newest lands on top.
  for (int index = cards.size() - 1; index >= 0; --index) {
    const RecentCard &card = cards.at(index);
    const bool hovered = recentsOpen_ && index == hoveredRecent_;
    const QImage &thumb = recents_.at(index).thumbnail;
    painter.save();
    painter.translate(card.rect.center());
    painter.rotate(card.rotation);
    if (hovered) {
      painter.scale(1.08, 1.08);
      painter.translate(-4.0, 0.0);
    }
    const QRectF local(-card.rect.width() / 2.0, -card.rect.height() / 2.0,
                       card.rect.width(), card.rect.height());
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(0, 0, 0, hovered ? 140 : 100));
    painter.drawRoundedRect(local.translated(0, 3).adjusted(-1, -1, 1, 1), 6,
                            6);
    QPainterPath clip;
    clip.addRoundedRect(local, 4, 4);
    painter.save();
    painter.setClipPath(clip);
    if (thumb.isNull())
      painter.fillRect(local, chromeTheme().surface);
    else
      painter.drawImage(local, thumb);
    // Cards beneath the top one are dimmed while stacked so the deck reads
    // as depth; fanned, every card shows at full strength.
    if (index > 0 && recentsFan_ < 1.0)
      painter.fillRect(local, QColor(0, 0, 0, static_cast<int>(
                                                  90 * (1.0 - recentsFan_))));
    painter.restore();
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(hovered ? chromeTheme().accent
                                : chromeAlpha(chromeTheme().foreground, 120),
                        hovered ? 2.0 : 1.0));
    painter.drawRoundedRect(local, 4, 4);
    painter.restore();

    if (hovered) {
      const QString age = relativeAge(recents_.at(index).stampMs);
      if (!age.isEmpty()) {
        QFont ageFont(QStringLiteral("Noto Sans"));
        ageFont.setPixelSize(10);
        ageFont.setBold(true);
        painter.setFont(ageFont);
        const QFontMetricsF metrics(ageFont);
        const qreal w = metrics.horizontalAdvance(age) + 12.0;
        const QRectF pill(card.rect.left() - 12.0 - w,
                          card.rect.center().y() - 9.0, w, 18.0);
        painter.setPen(Qt::NoPen);
        painter.setBrush(chromeTheme().surface);
        painter.drawRoundedRect(pill, 9, 9);
        painter.setPen(chromeAlpha(chromeTheme().foreground, 220));
        painter.drawText(pill, Qt::AlignCenter, age);
      }
    }
  }

  // Caption under the stack names it; under the fan it says what a click does.
  QFont captionFont(QStringLiteral("Noto Sans"));
  captionFont.setPixelSize(10);
  captionFont.setBold(true);
  captionFont.setLetterSpacing(QFont::AbsoluteSpacing, 0.8);
  painter.setFont(captionFont);
  const QString caption = recentsFan_ < 0.5 ? QStringLiteral("RECENT")
                                            : QStringLiteral("CLICK TO REOPEN");
  const qreal fade = std::abs(recentsFan_ - 0.5) * 2.0;
  painter.setPen(chromeAlpha(chromeTheme().foreground, static_cast<int>(150 * fade)));
  qreal bottom = cards.constFirst().rect.bottom();
  for (const RecentCard &card : cards)
    bottom = std::max(bottom, card.rect.bottom());
  const qreal captionCentreX = cards.constFirst().rect.center().x();
  painter.drawText(QRectF(captionCentreX - 80.0, bottom + 10.0, 160.0, 16.0),
                   Qt::AlignCenter, caption);
  painter.restore();
}

void CaptureEditor::reopenRecent(int index) {
  if (index < 0 || index >= recents_.size() || reopenPending_)
    return;
  // The earlier working document opens here, in place of a new capture:
  // same surface, layers still editable. Nothing was captured yet, so there
  // is no snapshot to clean up. A shelved capture can be a stitched scroll
  // result tens of megapixels large, so the decode runs on the worker pool
  // rather than blocking the click that asked for it.
  const RecentSnap recent = recents_.at(index);
  reopenPending_ = true;
  setRecentsOpen(false);
  setStatus(QStringLiteral("Opening…"));
  reopenWatcher_.setFuture(QtConcurrent::run([recent] {
    ReopenResult result;
    result.recent = recent;
    if (!result.image.load(recent.sourcePath)) {
      result.error = QStringLiteral("Could not load that capture");
      return result;
    }
    if (!recent.logPath.isEmpty() &&
        !loadOperationLog(recent.logPath, result.log, result.error))
      result.image = {};
    return result;
  }));
}

void CaptureEditor::completeReopenRecent(const ReopenResult &result) {
  reopenPending_ = false;
  if (result.image.isNull()) {
    setStatus(result.error.isEmpty()
                  ? QStringLiteral("Could not restore that capture")
                  : result.error);
    return;
  }
  // The shelf is always an edit action, even when this overlay normally
  // copies fresh captures straight into timed previews.
  quickOutputMode_ = QuickOutputMode::None;
  adoptImage(result.image, result.log, CaptureMode::Region,
             QStringLiteral("Reopened recent capture · Copy/Save to output"));
  editingRecent_ = result.recent;
}

void CaptureEditor::selectFullscreen() {
  smartMode_ = false;
  windowMode_ = false;
  dragging_ = false;
  hoveredWindow_ = -1;
  selection_ = QRectF(QPointF(), capture_.previewSize);
  editedMode_ = CaptureMode::Fullscreen;
  enterSelectedCapture(QStringLiteral(
      "Full screen selected · native resolution · outer handles crop"));
  update();
}

QVector<QPair<QString, QString>> CaptureEditor::captureHotkeyEntries() const {
  QVector<QPair<QString, QString>> hotkeys;
  if (smartMode_)
    hotkeys = {
        {QStringLiteral("Click"), QStringLiteral("Window / full screen")},
        {QStringLiteral("Drag"), QStringLiteral("Area")},
        {QStringLiteral("R"), QStringLiteral("Last region")},
        {QStringLiteral("S"), QStringLiteral("Scrolling region")},
        {QStringLiteral("Esc"), QStringLiteral("Close")}};
  else
    hotkeys = {{QStringLiteral("Drag"), QStringLiteral("Area")},
               {QStringLiteral("Ctrl+A"), QStringLiteral("Fullscreen")},
               {QStringLiteral("R"), QStringLiteral("Last region")},
               {QStringLiteral("S"), QStringLiteral("Scrolling region")},
               {QStringLiteral("Esc"), QStringLiteral("Close")}};
  if (!scrollMode_ && !windowMode_)
    hotkeys.insert(hotkeys.size() - 1,
                   {QStringLiteral("Tab"),
                    QStringLiteral("Aspect: %1").arg(regionAspectLabel())});
  hotkeys.insert(hotkeys.size() - 1,
                 {QStringLiteral("E / A"),
                  quickOutputMode_ == QuickOutputMode::None
                      ? QStringLiteral("Annotate after capture: on")
                      : QStringLiteral("Annotate after capture: off")});
  if (!recents_.isEmpty())
    hotkeys.insert(hotkeys.size() - 1,
                   {QStringLiteral("Space"),
                    recentsHidden_ ? QStringLiteral("Recent captures: hidden")
                                   : QStringLiteral("Recent captures: shown")});
  return hotkeys;
}

void CaptureEditor::paintSelect(QPainter &painter) {
  if (capture_.source.isNull()) {
    painter.fillRect(rect(), chromeAlpha(chromeTheme().scrim, kBackdropDim));
    drawStatusPill(painter, rect(), status_);
    return;
  }
  refreshBackdropCache();
  {
    StartupTimingScope timing("blit cached backdrop to overlay");
    painter.drawPixmap(rect(), dimmedBackdrop_);
  }
  const bool exporting = phase_ == Phase::Export;

  const bool smartWindow = smartMode_ && !dragging_ && hoveredWindow_ >= 0 &&
                           hoveredWindow_ < capture_.windows.size();
  const bool smartFullscreen =
      smartMode_ && !dragging_ && !recentsOpen_ && hoveredWindow_ < 0;
  const bool targetWindow = windowMode_ || smartWindow;
  const bool haveHole =
      exporting ? !selection_.isEmpty()
      : targetWindow
          ? hoveredWindow_ >= 0 && hoveredWindow_ < capture_.windows.size()
          : smartFullscreen || !selection_.isEmpty();
  if (haveHole) {
    const bool previewCoordinates =
        targetWindow || smartFullscreen ||
        (exporting && editedMode_ != CaptureMode::Region);
    QRectF previewHole = selection_;
    if (targetWindow)
      previewHole = QRectF(capture_.windows.at(hoveredWindow_).rect);
    else if (smartFullscreen)
      previewHole = QRectF(QPointF(), capture_.previewSize);
    else if (!previewCoordinates)
      previewHole = mapWidgetToPreview(selection_);
    const QRectF destHole = previewCoordinates
                                ? mapPreviewToWidget(previewHole)
                                : selection_;
    painter.save();
    painter.setClipRect(destHole, Qt::IntersectClip);
    painter.drawImage(destHole, capture_.source, sourceRect(previewHole));
    painter.restore();
  }

  if (windowMode_) {
    for (int index = 0; index < capture_.windows.size(); ++index) {
      const WindowTarget &window = capture_.windows.at(index);
      const QRectF frame = mapPreviewToWidget(QRectF(window.rect));
      painter.setPen(QPen(
          (index == hoveredWindow_ ? chromeTheme().selectionBorder
                                   : chromeTheme().inactiveBorder).brush(frame), 2));
      painter.setBrush(Qt::NoBrush);
      painter.drawRect(frame);
    }
  } else if (smartWindow) {
    const QRectF frame =
        mapPreviewToWidget(QRectF(capture_.windows.at(hoveredWindow_).rect));
    painter.setPen(QPen(chromeTheme().selectionBorder.brush(frame), 2));
    painter.setBrush(Qt::NoBrush);
    painter.drawRect(frame);
  } else if (!selection_.isEmpty()) {
    const QRectF outline = exporting && editedMode_ != CaptureMode::Region
                               ? mapPreviewToWidget(selection_)
                               : selection_;
    painter.setPen(QPen(chromeTheme().selectionBorder.brush(outline), 2));
    painter.setBrush(Qt::NoBrush);
    painter.drawRect(outline);
  }

  if (!exporting && !windowMode_ && !dragging_ && !recentsOpen_) {
    painter.setPen(QPen(chromeAlpha(chromeTheme().foreground, 56), 1));
    painter.drawLine(QPointF(cursor_.x(), 0), QPointF(cursor_.x(), height()));
    painter.drawLine(QPointF(0, cursor_.y()), QPointF(width(), cursor_.y()));
  }
  if (!exporting)
    paintRecents(painter);
  drawStatusPill(painter, rect(), status_);
  if (!exporting)
    drawMeasureBadge(painter, rect(), cursor_, measurementText());
}

qreal selectionBoundsRadius(const Annotation &annotation, qreal inset) {
  if (annotation.kind == Annotation::Kind::Rectangle &&
      annotation.cornerRadius > 0.0)
    return annotation.cornerRadius + inset;
  if (annotation.kind == Annotation::Kind::Text &&
      annotation.textBackground == TextBackground::Pill) {
    const QRectF pill = annotationTextBounds(annotation);
    return std::min(pill.height() / 4.0, 6.0) + inset;
  }
  return 0.0;
}

QVector<QPair<QString, QString>> editorHotkeyEntries() {
  return {{QStringLiteral("V"), QStringLiteral("Select / move layer")},
          {QStringLiteral("A"), QStringLiteral("Arrow")},
          {QStringLiteral("L"), QStringLiteral("Line")},
          {QStringLiteral("F / H"), QStringLiteral("Freehand / Highlighter")},
          {QStringLiteral("C"), QStringLiteral("Marker")},
          {QStringLiteral("R / E"), QStringLiteral("Rectangle / Ellipse")},
          {QStringLiteral("X"), QStringLiteral("Cut out a band · Ctrl inserts")},
          {QStringLiteral("T"), QStringLiteral("Text")},
          {QStringLiteral("Double click"), QStringLiteral("Edit text layer")},
          {QStringLiteral("1–8"), QStringLiteral("Color")},
          {QStringLiteral("Wheel"), QStringLiteral("Zoom selected / tool size")},
          {QStringLiteral("D / O"), QStringLiteral("Redact / OCR text")},
          {QStringLiteral("B / P"), QStringLiteral("Backdrop / Pin on screen")},
          {QStringLiteral("W"), QStringLiteral("Editor to window / overlay")},
          {QStringLiteral("Ctrl+Z"), QStringLiteral("Undo")},
          {QStringLiteral("Ctrl+Shift+Z"), QStringLiteral("Redo")},
          {QStringLiteral("Enter"), QStringLiteral("Copy + save")},
          {QStringLiteral("Ctrl+C"), QStringLiteral("Copy only")},
          {QStringLiteral("Ctrl+S"), QStringLiteral("Save only")},
          {QStringLiteral("Ctrl+Shift+S"), QStringLiteral("Save As…")},
          {QStringLiteral("Esc"), QStringLiteral("Close")}};
}

QVector<QPair<QString, QString>> CaptureEditor::editGuideEntries() const {
  QVector<QPair<QString, QString>> entries = editorHotkeyEntries();
  if (!liftAvailable_)
    return entries;
  // Only when it can lift, as the capture guide's Hold. That is known just
  // after a window has laid itself out, so there it goes in only where the
  // guide has a free place for it and nothing moves.
  entries.push_back({QStringLiteral("Hold"), QStringLiteral("Lift a subject")});
  if (windowedPresentation_ &&
      hotkeyLegendAnchoredSize(entries, width() - 28.0).height() >
          windowLegendSize().height())
    entries.removeLast();
  return entries;
}

void CaptureEditor::paintEdit(QPainter &painter) {
  painter.setCompositionMode(QPainter::CompositionMode_Source);
  // The overlay dims the screen it covers; a windowed editor has its own
  // backdrop, an opaque theme surface so the desktop does not bleed
  // through and the capture reads as a picture on a table.
  const bool opaqueBackdrop = windowedPresentation_ && windowedBackdropOpaque_;
  painter.fillRect(rect(), opaqueBackdrop ? chromeTheme().canvasSurface
                                          : chromeAlpha(chromeTheme().scrim, 160));
  painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
  const QRectF image = editImageRect();
  const QRectF visibleImage = visibleEditImageRect();
  const QRectF sourceImage = sourceFrameWidgetRect();
  const QRectF visibleSourceImage = sourceImage.intersected(visibleImage);
  const bool grown = canvasGrown();
  const BackgroundStyle background = effectiveBackgroundStyle();
  const bool hasBackground = hasCaptureBackground();
  const qreal imageScale = editScale();
  // The mat follows the canvas a carried layer previews, in both directions:
  // it grows ahead of a layer leaving the image and gives way behind one
  // coming back, so what is on screen is what release will settle to. With
  // nothing carried this is the settled canvas, painted as it always was.
  const LiveLayers live = liveLayers(cursor_);
  const LiveCanvas canvas = liveCanvas(live);
  const QRectF previewClip = canvas.previews ? canvas.rect : canvasRect_;
  const qreal previewScale = std::max<qreal>(editScale(), 0.001);
  const QRectF matRect =
      canvas.previews
          ? QRectF(sourceImage.topLeft() + previewClip.topLeft() * previewScale,
                   previewClip.size() * previewScale)
          : image;
  const bool matGrown = canvas.previews ? exceedsSourceFrame(previewClip)
                                        : grown;
  const BackgroundStyle matStyle = canvas.previews ? canvas.backdrop
                                                   : background;
  const bool hasMat =
      matStyle != BackgroundStyle::None && matStyle != BackgroundStyle::Off &&
      (matStyle != BackgroundStyle::Custom || !customBackdrop_.isNull());
  if (imageShadow_ && opaqueBackdrop && !hasMat && !visibleSourceImage.isEmpty()) {
    // Two shadows, the macOS model: a tight even ambient halo that sits
    // the source card on the mat, and a wider key shadow offset downward.
    // The expanded canvas is not itself a card and never gets a shadow.
    // Drawn around the visible source rect and before the viewport clip,
    // the shadow still frames the band when zooming moves its real edges
    // off-screen.
    painter.setPen(Qt::NoPen);
    for (int layer = 14; layer > 0; --layer) {
      const qreal spread = layer * (40.0 / 14.0);
      painter.setBrush(QColor(0, 0, 0, 8));
      painter.drawRoundedRect(visibleSourceImage.adjusted(
                                  -spread, -spread + 14, spread, spread + 14),
                              spread, spread);
    }
    for (int layer = 8; layer > 0; --layer) {
      const qreal spread = layer * (12.0 / 8.0);
      painter.setBrush(QColor(0, 0, 0, 8));
      painter.drawRoundedRect(visibleSourceImage.adjusted(
                                  -spread, -spread, spread, spread),
                              spread, spread);
    }
  }
  // Zooming or expanding a crop at its press-time scale can exceed the
  // viewport; keep the content clear of the toolbar and status.
  const bool clipViewport =
      viewZoom_ > 1.0 || (dragging_ && interaction_ >= Interaction::CropTopLeft);
  if (clipViewport) {
    painter.save();
    painter.setClipRect(editViewportRect());
  }
  if (matGrown || (hasMat && canvasBoundaryMode_ == CanvasBoundaryMode::Framed)) {
    // Paint the same frame as export at the current view scale. Expanded
    // canvases already contain the mat; only the source card gets a shadow.
    // A preview back inside the image is framed around the source, wherever
    // the settled canvas it is leaving still reaches.
    const qreal margin = matGrown ? 0.0 : kBackdropMargin * imageScale;
    const QRectF card = matGrown ? matRect
                        : canvas.previews ? sourceImage
                                          : image;
    const QRectF backing = card.adjusted(-margin, -margin, margin, margin);
    painter.save();
    painter.setClipRect(backing, Qt::IntersectClip);
    paintCaptureBackground(painter, backing, matStyle, customBackdrop_);
    if (imageShadow_ && hasMat)
      paintCaptureImageShadow(painter, sourceImage, imageScale, imageScale);
    painter.restore();
  }

  QPainterPath clip;
  const qreal sourceRadius =
      !matGrown && hasMat && canvasBoundaryMode_ == CanvasBoundaryMode::Framed
          ? kCaptureImageRadius * imageScale
          : 0.0;
  clip.addRoundedRect(sourceImage, sourceRadius, sourceRadius);
  const QSize targetSize(qRound(sourceImage.width() * devicePixelRatioF()),
                         qRound(sourceImage.height() * devicePixelRatioF()));
  // Cache the un-annotated selection at display resolution. Rebuilding it
  // from the native source every pointer move would stall large captures.
  if (redactionBaseStale_ || redactionBaseSize_ != targetSize ||
      cachedRedactionSelection_ != selection_) {
    redactionBase_ = renderSelectionBase(capture_, selection_, targetSize);
    redactionBaseSize_ = targetSize;
    cachedRedactionSelection_ = selection_;
    redactionLayerCache_ = {};
    cachedCommittedRedactions_.clear();
    redactionBaseStale_ = false;
  }

  QVector<Annotation> committedRedactions;
  for (const Annotation &annotation : annotations_) {
    if (annotationLayer(annotation.kind) == AnnotationLayer::Redaction)
      committedRedactions.push_back(annotation);
  }
  if (redactionLayerCache_.isNull() ||
      cachedCommittedRedactions_ != committedRedactions) {
    cachedCommittedRedactions_ = committedRedactions;
    if (dragging_ && (interaction_ == Interaction::Move ||
                      isLayerResize(interaction_)))
      prepareRedactionMosaics(committedRedactions, capture_.source,
                              capture_.source.size(), capture_.previewSize,
                              selection_, {});
    redactionLayerCache_ =
        committedRedactions.isEmpty()
            ? redactionBase_
            : applyRedactionsScaled(redactionBase_, committedRedactions,
                                    selection_, QSizeF(targetSize));
  }

  QImage redactionLayer = redactionLayerCache_;
  if (dragging_ && interaction_ == Interaction::None &&
      tool_ == Tool::Redact) {
    const QLineF span = creationSpan(toUnclampedAnnotationPoint(cursor_));
    Annotation preview;
    preview.kind = Annotation::Kind::Redaction;
    preview.start = span.p1();
    preview.end = span.p2();
    preview.redactionStyle = redactionStyle_;
    preview.redactionSeed = activeRedactionSeed_;
    // Sample the same native pixels as release, including masks underneath.
    // The committed grids are shared, so only the new layer needs sampling.
    committedRedactions.push_back(std::move(preview));
    if (redactionStyle_ == RedactionStyle::Pixelate)
      prepareRedactionMosaics(committedRedactions, capture_.source,
                              capture_.source.size(), capture_.previewSize,
                              selection_, {});
    redactionLayer = applyRedactionsScaled(redactionLayerCache_,
                                           {committedRedactions.constLast()},
                                           selection_, QSizeF(targetSize));
  }

  painter.save();
  painter.setClipPath(clip, Qt::IntersectClip);
  if (!opaqueBackdrop && !hasMat && !matGrown &&
      (handedImage_ || captureMode_ == CaptureMode::File || !subjects_.isEmpty()) &&
      capture_.source.hasAlphaChannel()) {
    // A picture with transparency (a PNG, a lifted subject) would show the
    // live desktop through it on the overlay, so whatever it came from
    // ghosts behind it. Back it with the windowed editor's own surface.
    // Only a picture handed in, or cut down to a subject, can be
    // see-through: a frame of the screen
    // has an alpha channel but is opaque, and needs no backing. Drawn here
    // only: export renders the image without it.
    painter.fillRect(sourceImage, chromeTheme().canvasSurface);
  }
  if (!redactionLayer.isNull())
    painter.drawImage(sourceImage, redactionLayer);
  else
    painter.drawImage(sourceImage, capture_.source, sourceRect(selection_));

  painter.restore();

  QImage defaultLayerSource = redactionLayer;
  QRectF defaultLayerBounds(QPointF(), selection_.size());
  QRectF defaultLayerSourceRect; // null: the source image is the whole canvas
  QPoint defaultLayerSourceOrigin;
  const bool liveOutsidePreview = live.carried;
  const QVector<Annotation> &defaultAnnotations = live.annotations;

  painter.save();
  painter.translate(sourceImage.topLeft());
  painter.scale(editScale(), editScale());
  painter.save();
  // Clip to the same live canvas as the mat, including a text draft's growth.
  // Framed leaves carried layers unclipped so its counter ghost can float
  // over the surround.
  if (!liveOutsidePreview || canvasBoundaryMode_ != CanvasBoundaryMode::Framed) {
    if (sourceRadius > 0.0) {
      QPainterPath cardClip;
      cardClip.addRoundedRect(previewClip, kCaptureImageRadius,
                              kCaptureImageRadius);
      painter.setClipPath(cardClip, Qt::IntersectClip);
    } else {
      painter.setClipRect(previewClip, Qt::IntersectClip);
    }
  }
  const bool hasSpotlight = showsSpotlight(defaultAnnotations);
  if (hasSpotlight && !redactionLayer.isNull()) {
    // Spotlights sample the complete composed canvas. Build that source only
    // when one is present; a dragged preview may temporarily make it larger
    // than the settled canvas, so its opening stays live beyond the old edge.
    const QRectF spotlightCanvas = canvas.rect;
    const bool spotlightGrown = spotlightCanvas !=
                                QRectF(QPointF(), selection_.size());
    if (grown || spotlightGrown) {
      const qreal pixelScale = editScale() * devicePixelRatioF();
      const QSize canvasPixels(
          std::max(1, qCeil(spotlightCanvas.width() * pixelScale)),
          std::max(1, qCeil(spotlightCanvas.height() * pixelScale)));
      // Compose only the patch the lenses magnify, a fraction of their own
      // area: a whole 6K canvas on every paint, pointer hover included, costs
      // tens of milliseconds. Everything below still draws in whole-canvas
      // pixels; the painter is merely moved so that patch lands at its origin.
      defaultLayerSourceRect = QRectF(QPointF(), QSizeF(canvasPixels));
      const QRect patch =
          spotlightSampleBounds(defaultAnnotations, spotlightCanvas,
                                defaultLayerSourceRect)
              .toAlignedRect()
              .adjusted(-2, -2, 2, 2)
              .intersected(QRect(QPoint(), canvasPixels));
      defaultLayerSourceOrigin = patch.topLeft();
      defaultLayerSource =
          QImage(patch.isEmpty() ? QSize(1, 1) : patch.size(),
                 QImage::Format_ARGB32_Premultiplied);
      defaultLayerSource.fill(Qt::transparent);
      QPainter basePainter(&defaultLayerSource);
      basePainter.translate(-defaultLayerSourceOrigin);
      basePainter.setRenderHints(QPainter::SmoothPixmapTransform);
      const BackgroundStyle spotlightBackground = canvas.backdrop;
      paintCaptureBackground(basePainter, defaultLayerSourceRect,
                             spotlightBackground, customBackdrop_);
      const QRectF sourcePixels(-spotlightCanvas.left() * pixelScale,
                                -spotlightCanvas.top() * pixelScale,
                                selection_.width() * pixelScale,
                                selection_.height() * pixelScale);
      const bool spotlightHasBackground =
          spotlightBackground != BackgroundStyle::None &&
          spotlightBackground != BackgroundStyle::Off &&
          (spotlightBackground != BackgroundStyle::Custom ||
           !customBackdrop_.isNull());
      if (imageShadow_ && spotlightHasBackground)
        paintCaptureImageShadow(basePainter, sourcePixels, pixelScale,
                                pixelScale);
      basePainter.drawImage(sourcePixels, redactionLayer);
      basePainter.end();
      defaultLayerBounds = spotlightCanvas;
    }
  }
  // Default-layer tools (including spotlight) sample the redacted composed
  // canvas, never the raw capture. Once grown this includes the background,
  // so a spotlight carried past the old frame has valid pixels to sample.
  if (!defaultLayerSource.isNull()) {
    paintDefaultLayer(painter, defaultLayerSource, defaultLayerBounds,
                      defaultAnnotations, editScale(), defaultLayerSourceRect,
                      defaultLayerSourceOrigin);
  } else {
    for (const Annotation &annotation : defaultAnnotations)
      paintAnnotation(painter, annotation, editScale());
  }
  painter.restore();
  if (highlighterPreview_) {
    const qreal height =
        highlighterPreviewHeight(highlighterPreview_->annotationSize);
    const QPointF pointer = toAnnotationPoint(cursor_);
    paintHighlighterIBeam(
        painter, QPointF(pointer.x(), dragging_ && highlighterLock_
                                          ? highlighterPreview_->centerY
                                          : pointer.y()),
        height, editScale());
  }
  if (tool_ == Tool::Select && marqueeSelecting_ &&
      !marqueeRect_.isEmpty()) {
    const qreal scale = std::max<qreal>(editScale(), 0.01);
    painter.setPen(
        QPen(chromeTheme().accent, 2.0 / scale));
    painter.setBrush(chromeAlpha(chromeTheme().accent, 38));
    painter.drawRect(marqueeRect_.normalized());
  }
  if (cutDragActive_ && dragging_ && interaction_ == Interaction::None) {
    const qreal scale = std::max<qreal>(editScale(), 0.01);
    const QRectF band = liveCut_.orientation == Qt::Horizontal
                            ? QRectF(0, cutBandLo_, selection_.width(),
                                     cutBandHi_ - cutBandLo_)
                            : QRectF(cutBandLo_, 0, cutBandHi_ - cutBandLo_,
                                     selection_.height());
    painter.save();
    painter.setClipRect(band);
    painter.fillRect(band, liveCut_.insert
                               ? chromeAlpha(chromeTheme().accent, 140)
                               : chromeAlpha(chromeTheme().muted, 175));

    if (!liveCut_.insert) {
      const qreal spacing = 14.0 / scale;
      painter.setPen(QPen(chromeAlpha(chromeTheme().foreground, 72), 1.0 / scale));
      for (qreal x = band.left() - band.height(); x < band.right(); x += spacing)
        painter.drawLine(QPointF(x, band.bottom()),
                         QPointF(x + band.height(), band.top()));
    }

    const QPointF center = band.center();
    const qreal crossRadius =
        std::min<qreal>(10.0 / scale,
                        std::min(band.width(), band.height()) * 0.3);
    if (crossRadius >= 3.0 / scale) {
      painter.setPen(QPen(chromeAlpha(chromeTheme().foreground, 230), 2.0 / scale,
                          Qt::SolidLine, Qt::RoundCap));
      if (liveCut_.insert) {
        painter.drawLine(center + QPointF(-crossRadius, 0),
                         center + QPointF(crossRadius, 0));
        painter.drawLine(center + QPointF(0, -crossRadius),
                         center + QPointF(0, crossRadius));
      } else {
        painter.drawLine(center + QPointF(-crossRadius, -crossRadius),
                         center + QPointF(crossRadius, crossRadius));
        painter.drawLine(center + QPointF(-crossRadius, crossRadius),
                         center + QPointF(crossRadius, -crossRadius));
      }
    }
    painter.restore();

    painter.setPen(QPen(chromeAlpha(chromeTheme().foreground, 190), 1.0 / scale,
                        Qt::DashLine));
    if (liveCut_.orientation == Qt::Horizontal) {
      painter.drawLine(band.topLeft(), band.topRight());
      painter.drawLine(band.bottomLeft(), band.bottomRight());
    } else {
      painter.drawLine(band.topLeft(), band.bottomLeft());
      painter.drawLine(band.topRight(), band.bottomRight());
    }
  }

  if (selectedAnnotation_ >= 0 && selectedAnnotation_ < annotations_.size() &&
      selectedAnnotation_ != editingAnnotation_ && !draggingPointHandle()) {
    const qreal scale = std::max<qreal>(editScale(), 0.01);
    const bool multiple = selectedAnnotations_.size() > 1;
    // Faint while a wheel adjustment is in flight: the handles sit exactly
    // where the change shows, so at full strength they hide it.
    const qreal chromeOpacity = adjustingSelection_ ? 0.25 : 1.0;
    painter.setOpacity(chromeOpacity);
    if (!multiple &&
        showsSelectionBounds(annotations_.at(selectedAnnotation_).kind)) {
      const Annotation &selected = annotations_.at(selectedAnnotation_);
      const QRectF bounds =
          annotationBounds(selected).adjusted(-4, -4, 4, 4);
      painter.setPen(
          QPen(chromeAlpha(chromeTheme().foreground, 220), 1.0 / scale, Qt::DashLine));
      painter.setBrush(Qt::NoBrush);
      const qreal boxRadius = selectionBoundsRadius(selected, 4.0);
      if (boxRadius > 0.0) {
        // Build the dashes before clipping. Qt's clipped curve stroker can
        // shift them between partial and full repaints of a rounded box.
        QPainterPath outline;
        outline.addRoundedRect(bounds, boxRadius, boxRadius);
        const QPainterPathStroker stroker(painter.pen());
        painter.fillPath(stroker.createStroke(outline), painter.pen().brush());
      } else
        painter.drawRect(bounds);
    }
    if (multiple) {
      painter.setPen(
          QPen(chromeAlpha(chromeTheme().foreground, 220), 1.0 / scale, Qt::DashLine));
      painter.setBrush(Qt::NoBrush);
      // A multi-selection has no synthetic outer object: that reads as if the
      // whole grown canvas were selected. Outline each actual layer instead,
      // consistently for Ctrl-click, marquee, and Ctrl+A groups.
      for (const int index : selectedAnnotations_) {
        if (index < 0 || index >= annotations_.size() ||
            index == editingAnnotation_)
          continue;
        QRectF member = annotationBounds(annotations_.at(index));
        if (member.isNull())
          continue;
        member = member.normalized();
        // Flat arrows and lines have no extent across; the inset gives every
        // member a visible outline whatever its shape.
        painter.drawRect(member.adjusted(-3, -3, 3, 3));
      }
    }
    if (!multiple) {
      const Annotation &selected = annotations_.at(selectedAnnotation_);
      const qreal radius = 5.0 / scale;
      painter.setPen(QPen(chromeTheme().foreground, 1.0 / scale));
      painter.setBrush(chromeTheme().accent);
      for (const auto &[position, handle] : annotationHandles(selected))
        painter.drawEllipse(position, radius, radius);
    }
    painter.setOpacity(1.0);
  }
  painter.restore();
  paintOcrOverlay(painter, sourceImage, editScale());
  if (shapeMenuOpen_) {
    painter.setPen(QPen(chromeTheme().panelBorder.brush(shapeMenuRect()), 1));
    painter.setBrush(chromeTheme().surface);
    painter.drawRoundedRect(shapeMenuRect(), 9, 9);
  }
  if (colorPaletteOpen_) {
    painter.setPen(QPen(chromeTheme().panelBorder.brush(colorPaletteRect()), 1));
    painter.setBrush(chromeTheme().surface);
    painter.drawRoundedRect(colorPaletteRect(), 9, 9);
  }
  if (customColorPickerOpen_) {
    const QRectF panel = customColorPanelRect();
    const QRectF field = panel.adjusted(12, 12, -36, -12);
    const QRectF hue(panel.right() - 26, panel.top() + 12, 14,
                     panel.height() - 24);
    painter.setPen(QPen(chromeTheme().panelBorder.brush(panel), 1));
    painter.setBrush(chromeTheme().surface);
    painter.drawRoundedRect(panel, 10, 10);

    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor::fromHsvF(customHue_, 1.0, 1.0));
    painter.drawRoundedRect(field, 5, 5);
    QLinearGradient white(field.topLeft(), field.topRight());
    white.setColorAt(0, Qt::white);
    white.setColorAt(1, QColor(255, 255, 255, 0));
    painter.setBrush(white);
    painter.drawRoundedRect(field, 5, 5);
    QLinearGradient black(field.topLeft(), field.bottomLeft());
    black.setColorAt(0, QColor(0, 0, 0, 0));
    black.setColorAt(1, Qt::black);
    painter.setBrush(black);
    painter.drawRoundedRect(field, 5, 5);

    QLinearGradient hues(hue.topLeft(), hue.bottomLeft());
    hues.setColorAt(0.0, QColor::fromHsvF(0.0, 1, 1));
    hues.setColorAt(1.0 / 6.0, QColor::fromHsvF(1.0 / 6.0, 1, 1));
    hues.setColorAt(2.0 / 6.0, QColor::fromHsvF(2.0 / 6.0, 1, 1));
    hues.setColorAt(3.0 / 6.0, QColor::fromHsvF(3.0 / 6.0, 1, 1));
    hues.setColorAt(4.0 / 6.0, QColor::fromHsvF(4.0 / 6.0, 1, 1));
    hues.setColorAt(5.0 / 6.0, QColor::fromHsvF(5.0 / 6.0, 1, 1));
    hues.setColorAt(1.0, QColor::fromHsvF(1.0, 1, 1));
    painter.setBrush(hues);
    painter.drawRoundedRect(hue, 4, 4);

    const QPointF fieldMarker(
        field.left() + customColor_.hsvSaturationF() * field.width(),
        field.bottom() - customColor_.valueF() * field.height());
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(Qt::white, 2));
    painter.drawEllipse(fieldMarker, 5, 5);
    const qreal hueY = hue.top() + customHue_ * hue.height();
    painter.drawLine(QPointF(hue.left() - 2, hueY),
                     QPointF(hue.right() + 2, hueY));
  }

  if (textEditing()) {
    // Cream pill under the transparent inline editor, and
    // a caret spanning the glyph box rather than the face's whole line height.
    const QRectF box = textEditor_->geometry();
    if (textEditPill_) {
      // The widget keeps typing slack (a 48px floor plus room for the next
      // glyph), so its geometry cannot shape the pill. Rebuild the committed
      // pill's rect from the draft text instead, so nothing shifts on commit.
      const QRectF pill = annotationTextBounds(draftTextAnnotation());
      painter.save();
      painter.translate(sourceFrameWidgetRect().topLeft());
      painter.scale(editScale(), editScale());
      painter.setPen(Qt::NoPen);
      painter.setBrush(QColor(248, 245, 235));
      const qreal radius = std::min(pill.height() / 4.0, 6.0);
      painter.drawRoundedRect(pill, radius, radius);
      painter.restore();
    }
    if (textCaretOn_ && textEditor_->hasFocus()) {
      const QFontMetricsF metrics(textEditor_->font());
      const QRectF cursor =
          QRectF(textEditor_->cursorRect())
              .translated(box.topLeft() + textEditor_->viewport()->pos());
      const qreal baseline = cursor.top() + metrics.ascent();
      const qreal top = baseline - metrics.capHeight() * 1.15;
      const qreal bottom = baseline + metrics.descent() * 0.35;
      // Scale the pen to one line, not the widget: the multiline editor grows
      // taller with every Return, and the caret must not thicken with it.
      const qreal lineBox = metrics.lineSpacing() + metrics.descent() + 4.0;
      painter.setPen(QPen(textColor_, std::max(1.0, lineBox / 18.0)));
      painter.drawLine(QPointF(cursor.center().x(), top),
                       QPointF(cursor.center().x(), bottom));
    }
  }
  if (clipViewport)
    painter.restore();

  // Keep the image boundary visible with every tool, and brighten it when
  // cropping is available. Draw above the viewport clip to frame the visible
  // portion when zoomed; crop handles still belong only to an empty selection.
  const bool cropAvailable =
      tool_ == Tool::Select && selectedAnnotations_.isEmpty() && !editLiftUp();
  painter.save();
  painter.setOpacity(cropAvailable ? 1.0 : 0.6);
  painter.setPen(QPen(chromeTheme().selectionBorder.brush(visibleImage),
                      1, Qt::DashLine));
  painter.setBrush(Qt::NoBrush);
  // The boundary belongs to the canvas on screen, so it goes with the one a
  // carried layer previews rather than staying behind inside a growing mat.
  const QRectF visibleMat = matRect.intersected(editViewportRect());
  painter.drawRect(visibleMat.adjusted(-1, -1, 1, 1));
  if (matGrown && !visibleSourceImage.isEmpty()) {
    painter.setPen(QPen(chromeAlpha(chromeTheme().accent, 100), 1, Qt::DashLine));
    painter.drawRect(visibleSourceImage);
  }
  painter.restore();
  if (cropAvailable) {
    painter.setPen(QPen(chromeTheme().selectionBorder.brush(visibleImage), 2));
    painter.setBrush(chromeTheme().foreground);
    for (const QRectF &handle : cropHandleRects())
      if (!handle.isEmpty())
        painter.drawRoundedRect(handle, 3, 3);
  }
  // Over the picture and its layers, under the toolbar.
  paintEditLift(painter);

  const QString currentTool = toolAction(tool_);
  const QFont buttonFont = chromeFont(11, true);
  painter.setFont(buttonFont);
  QVector<qreal> toolbarDividers;
  const QVector<ToolbarButton> buttons = toolbarButtons(&toolbarDividers);
  if (!toolbarDividers.isEmpty()) {
    const qreal scale = toolbarScale(width());
    const qreal barHeight = 36 * scale;
    const qreal barY = toolbarTop();
    painter.setPen(QPen(chromeAlpha(chromeTheme().foreground, 30), 1));
    for (const qreal dividerX : std::as_const(toolbarDividers))
      painter.drawLine(QPointF(dividerX, barY + 6),
                       QPointF(dividerX, barY + barHeight - 6));
  }
  const ToolbarButton *hoveredButton = nullptr;
  for (const ToolbarButton &button : buttons) {
    const bool selected =
        button.action == currentTool ||
        (button.action.startsWith(QStringLiteral("tool-arrow-")) &&
         tool_ == Tool::Arrow) ||
        (button.action == QStringLiteral("shape-rectangle") &&
         tool_ == Tool::Rectangle) ||
        (button.action == QStringLiteral("shape-ellipse") &&
         tool_ == Tool::Ellipse) ||
        (button.action == QStringLiteral("shape-fill") && fillShapes_) ||
        (button.action == QStringLiteral("background") && hasBackground) ||
        (button.action == QStringLiteral("palette") && colorPaletteOpen_) ||
        (button.action == QStringLiteral("custom-color") &&
         usingCustomColor_) ||
        (!usingCustomColor_ &&
         button.action == QStringLiteral("color-%1").arg(colorIndex_));
    const bool hovered = button.rect.contains(cursor_);
    if (hovered)
      hoveredButton = &button;
    const ChromeTheme &theme = chromeTheme();
    painter.setPen(QPen((selected ? theme.buttonSelectedBorder
                        : hovered ? theme.buttonHoverBorder : theme.buttonBorder)
                           .brush(button.rect), 1));
    painter.setBrush(selected ? chromeTheme().buttonSelected
                              : (hovered ? chromeTheme().buttonHover
                                         : chromeTheme().button));
    if (button.action == QStringLiteral("both"))
      painter.setBrush(chromeTheme().accent);
    painter.drawRoundedRect(button.rect, 8, 8);
    if (button.color.isValid()) {
      const QPointF center = button.rect.center();
      painter.setPen(QPen(selected ? chromeTheme().foreground : chromeAlpha(chromeTheme().foreground, 80),
                          selected ? 2 : 1));
      painter.setBrush(button.color);
      painter.drawEllipse(center, 7, 7);
    } else {
      const QString icon = button.action == QStringLiteral("shape-rectangle")
                               ? QStringLiteral("tool-rectangle")
                               : button.action == QStringLiteral("shape-ellipse")
                                     ? QStringLiteral("tool-ellipse")
                                     : button.action == QStringLiteral("shape-fill")
                                           ? QStringLiteral("tool-rectangle")
                                     : button.action == QStringLiteral("tool-cut") &&
                                             cutInsertHint()
                                           ? QStringLiteral("tool-cut-insert")
                                           : button.action;
      const QColor text = button.action == QStringLiteral("both")
                              ? theme.accentText
                          : selected ? theme.buttonSelectedText
                          : hovered ? theme.buttonHoverText : theme.buttonText;
      drawToolbarIcon(painter, button.rect, icon, button.label, text);
    }
  }
  if (textSizeMenuOpen_ && !colorPaletteOpen_ && !customColorPickerOpen_) {
    const QRectF panel = textSizePanelRect();
    painter.setPen(QPen(chromeTheme().panelBorder.brush(panel), 1));
    painter.setBrush(chromeTheme().surface);
    painter.drawRoundedRect(panel, 9, 9);
    painter.setFont(chromeFont(11, true));
    for (int index = 0; index < 3; ++index) {
      const QRectF item(panel.left() + index * 34, panel.top(), 34,
                        panel.height());
      if (index == textSizeIndex_) {
        painter.setPen(Qt::NoPen);
        painter.setBrush(chromeTheme().accent);
        painter.drawRoundedRect(item.adjusted(3, 3, -3, -3), 7, 7);
      }
      painter.setPen(index == textSizeIndex_ ? chromeTheme().accentText
                                            : chromeTheme().foreground);
      painter.drawText(item, Qt::AlignCenter,
                       QString::fromLatin1(
                           kTextSizeNames.at(static_cast<std::size_t>(index))));
    }
  }
  if (const QRectF pill = scrollPillRect(); !pill.isNull()) {
    // A way into scroll capture from a region already drawn: the scroll
    // overlay opens with this frame in place.
    const bool hot = pill.contains(cursor_);
    const QFont pillFont = chromeFont(11, true);
    painter.setFont(pillFont);
    painter.setPen(QPen(chromeAlpha(chromeTheme().foreground, hot ? 90 : 40), 1));
    painter.setBrush(hot ? chromeTheme().buttonHover : chromeTheme().button);
    painter.drawRoundedRect(pill, 11, 11);
    painter.setPen(chromeAlpha(chromeTheme().foreground, hot ? 255 : 200));
    painter.drawText(pill, Qt::AlignCenter, QStringLiteral("SCROLL CAPTURE"));
  }
  drawStatusPill(painter, rect(), status_);
  // A windowed editor has no clear margin for the overlay's key column; the
  // guide spreads as a card over the reserved band above the toolbar.
  if (windowedPresentation_ && shortcutGuide_->expanded()) {
    QRectF legendAnchor;
    for (const ToolbarButton &button : buttons)
      legendAnchor = legendAnchor.isNull() ? button.rect
                                           : legendAnchor.united(button.rect);
    drawAnchoredHotkeyLegend(painter, rect(), editGuideEntries(),
                             legendAnchor);
  }
  if (hoveredButton) {
    drawInstantTooltip(painter, rect(), hoveredButton->rect,
                       hoveredButton->tooltip);
  } else if (tool_ == Tool::Arrow || tool_ == Tool::Line ||
             tool_ == Tool::Freehand || tool_ == Tool::Highlighter ||
             tool_ == Tool::Marker || tool_ == Tool::Redact ||
             tool_ == Tool::Rectangle || tool_ == Tool::Ellipse ||
             tool_ == Tool::Text) {
    const QString selectedAction = toolAction(tool_);
    for (const ToolbarButton &button : buttons) {
      if (button.action == selectedAction ||
          (tool_ == Tool::Arrow &&
           button.action.startsWith(QStringLiteral("tool-arrow-")))) {
        QString tooltip;
        if (tool_ == Tool::Text) {
          tooltip = QStringLiteral(
                        "%1 · S  M  L · current %2 · Scroll wheel · %3 · T "
                        "again cycles style · Shift+T cycles font")
                        .arg(annotationTextFontName(textFont_))
                        .arg(QString::fromLatin1(kTextSizeNames.at(
                            static_cast<std::size_t>(textSizeIndex_))))
                        .arg(textBackgroundName(textBackground_));
        } else if (tool_ == Tool::Redact) {
          tooltip = QStringLiteral("Redact · %1 · D toggles style")
                        .arg(redactionStyleName(redactionStyle_));
        } else if (tool_ == Tool::Highlighter) {
          tooltip = highlighterTooltip();
        } else if (tool_ == Tool::Rectangle) {
          tooltip = QStringLiteral("Rectangle · %1 · Size %2 · Scroll wheel · "
                                   "Alt+Wheel %3")
                        .arg(fillName(fillShapes_))
                        .arg(qRound(annotationSize_))
                        .arg(cornerName(cornerRadius_));
        } else if (tool_ == Tool::Ellipse) {
          tooltip = QStringLiteral("Ellipse · %1 · Size %2 · Scroll wheel")
                        .arg(fillName(fillShapes_))
                        .arg(qRound(annotationSize_));
        } else if (tool_ == Tool::Freehand) {
          tooltip = QStringLiteral("Size %1 · Scroll wheel · Smoothing %2/%3 "
                                   "· Alt+Wheel")
                        .arg(qRound(annotationSize_))
                        .arg(freehandSmoothingLevel_)
                        .arg(stroke::maximumSmoothingLevel);
        } else {
          tooltip = QStringLiteral("Size %1 · Scroll wheel")
                        .arg(qRound(annotationSize_));
        }
        drawInstantTooltip(painter, rect(), button.rect, tooltip);
        break;
      }
    }
  }
  drawMeasureBadge(painter, rect(), cursor_, measurementText());
}

bool CaptureEditor::shortcutGuideAllowed() const {
  return !scrollPanel_ && phase_ != Phase::Export;
}

void CaptureEditor::paintEvent(QPaintEvent *event) {
  const bool showGuide = !windowedPresentation_ && shortcutGuideAllowed();
  if (showGuide)
    shortcutGuide_->setEntries(phase_ == Phase::Edit ? editGuideEntries()
                                                   : captureHotkeyEntries());
  shortcutGuide_->setVisible(showGuide && shortcutGuide_->expanded());
  const bool firstPaint = !firstPaintReported_;
  if (firstPaint)
    startupTimingMark("first overlay paint started");
  if (scrollPanel_)
    return; // the panel owns the surface; the page shows through its hole
  QPainter painter(this);
  // Make Qt's widget damage explicit to every nested paint helper. The
  // backing store retains the rest of the translucent layer surface.
  painter.setClipRegion(event->region());
  painter.setRenderHints(QPainter::Antialiasing |
                         QPainter::SmoothPixmapTransform |
                         QPainter::TextAntialiasing);
  switch (phase_) {
  case Phase::Select:
  case Phase::Export:
    paintSelect(painter);
    break;
  case Phase::Edit:
    paintEdit(painter);
    break;
  }
  if (firstPaint) {
    firstPaintReported_ = true;
    startupTimingMark("first overlay paint completed");
    QTimer::singleShot(0, this, [] {
      startupTimingMark("event loop resumed after first paint");
    });
  }
}
