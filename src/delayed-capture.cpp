/** @fileoverview Click-through countdown overlay (see delayed-capture.hpp). */
#include "delayed-capture.hpp"

#include "chrome-theme.hpp"
#include "overlay-chrome.hpp"
#include "overlay-dismissal.hpp"

#include <LayerShellQt/Window>

#include <QtConcurrent/QtConcurrentRun>

#include <QCoreApplication>
#include <QDir>
#include <QEnterEvent>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QFontMetricsF>
#include <QFutureWatcher>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QRegion>
#include <QResizeEvent>
#include <QScreen>
#include <QWindow>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <mutex>
#include <optional>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

namespace {
constexpr qreal kPillHeight = 42.0;
constexpr qreal kPillRadius = 12.0;
constexpr qreal kPillGap = 14.0;
constexpr qreal kPillPadX = 14.0;
constexpr qreal kActionButtonHeight = 26.0;
constexpr qreal kNowButtonWidth = 50.0;
constexpr qreal kCancelButtonWidth = 28.0;
constexpr qreal kItemGap = 8.0;
constexpr qreal kDotSize = 8.0;
constexpr qreal kMinRegionForBadge = 140.0;
constexpr qreal kMinBadgeDiameter = 88.0;
constexpr qreal kMaxBadgeDiameter = 132.0;
constexpr int kAnimFrameMs = 33;
constexpr int kCursorPollMs = 45;
constexpr qreal kPulseDurationMs = 240.0;
constexpr qreal kDodgeTriggerPad = 24.0;
constexpr qreal kDodgeClearancePad = 48.0;
constexpr int kDodgeCooldownMs = 220;
constexpr int kMaxTrailSamples = 12;
constexpr int kRaiseDebounceMs = 90;
constexpr int kSelfRaiseCooldownMs = 250;
constexpr qint64 kPreShutterGuardMs = 220;
constexpr size_t kMaxEventLineBytes = 4096;

qreal distanceBetween(const QPointF &a, const QPointF &b) {
  return std::hypot(a.x() - b.x(), a.y() - b.y());
}

QPointF clampPointToRect(const QPointF &point, const QRectF &bounds) {
  if (bounds.isEmpty())
    return bounds.center();
  return {std::clamp(point.x(), bounds.left(), bounds.right()),
          std::clamp(point.y(), bounds.top(), bounds.bottom())};
}

bool isValidOwnedSocket(const QString &path) {
  const QByteArray encoded = QFile::encodeName(path);
  if (encoded.isEmpty())
    return false;
  struct stat st {};
  return ::lstat(encoded.constData(), &st) == 0 && S_ISSOCK(st.st_mode) &&
         st.st_uid == ::geteuid();
}

QString hyprlandSocketPathFor(const QString &socketName) {
  const QString signature = qEnvironmentVariable("HYPRLAND_INSTANCE_SIGNATURE");
  if (signature.isEmpty())
    return {};
  const QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR");
  if (!runtime.isEmpty()) {
    const QString candidate = QDir(runtime).filePath(
        QStringLiteral("hypr/%1/%2").arg(signature, socketName));
    if (isValidOwnedSocket(candidate))
      return candidate;
  }
  const QString tmpCandidate =
      QStringLiteral("/tmp/hypr/%1/%2").arg(signature, socketName);
  if (isValidOwnedSocket(tmpCandidate))
    return tmpCandidate;
  return {};
}

QString hyprlandSocketPath() {
  return hyprlandSocketPathFor(QStringLiteral(".socket.sock"));
}

QString hyprlandEventSocketPath() {
  return hyprlandSocketPathFor(QStringLiteral(".socket2.sock"));
}

std::optional<QPointF> queryHyprlandCursorPos(const QString &socketPath) {
  if (socketPath.isEmpty())
    return std::nullopt;
  const QByteArray encoded = QFile::encodeName(socketPath);
  sockaddr_un address{};
  if (encoded.isEmpty() ||
      encoded.size() >= static_cast<qsizetype>(sizeof(address.sun_path)))
    return std::nullopt;
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, encoded.constData(),
              static_cast<size_t>(encoded.size()) + 1);

  const int fd =
      ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0)
    return std::nullopt;

  const auto waitSocket = [fd](short events) -> bool {
    pollfd pfd{fd, events, 0};
    for (;;) {
      const int ready = ::poll(&pfd, 1, 40);
      if (ready < 0 && errno == EINTR)
        continue;
      if (ready <= 0 || (pfd.revents & POLLERR) != 0)
        return false;
      if (events == POLLOUT)
        return (pfd.revents & POLLHUP) == 0 && (pfd.revents & POLLOUT) != 0;
      return (pfd.revents & (POLLIN | POLLHUP)) != 0;
    }
  };

  int connectResult = 0;
  do {
    connectResult = ::connect(
        fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address));
  } while (connectResult != 0 && errno == EINTR);
  if (connectResult != 0 && errno != EISCONN) {
    if (errno != EINPROGRESS && errno != EAGAIN) {
      ::close(fd);
      return std::nullopt;
    }
    int sockErr = 0;
    socklen_t errLen = sizeof(sockErr);
    if (!waitSocket(POLLOUT) ||
        ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &sockErr, &errLen) != 0 ||
        sockErr != 0) {
      ::close(fd);
      return std::nullopt;
    }
  }

  static constexpr char kCmd[] = "cursorpos";
  const char *sendPtr = kCmd;
  size_t sendRemaining = sizeof(kCmd) - 1;
  while (sendRemaining > 0) {
    const ssize_t sent = ::send(fd, sendPtr, sendRemaining, MSG_NOSIGNAL);
    if (sent < 0) {
      if (errno == EINTR)
        continue;
      if ((errno == EAGAIN || errno == EWOULDBLOCK) && waitSocket(POLLOUT))
        continue;
      ::close(fd);
      return std::nullopt;
    }
    if (sent == 0) {
      ::close(fd);
      return std::nullopt;
    }
    sendPtr += sent;
    sendRemaining -= static_cast<size_t>(sent);
  }

  std::array<char, 128> buf{};
  size_t total = 0;
  while (total < buf.size() - 1) {
    const ssize_t n =
        ::recv(fd, buf.data() + total, buf.size() - 1 - total, 0);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      if ((errno == EAGAIN || errno == EWOULDBLOCK) && waitSocket(POLLIN))
        continue;
      ::close(fd);
      return std::nullopt;
    }
    if (n == 0)
      break;
    total += static_cast<size_t>(n);
    if (std::memchr(buf.data(), '\n', total) != nullptr)
      break;
  }
  ::close(fd);
  if (total == 0)
    return std::nullopt;

  const QString reply =
      QString::fromLatin1(buf.data(), static_cast<qsizetype>(total));
  const QStringList parts = reply.split(QLatin1Char(','));
  if (parts.size() != 2)
    return std::nullopt;
  bool okX = false;
  bool okY = false;
  const qreal x = parts.at(0).trimmed().toDouble(&okX);
  const qreal y = parts.at(1).trimmed().toDouble(&okY);
  if (!okX || !okY || !std::isfinite(x) || !std::isfinite(y))
    return std::nullopt;
  return QPointF(x, y);
}

