/** @fileoverview Top-center completion toast shown when omarchy-notifications
 *  is occluded by another overlay layer. */
#pragma once

#include <QElapsedTimer>
#include <QFutureSynchronizer>
#include <QImage>
#include <QPointF>
#include <QRect>
#include <QRectF>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QWidget>

#include <functional>
#include <memory>

class QEnterEvent;
class QEvent;
class QKeyEvent;
class QMouseEvent;
class QPaintEvent;
class QResizeEvent;
class QWindow;
class ToastDismissal;

namespace LayerShellQt {
class Window;
}

class OverlayToastPanel final : public QWidget {
  Q_OBJECT
public:
  using Launcher = std::function<bool(const QString &, const QStringList &)>;

  struct Data {
    QString title;
    QString subtitle;
    QString openLabel;
    QString editLabel;
    QString savedPath;
    QString recentId;
    QImage thumbnail;
    Launcher launcher;
  };

  OverlayToastPanel(Data data, LayerShellQt::Window *layer,
                    QWidget *parent = nullptr);
  ~OverlayToastPanel() override;

  /// Shows the toast card, applies the click-through mask, and starts the
  /// 5-second countdown.
  void present();

  /// Stops timers, clears dismissal listening, and hides the panel.
  void release();

  /// Stops countdown timers without hiding (used when parent closes first).
  void stopCountdown();

  /// Dismisses the toast (idempotent) and emits `dismissed()`.
  void dismiss();

  // Headless smoke hooks.
  [[nodiscard]] QRectF cardRectForTest() const { return cardRect(); }
  [[nodiscard]] QRectF openButtonRectForTest() const { return openButtonRect(); }
  [[nodiscard]] QRectF editButtonRectForTest() const { return editButtonRect(); }
  [[nodiscard]] QRectF closeButtonRectForTest() const {
    return closeButtonRect();
  }
  [[nodiscard]] QString titleForTest() const { return data_.title; }
  [[nodiscard]] QString subtitleForTest() const { return data_.subtitle; }
  [[nodiscard]] QString openLabelForTest() const { return openLabel(); }
  [[nodiscard]] QString editLabelForTest() const { return editLabel(); }
  [[nodiscard]] bool hoveredForTest() const { return hovered_; }
  [[nodiscard]] qreal progressRemainingForTest() const {
    return progressRemaining();
  }
  void setDurationForTest(int ms);

signals:
  void dismissed();

protected:
  void enterEvent(QEnterEvent *event) override;
  void keyPressEvent(QKeyEvent *event) override;
  void leaveEvent(QEvent *event) override;
  void mouseMoveEvent(QMouseEvent *event) override;
  void mousePressEvent(QMouseEvent *event) override;
  void paintEvent(QPaintEvent *event) override;
  void resizeEvent(QResizeEvent *event) override;

private:
  [[nodiscard]] QWindow *surfaceWindow() const;
  [[nodiscard]] QRectF cardRect() const;
  [[nodiscard]] QRect cardDirtyRect() const;
  [[nodiscard]] QRectF thumbnailRect() const;
  [[nodiscard]] QString openLabel() const;
  [[nodiscard]] QString editLabel() const;
  [[nodiscard]] QPair<QRectF, QRectF> actionButtonRects() const;
  [[nodiscard]] QRectF closeButtonRect() const;
  [[nodiscard]] QRectF openButtonRect() const;
  [[nodiscard]] QRectF editButtonRect() const;
  [[nodiscard]] qreal progressRemaining() const;
  void applyInputRegion();
  void setHovered(bool hovered);
  void launchDetached(const QString &program, const QStringList &arguments);
  void triggerOpen();
  void triggerEdit();

  Data data_;
  LayerShellQt::Window *layer_ = nullptr;
  std::unique_ptr<ToastDismissal> toastDismissal_;
  int totalDurationMs_ = 5000;
  qint64 remainingMs_ = 5000;
  bool hovered_ = false;
  bool active_ = false;
  bool dismissed_ = false;
  QPointF cursor_{-1.0, -1.0};
  QTimer expiryTimer_;
  QTimer animTimer_;
  QElapsedTimer activeClock_;
  QFutureSynchronizer<void> launchFutures_;
};
