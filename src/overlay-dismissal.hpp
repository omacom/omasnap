/** @fileoverview Routes external close requests to the active overlay or toast. */
#pragma once

#include <QObject>
#include <QPointer>
#include <QString>
#include <QVector>

#include <functional>

class QSocketNotifier;
class QWidget;

/** Nonblocking local AF_UNIX socket server bound while `target` is visible. */
class DismissSocket final : public QObject {
  Q_OBJECT
public:
  DismissSocket(QWidget &target, QString path, std::function<void()> onDismiss,
                QObject *parent = nullptr);
  ~DismissSocket() override;

  void disable();
  void beginKeepOnHide();
  void endKeepOnHide();
  [[nodiscard]] bool isListening() const { return fd_ >= 0; }

protected:
  bool eventFilter(QObject *watched, QEvent *event) override;

private:
  void listen();
  void closeSocket();

  QWidget &target_;
  QString path_;
  std::function<void()> onDismiss_;
  int fd_ = -1;
  int keepOnHideDepth_ = 0;
  bool disabled_ = false;
  QSocketNotifier *notifier_ = nullptr;
};

/** Keeps any DismissSocket on `target` bound across an intentional internal
 *  hide()/show() cycle (e.g. layer re-raise) so concurrent dismiss requests
 *  are never dropped. */
class ScopedKeepDismissSocket final {
public:
  explicit ScopedKeepDismissSocket(QWidget *target);
  ~ScopedKeepDismissSocket();

  ScopedKeepDismissSocket(const ScopedKeepDismissSocket &) = delete;
  ScopedKeepDismissSocket &operator=(const ScopedKeepDismissSocket &) = delete;

private:
  QVector<QPointer<DismissSocket>> sockets_;
};

/** Own only in the overlay process, after acquiring the instance lock. The
 * private socket exists while the overlay is shown, never for a normal editor
 * window. Connecting requests the same action as Escape. */
class OverlayDismissal final : public QObject {
  Q_OBJECT
public:
  explicit OverlayDismissal(QWidget &overlay);
  ~OverlayDismissal() override = default;

  void stop() { socket_.disable(); }

private:
  DismissSocket socket_;
};

/** Own while the top-center occlusion toast is visible on the overlay surface.
 * Listening on toast-close.sock allows a rapid subsequent capture to dismiss
 * the toast before grabbing screen pixels. */
class ToastDismissal final : public QObject {
  Q_OBJECT
public:
  ToastDismissal(QWidget &toast, std::function<void()> onDismiss);
  ~ToastDismissal() override = default;

  void stop() { socket_.disable(); }
  [[nodiscard]] bool isListening() const { return socket_.isListening(); }

private:
  DismissSocket socket_;
};

/** Nonblocking local IPC. False means no overlay or toast accepted the close request. */
[[nodiscard]] bool dismissActiveOverlay();

/** Signals any active overlay toast to close immediately and waits up to
 * `waitMs` for its socket/overlay to disappear. False means none was active. */
[[nodiscard]] bool dismissActiveToast(int waitMs = 150);