void drawCornerBrackets(QPainter &painter, const QRectF &frame, qreal arm,
                        qreal width, const QColor &halo, const QColor &stroke) {
  const qreal clampedArm =
      std::min({arm, frame.width() * 0.35, frame.height() * 0.35});
  if (clampedArm < 4.0)
    return;

  const auto paintCorners = [&](const QPen &pen) {
    painter.setPen(pen);
    painter.setBrush(Qt::NoBrush);
    painter.drawLine(QPointF(frame.left(), frame.top() + clampedArm),
                     frame.topLeft());
    painter.drawLine(frame.topLeft(),
                     QPointF(frame.left() + clampedArm, frame.top()));
    painter.drawLine(QPointF(frame.right() - clampedArm, frame.top()),
                     frame.topRight());
    painter.drawLine(frame.topRight(),
                     QPointF(frame.right(), frame.top() + clampedArm));
    painter.drawLine(QPointF(frame.right(), frame.bottom() - clampedArm),
                     frame.bottomRight());
    painter.drawLine(frame.bottomRight(),
                     QPointF(frame.right() - clampedArm, frame.bottom()));
    painter.drawLine(QPointF(frame.left() + clampedArm, frame.bottom()),
                     frame.bottomLeft());
    painter.drawLine(frame.bottomLeft(),
                     QPointF(frame.left(), frame.bottom() - clampedArm));
  };

  QPen haloPen(halo, width + 3.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
  paintCorners(haloPen);
  QPen strokePen(stroke, width, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
  paintCorners(strokePen);
}
} // namespace

struct DelayedCapturePanel::PointerPollState {
  std::mutex mutex;
  int wakeFds[2]{-1, -1};
  bool stop = false;
  DelayedCapturePanel *panel = nullptr;

  ~PointerPollState() {
    for (int &fd : wakeFds) {
      if (fd >= 0) {
        ::close(fd);
        fd = -1;
      }
    }
  }
};

DelayedCapturePanel::DelayedCapturePanel(MonitorInfo monitor,
                                         LayerShellQt::Window *layer,
                                         QWidget *parent)
    : QWidget(parent), monitor_(std::move(monitor)), layer_(layer) {
  setMouseTracking(true);
  setFocusPolicy(Qt::StrongFocus);
  setAttribute(Qt::WA_TranslucentBackground);
  if (parent)
    setGeometry(parent->rect());

  countdownTimer_.setSingleShot(false);
  connect(&countdownTimer_, &QTimer::timeout, this, [this] {
    if (released_ || capturing_)
      return;
    const bool wasFinal = remainingSeconds_ <= 1;
    --remainingSeconds_;
    if (remainingSeconds_ <= 0) {
      remainingSeconds_ = 0;
      triggerCapture();
      return;
    }
    const bool nowFinal = remainingSeconds_ <= 1;
    tickClock_.restart();
    const QRect oldPill = lastPillDirtyRect_;
    const QRect oldBadge = lastBadgeDirtyRect_;
    applyInputRegion();
    const QRect newPill = pillDirtyRect();
    const QRect newBadge = badgeDirtyRect();
    lastPillDirtyRect_ = newPill;
    lastBadgeDirtyRect_ = newBadge;
    QRegion dirty;
    if (!oldPill.isEmpty())
      dirty += oldPill;
    if (!newPill.isEmpty())
      dirty += newPill;
    if (!oldBadge.isEmpty())
      dirty += oldBadge;
    if (!newBadge.isEmpty())
      dirty += newBadge;
    if (wasFinal != nowFinal)
      dirty += targetFrameDirtyRegion();
    if (!dirty.isEmpty())
      update(dirty);
  });

  animTimer_.setSingleShot(false);
  connect(&animTimer_, &QTimer::timeout, this, [this] {
    if (released_ || capturing_)
      return;
    const QRect oldBadge = lastBadgeDirtyRect_;
    stepBadgeAnimation();
    const QRect newBadge = badgeDirtyRect();
    lastBadgeDirtyRect_ = newBadge;
    const QRect oldPill = lastPillDirtyRect_;
    const QRect newPill = pillDirtyRect();
    lastPillDirtyRect_ = newPill;
    QRegion dirty;
    if (!oldBadge.isEmpty())
      dirty += oldBadge;
    if (!newBadge.isEmpty())
      dirty += newBadge;
    if (!oldPill.isEmpty())
      dirty += oldPill;
    if (!newPill.isEmpty())
      dirty += newPill;
    if (!dirty.isEmpty())
      update(dirty);
  });

  minSettleTimer_.setSingleShot(true);
  connect(&minSettleTimer_, &QTimer::timeout, this, [this] {
    minSettleDone_ = true;
    if (released_ || !capturing_)
      return;
    if (pendingUpdateFrames_ == 0 || !observedWindow_) {
      settleTimer_.stop();
      clearFrameSync();
      launchWorker();
    }
  });

  settleTimer_.setSingleShot(true);
  connect(&settleTimer_, &QTimer::timeout, this, [this] {
    minSettleTimer_.stop();
    clearFrameSync();
    if (!released_ && capturing_)
      launchWorker();
  });

  raiseOverlayTimer_.setSingleShot(true);
  raiseOverlayTimer_.setInterval(kRaiseDebounceMs);
  connect(&raiseOverlayTimer_, &QTimer::timeout, this,
          [this] { performOverlayRaise(); });
}

DelayedCapturePanel::~DelayedCapturePanel() { release(); }

void DelayedCapturePanel::begin(const QRectF &region, int delaySeconds,
                                bool fullscreen) {
  countdownTimer_.stop();
  animTimer_.stop();
  minSettleTimer_.stop();
  settleTimer_.stop();
  raiseOverlayTimer_.stop();
  minSettleDone_ = false;
  stopPointerPoller();
  clearFrameSync();
  if (captureCancel_) {
    captureCancel_->store(true, std::memory_order_release);
    captureCancel_.reset();
  }
  ++generation_;

  if (parentWidget())
    setGeometry(parentWidget()->rect());

  region_ = region;
  fullscreen_ = fullscreen;
  totalSeconds_ = std::max(1, delaySeconds);
  remainingSeconds_ = totalSeconds_;
  capturing_ = false;
  released_ = false;
  raiseCount_ = 0;
  pointerTrail_.clear();
  dodgeCooldown_.invalidate();
  selfRaiseCooldown_.invalidate();

  badgeInitialized_ = false;
  badgeCenter_ = defaultBadgeCenter();
  badgeTarget_ = badgeCenter_;
  badgeInitialized_ = !badgeRect().isEmpty();

  // Release exclusive focus immediately so menus, bar popups, and windows
  // underneath stay live and receive clicks normally during the countdown.
  if (layer_)
    layer_->setKeyboardInteractivity(
        LayerShellQt::Window::KeyboardInteractivityNone);
  setCursor(Qt::ArrowCursor);
  applyInputRegion();
  lastBadgeDirtyRect_ = badgeDirtyRect();
  lastPillDirtyRect_ = pillDirtyRect();
  show();
  raise();

  totalClock_.start();
  tickClock_.start();
  update();

  countdownTimer_.start(std::max(1, tickIntervalMs_));
  if (tickIntervalMs_ >= 200) {
    animTimer_.start(kAnimFrameMs);
    startPointerPoller();
  }
}

void DelayedCapturePanel::release() {
  if (released_)
    return;
  released_ = true;
  ++generation_;
  countdownTimer_.stop();
  animTimer_.stop();
  minSettleTimer_.stop();
  settleTimer_.stop();
  raiseOverlayTimer_.stop();
  minSettleDone_ = false;
  selfRaiseCooldown_.invalidate();
  stopPointerPoller();
  clearFrameSync();
  if (captureCancel_) {
    captureCancel_->store(true, std::memory_order_release);
    captureCancel_.reset();
  }
  if (QWindow *window = surfaceWindow())
    window->setMask(QRegion());
  if (layer_)
    layer_->setKeyboardInteractivity(
        LayerShellQt::Window::KeyboardInteractivityNone);
  hide();
}

QWindow *DelayedCapturePanel::surfaceWindow() const {
  const QWidget *top = window();
  return top ? top->windowHandle() : nullptr;
}

qreal DelayedCapturePanel::pillWidth(bool compact) const {
  const QFont mono = chromeMonoFont(15, true);
  const QString countText = QStringLiteral("%1s").arg(remainingSeconds_);
  qreal textWidth =
      kDotSize + 8.0 + QFontMetricsF(mono).horizontalAdvance(countText);
  if (!compact) {
    const QFont labelFont = chromeFont(12, true);
    const QString leadText = QStringLiteral("Capturing in");
    textWidth += QFontMetricsF(labelFont).horizontalAdvance(leadText) + 6.0;
  }
  return kPillPadX + textWidth + kItemGap + 4.0 + kNowButtonWidth + kItemGap +
         kCancelButtonWidth + kPillPadX;
}

bool DelayedCapturePanel::compactPillLabel() const {
  const OverlaySafeMargins margins = overlaySafeMargins(this);
  return pillWidth(false) > (width() - margins.left - margins.right);
}

QRectF DelayedCapturePanel::pillRect() const {
  const OverlaySafeMargins margins = overlaySafeMargins(this);
  const qreal widthPx = pillWidth(compactPillLabel());

  const qreal maxX =
      std::max(margins.left, width() - widthPx - margins.right);
  const qreal maxY =
      std::max(margins.top, height() - kPillHeight - margins.bottom);

  if (fullscreen_ || region_.isEmpty()) {
    return QRectF(std::clamp((width() - widthPx) / 2.0, margins.left, maxX),
                  margins.top, widthPx, kPillHeight);
  }

  // Prefer placing the pill outside the capture region so it never gets in the
  // way of what the user is opening inside the target area, and clear panel
  // bars whenever placing near any screen edge.
  const qreal centerX =
      std::clamp(region_.center().x() - widthPx / 2.0, margins.left, maxX);
  if (region_.bottom() + kPillGap + kPillHeight <= height() - margins.bottom)
    return QRectF(centerX, region_.bottom() + kPillGap, widthPx, kPillHeight);
  if (region_.top() - kPillGap - kPillHeight >= margins.top)
    return QRectF(centerX, region_.top() - kPillGap - kPillHeight, widthPx,
                  kPillHeight);
  if (region_.left() - kPillGap - widthPx >= margins.left) {
    const qreal centerY = std::clamp(region_.center().y() - kPillHeight / 2.0,
                                     margins.top, maxY);
    return QRectF(region_.left() - kPillGap - widthPx, centerY, widthPx,
                  kPillHeight);
  }
  if (region_.right() + kPillGap + widthPx <= width() - margins.right) {
    const qreal centerY = std::clamp(region_.center().y() - kPillHeight / 2.0,
                                     margins.top, maxY);
    return QRectF(region_.right() + kPillGap, centerY, widthPx, kPillHeight);
  }
  return QRectF(std::clamp((width() - widthPx) / 2.0, margins.left, maxX),
                margins.top, widthPx, kPillHeight);
}

qreal DelayedCapturePanel::badgeDiameter() const {
  if (fullscreen_ || region_.isEmpty()) {
    const qreal maxFit = std::min(width(), height()) * 0.45;
    if (maxFit < kMinBadgeDiameter)
      return 0.0;
    return std::clamp(maxFit, kMinBadgeDiameter, kMaxBadgeDiameter);
  }
  if (region_.width() < kMinRegionForBadge ||
      region_.height() < kMinRegionForBadge)
    return 0.0;
  return std::clamp(std::min(region_.width(), region_.height()) * 0.45,
                    kMinBadgeDiameter, kMaxBadgeDiameter);
}

QPointF DelayedCapturePanel::defaultBadgeCenter() const {
  if (fullscreen_ || region_.isEmpty())
    return {width() / 2.0, height() / 2.0};
  return region_.center();
}

QRectF DelayedCapturePanel::badgeRect() const {
  const qreal diameter = badgeDiameter();
  if (diameter <= 0.0)
    return {};
  const QPointF center =
      badgeInitialized_ ? badgeCenter_ : defaultBadgeCenter();
  const QRectF candidate(center.x() - diameter / 2.0,
                         center.y() - diameter / 2.0, diameter, diameter);
  if (candidate.intersects(pillRect().adjusted(-8.0, -8.0, 8.0, 8.0)))
    return {};
  return candidate;
}

QRect DelayedCapturePanel::badgeDirtyRect() const {
  const QRectF badge = badgeRect();
  if (badge.isEmpty())
    return {};
  return badge.adjusted(-18.0, -18.0, 18.0, 18.0)
      .toAlignedRect()
      .intersected(rect());
}

QRect DelayedCapturePanel::pillDirtyRect() const {
  return pillRect()
      .adjusted(-5.0, -5.0, 5.0, 6.0)
      .toAlignedRect()
      .intersected(rect());
}

QRegion DelayedCapturePanel::targetFrameDirtyRegion() const {
  const QRect bounds = rect();
  if (bounds.isEmpty())
    return {};
  if (fullscreen_ || region_.isEmpty()) {
    QRegion region;
    region += QRect(0, 0, bounds.width(), 12);
    region += QRect(0, bounds.height() - 12, bounds.width(), 12);
    region += QRect(0, 0, 12, bounds.height());
    region += QRect(bounds.width() - 12, 0, 12, bounds.height());
    region += QRect(0, 0, 36, 36);
    region += QRect(bounds.width() - 36, 0, 36, 36);
    region += QRect(0, bounds.height() - 36, 36, 36);
    region += QRect(bounds.width() - 36, bounds.height() - 36, 36, 36);
    return region.intersected(bounds);
  }
  const QRect outerExtent = region_.adjusted(-11.0, -11.0, 11.0, 11.0)
                                .toAlignedRect()
                                .intersected(bounds);
  return QRegion(outerExtent).subtracted(QRegion(region_.toAlignedRect()));
}

QRectF DelayedCapturePanel::nowButtonRect() const {
  const QRectF pill = pillRect();
  const qreal y = pill.top() + (pill.height() - kActionButtonHeight) / 2.0;
  const qreal cancelLeft = pill.right() - kPillPadX - kCancelButtonWidth;
  return QRectF(cancelLeft - kItemGap - kNowButtonWidth, y, kNowButtonWidth,
                kActionButtonHeight);
}

QRectF DelayedCapturePanel::cancelButtonRect() const {
  const QRectF pill = pillRect();
  const qreal y = pill.top() + (pill.height() - kActionButtonHeight) / 2.0;
  return QRectF(pill.right() - kPillPadX - kCancelButtonWidth, y,
                kCancelButtonWidth, kActionButtonHeight);
}

qreal DelayedCapturePanel::progressRemaining() const {
  if (totalSeconds_ <= 0)
    return 0.0;
  if (totalClock_.isValid() && tickIntervalMs_ >= 200) {
    const qreal totalMs =
        static_cast<qreal>(totalSeconds_) * static_cast<qreal>(tickIntervalMs_);
    return std::clamp(
        1.0 - static_cast<qreal>(totalClock_.elapsed()) / totalMs, 0.0, 1.0);
  }
  return std::clamp(static_cast<qreal>(remainingSeconds_) /
                        static_cast<qreal>(totalSeconds_),
                    0.0, 1.0);
}

qint64 DelayedCapturePanel::remainingCountdownMs() const {
  if (released_ || capturing_ || remainingSeconds_ <= 0 ||
      !countdownTimer_.isActive())
    return 0;
  const qint64 stepMs = std::max(1, tickIntervalMs_);
  const qint64 currentTickRemaining =
      std::max<qint64>(0, countdownTimer_.remainingTime());
  return static_cast<qint64>(remainingSeconds_ - 1) * stepMs +
         currentTickRemaining;
}

qreal DelayedCapturePanel::tickPulse() const {
  if (!tickClock_.isValid() || tickIntervalMs_ < 200)
    return 0.0;
  const qreal elapsed = static_cast<qreal>(tickClock_.elapsed());
  if (elapsed >= kPulseDurationMs)
    return 0.0;
  const qreal t = 1.0 - (elapsed / kPulseDurationMs);
  return t * t;
}

QPointF DelayedCapturePanel::pickDodgeTarget(const QPointF &pointerPos) const {
  const qreal diameter = badgeDiameter();
  if (diameter <= 0.0)
    return badgeTarget_;
  const qreal radius = diameter / 2.0;
  const QRectF pillKeepout = pillRect().adjusted(-12.0, -12.0, 12.0, 12.0);
  const qreal minClearDist = radius + kDodgeClearancePad;

  const OverlaySafeMargins margins = overlaySafeMargins(this);
  const qreal leftBound = margins.left + radius + 6.0;
  const qreal topBound = margins.top + radius + 16.0;
  const qreal rightInset = margins.right + radius + 6.0;
  const qreal bottomInset = margins.bottom + radius + 6.0;
  const QRectF screenBounds(
      leftBound, topBound,
      std::max(1.0, width() - leftBound - rightInset),
      std::max(1.0, height() - topBound - bottomInset));
  QRectF preferredBounds = screenBounds;
  if (!fullscreen_ && !region_.isEmpty()) {
    const qreal inset = radius + 14.0;
    const QRectF inner(region_.left() + inset, region_.top() + inset,
                       region_.width() - 2.0 * inset,
                       region_.height() - 2.0 * inset);
    if (inner.width() >= 20.0 && inner.height() >= 20.0)
      preferredBounds = inner.intersected(screenBounds);
  }

  // Find where the pointer came from using the recent approach trail.
  QPointF approachOrigin;
  bool hasOrigin = false;
  for (qsizetype i = pointerTrail_.size() - 1; i >= 0; --i) {
    const QPointF &sample = pointerTrail_.at(i);
    if (distanceBetween(sample, badgeTarget_) >= radius + 90.0 &&
        distanceBetween(sample, pointerPos) >= 60.0) {
      approachOrigin = sample;
      hasOrigin = true;
      break;
    }
  }
  if (!hasOrigin && !pointerTrail_.isEmpty()) {
    const QPointF &oldest = pointerTrail_.first();
    if (distanceBetween(oldest, pointerPos) >= 24.0) {
      approachOrigin = oldest;
      hasOrigin = true;
    }
  }
  if (!hasOrigin) {
    // No approach history yet (e.g. pointer started directly on the badge):
    // mirror across the home center.
    const QPointF home = defaultBadgeCenter();
    approachOrigin = home + (home - pointerPos);
  }

  const auto isClear = [&](const QPointF &center) {
    const QRectF rect(center.x() - radius, center.y() - radius, diameter,
                      diameter);
    if (rect.intersects(pillKeepout))
      return false;
    return distanceBetween(center, pointerPos) >= minClearDist;
  };

  const auto tryBounds = [&](const QRectF &bounds) -> std::optional<QPointF> {
    if (bounds.isEmpty())
      return std::nullopt;

    // 1. Primary choice: shift toward the region where the pointer came from.
    const QPointF delta = approachOrigin - pointerPos;
    const qreal deltaLen = std::hypot(delta.x(), delta.y());
    if (deltaLen >= 12.0) {
      const QPointF unit(delta.x() / deltaLen, delta.y() / deltaLen);
      const qreal desiredDist =
          std::clamp(deltaLen, diameter + 54.0, diameter + 200.0);
      const QPointF shifted =
          clampPointToRect(pointerPos + unit * desiredDist, bounds);
      if (isClear(shifted))
        return shifted;
    }

    // 2. Fallback: pick the best clear anchor in these bounds that stays
    //    closest to where the pointer came from.
    const QPointF mid = bounds.center();
    const QVector<QPointF> candidates = {
        clampPointToRect(approachOrigin, bounds),
        bounds.topLeft(),
        bounds.topRight(),
        bounds.bottomLeft(),
        bounds.bottomRight(),
        QPointF(mid.x(), bounds.top()),
        QPointF(mid.x(), bounds.bottom()),
        QPointF(bounds.left(), mid.y()),
        QPointF(bounds.right(), mid.y()),
    };

    std::optional<QPointF> best;
    qreal bestScore = std::numeric_limits<qreal>::max();
    for (const QPointF &cand : candidates) {
      if (!isClear(cand))
        continue;
      const qreal distToOrigin = distanceBetween(cand, approachOrigin);
      if (distToOrigin < bestScore) {
        bestScore = distToOrigin;
        best = cand;
      }
    }
    return best;
  };

  if (const std::optional<QPointF> local = tryBounds(preferredBounds))
    return *local;
  if (preferredBounds != screenBounds) {
    if (const std::optional<QPointF> fallback = tryBounds(screenBounds))
      return *fallback;
  }
  return badgeTarget_;
}

void DelayedCapturePanel::startPointerPoller() {
  stopPointerPoller();
  if (released_ || capturing_ || !layer_ || tickIntervalMs_ < 200)
    return;

  auto state = std::make_shared<PointerPollState>();
  if (::pipe2(state->wakeFds, O_NONBLOCK | O_CLOEXEC) != 0) {
    state->wakeFds[0] = -1;
    state->wakeFds[1] = -1;
  }
  state->panel = this;
  pointerPollState_ = state;
  const quint64 generation = generation_;
  const bool initialPollCursor = badgeInitialized_;

  static_cast<void>(QtConcurrent::run([state, generation, initialPollCursor] {
    using Clock = std::chrono::steady_clock;
    const QString socketPath =
        initialPollCursor ? hyprlandSocketPath() : QString();
    const QString eventSocketPath = hyprlandEventSocketPath();
    bool pollCursor = initialPollCursor && !socketPath.isEmpty();
    if (!pollCursor && eventSocketPath.isEmpty())
      return;

    int consecutiveFailures = 0;
    constexpr int kMaxConsecutiveFailures = 5;
    int eventFd = -1;
    bool eventConnecting = false;
    std::string lineBuffer;
    bool discardingLine = false;
    int backoffMs = 100;
    auto nextReconnect = Clock::now();
    auto nextCursorPoll = Clock::now();

    const auto isStopped = [&state] {
      std::unique_lock lock(state->mutex);
      return state->stop || !state->panel;
    };

    const auto closeEventSocket = [&](bool resetBackoff) {
      if (eventFd >= 0) {
        ::close(eventFd);
        eventFd = -1;
      }
      eventConnecting = false;
      lineBuffer.clear();
      discardingLine = false;
      if (resetBackoff) {
        backoffMs = 100;
      } else {
        nextReconnect = Clock::now() + std::chrono::milliseconds(backoffMs);
        backoffMs = std::min(backoffMs * 2, 2000);
      }
    };

    const auto openEventSocket = [&] {
      const QByteArray encoded = QFile::encodeName(eventSocketPath);
      sockaddr_un address{};
      if (encoded.isEmpty() ||
          encoded.size() >= static_cast<qsizetype>(sizeof(address.sun_path))) {
        closeEventSocket(false);
        return;
      }
      address.sun_family = AF_UNIX;
      std::memcpy(address.sun_path, encoded.constData(),
                  static_cast<size_t>(encoded.size()) + 1);
      const int fd =
          ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
      if (fd < 0) {
        closeEventSocket(false);
        return;
      }
      int res = 0;
      do {
        res = ::connect(fd, reinterpret_cast<const sockaddr *>(&address),
                        sizeof(address));
      } while (res != 0 && errno == EINTR);
      if (res == 0 || errno == EISCONN) {
        eventFd = fd;
        eventConnecting = false;
        return;
      }
      if (errno == EINPROGRESS || errno == EALREADY) {
        eventFd = fd;
        eventConnecting = true;
        return;
      }
      ::close(fd);
      closeEventSocket(false);
    };

    const auto dispatchOpenLayer = [&](std::string_view line) {
      while (!line.empty() && line.back() == '\r')
        line.remove_suffix(1);
      static constexpr std::string_view kPrefix = "openlayer>>";
      if (!line.starts_with(kPrefix))
        return;
      const std::string_view nsView = line.substr(kPrefix.size());
      const QString layerNamespace = QString::fromUtf8(
          nsView.data(), static_cast<qsizetype>(nsView.size()));
      std::unique_lock lock(state->mutex);
      if (state->stop || !state->panel)
        return;
      DelayedCapturePanel *panel = state->panel;
      QMetaObject::invokeMethod(
          panel,
          [panel, generation, layerNamespace] {
            if (panel->released_ || panel->capturing_ ||
                panel->generation_ != generation)
              return;
            panel->handleOpenLayerEvent(layerNamespace);
          },
          Qt::QueuedConnection);
    };

    const auto drainEventSocket = [&] {
      std::array<char, 1024> buf{};
      for (;;) {
        const ssize_t n =
            ::recv(eventFd, buf.data(), buf.size(), MSG_DONTWAIT);
        if (n > 0) {
          backoffMs = 100;
          const std::string_view chunk(buf.data(), static_cast<size_t>(n));
          size_t pos = 0;
          while (pos < chunk.size()) {
            const size_t nl = chunk.find('\n', pos);
            if (nl == std::string_view::npos) {
              if (!discardingLine) {
                if (lineBuffer.size() + (chunk.size() - pos) >
                    kMaxEventLineBytes) {
                  lineBuffer.clear();
                  discardingLine = true;
                } else {
                  lineBuffer.append(chunk.data() + pos, chunk.size() - pos);
                }
              }
              break;
            }
            if (discardingLine) {
              discardingLine = false;
            } else {
              const size_t partLen = nl - pos;
              if (lineBuffer.size() + partLen <= kMaxEventLineBytes) {
                lineBuffer.append(chunk.data() + pos, partLen);
                dispatchOpenLayer(lineBuffer);
              }
              lineBuffer.clear();
            }
            pos = nl + 1;
          }
          continue;
        }
        if (n == 0) {
          closeEventSocket(false);
          return;
        }
        if (errno == EINTR)
          continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
          return;
        closeEventSocket(false);
        return;
      }
    };

    for (;;) {
      if (isStopped()) {
        closeEventSocket(true);
        return;
      }

      const auto now = Clock::now();
      if (pollCursor && now >= nextCursorPoll) {
        const std::optional<QPointF> globalPos =
            queryHyprlandCursorPos(socketPath);
        if (globalPos) {
          consecutiveFailures = 0;
          std::unique_lock lock(state->mutex);
          if (state->stop || !state->panel) {
            lock.unlock();
            closeEventSocket(true);
            return;
          }
          DelayedCapturePanel *panel = state->panel;
          const QPointF capturedGlobal = *globalPos;
          QMetaObject::invokeMethod(
              panel,
              [panel, generation, capturedGlobal] {
                if (panel->released_ || panel->capturing_ ||
                    panel->generation_ != generation)
                  return;
                QPointF localPos(
                    capturedGlobal.x() - panel->monitor_.geometry.x(),
                    capturedGlobal.y() - panel->monitor_.geometry.y());
                const QSize geomSize = panel->monitor_.geometry.size();
                if (geomSize.width() > 0 && geomSize.height() > 0 &&
                    !panel->size().isEmpty() && panel->size() != geomSize) {
                  localPos.rx() *= static_cast<qreal>(panel->width()) /
                                   static_cast<qreal>(geomSize.width());
                  localPos.ry() *= static_cast<qreal>(panel->height()) /
                                   static_cast<qreal>(geomSize.height());
                }
                panel->handlePointerPosition(localPos);
              },
              Qt::QueuedConnection);
        } else if (++consecutiveFailures >= kMaxConsecutiveFailures) {
          pollCursor = false;
          if (eventSocketPath.isEmpty()) {
            closeEventSocket(true);
            return;
          }
        }
        nextCursorPoll = Clock::now() + std::chrono::milliseconds(kCursorPollMs);
      }

      if (!eventSocketPath.isEmpty() && eventFd < 0 &&
          Clock::now() >= nextReconnect) {
        openEventSocket();
      }

      int waitMs = kCursorPollMs;
      if (pollCursor) {
        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                             nextCursorPoll - Clock::now())
                             .count();
        waitMs = static_cast<int>(
            std::clamp<long long>(rem, 0, kCursorPollMs));
      } else if (eventFd < 0 && !eventSocketPath.isEmpty()) {
        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                             nextReconnect - Clock::now())
                             .count();
        waitMs = static_cast<int>(std::clamp<long long>(rem, 10, 250));
      } else {
        waitMs = 250;
      }

      std::array<pollfd, 2> pfds{};
      nfds_t nfds = 0;
      int wakeIndex = -1;
      int eventIndex = -1;
      if (state->wakeFds[0] >= 0) {
        wakeIndex = static_cast<int>(nfds);
        pfds[nfds++] = {state->wakeFds[0], POLLIN, 0};
      }
      if (eventFd >= 0) {
        eventIndex = static_cast<int>(nfds);
        pfds[nfds++] = {
            eventFd, static_cast<short>(eventConnecting ? POLLOUT : POLLIN), 0};
      }

      if (nfds > 0) {
        int ready = 0;
        do {
          ready = ::poll(pfds.data(), nfds, waitMs);
        } while (ready < 0 && errno == EINTR && !isStopped());
        if (wakeIndex >= 0 && (pfds[wakeIndex].revents & (POLLIN | POLLHUP))) {
          closeEventSocket(true);
          return;
        }
        if (eventIndex >= 0 && pfds[eventIndex].revents != 0) {
          const short revents = pfds[eventIndex].revents;
          if (eventConnecting) {
            int sockErr = 0;
            socklen_t errLen = sizeof(sockErr);
            if ((revents & (POLLERR | POLLHUP)) ||
                ::getsockopt(eventFd, SOL_SOCKET, SO_ERROR, &sockErr,
                             &errLen) != 0 ||
                sockErr != 0) {
              closeEventSocket(false);
            } else {
              eventConnecting = false;
              backoffMs = 100;
            }
          } else if (revents & (POLLIN | POLLERR | POLLHUP)) {
            drainEventSocket();
          }
        }
      } else {
        std::this_thread::sleep_for(
            std::chrono::milliseconds(std::max(1, waitMs)));
      }
    }
  }));
}

