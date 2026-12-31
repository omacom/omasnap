#pragma once

/** @fileoverview Keeps omasnap's own timed preview cards out of the next
 *  screen grab.
 *
 *  A capture taken while the previous capture's preview card is still up
 *  would otherwise contain that card. Timed cards advertise their presence
 *  in the private runtime folder. The capture asks them to repaint transparent
 *  and waits briefly for their acknowledgement before requesting the frame.
 *  Removing the request restores the cards. Kept pins stay in the picture.
 *  The existing instance lock serializes the requests. */

#include <QString>
#include <QVector>

/// `timed-<pid>`: this pin process shows a timed (not kept) preview card.
[[nodiscard]] QString timedPreviewMarkerPath(const QString &runtime, qint64 pid);
/// `grab-ack-<pid>`: the card of pin process `pid` is hidden for that grab.
[[nodiscard]] QString grabAckPath(const QString &runtime, qint64 pid);

/// The requesting pid when a live process asks cards to hide, else 0.
[[nodiscard]] qint64 activeGrabRequest(const QString &runtime);

/// Capture side, scoped around the grab. Waits at most `timeoutMs` for the
/// cards to hide (with none on screen, no wait at all); the destructor brings
/// them back.
class TimedPreviewsHidden final {
public:
  explicit TimedPreviewsHidden(QString runtime, int timeoutMs = 150);
  ~TimedPreviewsHidden();
  TimedPreviewsHidden(const TimedPreviewsHidden &) = delete;
  TimedPreviewsHidden &operator=(const TimedPreviewsHidden &) = delete;

private:
  QString runtime_;
  QVector<qint64> pids_;
  bool requested_ = false;
};
