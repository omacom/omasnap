/** @fileoverview Top-center completion toast (see overlay-toast.hpp). */
#include "overlay-toast.hpp"

#include "chrome-theme.hpp"
#include "overlay-chrome.hpp"
#include "overlay-dismissal.hpp"

#include <LayerShellQt/Window>

#include <QtConcurrent/QtConcurrentRun>

#include <QCoreApplication>
#include <QDir>
#include <QEnterEvent>
#include <QEvent>
#include <QFileInfo>
#include <QFontMetricsF>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QProcess>
#include <QRegion>
#include <QResizeEvent>
#include <QWindow>

#include <algorithm>
#include <utility>

namespace {
constexpr qreal kIdealCardWidth = 376.0;
constexpr qreal kMinCardWidth = 220.0;
constexpr qreal kCardHeight = 111.0;
constexpr qreal kCardRadius = 12.0;
constexpr qreal kCardPadX = 14.0;
constexpr qreal kCardPadY = 12.0;
constexpr qreal kThumbSize = 48.0;
constexpr qreal kThumbRadius = 8.0;
constexpr qreal kThumbGap = 12.0;
constexpr qreal kCloseButtonSize = 24.0;
constexpr qreal kActionButtonHeight = 28.0;
constexpr qreal kActionButtonGap = 8.0;
constexpr qreal kProgressBarHeight = 3.0;
constexpr int kAnimFrameMs = 33;
} // namespace

OverlayToastPanel::OverlayToastPanel(Data data, LayerShellQt::Window *layer,
                                     QWidget *parent)
    : QWidget(parent), data_(std::move(data)), layer_(layer) {
  setMouseTracking(true);
  setFocusPolicy(Qt::StrongFocus);
  setAttribute(Qt::WA_TranslucentBackground);
  if (parent)
    setGeometry(parent->rect());

  toastDismissal_ =
      std::make_unique<ToastDismissal>(*this, [this] { dismiss(); });

  expiryTimer_.setSingleShot(true);
  connect(&expiryTimer_, &QTimer::timeout, this, [this] { dismiss(); });

  animTimer_.setInterval(kAnimFrameMs);
  connect(&animTimer_, &QTimer::timeout, this, [this] {
    if (!active_ || dismissed_ || hovered_)
      return;
    const QRect dirty = cardDirtyRect();
    if (!dirty.isEmpty())
      update(dirty);
  });
}

OverlayToastPanel::~OverlayToastPanel() {
  release();
  launchFutures_.waitForFinished();
}

void OverlayToastPanel::present() {
  if (parentWidget())
    setGeometry(parentWidget()->rect());
  dismissed_ = false;
  active_ = true;
  remainingMs_ = totalDurationMs_;
  hovered_ = false;
  cursor_ = {-1.0, -1.0};
  setCursor(Qt::ArrowCursor);
  if (layer_) {
    layer_->setKeyboardInteractivity(
        LayerShellQt::Window::KeyboardInteractivityNone);
    layer_->setActivateOnShow(false);
  }
  show();
  raise();
  applyInputRegion();
  activeClock_.start();
  expiryTimer_.start(totalDurationMs_);
  animTimer_.start();
  update();
}

void OverlayToastPanel::stopCountdown() {
  active_ = false;
  expiryTimer_.stop();
  animTimer_.stop();
}

void OverlayToastPanel::release() {
  dismissed_ = true;
  hovered_ = false;
  clearFocus();
  if (layer_)
    layer_->setKeyboardInteractivity(
        LayerShellQt::Window::KeyboardInteractivityNone);
  stopCountdown();
  if (toastDismissal_)
    toastDismissal_->stop();
  if (QWindow *win = surfaceWindow())
    win->setMask(QRegion());
  hide();
}

void OverlayToastPanel::dismiss() {
  if (dismissed_)
    return;
  dismissed_ = true;
  stopCountdown();
  emit dismissed();
}