void DelayedCapturePanel::stopPointerPoller() {
  if (!pointerPollState_)
    return;
  {
    std::unique_lock lock(pointerPollState_->mutex);
    pointerPollState_->stop = true;
    pointerPollState_->panel = nullptr;
    if (pointerPollState_->wakeFds[1] >= 0) {
      const char byte = 1;
      static_cast<void>(::write(pointerPollState_->wakeFds[1], &byte, 1));
    }
  }
  pointerPollState_.reset();
}

void DelayedCapturePanel::handleOpenLayerEvent(const QString &layerNamespace) {
  if (layerNamespace.isEmpty() || isOmasnapLayerNamespace(layerNamespace) ||
      layerNamespace == QLatin1String("omarchy-notifications")) {
    return;
  }
  if (!isVisible() || capturing_ || released_ ||
      remainingCountdownMs() < kPreShutterGuardMs) {
    return;
  }
  if (selfRaiseCooldown_.isValid() &&
      selfRaiseCooldown_.elapsed() < kSelfRaiseCooldownMs) {
    return;
  }
  raiseOverlayTimer_.start(kRaiseDebounceMs);
}

void DelayedCapturePanel::performOverlayRaise() {
  if (!isVisible() || capturing_ || released_ ||
      remainingCountdownMs() < kPreShutterGuardMs) {
    return;
  }
  if (selfRaiseCooldown_.isValid() &&
      selfRaiseCooldown_.elapsed() < kSelfRaiseCooldownMs) {
    return;
  }
  selfRaiseCooldown_.restart();
  ++raiseCount_;
  if (layer_) {
    layer_->setKeyboardInteractivity(
        LayerShellQt::Window::KeyboardInteractivityNone);
    layer_->setActivateOnShow(false);
  }
  if (QWidget *top = window()) {
    const ScopedKeepDismissSocket keepSocket(top);
    top->hide();
    top->show();
  } else {
    const ScopedKeepDismissSocket keepSocket(this);
    hide();
    show();
  }
  raise();
  cursor_ = {-1.0, -1.0};
  setCursor(Qt::ArrowCursor);
  applyInputRegion();
  const QRect pillDirty = pillDirtyRect();
  lastPillDirtyRect_ = pillDirty;
  if (!pillDirty.isEmpty())
    update(pillDirty);
}

