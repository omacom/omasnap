#include "overlay-dismissal.hpp"
#include "capture.hpp"

#include <QByteArray>
#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QDir>
#include <QEvent>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QKeyEvent>
#include <QObject>
#include <QSocketNotifier>
#include <QString>
#include <QThread>
#include <QWidget>
#include <Qt>
#include <QtLogging>
#include <QtTypes>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>

namespace {
QString runtimeSocketPath(const QString &fileName) {
  const QString runtime = secureRuntimeDirectory();
  return runtime.isEmpty() ? QString() : QDir(runtime).filePath(fileName);
}

QString overlaySocketPath() {
  return runtimeSocketPath(QStringLiteral("overlay-close.sock"));
}

QString toastSocketPath() {
  return runtimeSocketPath(QStringLiteral("toast-close.sock"));
}

bool socketAddress(const QString &path, sockaddr_un &address) {
  const QByteArray encoded = QFile::encodeName(path);
  if (encoded.isEmpty() ||
      encoded.size() >= static_cast<qsizetype>(sizeof(address.sun_path)))
    return false;
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, encoded.constData(),
              static_cast<size_t>(encoded.size()) + 1);
  return true;
}

bool connectDismissSocket(const QString &path) {
  sockaddr_un address{};
  if (!socketAddress(path, address))
    return false;
  const int fd =
      ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0)
    return false;
  const int result = ::connect(
      fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address));
  // A full accept queue still belongs to a live overlay/toast.
  const bool requested = result == 0 || errno == EAGAIN;
  ::close(fd);
  return requested;
}
} // namespace

DismissSocket::DismissSocket(QWidget &target, QString path,
                             std::function<void()> onDismiss, QObject *parent)
    : QObject(parent), target_(target), path_(std::move(path)),
      onDismiss_(std::move(onDismiss)) {
  target_.installEventFilter(this);
  if (target_.isVisible())
    listen();
}

DismissSocket::~DismissSocket() { disable(); }

bool DismissSocket::eventFilter(QObject *watched, QEvent *event) {
  if (!disabled_ && watched == &target_) {
    if (event->type() == QEvent::Show)
      listen();
    else if (event->type() == QEvent::Hide && keepOnHideDepth_ == 0)
      closeSocket();
  }
  return QObject::eventFilter(watched, event);
}

void DismissSocket::listen() {
  if (disabled_ || fd_ >= 0)
    return;
  sockaddr_un address{};
  if (!socketAddress(path_, address))
    return;
  fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd_ < 0) {
    qWarning("Could not open dismiss socket %s: %s",
             qUtf8Printable(path_), std::strerror(errno));
    return;
  }
  ::unlink(address.sun_path);
  if (::bind(fd_, reinterpret_cast<const sockaddr *>(&address),
             sizeof(address)) != 0 ||
      ::listen(fd_, 8) != 0) {
    qWarning("Could not listen on dismiss socket %s: %s",
             qUtf8Printable(path_), std::strerror(errno));
    ::close(fd_);
    fd_ = -1;
    return;
  }
  notifier_ = new QSocketNotifier(fd_, QSocketNotifier::Read, this);
  connect(notifier_, &QSocketNotifier::activated, this, [this] {
    // Coalesce requests already queued so one burst triggers at most once.
    bool requested = false;
    for (;;) {
      const int client =
          ::accept4(fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (client < 0)
        break;
      ::close(client);
      requested = true;
    }
    if (requested && target_.isVisible() && onDismiss_)
      onDismiss_();
  });
}

void DismissSocket::closeSocket() {
  if (notifier_) {
    notifier_->setEnabled(false);
    notifier_->deleteLater();
    notifier_ = nullptr;
  }
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
    QFile::remove(path_);
  }
}

void DismissSocket::disable() {
  disabled_ = true;
  target_.removeEventFilter(this);
  closeSocket();
}

void DismissSocket::beginKeepOnHide() { ++keepOnHideDepth_; }

void DismissSocket::endKeepOnHide() {
  if (keepOnHideDepth_ > 0)
    --keepOnHideDepth_;
  if (keepOnHideDepth_ == 0 && !disabled_ && !target_.isVisible())
    closeSocket();
}

ScopedKeepDismissSocket::ScopedKeepDismissSocket(QWidget *target) {
  if (!target)
    return;
  const QList<DismissSocket *> found = target->findChildren<DismissSocket *>();
  sockets_.reserve(found.size());
  for (DismissSocket *socket : found) {
    if (socket) {
      socket->beginKeepOnHide();
      sockets_.push_back(socket);
    }
  }
}

ScopedKeepDismissSocket::~ScopedKeepDismissSocket() {
  for (const QPointer<DismissSocket> &socket : sockets_) {
    if (socket)
      socket->endKeepOnHide();
  }
}

OverlayDismissal::OverlayDismissal(QWidget &overlay)
    : QObject(&overlay),
      socket_(
          overlay, overlaySocketPath(),
          [&overlay] {
            QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
            QCoreApplication::sendEvent(&overlay, &escape);
          },
          this) {}

ToastDismissal::ToastDismissal(QWidget &toast, std::function<void()> onDismiss)
    : QObject(&toast),
      socket_(toast, toastSocketPath(), std::move(onDismiss), this) {}

bool dismissActiveOverlay() {
  return connectDismissSocket(overlaySocketPath()) ||
         connectDismissSocket(toastSocketPath());
}

bool dismissActiveToast(int waitMs) {
  const QString path = toastSocketPath();
  if (!connectDismissSocket(path))
    return false;
  if (waitMs <= 0)
    return true;
  QDeadlineTimer deadline(waitMs);
  while (QFileInfo::exists(path) && !deadline.hasExpired()) {
    if (QCoreApplication *app = QCoreApplication::instance();
        app && QThread::currentThread() == app->thread()) {
      QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }
    const qint64 remaining = deadline.remainingTime();
    if (remaining > 0 && QFileInfo::exists(path))
      QThread::msleep(static_cast<unsigned long>(std::min<qint64>(remaining, 5)));
  }
  return true;
}