void OverlayToastPanel::setDurationForTest(int ms) {
  totalDurationMs_ = std::max(1, ms);
  remainingMs_ = totalDurationMs_;
  if (active_ && !dismissed_) {
    activeClock_.restart();
    if (!hovered_)
      expiryTimer_.start(totalDurationMs_);
    update(cardDirtyRect());
  }
}

QWindow *OverlayToastPanel::surfaceWindow() const {
  const QWidget *top = window();
  return top ? top->windowHandle() : nullptr;
}

QRectF OverlayToastPanel::cardRect() const {
  const OverlaySafeMargins margins = overlaySafeMargins(this);
  const qreal availW = std::max(
      1.0, static_cast<qreal>(width()) - margins.left - margins.right);
  const qreal cardWidth = std::clamp(
      kIdealCardWidth, std::min(kMinCardWidth, availW), availW);
  const qreal cardHeight =
      std::min(kCardHeight, std::max<qreal>(1.0, height()));
  const qreal maxX = std::max(
      margins.left, static_cast<qreal>(width()) - cardWidth - margins.right);
  const qreal cardX = std::clamp(
      (static_cast<qreal>(width()) - cardWidth) / 2.0, margins.left, maxX);
  const qreal maxY = std::max<qreal>(
      0.0, static_cast<qreal>(height()) - cardHeight - margins.bottom);
  const qreal cardY = std::clamp(margins.top, 0.0, maxY);
  return QRectF(cardX, cardY, cardWidth, cardHeight)
      .intersected(QRectF(0.0, 0.0, width(), height()));
}

QRect OverlayToastPanel::cardDirtyRect() const {
  return cardRect()
      .adjusted(-5.0, -4.0, 5.0, 6.0)
      .toAlignedRect()
      .intersected(rect());
}

QRectF OverlayToastPanel::thumbnailRect() const {
  const QRectF card = cardRect();
  return QRectF(card.left() + kCardPadX, card.top() + kCardPadY, kThumbSize,
                kThumbSize);
}

QRectF OverlayToastPanel::closeButtonRect() const {
  const QRectF card = cardRect();
  return QRectF(card.right() - kCardPadX - kCloseButtonSize,
                card.top() + kCardPadY - 2.0, kCloseButtonSize,
                kCloseButtonSize);
}

QString OverlayToastPanel::openLabel() const {
  return data_.openLabel.isEmpty() ? QStringLiteral("Open") : data_.openLabel;
}

QString OverlayToastPanel::editLabel() const {
  return data_.editLabel.isEmpty() ? QStringLiteral("Edit") : data_.editLabel;
}

QPair<QRectF, QRectF> OverlayToastPanel::actionButtonRects() const {
  const QRectF card = cardRect();
  const qreal availW = std::max(
      40.0, card.width() - 2.0 * kCardPadX - kThumbSize - kThumbGap);
  const QString openText = openLabel();
  const QString editText = editLabel();
  const qreal desiredOpenW = std::clamp(
      std::ceil(QFontMetricsF(chromeFont(11, false)).horizontalAdvance(openText)) +
          24.0,
      64.0, 140.0);
  const qreal desiredEditW = std::clamp(
      std::ceil(QFontMetricsF(chromeFont(11, true)).horizontalAdvance(editText)) +
          24.0,
      64.0, 140.0);
  const qreal maxCombined = std::max(56.0, availW - kActionButtonGap);
  qreal openW = desiredOpenW;
  qreal editW = desiredEditW;
  if (openW + editW > maxCombined) {
    const qreal scale = maxCombined / (openW + editW);
    openW = std::max(28.0, std::floor(openW * scale));
    editW = std::max(28.0, maxCombined - openW);
  }
  const qreal btnY =
      card.bottom() - kProgressBarHeight - 10.0 - kActionButtonHeight;
  const QRectF editRect(card.right() - kCardPadX - editW, btnY, editW,
                        kActionButtonHeight);
  const QRectF openRect(editRect.left() - kActionButtonGap - openW, btnY, openW,
                        kActionButtonHeight);
  return {openRect, editRect};
}

QRectF OverlayToastPanel::openButtonRect() const {
  return actionButtonRects().first;
}