void DelayedCapturePanel::startFrameSync(QWindow *window, int minSettleMs) {
  clearFrameSync();
  if (!window) {
    settleTimer_.start(minSettleMs);
    return;
  }
  observedWindow_ = window;
  pendingUpdateFrames_ = 2;
  window->installEventFilter(this);
  window->requestUpdate();
  settleTimer_.start(std::max(minSettleMs + 60, 140));
}

void DelayedCapturePanel::clearFrameSync() {
  if (observedWindow_) {
    observedWindow_->removeEventFilter(this);
    observedWindow_.clear();
  }
  pendingUpdateFrames_ = 0;
}

void DelayedCapturePanel::handlePointerPosition(const QPointF &localPos) {
  if (released_ || capturing_ || !badgeInitialized_)
    return;
  if (!std::isfinite(localPos.x()) || !std::isfinite(localPos.y()) ||
      !QRectF(rect()).contains(localPos)) {
    pointerTrail_.clear();
    return;
  }
  const qreal diameter = badgeDiameter();
  if (diameter <= 0.0)
    return;

  if (pointerTrail_.isEmpty() ||
      distanceBetween(pointerTrail_.last(), localPos) >= 6.0) {
    pointerTrail_.push_back(localPos);
    if (pointerTrail_.size() > kMaxTrailSamples)
      pointerTrail_.removeFirst();
  }

  if (dodgeCooldown_.isValid() && dodgeCooldown_.elapsed() < kDodgeCooldownMs)
    return;

  const qreal triggerRadius = diameter / 2.0 + kDodgeTriggerPad;
  if (distanceBetween(localPos, badgeTarget_) < triggerRadius) {
    const QPointF nextTarget = pickDodgeTarget(localPos);
    if (distanceBetween(nextTarget, badgeTarget_) >= 8.0) {
      const QRect oldBadge = lastBadgeDirtyRect_;
      badgeTarget_ = nextTarget;
      dodgeCooldown_.restart();
      if (!animTimer_.isActive())
        badgeCenter_ = badgeTarget_;
      const QRect newBadge = badgeDirtyRect();
      lastBadgeDirtyRect_ = newBadge;
      QRegion dirty;
      if (!oldBadge.isEmpty())
        dirty += oldBadge;
      if (!newBadge.isEmpty())
        dirty += newBadge;
      if (!dirty.isEmpty())
        update(dirty);
    }
  }
}

