#include "state-marker.hpp"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFutureSynchronizer>
#include <QHash>
#include <QIODevice>
#include <QMutex>
#include <QMutexLocker>
#include <QSaveFile>
#include <QStandardPaths>
#include <QString>
#include <QtConcurrent/QtConcurrentRun>

#include <optional>

namespace {
QString markerPath(const QString &name) {
  const QString state =
      QStandardPaths::writableLocation(QStandardPaths::StateLocation);
  return state.isEmpty() ? QString() : QDir(state).filePath(name);
}

/// Longest value a marker carries; anything bigger is not one of ours.
constexpr qint64 kMaxMarkerBytes = 256;

QMutex wantedLock;
/// Latest contents per marker path; nullopt removes the marker.
QHash<QString, std::optional<QByteArray>> wanted;
QMutex writing;

QFutureSynchronizer<void> &saving() {
  static QFutureSynchronizer<void> futures;
  return futures;
}

void writeMarker(const QString &name, std::optional<QByteArray> contents) {
  const QString path = markerPath(name);
  if (path.isEmpty())
    return;
  {
    const QMutexLocker lock(&wantedLock);
    wanted.insert(path, std::move(contents));
  }
  saving().addFuture(QtConcurrent::run([path] {
    const QMutexLocker lock(&writing);
    std::optional<QByteArray> want;
    {
      const QMutexLocker wantedGuard(&wantedLock);
      want = wanted.value(path);
    }
    if (!want) {
      QFile::remove(path);
    } else if (QDir().mkpath(QFileInfo(path).path())) {
      QSaveFile file(path);
      if (file.open(QIODevice::WriteOnly) && file.write(*want) == want->size())
        (void)file.commit();
    }
  }));
}
} // namespace

bool stateMarkerSet(const QString &name) {
  const QString path = markerPath(name);
  return !path.isEmpty() && QFile::exists(path);
}

QString stateMarkerValue(const QString &name) {
  const QString path = markerPath(name);
  if (path.isEmpty())
    return {};
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly))
    return {};
  return QString::fromUtf8(file.read(kMaxMarkerBytes)).trimmed();
}

void setStateMarker(const QString &name, bool set) {
  writeMarker(name, set ? std::optional<QByteArray>(QByteArray())
                        : std::nullopt);
}

void setStateMarkerValue(const QString &name, const QString &value) {
  writeMarker(name, value.toUtf8());
}

void finishSavingStateMarkers() { saving().waitForFinished(); }