QRectF OverlayToastPanel::editButtonRect() const {
  return actionButtonRects().second;
}

qreal OverlayToastPanel::progressRemaining() const {
  if (dismissed_ || !active_ || totalDurationMs_ <= 0)
    return 0.0;
  const qint64 rem =
      hovered_ ? remainingMs_
               : std::max<qint64>(0, remainingMs_ - activeClock_.elapsed());
  return std::clamp(
      static_cast<qreal>(rem) / static_cast<qreal>(totalDurationMs_), 0.0, 1.0);
}

void OverlayToastPanel::applyInputRegion() {
  QWindow *win = surfaceWindow();
  if (!win)
    return;
  if (dismissed_ || !active_) {
    win->setMask(QRegion(-1, -1, 1, 1));
    return;
  }
  win->setMask(QRegion(cardRect().toAlignedRect()));
}

void OverlayToastPanel::setHovered(bool hovered) {
  if (hovered_ == hovered || dismissed_ || !active_)
    return;
  hovered_ = hovered;
  if (hovered_) {
    if (layer_)
      layer_->setKeyboardInteractivity(
          LayerShellQt::Window::KeyboardInteractivityExclusive);
    setFocus(Qt::OtherFocusReason);
    const qint64 elapsed =
        activeClock_.isValid() ? std::max<qint64>(0, activeClock_.elapsed()) : 0;
    remainingMs_ = std::max<qint64>(0, remainingMs_ - elapsed);
    expiryTimer_.stop();
    animTimer_.stop();
  } else {
    clearFocus();
    if (layer_)
      layer_->setKeyboardInteractivity(
          LayerShellQt::Window::KeyboardInteractivityNone);
    if (remainingMs_ <= 0) {
      dismiss();
      return;
    }
    activeClock_.restart();
    expiryTimer_.start(static_cast<int>(remainingMs_));
    animTimer_.start();
  }
  update(cardDirtyRect());
}

void OverlayToastPanel::launchDetached(const QString &program,
                                       const QStringList &arguments) {
  if (data_.launcher) {
    static_cast<void>(data_.launcher(program, arguments));
    return;
  }
  launchFutures_.addFuture(QtConcurrent::run([program, arguments] {
    if (!QProcess::startDetached(program, arguments))
      qWarning("Could not start %s", qPrintable(program));
  }));
}

void OverlayToastPanel::triggerOpen() {
  if (!data_.savedPath.isEmpty())
    launchDetached(QStringLiteral("xdg-open"), {data_.savedPath});
  dismiss();
}

void OverlayToastPanel::triggerEdit() {
  QString omasnap = QDir(QCoreApplication::applicationDirPath())
                        .filePath(QStringLiteral("omasnap"));
  if (!QFileInfo::exists(omasnap))
    omasnap = QStringLiteral("omasnap");
  QStringList arguments;
  if (!data_.recentId.isEmpty())
    arguments << QStringLiteral("--recent") << data_.recentId;
  if (!data_.savedPath.isEmpty())
    arguments << data_.savedPath;
  if (!arguments.isEmpty())
    launchDetached(omasnap, arguments);
  dismiss();
}

void OverlayToastPanel::enterEvent(QEnterEvent *event) {
  if (active_ && !dismissed_) {
    cursor_ = event->position();
    setHovered(cardRect().contains(cursor_));
    const bool overButton = openButtonRect().contains(cursor_) ||
                            editButtonRect().contains(cursor_) ||
                            closeButtonRect().contains(cursor_);
    setCursor(overButton ? Qt::PointingHandCursor : Qt::ArrowCursor);
    update(cardDirtyRect());
  }
  QWidget::enterEvent(event);
}

void OverlayToastPanel::keyPressEvent(QKeyEvent *event) {
  if (active_ && !dismissed_) {
    const bool dismissKey =
        event->key() == Qt::Key_Escape ||
        (event->key() == Qt::Key_W && event->modifiers() == Qt::MetaModifier);
    if (dismissKey) {
      dismiss();
      event->accept();
      return;
    }
  }
  QWidget::keyPressEvent(event);
}