void DelayedCapturePanel::stepBadgeAnimation() {
  if (!badgeInitialized_)
    return;
  const QPointF delta = badgeTarget_ - badgeCenter_;
  if (std::hypot(delta.x(), delta.y()) <= 0.8) {
    badgeCenter_ = badgeTarget_;
    return;
  }
  badgeCenter_ += delta * 0.28;
}

void DelayedCapturePanel::applyInputRegion() {
  QWindow *window = surfaceWindow();
  if (!window)
    return;
  if (capturing_) {
    // Non-empty 1x1 offscreen mask so Qt does not clear the mask to
    // full-surface while keeping (0..width, 0..height) click-through.
    window->setMask(QRegion(-1, -1, 1, 1));
    return;
  }
  // Only the floating control pill accepts pointer hits; the giant countdown
  // ring and target frame remain 100% click-through so the desktop underneath
  // stays completely interactive.
  window->setMask(QRegion(pillRect().toAlignedRect()));
}

void DelayedCapturePanel::triggerCapture() {
  if (released_ || capturing_)
    return;
  countdownTimer_.stop();
  animTimer_.stop();
  raiseOverlayTimer_.stop();
  stopPointerPoller();
  capturing_ = true;
  applyInputRegion();
  if (layer_)
    layer_->setKeyboardInteractivity(
        LayerShellQt::Window::KeyboardInteractivityNone);
  // Paint transparent before grabbing so neither the outline, countdown badge,
  // nor pill can appear in the live frame.
  repaint();
  if (settleDelayMs_ <= 0) {
    launchWorker();
    return;
  }
  QWindow *win = surfaceWindow();
  const QScreen *scr = (win && win->screen()) ? win->screen() : screen();
  qreal hz = scr ? scr->refreshRate() : 60.0;
  if (!std::isfinite(hz) || hz < 10.0)
    hz = 60.0;
  hz = std::clamp(hz, 24.0, 240.0);
  const int minSettleMs =
      std::max(settleDelayMs_, static_cast<int>(std::ceil(2500.0 / hz)));
  minSettleDone_ = false;
  if (win && win->isExposed()) {
    minSettleTimer_.start(minSettleMs);
    startFrameSync(win, minSettleMs);
  } else {
    settleTimer_.start(minSettleMs);
  }
}

