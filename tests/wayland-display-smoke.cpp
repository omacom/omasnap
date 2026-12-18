/** @fileoverview Tests the Wayland display check run before QApplication. */
#include "wayland-display-smoke.hpp"

#include "capture.hpp"

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QProcessEnvironment>
#include <QScopeGuard>
#include <QStringList>
#include <QTemporaryDir>

#include <cstddef>
#include <cstring>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
/** Listens on a Unix socket at `path`, as a compositor does; -1 on failure. */
int listenOnSocket(const QString &path) {
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  const QByteArray encoded = QFile::encodeName(path);
  if (encoded.size() >= static_cast<qsizetype>(sizeof(address.sun_path)))
    return -1;
  std::memcpy(address.sun_path, encoded.constData(),
              static_cast<std::size_t>(encoded.size()));
  const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0)
    return -1;
  if (::bind(fd, reinterpret_cast<const sockaddr *>(&address),
             sizeof(address)) != 0 ||
      ::listen(fd, 4) != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

struct StartupCase {
  QStringList arguments;
  QByteArray display;
  QByteArray platform;
  int exitCode;
  QString message;
};

bool runOmasnap(const QString &runtime, const StartupCase &check, QString &error) {
  QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
  for (const char *name :
       {"WAYLAND_DISPLAY", "WAYLAND_SOCKET", "DISPLAY", "QT_QPA_PLATFORM"})
    environment.remove(QString::fromLatin1(name));
  if (!check.display.isEmpty())
    environment.insert(QStringLiteral("WAYLAND_DISPLAY"),
                       QString::fromLatin1(check.display));
  if (!check.platform.isEmpty())
    environment.insert(QStringLiteral("QT_QPA_PLATFORM"),
                       QString::fromLatin1(check.platform));
  environment.insert(QStringLiteral("XDG_RUNTIME_DIR"), runtime);
  environment.insert(QStringLiteral("QT_FORCE_STDERR_LOGGING"),
                     QStringLiteral("1"));
  QProcess process;
  process.setProcessEnvironment(environment);
  process.setChildProcessModifier([] {
    const rlimit limit{1, 1};
    setrlimit(RLIMIT_CORE, &limit);
  });
  process.start(QDir(QCoreApplication::applicationDirPath())
                    .filePath(QStringLiteral("omasnap")),
                check.arguments);
  if (!process.waitForFinished(10000)) {
    error = QStringLiteral("omasnap %1 did not finish: %2")
                .arg(check.arguments.join(u' '), process.errorString());
    return false;
  }
  const auto output = QString::fromLocal8Bit(
      check.exitCode == 0 ? process.readAllStandardOutput()
                          : process.readAllStandardError());
  if (process.exitStatus() != QProcess::NormalExit ||
      process.exitCode() != check.exitCode || !output.contains(check.message)) {
    error = QStringLiteral("omasnap %1 (display '%2', platform '%3') expected "
                           "exit %4 and '%5', got exit %6: %7")
                .arg(check.arguments.join(u' '), QString::fromLatin1(check.display),
                     QString::fromLatin1(check.platform))
                .arg(check.exitCode)
                .arg(check.message)
                .arg(process.exitCode())
                .arg(output.trimmed());
    return false;
  }
  return true;
}
} // namespace

