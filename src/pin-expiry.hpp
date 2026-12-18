#pragma once

#include <QObject>
#include <QTimer>
#include <QVariantAnimation>

/// A preview gets a brief idle lifetime (seven seconds by default), then a
/// short fade. Keeping it cancels expiry; browsing the stack pauses the
/// remaining time.
class PinExpiry final : public QObject {
  Q_OBJECT
public:
  static constexpr int kDefaultDurationMs = 7000;

  explicit PinExpiry(bool kept, int durationMs = kDefaultDurationMs,
                     QObject *parent = nullptr);
  [[nodiscard]] bool kept() const { return kept_; }
  [[nodiscard]] int durationMs() const { return durationMs_; }
  void start();
  void setKept(bool kept);
  void setPaused(bool paused);

signals:
  void opacityChanged(qreal opacity);
  void expired();

private:
  void updateCountdown();
  QTimer timer_;
  QVariantAnimation fade_;
  int durationMs_;
  int remainingMs_;
  bool kept_;
  bool started_ = false;
  bool paused_ = false;
};