void DelayedCapturePanel::launchWorker() {
  if (released_)
    return;
  if (captureCancel_)
    captureCancel_->store(true, std::memory_order_release);
  auto cancel = std::make_shared<std::atomic<bool>>(false);
  captureCancel_ = cancel;
  const quint64 generation = generation_;
  const MonitorInfo monitor = monitor_;
  const CaptureRunner runner = captureRunner_;
  // Parent to QCoreApplication instead of `this` so ~DelayedCapturePanel() is
  // not blocked by ~QFutureWatcher() calling waitForFinished().
  auto *watcher =
      new QFutureWatcher<CaptureResult>(QCoreApplication::instance());
  const QPointer<DelayedCapturePanel> self(this);
  connect(watcher, &QFutureWatcher<CaptureResult>::finished, watcher,
          [self, watcher, generation, cancel] {
            const CaptureResult result = watcher->result();
            watcher->deleteLater();
            if (!self || self->released_ || self->generation_ != generation ||
                cancel->load(std::memory_order_acquire))
              return;
            self->release();
            if (result.ok)
              emit self->captured(result.capture);
            else
              emit self->failed(result.error);
          });
  watcher->setFuture(QtConcurrent::run([monitor, runner, cancel] {
    CaptureResult result;
    if (cancel->load(std::memory_order_acquire))
      return result;
    if (runner)
      result.ok = runner(monitor, result.capture, result.error);
    else
      result.ok = captureMonitorPixels(monitor, result.capture, true,
                                       result.error, cancel.get());
    return result;
  }));
}