void OverlayToastPanel::leaveEvent(QEvent *event) {
  if (active_ && !dismissed_) {
    cursor_ = {-1.0, -1.0};
    setCursor(Qt::ArrowCursor);
    setHovered(false);
    update(cardDirtyRect());
  }
  QWidget::leaveEvent(event);
}

void OverlayToastPanel::mouseMoveEvent(QMouseEvent *event) {
  if (!active_ || dismissed_)
    return;
  cursor_ = event->position();
  setHovered(cardRect().contains(cursor_));
  const bool overButton = openButtonRect().contains(cursor_) ||
                          editButtonRect().contains(cursor_) ||
                          closeButtonRect().contains(cursor_);
  setCursor(overButton ? Qt::PointingHandCursor : Qt::ArrowCursor);
  update(cardDirtyRect());
}

void OverlayToastPanel::mousePressEvent(QMouseEvent *event) {
  if (!active_ || dismissed_ || event->button() != Qt::LeftButton)
    return;
  const QPointF pos = event->position();
  if (closeButtonRect().contains(pos)) {
    dismiss();
    event->accept();
    return;
  }
  if (openButtonRect().contains(pos)) {
    triggerOpen();
    event->accept();
    return;
  }
  if (editButtonRect().contains(pos)) {
    triggerEdit();
    event->accept();
    return;
  }
}

void OverlayToastPanel::resizeEvent(QResizeEvent *event) {
  QWidget::resizeEvent(event);
  if (active_ && !dismissed_ && isVisible()) {
    applyInputRegion();
    update();
  }
}

