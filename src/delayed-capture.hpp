/** @fileoverview Click-through countdown overlay for delayed live capture. */
#pragma once

#include "capture.hpp"

#include <QElapsedTimer>
#include <QPointF>
#include <QPointer>
#include <QRect>
#include <QRectF>
#include <QTimer>
#include <QVector>
#include <QWidget>

#include <atomic>
#include <functional>
#include <memory>

class QEnterEvent;
class QEvent;
class QKeyEvent;
class QMouseEvent;
class QObject;
class QPaintEvent;
class QResizeEvent;
class QWindow;

namespace LayerShellQt {
class Window;
}

/// Counts down after the user chooses a region, window, or full monitor with a
/// capture delay armed. The surface drops its exclusive keyboard grab and masks
/// input down to the small countdown pill, leaving the desktop underneath live
/// so popups, menus, and hover states can be opened before the shutter fires.
/// Just before grabbing, the panel hides its chrome and waits briefly for the
/// compositor to present a clean frame, then captures fresh pixels on a worker.
class DelayedCapturePanel final : public QWidget {
  Q_OBJECT
public:
  using CaptureRunner =
      std::function<bool(const MonitorInfo &, CaptureData &, QString &)>;

  DelayedCapturePanel(MonitorInfo monitor, LayerShellQt::Window *layer,
                      QWidget *parent = nullptr);
  ~DelayedCapturePanel() override;

  /// Starts a `delaySeconds` countdown for `region` (widget/logical coords on
  /// `monitor_`). When `fullscreen` is true no region outline is drawn.
  void begin(const QRectF &region, int delaySeconds, bool fullscreen);

  /// Cancels any active timer or capture and restores the parent layer surface.
  void release();

  [[nodiscard]] int remainingSeconds() const { return remainingSeconds_; }
  [[nodiscard]] bool capturing() const { return capturing_; }

  // Headless smoke hooks.
  void setCaptureRunnerForTest(CaptureRunner runner) {
    captureRunner_ = std::move(runner);
  }
  void setTickIntervalForTest(int ms) { tickIntervalMs_ = ms; }
  void setSettleDelayForTest(int ms) { settleDelayMs_ = ms; }
  [[nodiscard]] QRectF pillRectForTest() const { return pillRect(); }
  [[nodiscard]] QRectF badgeRectForTest() const { return badgeRect(); }
  [[nodiscard]] QPointF badgeTargetForTest() const { return badgeTarget_; }
  void handlePointerPositionForTest(const QPointF &localPos) {
    handlePointerPosition(localPos);
  }
  [[nodiscard]] QRectF nowButtonRectForTest() const { return nowButtonRect(); }
  [[nodiscard]] QRectF cancelButtonRectForTest() const {
    return cancelButtonRect();
  }
  void handleOpenLayerEventForTest(const QString &layerNamespace) {
    handleOpenLayerEvent(layerNamespace);
  }
  [[nodiscard]] int raiseCountForTest() const { return raiseCount_; }

signals:
  void captured(const CaptureData &capture);
  void failed(const QString &error);
  void cancelled();

protected:
  void enterEvent(QEnterEvent *event) override;
  void leaveEvent(QEvent *event) override;
  void resizeEvent(QResizeEvent *event) override;
  bool eventFilter(QObject *watched, QEvent *event) override;
  void keyPressEvent(QKeyEvent *event) override;
  void mouseMoveEvent(QMouseEvent *event) override;
  void mousePressEvent(QMouseEvent *event) override;
  void paintEvent(QPaintEvent *event) override;

private:
  struct CaptureResult {
    bool ok = false;
    CaptureData capture;
    QString error;
  };
  struct PointerPollState;

  [[nodiscard]] QWindow *surfaceWindow() const;
  [[nodiscard]] qreal pillWidth(bool compact) const;
  [[nodiscard]] bool compactPillLabel() const;
  [[nodiscard]] QRectF pillRect() const;
  [[nodiscard]] qreal badgeDiameter() const;
  [[nodiscard]] QPointF defaultBadgeCenter() const;
  [[nodiscard]] QRectF badgeRect() const;
  [[nodiscard]] QRect badgeDirtyRect() const;
  [[nodiscard]] QRect pillDirtyRect() const;
  [[nodiscard]] QRegion targetFrameDirtyRegion() const;
  [[nodiscard]] QRectF nowButtonRect() const;
  [[nodiscard]] QRectF cancelButtonRect() const;
  [[nodiscard]] qreal progressRemaining() const;
  [[nodiscard]] qint64 remainingCountdownMs() const;
  [[nodiscard]] qreal tickPulse() const;
  [[nodiscard]] QPointF pickDodgeTarget(const QPointF &pointerPos) const;
  void startPointerPoller();
  void stopPointerPoller();
  void handleOpenLayerEvent(const QString &layerNamespace);
  void performOverlayRaise();
  void startFrameSync(QWindow *window, int minSettleMs);
  void clearFrameSync();
  void handlePointerPosition(const QPointF &localPos);
  void stepBadgeAnimation();
  void applyInputRegion();
  void triggerCapture();
  void launchWorker();

  MonitorInfo monitor_;
  LayerShellQt::Window *layer_ = nullptr;
  QRectF region_;
  bool fullscreen_ = false;
  int totalSeconds_ = 0;
  int remainingSeconds_ = 0;
  int tickIntervalMs_ = 1000;
  int settleDelayMs_ = 60;
  bool capturing_ = false;
  bool released_ = false;
  quint64 generation_ = 0;
  QPointF cursor_{-1, -1};
  QPointF badgeCenter_;
  QPointF badgeTarget_;
  bool badgeInitialized_ = false;
  QVector<QPointF> pointerTrail_;
  QRect lastBadgeDirtyRect_;
  QRect lastPillDirtyRect_;
  QTimer countdownTimer_;
  QTimer animTimer_;
  QTimer minSettleTimer_;
  QTimer settleTimer_;
  QTimer raiseOverlayTimer_;
  bool minSettleDone_ = false;
  QElapsedTimer totalClock_;
  QElapsedTimer tickClock_;
  QElapsedTimer dodgeCooldown_;
  QElapsedTimer selfRaiseCooldown_;
  int raiseCount_ = 0;
  QPointer<QWindow> observedWindow_;
  int pendingUpdateFrames_ = 0;
  std::shared_ptr<std::atomic<bool>> captureCancel_;
  std::shared_ptr<PointerPollState> pointerPollState_;
  CaptureRunner captureRunner_;
};