void DelayedCapturePanel::enterEvent(QEnterEvent *event) {
  if (!released_ && !capturing_) {
    cursor_ = event->position();
    const bool overPill = pillRect().contains(cursor_);
    if (layer_)
      layer_->setKeyboardInteractivity(
          overPill ? LayerShellQt::Window::KeyboardInteractivityExclusive
                   : LayerShellQt::Window::KeyboardInteractivityNone);
    if (overPill)
      setFocus(Qt::OtherFocusReason);
    else
      clearFocus();
    const bool overAction = nowButtonRect().contains(cursor_) ||
                            cancelButtonRect().contains(cursor_);
    setCursor(overAction ? Qt::PointingHandCursor : Qt::ArrowCursor);
    const QRect pillDirty = pillDirtyRect();
    lastPillDirtyRect_ = pillDirty;
    if (!pillDirty.isEmpty())
      update(pillDirty);
  }
  QWidget::enterEvent(event);
}

void DelayedCapturePanel::leaveEvent(QEvent *event) {
  if (!released_) {
    if (layer_)
      layer_->setKeyboardInteractivity(
          LayerShellQt::Window::KeyboardInteractivityNone);
    if (!capturing_) {
      cursor_ = {-1.0, -1.0};
      setCursor(Qt::ArrowCursor);
      const QRect pillDirty = pillDirtyRect();
      lastPillDirtyRect_ = pillDirty;
      if (!pillDirty.isEmpty())
        update(pillDirty);
    }
  }
  QWidget::leaveEvent(event);
}

void DelayedCapturePanel::resizeEvent(QResizeEvent *event) {
  QWidget::resizeEvent(event);
  const QSize oldSize = event->oldSize();
  const QSize newSize = event->size();
  if (oldSize.isValid() && oldSize.width() > 0 && oldSize.height() > 0 &&
      newSize.width() > 0 && newSize.height() > 0 && oldSize != newSize) {
    const qreal sx =
        static_cast<qreal>(newSize.width()) / static_cast<qreal>(oldSize.width());
    const qreal sy = static_cast<qreal>(newSize.height()) /
                     static_cast<qreal>(oldSize.height());
    if (!fullscreen_ && !region_.isEmpty()) {
      region_ = QRectF(region_.x() * sx, region_.y() * sy,
                       region_.width() * sx, region_.height() * sy);
    }
    if (badgeInitialized_) {
      badgeCenter_ = QPointF(badgeCenter_.x() * sx, badgeCenter_.y() * sy);
      badgeTarget_ = QPointF(badgeTarget_.x() * sx, badgeTarget_.y() * sy);
    }
  }
  if (!released_ && !capturing_ && isVisible()) {
    applyInputRegion();
    lastBadgeDirtyRect_ = badgeDirtyRect();
    lastPillDirtyRect_ = pillDirtyRect();
    update();
  }
}

bool DelayedCapturePanel::eventFilter(QObject *watched, QEvent *event) {
  if (watched == observedWindow_ && event &&
      event->type() == QEvent::UpdateRequest) {
    if (!released_ && capturing_ && pendingUpdateFrames_ > 0) {
      --pendingUpdateFrames_;
      if (pendingUpdateFrames_ == 0) {
        clearFrameSync();
        if (minSettleDone_) {
          settleTimer_.stop();
          launchWorker();
        }
      } else if (observedWindow_) {
        observedWindow_->requestUpdate();
      }
    }
  }
  return QWidget::eventFilter(watched, event);
}

void DelayedCapturePanel::keyPressEvent(QKeyEvent *event) {
  if (capturing_ || released_) {
    event->ignore();
    return;
  }
  if (event->key() == Qt::Key_Escape) {
    release();
    emit cancelled();
    event->accept();
    return;
  }
  if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
    triggerCapture();
    event->accept();
    return;
  }
  QWidget::keyPressEvent(event);
}

void DelayedCapturePanel::mouseMoveEvent(QMouseEvent *event) {
  if (released_ || capturing_)
    return;
  cursor_ = event->position();
  const bool overPill = pillRect().contains(cursor_);
  if (layer_)
    layer_->setKeyboardInteractivity(
        overPill ? LayerShellQt::Window::KeyboardInteractivityExclusive
                 : LayerShellQt::Window::KeyboardInteractivityNone);
  if (overPill)
    setFocus(Qt::OtherFocusReason);
  else
    clearFocus();
  const bool overAction =
      nowButtonRect().contains(cursor_) || cancelButtonRect().contains(cursor_);
  setCursor(overAction ? Qt::PointingHandCursor : Qt::ArrowCursor);
  const QRect pillDirty = pillDirtyRect();
  lastPillDirtyRect_ = pillDirty;
  if (!pillDirty.isEmpty())
    update(pillDirty);
}

void DelayedCapturePanel::mousePressEvent(QMouseEvent *event) {
  if (released_ || capturing_ || event->button() != Qt::LeftButton)
    return;
  const QPointF pos = event->position();
  if (cancelButtonRect().contains(pos)) {
    release();
    emit cancelled();
    event->accept();
    return;
  }
  if (nowButtonRect().contains(pos)) {
    triggerCapture();
    event->accept();
    return;
  }
}