void OverlayToastPanel::paintEvent(QPaintEvent *event) {
  const QRegion dirtyRegion =
      event && !event->region().isEmpty() ? event->region() : QRegion(rect());
  QPainter painter(this);
  painter.setClipRegion(dirtyRegion);
  painter.setCompositionMode(QPainter::CompositionMode_Source);
  painter.fillRect(dirtyRegion.boundingRect(), Qt::transparent);
  if (!active_ || dismissed_)
    return;

  const QRect dirty = cardDirtyRect();
  if (!dirtyRegion.intersects(dirty))
    return;

  painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
  painter.setRenderHints(QPainter::Antialiasing |
                         QPainter::SmoothPixmapTransform |
                         QPainter::TextAntialiasing);

  const ChromeTheme &theme = chromeTheme();
  const QRectF card = cardRect();
  const qreal progress = progressRemaining();

  // Drop shadow
  painter.setPen(Qt::NoPen);
  painter.setBrush(chromeAlpha(theme.scrim, 120));
  painter.drawRoundedRect(card.adjusted(-3.0, -2.0, 3.0, 4.0), kCardRadius + 2.0,
                          kCardRadius + 2.0);

  // Card surface + accent border
  painter.setPen(QPen(chromeAlpha(theme.accent, 195), 1.5));
  painter.setBrush(chromeAlpha(theme.surface, 245));
  painter.drawRoundedRect(card, kCardRadius, kCardRadius);

  // Bottom draining progress bar clipped to card
  if (progress > 0.001) {
    painter.save();
    QPainterPath clipPath;
    clipPath.addRoundedRect(card.adjusted(1.0, 1.0, -1.0, -1.0),
                            kCardRadius - 1.0, kCardRadius - 1.0);
    painter.setClipPath(clipPath);
    const QRectF track(card.left(), card.bottom() - kProgressBarHeight,
                       card.width(), kProgressBarHeight);
    painter.setPen(Qt::NoPen);
    painter.setBrush(chromeAlpha(theme.foreground, 26));
    painter.drawRect(track);
    painter.setBrush(theme.accent);
    painter.drawRect(QRectF(card.left(), card.bottom() - kProgressBarHeight,
                            card.width() * progress, kProgressBarHeight));
    painter.restore();
  }

  // 48x48 thumbnail
  const QRectF thumb = thumbnailRect();
  painter.save();
  QPainterPath thumbClip;
  thumbClip.addRoundedRect(thumb, kThumbRadius, kThumbRadius);
  painter.setClipPath(thumbClip);
  painter.setPen(Qt::NoPen);
  painter.setBrush(chromeAlpha(theme.scrim, 95));
  painter.drawRect(thumb);
  if (!data_.thumbnail.isNull()) {
    const QSizeF imgSize(data_.thumbnail.size());
    const qreal scale = std::min(thumb.width() / std::max<qreal>(1.0, imgSize.width()),
                                 thumb.height() / std::max<qreal>(1.0, imgSize.height()));
    const QSizeF drawnSize(imgSize.width() * scale, imgSize.height() * scale);
    const QRectF target(thumb.center().x() - drawnSize.width() / 2.0,
                        thumb.center().y() - drawnSize.height() / 2.0,
                        drawnSize.width(), drawnSize.height());
    painter.drawImage(target, data_.thumbnail);
  }
  painter.restore();
  painter.setPen(QPen(chromeAlpha(theme.foreground, 36), 1.0));
  painter.setBrush(Qt::NoBrush);
  painter.drawRoundedRect(thumb, kThumbRadius, kThumbRadius);

  const QRectF closeRect = closeButtonRect();
  const QRectF openRect = openButtonRect();
  const QRectF editRect = editButtonRect();

  // Title & subtitle
  const qreal textLeft = thumb.right() + kThumbGap;
  const qreal titleWidth = std::max<qreal>(0.0, closeRect.left() - 8.0 - textLeft);
  const qreal subWidth =
      std::max<qreal>(0.0, card.right() - kCardPadX - textLeft);

  const QFont titleFont = chromeFont(13, true);
  painter.setFont(titleFont);
  painter.setPen(theme.foreground);
  const QString elidedTitle =
      QFontMetricsF(titleFont).elidedText(data_.title, Qt::ElideRight, titleWidth);
  painter.drawText(QRectF(textLeft, thumb.top(), titleWidth, 22.0),
                   Qt::AlignLeft | Qt::AlignVCenter, elidedTitle);

  if (!data_.subtitle.isEmpty()) {
    const QFont subFont = chromeFont(11, false);
    painter.setFont(subFont);
    painter.setPen(theme.muted);
    const QString elidedSub =
        QFontMetricsF(subFont).elidedText(data_.subtitle, Qt::ElideRight, subWidth);
    painter.drawText(QRectF(textLeft, thumb.top() + 24.0, subWidth, 18.0),
                     Qt::AlignLeft | Qt::AlignVCenter, elidedSub);
  }

  const auto drawButton = [&](const QRectF &buttonRect, const QString &label,
                              bool emphasize) {
    const bool hovered = buttonRect.contains(cursor_);
    const QBrush borderBrush =
        emphasize ? QBrush(chromeAlpha(theme.accent, hovered ? 240 : 180))
                  : (hovered ? theme.buttonHoverBorder : theme.buttonBorder)
                        .brush(buttonRect);
    const QColor fill = emphasize
                            ? chromeAlpha(theme.accent, hovered ? 64 : 40)
                            : (hovered ? theme.buttonHover : theme.button);
    painter.setPen(QPen(borderBrush, 1.0));
    painter.setBrush(fill);
    painter.drawRoundedRect(buttonRect, 7.0, 7.0);
    const QFont btnFont = chromeFont(11, emphasize);
    painter.setFont(btnFont);
    painter.setPen(emphasize ? theme.foreground
                             : (hovered ? theme.buttonHoverText
                                        : theme.buttonText));
    const QString text =
        label == QStringLiteral("×")
            ? label
            : QFontMetricsF(btnFont).elidedText(
                  label, Qt::ElideRight,
                  std::max<qreal>(0.0, buttonRect.width() - 10.0));
    painter.drawText(buttonRect, Qt::AlignCenter, text);
  };

  drawButton(closeRect, QStringLiteral("×"), false);
  drawButton(openRect, openLabel(), false);
  drawButton(editRect, editLabel(), true);
}