bool runWaylandDisplaySmoke(QString &error) {
  QTemporaryDir runtime;
  if (!runtime.isValid()) {
    error = QStringLiteral("Could not create Wayland runtime directory");
    return false;
  }
  const QByteArray oldDisplay = qgetenv("WAYLAND_DISPLAY");
  const QByteArray oldSocket = qgetenv("WAYLAND_SOCKET");
  const QByteArray oldRuntime = qgetenv("XDG_RUNTIME_DIR");
  const auto restore = qScopeGuard([&] {
    oldDisplay.isNull() ? qunsetenv("WAYLAND_DISPLAY")
                        : qputenv("WAYLAND_DISPLAY", oldDisplay);
    oldSocket.isNull() ? qunsetenv("WAYLAND_SOCKET")
                       : qputenv("WAYLAND_SOCKET", oldSocket);
    oldRuntime.isNull() ? qunsetenv("XDG_RUNTIME_DIR")
                        : qputenv("XDG_RUNTIME_DIR", oldRuntime);
  });
  qunsetenv("WAYLAND_SOCKET");
  qputenv("XDG_RUNTIME_DIR", QFile::encodeName(runtime.path()));

  qunsetenv("WAYLAND_DISPLAY");
  if (waylandDisplayError().isEmpty()) {
    error = QStringLiteral("Unset WAYLAND_DISPLAY passed the display check");
    return false;
  }
  qputenv("WAYLAND_DISPLAY", "wayland-gone");
  if (!waylandDisplayError().contains(QStringLiteral("wayland-gone"))) {
    error = QStringLiteral("Missing Wayland socket passed the display check");
    return false;
  }
  // A compositor that died leaves its socket file behind, refusing connects.
  const int staleFd =
      listenOnSocket(runtime.filePath(QStringLiteral("wayland-stale")));
  if (staleFd < 0) {
    error = QStringLiteral("Could not create the stale Wayland socket");
    return false;
  }
  ::close(staleFd);
  qputenv("WAYLAND_DISPLAY", "wayland-stale");
  if (waylandDisplayError().isEmpty()) {
    error = QStringLiteral("Stale Wayland socket passed the display check");
    return false;
  }
  const QStringList capture{QStringLiteral("--capture-fullscreen"),
                            QStringLiteral("--save")};
  const QString image = runtime.filePath(QStringLiteral("missing.png"));
  const QString displayError = QStringLiteral("Wayland display");
  const QString imageError = QStringLiteral("Could not load image");
  const StartupCase cases[]{
      {capture, {}, {}, 1, displayError},
      {capture, "wayland-gone", {}, 1, displayError},
      {capture, "wayland-stale", {}, 1, displayError},
      {capture, "wayland-stale", "wayland;xcb", 1, displayError},
      {{QStringLiteral("--help")}, {}, {}, 0, QStringLiteral("Usage:")},
      {{QStringLiteral("--help-all")}, {}, {}, 0, QStringLiteral("--qmljsdebugger")},
      {{QStringLiteral("--version")}, {}, {}, 0, QStringLiteral("omasnap ")},
      {{QStringLiteral("--file"), image}, {}, "offscreen", 1, imageError},
      {{QStringLiteral("-platform"), QStringLiteral("offscreen"),
        QStringLiteral("--file"), image}, {}, "wayland;xcb", 1, imageError},
  };
  for (const auto &check : cases) {
    if (!runOmasnap(runtime.path(), check, error))
      return false;
  }

  const int liveFd =
      listenOnSocket(runtime.filePath(QStringLiteral("wayland-0")));
  if (liveFd < 0) {
    error = QStringLiteral("Could not create the live Wayland socket");
    return false;
  }
  const auto closeLive = qScopeGuard([liveFd] { ::close(liveFd); });
  qunsetenv("WAYLAND_DISPLAY");
  const QString liveError = waylandDisplayError();
  if (!liveError.isEmpty()) {
    error = QStringLiteral("Live Wayland socket failed the display check: %1")
                .arg(liveError);
    return false;
  }

  int sockets[2]{};
  if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) != 0) {
    error = QStringLiteral("Could not create the inherited Wayland socket");
    return false;
  }
  const auto closeSockets = qScopeGuard([&] {
    ::close(sockets[0]);
    ::close(sockets[1]);
  });
  const QByteArray inheritedSocket = QByteArray::number(sockets[0]);
  qputenv("WAYLAND_SOCKET", inheritedSocket);
  if (!waylandDisplayError().isEmpty() ||
      qgetenv("WAYLAND_SOCKET") != inheritedSocket ||
      ::fcntl(sockets[0], F_GETFD) == -1) {
    error = QStringLiteral("Display check changed the inherited Wayland socket");
    return false;
  }

  return true;
}