void DelayedCapturePanel::paintEvent(QPaintEvent *event) {
  const QRegion dirtyRegion =
      event && !event->region().isEmpty() ? event->region() : QRegion(rect());
  QPainter painter(this);
  painter.setClipRegion(dirtyRegion);
  painter.setCompositionMode(QPainter::CompositionMode_Source);
  painter.fillRect(dirtyRegion.boundingRect(), Qt::transparent);
  if (capturing_ || released_)
    return;

  painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
  painter.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing);

  const ChromeTheme &theme = chromeTheme();
  const bool finalSecond = remainingSeconds_ <= 1;
  const QColor activeColor = finalSecond ? theme.warning : theme.accent;
  const qreal progress = progressRemaining();
  const qreal pulse = tickPulse();

  // 1. Prominent target frame (dashed + viewfinder corners) in Region, Window,
  //    AND Fullscreen modes so the armed area is immediately unmistakable.
  const QRegion frameRegion = targetFrameDirtyRegion();
  if (dirtyRegion.intersects(frameRegion)) {
    if (fullscreen_ || region_.isEmpty()) {
      const QRectF frame = QRectF(rect()).adjusted(3.0, 3.0, -3.0, -3.0);
      QPen haloPen(chromeAlpha(theme.scrim, 140), 5.0);
      painter.setPen(haloPen);
      painter.setBrush(Qt::NoBrush);
      painter.drawRect(frame);

      QPen edgePen(chromeAlpha(activeColor, 200), 2.5);
      painter.setPen(edgePen);
      painter.drawRect(frame);

      drawCornerBrackets(painter, frame.adjusted(2.0, 2.0, -2.0, -2.0), 24.0,
                         4.0, chromeAlpha(theme.scrim, 180), activeColor);
    } else {
      painter.save();
      painter.setClipRegion(
          dirtyRegion.subtracted(QRegion(region_.toAlignedRect())));
      const QRectF outer = region_.adjusted(-5.0, -5.0, 5.0, 5.0);
      QPen haloPen(chromeAlpha(theme.scrim, 175), 4.5);
      painter.setPen(haloPen);
      painter.setBrush(Qt::NoBrush);
      painter.drawRect(outer);

      QPen dashPen(finalSecond ? QBrush(activeColor)
                               : theme.selectionBorder.brush(outer),
                   2.5, Qt::DashLine);
      dashPen.setDashPattern({7.0, 4.0});
      painter.setPen(dashPen);
      painter.drawRect(outer);

      drawCornerBrackets(painter, outer, 16.0, 3.5,
                         chromeAlpha(theme.scrim, 190), activeColor);
      painter.restore();
    }
  }

  // 2. Large click-through circular countdown HUD with smooth progress ring.
  const QRectF badge = badgeRect();
  const QRect badgeDirty = badgeDirtyRect();
  if (!badge.isEmpty() && dirtyRegion.intersects(badgeDirty)) {
    const qreal diameter = badge.width();

    // Subtle expanding pulse halo on each second tick
    if (pulse > 0.01) {
      const qreal expand = (1.0 - pulse) * 14.0;
      const QRectF pulseRect =
          badge.adjusted(-expand, -expand, expand, expand);
      painter.setPen(
          QPen(chromeAlpha(activeColor, static_cast<int>(120.0 * pulse)), 2.5));
      painter.setBrush(Qt::NoBrush);
      painter.drawEllipse(pulseRect);
    }

    // Soft dark drop halo for contrast on bright/busy wallpapers
    painter.setPen(Qt::NoPen);
    painter.setBrush(chromeAlpha(theme.scrim, 105));
    painter.drawEllipse(badge.adjusted(-5.0, -3.0, 5.0, 7.0));

    // Translucent dark disc
    painter.setBrush(chromeAlpha(theme.surface, 220));
    painter.setPen(QPen(chromeAlpha(theme.foreground, 44), 1.5));
    painter.drawEllipse(badge);

    // Ring track + animated draining progress arc
    const qreal ringInset = diameter * 0.10;
    const qreal ringWidth = std::max(5.0, diameter * 0.055);
    const QRectF ringRect =
        badge.adjusted(ringInset, ringInset, -ringInset, -ringInset);
    painter.setBrush(Qt::NoBrush);
    painter.setPen(
        QPen(chromeAlpha(theme.foreground, 36), ringWidth, Qt::SolidLine));
    painter.drawEllipse(ringRect);

    if (progress > 0.001) {
      QPen arcPen(activeColor, ringWidth, Qt::SolidLine, Qt::RoundCap);
      painter.setPen(arcPen);
      const int startAngle = 90 * 16; // 12 o'clock
      const int spanAngle =
          -static_cast<int>(std::lround(progress * 360.0 * 16.0));
      painter.drawArc(ringRect, startAngle, spanAngle);
    }

    // Huge countdown digit + micro-label
    const int digitPx =
        static_cast<int>(std::lround(std::clamp(diameter * 0.44, 38.0, 58.0)));
    const QString digitText = QString::number(remainingSeconds_);
    painter.setFont(chromeMonoFont(digitPx, true));
    painter.setPen(finalSecond ? activeColor : theme.foreground);
    const QRectF digitBox(badge.left(), badge.top() + diameter * 0.10, diameter,
                          diameter * 0.64);
    painter.drawText(digitBox, Qt::AlignCenter, digitText);

    const int subPx =
        std::max(9, static_cast<int>(std::lround(diameter * 0.085)));
    painter.setFont(chromeFont(subPx, true));
    painter.setPen(chromeAlpha(theme.muted, 220));
    const QRectF subBox(badge.left(), badge.top() + diameter * 0.68, diameter,
                        diameter * 0.18);
    painter.drawText(subBox, Qt::AlignCenter,
                     finalSecond ? QStringLiteral("SNAP")
                                 : QStringLiteral("SEC"));
  }

  // 3. Prominent interactive control pill (the only clickable region).
  const QRect pillDirty = pillDirtyRect();
  if (!dirtyRegion.intersects(pillDirty))
    return;
  const QRectF pill = pillRect();

  // Outer shadow for crisp separation over dark windows
  painter.setPen(Qt::NoPen);
  painter.setBrush(chromeAlpha(theme.scrim, 120));
  painter.drawRoundedRect(pill.adjusted(-3.0, -2.0, 3.0, 4.0), kPillRadius + 2.0,
                          kPillRadius + 2.0);

  // Pill surface + accent-tinted border
  painter.setPen(QPen(chromeAlpha(activeColor, 195), 1.5));
  painter.setBrush(chromeAlpha(theme.surface, 245));
  painter.drawRoundedRect(pill, kPillRadius, kPillRadius);

  // Slim bottom progress bar clipped to the pill
  if (progress > 0.001) {
    painter.save();
    QPainterPath clipPath;
    clipPath.addRoundedRect(pill.adjusted(1.0, 1.0, -1.0, -1.0),
                            kPillRadius - 1.0, kPillRadius - 1.0);
    painter.setClipPath(clipPath);
    const qreal barH = 3.0;
    const QRectF barTrack(pill.left(), pill.bottom() - barH, pill.width(), barH);
    painter.setPen(Qt::NoPen);
    painter.setBrush(chromeAlpha(theme.foreground, 26));
    painter.drawRect(barTrack);
    painter.setBrush(activeColor);
    painter.drawRect(
        QRectF(pill.left(), pill.bottom() - barH, pill.width() * progress, barH));
    painter.restore();
  }

  const QRectF nowRect = nowButtonRect();
  const QRectF cancelRect = cancelButtonRect();

  // Live indicator dot + label + bold countdown seconds
  const qreal dotX = pill.left() + kPillPadX;
  const qreal dotY = pill.center().y() - kDotSize / 2.0;
  if (pulse > 0.01) {
    painter.setPen(Qt::NoPen);
    painter.setBrush(
        chromeAlpha(activeColor, static_cast<int>(130.0 * pulse)));
    const qreal glow = 3.0 * pulse;
    painter.drawEllipse(QRectF(dotX - glow, dotY - glow, kDotSize + glow * 2.0,
                               kDotSize + glow * 2.0));
  }
  painter.setPen(Qt::NoPen);
  painter.setBrush(activeColor);
  painter.drawEllipse(QRectF(dotX, dotY, kDotSize, kDotSize));

  const QString countText = QStringLiteral("%1s").arg(remainingSeconds_);
  const QFont countFont = chromeMonoFont(15, true);
  const qreal textLeft = dotX + kDotSize + 8.0;
  qreal countLeft = textLeft;

  if (!compactPillLabel()) {
    const QString leadText = QStringLiteral("Capturing in");
    const QFont labelFont = chromeFont(12, true);
    const qreal leadWidth = QFontMetricsF(labelFont).horizontalAdvance(leadText);
    painter.setFont(labelFont);
    painter.setPen(theme.foreground);
    painter.drawText(QRectF(textLeft, pill.top(), leadWidth + 2.0, pill.height()),
                     Qt::AlignLeft | Qt::AlignVCenter, leadText);
    countLeft += leadWidth + 6.0;
  }

  painter.setFont(countFont);
  painter.setPen(activeColor);
  painter.drawText(
      QRectF(countLeft, pill.top(),
             std::max<qreal>(0.0, nowRect.left() - countLeft - 4.0),
             pill.height()),
      Qt::AlignLeft | Qt::AlignVCenter, countText);

  const auto drawPillButton = [&](const QRectF &buttonRect,
                                  const QString &label, bool emphasize) {
    const bool hovered = buttonRect.contains(cursor_);
    const QBrush borderBrush =
        emphasize ? QBrush(chromeAlpha(activeColor, hovered ? 240 : 180))
                  : (hovered ? theme.buttonHoverBorder : theme.buttonBorder)
                        .brush(buttonRect);
    const QColor fill = emphasize
                            ? chromeAlpha(activeColor, hovered ? 64 : 40)
                            : (hovered ? theme.buttonHover : theme.button);
    painter.setPen(QPen(borderBrush, 1.0));
    painter.setBrush(fill);
    painter.drawRoundedRect(buttonRect, 7.0, 7.0);
    painter.setFont(chromeFont(11, emphasize));
    painter.setPen(emphasize ? theme.foreground
                             : (hovered ? theme.buttonHoverText
                                        : theme.buttonText));
    painter.drawText(buttonRect, Qt::AlignCenter, label);
  };

  drawPillButton(nowRect, QStringLiteral("Now"), true);
  drawPillButton(cancelRect, QStringLiteral("×"), false);
}
