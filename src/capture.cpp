/** @fileoverview Captures, renders, saves, and shares screenshots. */
#include <QTextLayout>
#include <QTextOption>
#include "capture.hpp"
#include "pin-file.hpp"
#include "pin-layout.hpp"
#include "png.hpp"
#include "recent-snaps.hpp"
#include "stroke-smoothing.hpp"
#include "output-config.hpp"
#include "startup-timing.hpp"

#include <QBuffer>
#include <QColorSpace>
#include <QCoreApplication>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QHash>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLinearGradient>
#include <QLocale>
#include <QPainter>
#include <QPainterPath>
#include <QPointF>
#include <QProcess>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryFile>
#include <QVarLengthArray>
#include <QtTypes>

#include <QUrl>
#include <QUuid>
#include <algorithm>
#include <array>
#include <utility>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <numbers>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

/// Mat a Framed canvas keeps beyond a layer that outgrew the normal frame.
constexpr qreal kFramedLayerMargin = 15.0;

bool loadCaptureFonts() {
  static const std::array<int, 3> fontIds{
      QFontDatabase::addApplicationFont(QStringLiteral(":/fonts/Neucha.ttf")),
      QFontDatabase::addApplicationFont(
          QStringLiteral(":/fonts/JetBrainsMono-Regular.ttf")),
      QFontDatabase::addApplicationFont(
          QStringLiteral(":/fonts/InterDisplay-SemiBold.ttf"))};
  return std::ranges::all_of(fontIds, [](int id) { return id >= 0; });
}

QString annotationTextFontName(TextFont textFont) {
  switch (textFont) {
  case TextFont::Neucha:
    return QStringLiteral("Neucha");
  case TextFont::JetBrainsMono:
    return QStringLiteral("JetBrains Mono");
  case TextFont::InterDisplay:
    return QStringLiteral("Inter Display");
  }
  return QStringLiteral("Neucha");
}

QFont annotationTextFont(qreal size, TextFont textFont) {
  static_cast<void>(loadCaptureFonts());
  QFont font(annotationTextFontName(textFont));
  font.setWeight(textFont == TextFont::InterDisplay ? QFont::DemiBold
                                                    : QFont::Normal);
  font.setItalic(false);
  font.setPixelSize(qRound(std::max<qreal>(18.0, size * 5.0)));
  return font;
}

qreal annotationTextWrapWidth(const Annotation &annotation,
                              qreal canvasWidth) {
  if (annotation.textWidth > 0.0)
    return annotation.textWidth;
  if (canvasWidth <= 0.0)
    return 0.0;
  // Room left before the right edge. Narrower than this and the text would be
  // wrapping to a sliver, so leave it on one line and let it run.
  const qreal room = canvasWidth - annotation.start.x();
  return room >= kMinimumTextWrapWidth ? room : 0.0;
}

QStringList annotationTextLines(const Annotation &annotation,
                                qreal canvasWidth) {
  const QStringList paragraphs = annotation.text.split('\n');
  const qreal wrap = annotationTextWrapWidth(annotation, canvasWidth);
  if (wrap <= 0.0)
    return paragraphs;
  QStringList lines;
  for (const QString &paragraph : paragraphs) {
    if (paragraph.isEmpty()) {
      lines.push_back(paragraph);
      continue;
    }
    QTextLayout layout(paragraph,
                       annotationTextFont(annotation.size, annotation.textFont));
    QTextOption option;
    option.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    layout.setTextOption(option);
    layout.beginLayout();
    while (true) {
      QTextLine line = layout.createLine();
      if (!line.isValid())
        break;
      line.setLineWidth(wrap);
      lines.push_back(paragraph.mid(line.textStart(), line.textLength()));
    }
    layout.endLayout();
  }
  return lines;
}

QRectF annotationTextBounds(const Annotation &annotation,
                           qreal canvasWidth) {
  const QFontMetricsF metrics(
      annotationTextFont(annotation.size, annotation.textFont));
  const QStringList lines = annotationTextLines(annotation, canvasWidth);
  qreal widestLine = 0.0;
  for (const QString &line : lines) {
    // QTextLayout excludes trailing wrap whitespace from naturalTextWidth;
    // keep indentation, but match that painted width for the pill.
    QString visible = line;
    while (!visible.isEmpty() && visible.back().isSpace())
      visible.chop(1);
    widestLine = std::max(widestLine, metrics.horizontalAdvance(visible));
  }
  const QRectF glyphs(
      annotation.start.x(), annotation.start.y() - metrics.ascent(),
      widestLine,
      metrics.height() +
          std::max<qsizetype>(0, lines.size() - 1) * metrics.lineSpacing());
  if (annotation.textBackground != TextBackground::Pill)
    return glyphs;
  // The pill has even side/top padding and a bottom pad that grows with the
  // descender, so commas and tails stay inside the cream.
  const qreal pad = std::max<qreal>(4.0, metrics.height() * 0.18);
  const qreal bottom = std::max(pad, metrics.descent() + 2.0);
  return glyphs.adjusted(-pad, -pad, pad, bottom - metrics.descent());
}

qreal annotationPenWidth(const Annotation &annotation) {
  switch (annotation.kind) {
  case Annotation::Kind::Highlighter:
    return std::max<qreal>(6.0, annotation.size * 3.0);
  case Annotation::Kind::Freehand:
  case Annotation::Kind::Line:
    return std::max<qreal>(2.0, annotation.size);
  case Annotation::Kind::Rectangle:
  case Annotation::Kind::Ellipse:
    return annotation.filled ? 0.0 : std::max<qreal>(2.0, annotation.size);
  case Annotation::Kind::Spotlight:
    return std::max<qreal>(1.0, annotation.size / 2.0);
  default:
    return 0.0;
  }
}

QRectF annotationPaintedBounds(const Annotation &annotation) {
  const auto pointBounds = [](const QVector<QPointF> &points) {
    if (points.isEmpty())
      return QRectF();
    qreal left = points.constFirst().x();
    qreal right = left;
    qreal top = points.constFirst().y();
    qreal bottom = top;
    for (const QPointF &point : points) {
      left = std::min(left, point.x());
      right = std::max(right, point.x());
      top = std::min(top, point.y());
      bottom = std::max(bottom, point.y());
    }
    return QRectF(QPointF(left, top), QPointF(right, bottom));
  };
  // Redaction only replaces pixels inside the source frame. Its geometry
  // can extend past that frame, but there are no painted pixels there for a
  // larger canvas to reveal.
  if (annotation.kind == Annotation::Kind::Redaction)
    return QRectF();
  if (annotation.kind == Annotation::Kind::Text)
    return annotationTextBounds(annotation).adjusted(-1, -1, 1, 1);
  if (annotation.kind == Annotation::Kind::Marker) {
    const qreal diameter = std::max<qreal>(24.0, annotation.size * 6.0);
    const qreal antialias =
        std::max<qreal>(1.0, annotation.size * 0.35) / 2.0 + 1.0;
    return QRectF(annotation.start.x() - diameter / 2.0,
                  annotation.start.y() - diameter / 2.0, diameter, diameter)
        .adjusted(-antialias, -antialias, antialias, antialias);
  }
  if (annotation.kind == Annotation::Kind::Freehand ||
      annotation.kind == Annotation::Kind::Highlighter) {
    if (annotation.points.size() < 2)
      return QRectF();
    const qreal extent = annotationPenWidth(annotation) / 2.0 + 1.0;
    return pointBounds(annotation.points)
        .adjusted(-extent, -extent, extent, extent);
  }

  QRectF bounds(annotation.start, annotation.end);
  bounds = bounds.normalized();
  if (annotation.kind == Annotation::Kind::Arrow) {
    const QRectF visual = arrowVisualBounds(annotation);
    return visual.isEmpty() ? QRectF() : visual.adjusted(-1, -1, 1, 1);
  }
  const qreal extent = annotationPenWidth(annotation) / 2.0 + 1.0;
  return bounds.adjusted(-extent, -extent, extent, extent);
}

QRectF captureCanvasRect(const QSizeF &sourceFrameSize,
                         const QVector<Annotation> &annotations,
                         CanvasBoundaryMode boundaryMode) {
  const QRectF sourceFrame(QPointF(), sourceFrameSize);
  if (sourceFrame.isEmpty())
    return {};
  if (boundaryMode == CanvasBoundaryMode::Image)
    return sourceFrame;

  QRectF canvas = sourceFrame;

  for (const Annotation &annotation : annotations) {
    const QRectF bounds = annotationPaintedBounds(annotation);
    if (!bounds.isNull())
      canvas = canvas.united(bounds);
  }

  const bool growsLeft = canvas.left() < sourceFrame.left();
  const bool growsTop = canvas.top() < sourceFrame.top();
  const bool growsRight = canvas.right() > sourceFrame.right();
  const bool growsBottom = canvas.bottom() > sourceFrame.bottom();
  if (!growsLeft && !growsTop && !growsRight && !growsBottom)
    return sourceFrame;

  if (boundaryMode == CanvasBoundaryMode::Overflow) {
    const qreal left = std::floor(canvas.left());
    const qreal top = std::floor(canvas.top());
    const qreal right = std::ceil(canvas.right());
    const qreal bottom = std::ceil(canvas.bottom());
    return {left, top, right - left, bottom - top};
  }

  // Framed mode begins with the same frame as a regular backdrop, then
  // extends only a side whose annotation exceeds it, keeping a little mat
  // beyond that layer so it never ends flush against the edge. Source and
  // layer coordinates stay fixed.
  const QRectF backdropFrame = sourceFrame.adjusted(
      -kBackdropMargin, -kBackdropMargin, kBackdropMargin, kBackdropMargin);
  const QRectF layers =
      canvas.adjusted(-kFramedLayerMargin, -kFramedLayerMargin,
                      kFramedLayerMargin, kFramedLayerMargin);
  const qreal left = std::floor(std::min(layers.left(), backdropFrame.left()));
  const qreal top = std::floor(std::min(layers.top(), backdropFrame.top()));
  const qreal right =
      std::ceil(std::max(layers.right(), backdropFrame.right()));
  const qreal bottom =
      std::ceil(std::max(layers.bottom(), backdropFrame.bottom()));
  return {left, top, right - left, bottom - top};
}

bool ensurePrivateDirectory(const QString &path) {
  if (path.isEmpty())
    return false;

  const QString cleanPath = QDir::cleanPath(path);
  const QByteArray encoded = QFile::encodeName(cleanPath);
  const int fd = ::open(encoded.constData(),
                        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd >= 0) {
    struct stat info{};
    const bool ownedDirectory = ::fstat(fd, &info) == 0 &&
                                S_ISDIR(info.st_mode) &&
                                info.st_uid == ::geteuid();
    const bool secured = ownedDirectory && ::fchmod(fd, S_IRWXU) == 0;
    ::close(fd);
    return secured;
  }
  if (errno != ENOENT)
    return false;

  const QString parent = QFileInfo(cleanPath).dir().absolutePath();
  if (parent.isEmpty() || parent == cleanPath)
    return false;
  if (!QFileInfo(parent).isDir() && !ensurePrivateDirectory(parent))
    return false;

  if (::mkdir(encoded.constData(), S_IRWXU) == 0)
    return true;
  return errno == EEXIST && ensurePrivateDirectory(cleanPath);
}

QString secureRuntimeDirectory() {
  QString runtime =
      QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
  if (runtime.isEmpty()) {
    runtime = QDir(QDir::tempPath())
                  .filePath(QStringLiteral("omasnap-%1").arg(::getuid()));
  } else {
    runtime = QDir(runtime).filePath(QStringLiteral("omasnap"));
  }
  return ensurePrivateDirectory(runtime) ? QDir::cleanPath(runtime) : QString();
}

namespace {
struct ProcessResult {
  QByteArray output;
  QByteArray error;
  int exitCode = -1;
  bool finished = false;
  bool outputTooLarge = false;
  bool started = true;
  bool cancelled = false;
  /// It ended, but by a signal rather than an exit of its own.
  bool crashed = false;
};

/// Runs `program` and collects its output. With `maxOutputBytes` set, stdout
/// is read as it arrives and the process is stopped as soon as it exceeds
/// that size, so a large or endless stream is never buffered in full. With
/// `cancelled` as well, the flag is checked between waits of at most 50 ms
/// each (two to a pass, so about every 100 ms at worst) and setting it kills
/// the process.
ProcessResult runProcess(const QString &program, const QStringList &arguments,
                         const QByteArray &input = {}, int timeoutMs = 10000,
                         const QProcessEnvironment &environment = {},
                         qint64 maxOutputBytes = -1,
                         const std::atomic_bool *cancelled = nullptr) {
  QProcess process;
  process.setProcessChannelMode(QProcess::SeparateChannels);
  if (!environment.isEmpty())
    process.setProcessEnvironment(environment);
  process.start(program, arguments);
  if (!process.waitForStarted(2000)) {
    ProcessResult failed{{}, process.errorString().toUtf8(), -1, false};
    failed.started = false;
    return failed;
  }

  if (!input.isEmpty())
    process.write(input);
  process.closeWriteChannel();
  if (maxOutputBytes >= 0) {
    QByteArray output;
    const QDeadlineTimer deadline(timeoutMs);
    const auto slice = [&deadline, cancelled] {
      const qint64 remaining = std::max<qint64>(1, deadline.remainingTime());
      return static_cast<int>(cancelled ? std::min<qint64>(remaining, 50)
                                        : remaining);
    };
    while (process.state() != QProcess::NotRunning && !deadline.hasExpired() &&
           !(cancelled && cancelled->load())) {
      const bool ready = process.waitForReadyRead(slice());
      output += process.readAllStandardOutput();
      if (output.size() > maxOutputBytes)
        break;
      // Once the child closes stdout before exiting, waitForReadyRead()
      // returns false immediately; wait for exit instead of busy-spinning.
      if (!ready && process.state() != QProcess::NotRunning &&
          !deadline.hasExpired())
        process.waitForFinished(slice());
    }
    if (cancelled && cancelled->load()) {
      process.kill();
      process.waitForFinished(1000);
      ProcessResult stopped;
      stopped.cancelled = true;
      return stopped;
    }
    output += process.readAllStandardOutput();
    if (output.size() > maxOutputBytes) {
      process.kill();
      process.waitForFinished(1000);
      ProcessResult refused;
      refused.outputTooLarge = true;
      return refused;
    }
    const bool finished = process.state() == QProcess::NotRunning;
    if (!finished) {
      process.kill();
      process.waitForFinished(1000);
    }
    const bool normalExit =
        finished && process.exitStatus() == QProcess::NormalExit;
    ProcessResult result{output, process.readAllStandardError(),
                         normalExit ? process.exitCode() : -1, normalExit};
    result.crashed = finished && !normalExit;
    return result;
  }
  const bool finished = process.waitForFinished(timeoutMs);
  if (!finished) {
    process.kill();
    process.waitForFinished(1000);
  }
  const bool normalExit =
      finished && process.exitStatus() == QProcess::NormalExit;
  return {process.readAllStandardOutput(), process.readAllStandardError(),
          normalExit ? process.exitCode() : -1, normalExit};
}

bool copyToWaylandClipboard(const QString &mimeType, const QByteArray &payload,
                            QString &error) {
  QByteArray lastError;
  for (int attempt = 0; attempt < 2; ++attempt) {
    const ProcessResult copied =
        runProcess(QStringLiteral("wl-copy"),
                   {QStringLiteral("--type"), mimeType}, payload, 5000);
    if (!copied.finished || copied.exitCode != 0) {
      lastError = copied.error;
      continue;
    }

    const ProcessResult verified = runProcess(
        QStringLiteral("wl-paste"),
        {QStringLiteral("--no-newline"), QStringLiteral("--type"), mimeType},
        {}, 5000);
    if (verified.finished && verified.exitCode == 0 &&
        verified.output == payload)
      return true;
    lastError = verified.error;
    if (lastError.isEmpty())
      lastError = QByteArrayLiteral("clipboard verification did not match");
  }
  error = QStringLiteral("Could not persist clipboard: %1")
              .arg(QString::fromUtf8(lastError).trimmed());
  return false;
}

QString runtimePath(const QString &name) {
  const QString runtime = secureRuntimeDirectory();
  return runtime.isEmpty() ? QString() : QDir(runtime).filePath(name);
}

QString suggestedScreenshotPathImpl(const QString &appSlug) {
  // Precedence: OMASNAP_SCREENSHOT_DIR, then [output] directory in the
  // config, then ~/Pictures/Screenshots. The filename pattern comes from
  // [output] filename; its default keeps the date first so the folder always
  // sorts chronologically.
  const OutputConfig config = loadOutputConfig(defaultConfigPath());
  QString root = qEnvironmentVariable("OMASNAP_SCREENSHOT_DIR");
  if (root.isEmpty())
    root = config.directory;
  if (root.isEmpty())
    root =
        QDir(QStandardPaths::writableLocation(QStandardPaths::PicturesLocation))
            .filePath(QStringLiteral("Screenshots"));
  return QDir(root).filePath(formatScreenshotFilename(
      config.filename, QDateTime::currentDateTime(), appSlug));
}

QString screenshotTargetPath(QString &error, const QString &appSlug) {
  const QString suggested = suggestedScreenshotPathImpl(appSlug);
  const QFileInfo file(suggested);
  const QString root = file.absolutePath();
  if (!QDir().mkpath(root)) {
    error =
        QStringLiteral("Could not create screenshot directory: %1").arg(root);
    return {};
  }

  const QString fileName = file.fileName();
  const QString stem = fileName.chopped(4);
  QString path = QDir(root).filePath(fileName);
  for (int suffix = 2; QFile::exists(path); ++suffix)
    path =
        QDir(root).filePath(QStringLiteral("%1-%2.png").arg(stem).arg(suffix));
  return path;
}

bool parseMonitor(const QByteArray &json, MonitorInfo &monitor,
                  QString &error) {
  QJsonParseError parseError;
  const QJsonDocument document = QJsonDocument::fromJson(json, &parseError);
  if (parseError.error != QJsonParseError::NoError || !document.isArray()) {
    error = QStringLiteral("Could not parse Hyprland monitors: %1")
                .arg(parseError.errorString());
    return false;
  }

  for (const QJsonValue value : document.array()) {
    const QJsonObject object = value.toObject();
    if (!object.value(QStringLiteral("focused")).toBool())
      continue;

    const qreal scale = object.value(QStringLiteral("scale")).toDouble(1.0);
    const int rawWidth = object.value(QStringLiteral("width")).toInt();
    const int rawHeight = object.value(QStringLiteral("height")).toInt();
    const int transform = object.value(QStringLiteral("transform")).toInt();
    int logicalWidth = qRound(rawWidth / std::max<qreal>(scale, 0.01));
    int logicalHeight = qRound(rawHeight / std::max<qreal>(scale, 0.01));
    if (transform == 1 || transform == 3 || transform == 5 || transform == 7)
      std::swap(logicalWidth, logicalHeight);

    monitor.name = object.value(QStringLiteral("name")).toString();
    monitor.geometry = {object.value(QStringLiteral("x")).toInt(),
                        object.value(QStringLiteral("y")).toInt(), logicalWidth,
                        logicalHeight};
    monitor.pixelSize = {rawWidth, rawHeight};
    monitor.scale = scale;
    monitor.workspaceId = object.value(QStringLiteral("activeWorkspace"))
                              .toObject()
                              .value(QStringLiteral("id"))
                              .toInt();
    return !monitor.name.isEmpty() && logicalWidth > 0 && logicalHeight > 0;
  }

  error = QStringLiteral("Hyprland did not report a focused monitor");
  return false;
}

QVector<WindowTarget> parseWindows(const QByteArray &json,
                                   const MonitorInfo &monitor) {
  QVector<WindowTarget> result;
  const QJsonDocument document = QJsonDocument::fromJson(json);
  if (!document.isArray())
    return result;

  for (const QJsonValue value : document.array()) {
    const QJsonObject object = value.toObject();
    if (object.value(QStringLiteral("workspace"))
            .toObject()
            .value(QStringLiteral("id"))
            .toInt() != monitor.workspaceId)
      continue;

    const QJsonArray at = object.value(QStringLiteral("at")).toArray();
    const QJsonArray size = object.value(QStringLiteral("size")).toArray();
    if (at.size() < 2 || size.size() < 2)
      continue;

    QRect rect(at.at(0).toInt() - monitor.geometry.x(),
               at.at(1).toInt() - monitor.geometry.y(), size.at(0).toInt(),
               size.at(1).toInt());
    rect = rect.intersected(QRect(QPoint(), monitor.geometry.size()));
    if (rect.isEmpty())
      continue;

    QString appClass = object.value(QStringLiteral("class")).toString();
    QString title = object.value(QStringLiteral("title")).toString();
    if (title.isEmpty())
      title = appClass.isEmpty() ? QStringLiteral("window") : appClass;
    result.push_back({rect, object.value(QStringLiteral("stableId")).toString(),
                      std::move(title), std::move(appClass)});
  }
  return result;
}

namespace {
constexpr std::array<qreal, 6> kArrowLineWidths{1.5, 3.0, 5.0, 7.0, 11.0, 16.0};
constexpr std::array<qreal, 6> kStandardBodyWidths{5.5,  7.0,  11.5,
                                                   14.5, 19.5, 29.5};
constexpr std::array<qreal, 6> kStandardBackWidths{1.5, 2.5, 3.5,
                                                   4.5, 6.0, 8.5};
constexpr std::array<qreal, 6> kStandardHeadLengths{15.0, 20.0, 31.5,
                                                    38.0, 52.0, 78.5};
constexpr std::array<qreal, 6> kStandardHeadHeights{14.0, 18.5, 29.0,
                                                    36.0, 49.0, 75.0};
constexpr std::array<qreal, 6> kPointyBodyWidths{8.0,  10.0, 16.0,
                                                 20.0, 27.0, 41.0};
constexpr std::array<qreal, 6> kPointyBackWidths{1.5, 1.5, 1.75, 2.0, 2.5, 3.5};
constexpr std::array<qreal, 6> kPointyHeadLengths{15.5, 22.0, 34.5,
                                                  43.0, 59.0, 89.5};
constexpr std::array<qreal, 6> kPointyHeadHeights{15.5, 22.0, 33.0,
                                                  41.5, 56.5, 85.5};
constexpr std::array<qreal, 6> kCurvedHeadSides{9.0,  9.0,  15.0,
                                                19.0, 26.0, 40.0};
constexpr std::array<qreal, 6> kCurvedShaftWidths{3.0, 3.0,  6.0,
                                                  7.5, 11.5, 18.5};
constexpr qreal kStandardShoulderRatio = 0.05;
constexpr qreal kPointyWingBackRatio = 0.22;
constexpr qreal kPointyWingHeightRatio = 0.22;
constexpr qreal kCurveAmount = 0.25;
constexpr qreal kOpenHeadHalfAngle = std::numbers::pi_v<qreal> / 4.0;

qreal arrowMetric(qreal lineWidth, const std::array<qreal, 6> &values) {
  const qreal width = std::max<qreal>(0.01, lineWidth);
  if (width <= kArrowLineWidths.front())
    return values.front() * width / kArrowLineWidths.front();
  if (width >= kArrowLineWidths.back())
    return values.back() * width / kArrowLineWidths.back();
  const auto upper =
      std::upper_bound(kArrowLineWidths.begin(), kArrowLineWidths.end(), width);
  const auto high =
      static_cast<std::size_t>(std::distance(kArrowLineWidths.begin(), upper));
  const auto low = high - 1;
  const qreal amount = (width - kArrowLineWidths.at(low)) /
                       (kArrowLineWidths.at(high) - kArrowLineWidths.at(low));
  return std::lerp(values.at(low), values.at(high), amount);
}

struct ArrowGeometry {
  QPainterPath fill;
  QPainterPath stroke;
  qreal strokeWidth = 0.0;
};

QPointF arrowPoint(const QPointF &origin, const QPointF &along,
                   const QPointF &across, qreal x, qreal y) {
  return origin + along * x + across * y;
}

QPointF defaultCurveControl(const Annotation &annotation) {
  const QPointF chord = annotation.end - annotation.start;
  return (annotation.start + annotation.end) / 2.0 +
         QPointF(chord.y(), -chord.x()) * kCurveAmount;
}

QPointF curveControl(const Annotation &annotation) {
  return annotation.curveControl.value_or(defaultCurveControl(annotation));
}

QPointF quadraticPoint(const QPointF &start, const QPointF &control,
                       const QPointF &end, qreal amount) {
  const qreal remaining = 1.0 - amount;
  return start * (remaining * remaining) +
         control * (2.0 * remaining * amount) + end * (amount * amount);
}

qreal pointToSegmentDistance(const QPointF &point, const QPointF &start,
                             const QPointF &end) {
  const QPointF segment = end - start;
  const qreal lengthSquared = QPointF::dotProduct(segment, segment);
  if (lengthSquared <= 0.000001)
    return QLineF(point, start).length();
  const qreal amount = std::clamp(
      QPointF::dotProduct(point - start, segment) / lengthSquared, 0.0, 1.0);
  return QLineF(point, start + segment * amount).length();
}

void addOpenArrowHead(QPainterPath &path, const QPointF &tip,
                      const QPointF &direction, qreal sideLength) {
  const qreal length = QLineF(QPointF(), direction).length();
  if (length < 0.001)
    return;
  const QPointF along = direction / length;
  const QPointF across(-along.y(), along.x());
  const qreal back = sideLength * std::cos(kOpenHeadHalfAngle);
  const qreal side = sideLength * std::sin(kOpenHeadHalfAngle);
  const QPointF root = tip - along * back;
  path.moveTo(root + across * side);
  path.lineTo(tip);
  path.lineTo(root - across * side);
}

ArrowGeometry makeArrowGeometry(const Annotation &annotation,
                                qreal displayScale = 1.0) {
  ArrowGeometry geometry;
  const QPointF chord = annotation.end - annotation.start;
  const qreal length = QLineF(QPointF(), chord).length();
  if (length < 1.0)
    return geometry;
  const QPointF along = chord / length;
  const QPointF across(-along.y(), along.x());

  if (annotation.arrowStyle == ArrowStyle::Curved ||
      annotation.arrowStyle == ArrowStyle::Double) {
    const QPointF control = curveControl(annotation);
    geometry.stroke.moveTo(annotation.start);
    geometry.stroke.quadTo(control, annotation.end);
    const qreal headSide = arrowMetric(annotation.size, kCurvedHeadSides);
    const auto tangentOrChord = [&](const QPointF &tangent,
                                    const QPointF &fallback) {
      return QLineF(QPointF(), tangent).length() < 0.001 ? fallback : tangent;
    };
    addOpenArrowHead(geometry.stroke, annotation.end,
                     tangentOrChord(annotation.end - control, chord), headSide);
    if (annotation.arrowStyle == ArrowStyle::Double)
      addOpenArrowHead(geometry.stroke, annotation.start,
                       tangentOrChord(annotation.start - control, -chord), headSide);
    geometry.strokeWidth = arrowMetric(annotation.size, kCurvedShaftWidths);
    return geometry;
  }

  const bool pointy = annotation.arrowStyle == ArrowStyle::Pointy;
  const qreal bodyWidth = arrowMetric(
      annotation.size, pointy ? kPointyBodyWidths : kStandardBodyWidths);
  const qreal naturalBackWidth = arrowMetric(
      annotation.size, pointy ? kPointyBackWidths : kStandardBackWidths);
  // Keep the tail at its 1:1 screen width while zoomed out.
  // The cap keeps an extreme fit from widening it past the body; at and above
  // 1:1 this is exactly the calibrated natural geometry.
  const qreal backWidth =
      std::min(naturalBackWidth /
                   std::clamp(displayScale, qreal(0.0001), qreal(1.0)),
               bodyWidth);
  qreal headLength = arrowMetric(
      annotation.size, pointy ? kPointyHeadLengths : kStandardHeadLengths);
  const qreal headHalfHeight =
      arrowMetric(annotation.size,
                  pointy ? kPointyHeadHeights : kStandardHeadHeights) /
      2.0;
  headLength = std::min(headLength, length * 0.95);
  const qreal outerX = length - headLength;
  const qreal innerX =
      outerX + (pointy ? 0.0 : headLength * kStandardShoulderRatio);
  const qreal wingX =
      pointy ? outerX - headLength * kPointyWingBackRatio : outerX;
  const qreal wingHalfHeight =
      pointy ? headHalfHeight * (1.0 + kPointyWingHeightRatio) : headHalfHeight;
  // Standard gets a same-color rounded outline. Inset its body path so the
  // visible width after that outline matches the calibrated body width.
  const qreal bodyHalf =
      std::max<qreal>(0.0, bodyWidth - (pointy ? 0.0 : backWidth)) / 2.0;
  const qreal backHalf = pointy ? backWidth / 2.0 : 0.0;

  geometry.fill.moveTo(
      arrowPoint(annotation.start, along, across, 0.0, backHalf));
  geometry.fill.lineTo(
      arrowPoint(annotation.start, along, across, innerX, bodyHalf));
  geometry.fill.lineTo(
      arrowPoint(annotation.start, along, across, wingX, wingHalfHeight));
  geometry.fill.lineTo(annotation.end);
  geometry.fill.lineTo(
      arrowPoint(annotation.start, along, across, wingX, -wingHalfHeight));
  geometry.fill.lineTo(
      arrowPoint(annotation.start, along, across, innerX, -bodyHalf));
  geometry.fill.lineTo(
      arrowPoint(annotation.start, along, across, 0.0, -backHalf));
  geometry.fill.closeSubpath();
  if (!pointy) {
    geometry.stroke = geometry.fill;
    geometry.strokeWidth = backWidth;
  }
  return geometry;
}

QRectF strokedBounds(const QPainterPath &path, qreal width) {
  if (path.isEmpty())
    return {};
  const qreal radius = width / 2.0;
  return path.boundingRect().adjusted(-radius, -radius, radius, radius);
}
} // namespace

QRectF arrowVisualBoundsInternal(const Annotation &annotation,
                                 qreal displayScale) {
  const ArrowGeometry geometry = makeArrowGeometry(annotation, displayScale);
  QRectF bounds = geometry.fill.boundingRect();
  const QRectF stroke = strokedBounds(geometry.stroke, geometry.strokeWidth);
  if (bounds.isEmpty())
    bounds = stroke;
  else if (!stroke.isEmpty())
    bounds = bounds.united(stroke);
  return bounds;
}

bool arrowContainsPointInternal(const Annotation &annotation,
                                const QPointF &point, qreal tolerance) {
  const QPointF chord = annotation.end - annotation.start;
  if (QPointF::dotProduct(chord, chord) < 1.0)
    return false;

  const bool pointy = annotation.arrowStyle == ArrowStyle::Pointy;
  const qreal headLength = arrowMetric(
      annotation.size, pointy ? kPointyHeadLengths : kStandardHeadLengths);
  if (annotation.arrowStyle == ArrowStyle::Standard || pointy) {
    const qreal bodyWidth = arrowMetric(
        annotation.size, pointy ? kPointyBodyWidths : kStandardBodyWidths);
    const qreal pick = std::max(bodyWidth, headLength) / 2.0 + tolerance;
    return pointToSegmentDistance(point, annotation.start, annotation.end) <=
           pick;
  }

  const qreal shaftWidth = arrowMetric(annotation.size, kCurvedShaftWidths);
  const qreal pick = std::max(shaftWidth, headLength) / 2.0 + tolerance;
  const QPointF control = curveControl(annotation);
  constexpr int segments = 24;
  QPointF previous = annotation.start;
  for (int index = 1; index <= segments; ++index) {
    const QPointF next = quadraticPoint(annotation.start, control,
                                        annotation.end,
                                        qreal(index) / qreal(segments));
    if (pointToSegmentDistance(point, previous, next) <= pick)
      return true;
    previous = next;
  }
  return false;
}

void drawAnnotation(QPainter &painter, const Annotation &annotation,
                    qreal arrowDisplayScale) {
  // Redactions replace source pixels in renderCapture before ordinary vector
  // annotations are painted. They must never be approximated by a translucent
  // overlay here because that could leave recoverable source data in exports.
  if (annotation.kind == Annotation::Kind::Redaction ||
      annotation.kind == Annotation::Kind::Spotlight)
    return;

  const qreal width = std::max<qreal>(2.0, annotation.size);
  QPen pen(annotation.color, width, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
  painter.setPen(pen);
  painter.setBrush(annotation.color);

  if (annotation.kind == Annotation::Kind::Rectangle ||
      annotation.kind == Annotation::Kind::Ellipse) {
    // Filled shapes are a flat silhouette of the shape (no stroke), hollow
    // ones a stroke band centered on its outline.
    const QRectF bounds = QRectF(annotation.start, annotation.end).normalized();
    if (annotation.filled)
      painter.setPen(Qt::NoPen);
    else
      painter.setBrush(Qt::NoBrush);
    if (annotation.kind == Annotation::Kind::Ellipse) {
      painter.drawEllipse(bounds);
    } else if (annotation.cornerRadius > 0.0) {
      const qreal radius =
          std::min({annotation.cornerRadius, bounds.width() / 2.0,
                    bounds.height() / 2.0});
      painter.drawRoundedRect(bounds, radius, radius);
    } else {
      painter.drawRect(bounds);
    }
    return;
  }

  if (annotation.kind == Annotation::Kind::Line) {
    painter.drawLine(annotation.start, annotation.end);
    return;
  }

  if (annotation.kind == Annotation::Kind::Freehand ||
      annotation.kind == Annotation::Kind::Highlighter) {
    if (annotation.points.size() < 2)
      return;
    QPainterPath stroke(annotation.points.first());
    if (annotation.kind == Annotation::Kind::Freehand) {
      // Release-time Chaikin points already describe the curve. Connecting
      // them directly matches its geometry in preview, hit-testing and export
      // instead of applying a second, unrelated quadratic approximation.
      for (qsizetype index = 1; index < annotation.points.size(); ++index)
        stroke.lineTo(annotation.points.at(index));
    } else {
      for (int index = 1; index + 1 < annotation.points.size(); ++index) {
        const QPointF midpoint =
            (annotation.points.at(index) + annotation.points.at(index + 1)) /
            2.0;
        stroke.quadTo(annotation.points.at(index), midpoint);
      }
      if (annotation.points.size() > 1)
        stroke.lineTo(annotation.points.last());
    }
    painter.setBrush(Qt::NoBrush);
    if (annotation.kind == Annotation::Kind::Highlighter) {
      QColor ink = annotation.color;
      if (ink.alpha() >= 255)
        ink.setAlpha(120);
      const qreal highlightWidth = std::max<qreal>(6.0, annotation.size * 3.0);
      painter.setPen(QPen(ink, highlightWidth, Qt::SolidLine, Qt::RoundCap,
                          Qt::RoundJoin));
    }
    painter.drawPath(stroke);
    return;
  }

  if (annotation.kind == Annotation::Kind::Arrow) {
    const ArrowGeometry geometry =
        makeArrowGeometry(annotation, arrowDisplayScale);
    painter.save();
    if (!geometry.fill.isEmpty()) {
      painter.setPen(Qt::NoPen);
      painter.setBrush(annotation.color);
      painter.drawPath(geometry.fill);
    }
    if (!geometry.stroke.isEmpty()) {
      painter.setPen(QPen(annotation.color, geometry.strokeWidth,
                          Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
      painter.setBrush(Qt::NoBrush);
      painter.drawPath(geometry.stroke);
    }
    painter.restore();
    return;
  }

  if (annotation.kind == Annotation::Kind::Marker) {
    const qreal diameter = std::max<qreal>(24.0, annotation.size * 6.0);
    const QRectF marker(annotation.start.x() - diameter / 2.0,
                        annotation.start.y() - diameter / 2.0, diameter,
                        diameter);
    painter.setPen(
        QPen(Qt::white, std::max<qreal>(1.0, annotation.size * 0.35)));
    painter.setBrush(annotation.color);
    painter.drawEllipse(marker);
    QFont font(QStringLiteral("Noto Sans"));
    font.setBold(true);
    font.setPixelSize(
        static_cast<int>(std::max<qreal>(11.0, annotation.size * 3.2)));
    painter.setFont(font);
    painter.setPen(Qt::white);
    painter.drawText(marker, Qt::AlignCenter,
                     QString::number(annotation.number));
    return;
  }

  const QFont font = annotationTextFont(annotation.size, annotation.textFont);
  if (annotation.textBackground == TextBackground::Pill) {
    // A cream pill under the glyphs keeps text readable on any capture or
    // shape beneath it (the default text background).
    const QRectF pill = annotationTextBounds(annotation);
    const qreal radius = std::min(pill.height() / 4.0, 6.0);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(248, 245, 235));
    painter.drawRoundedRect(pill, radius, radius);
  }
  painter.setFont(font);
  painter.setPen(annotation.color);
  painter.setBrush(Qt::NoBrush);
  const QFontMetricsF metrics(font);
  const QStringList lines = annotationTextLines(annotation);
  if (annotation.textBackground == TextBackground::Outline) {
    // A white halo whatever the color: screenshots are mostly light UI, where
    // a dark halo reads as a drop shadow rather than a cut-out, and white
    // holds any palette color together over a busy background.
    QPainterPath glyphs;
    for (qsizetype index = 0; index < lines.size(); ++index)
      glyphs.addText(annotation.start +
                         QPointF(0, index * metrics.lineSpacing()),
                     font, lines.at(index));
    painter.setPen(QPen(QColor(255, 255, 255, 235), font.pixelSize() * 0.17,
                        Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    painter.drawPath(glyphs);
    painter.fillPath(glyphs, annotation.color);
    return;
  }
  for (qsizetype index = 0; index < lines.size(); ++index)
    painter.drawText(annotation.start + QPointF(0, index * metrics.lineSpacing()),
                     lines.at(index));
}

quint32 nextRedactionRandom(quint32 &state) {
  if (state == 0)
    state = 0x6d2b79f5U;
  state ^= state << 13;
  state ^= state >> 17;
  state ^= state << 5;
  return state;
}

QRect redactionPixelRect(const Annotation &annotation, qreal scaleX,
                         qreal scaleY, const QPointF &originOffset) {
  const QRectF logical(annotation.start, annotation.end);
  const QRectF normalized = logical.normalized();
  const int left = static_cast<int>(
      std::floor(normalized.left() * scaleX + originOffset.x()));
  const int top = static_cast<int>(
      std::floor(normalized.top() * scaleY + originOffset.y()));
  const int right = static_cast<int>(
      std::ceil(normalized.right() * scaleX + originOffset.x()));
  const int bottom = static_cast<int>(
      std::ceil(normalized.bottom() * scaleY + originOffset.y()));
  return QRect(left, top, std::max(0, right - left), std::max(0, bottom - top));
}

QVector<QColor> aggregateRedactionPalette(const QRect &region,
                                          const auto &sample) {
  struct Bucket {
    quint64 red = 0;
    quint64 green = 0;
    quint64 blue = 0;
    quint64 count = 0;
  };
  std::array<Bucket, 64> buckets{};
  // A bounded, uniform sample keeps live dragging responsive on 4K captures.
  // Coordinates are used only to choose samples; their positions are discarded
  // before the synthetic mosaic is generated.
  constexpr int maximumSamples = 4096;
  const qreal regionArea =
      static_cast<qreal>(region.width()) * static_cast<qreal>(region.height());
  const qreal sampleStride = std::max<qreal>(
      1.0, std::sqrt(regionArea / static_cast<qreal>(maximumSamples)));
  for (qreal sampleY = region.top() + sampleStride / 2.0;
       sampleY < region.bottom() + 1.0; sampleY += sampleStride) {
    for (qreal sampleX = region.left() + sampleStride / 2.0;
         sampleX < region.right() + 1.0; sampleX += sampleStride) {
      const QColor color =
          sample(QPoint(static_cast<int>(sampleX), static_cast<int>(sampleY)));
      const int bucketIndex = (color.red() >> 6) * 16 +
                              (color.green() >> 6) * 4 + (color.blue() >> 6);
      Bucket &bucket = buckets.at(static_cast<std::size_t>(bucketIndex));
      bucket.red += static_cast<quint64>(color.red());
      bucket.green += static_cast<quint64>(color.green());
      bucket.blue += static_cast<quint64>(color.blue());
      ++bucket.count;
    }
  }

  std::array<int, 64> order{};
  for (int index = 0; index < static_cast<int>(order.size()); ++index)
    order.at(static_cast<std::size_t>(index)) = index;
  std::ranges::sort(order, [&buckets](int first, int second) {
    return buckets.at(static_cast<std::size_t>(first)).count >
           buckets.at(static_cast<std::size_t>(second)).count;
  });

  QVector<QColor> palette;
  palette.reserve(6);
  for (const int bucketIndex : order) {
    const Bucket &bucket = buckets.at(static_cast<std::size_t>(bucketIndex));
    if (bucket.count == 0)
      break;
    palette.push_back(QColor(static_cast<int>(bucket.red / bucket.count),
                             static_cast<int>(bucket.green / bucket.count),
                             static_cast<int>(bucket.blue / bucket.count),
                             255));
    if (palette.size() == 6)
      break;
  }
  if (palette.isEmpty())
    palette.push_back(QColor(QStringLiteral("#121216")));
  return palette;
}

QVector<int> mosaicEdges(int extent, qreal scale) {
  const int block = std::max(1, qRound(12.0 * scale));
  QVector<int> ends;
  for (int start = 0; start < extent; start += block)
    ends.push_back(std::min(start + block, extent));
  return ends;
}

RedactionMosaic makeMosaic(const Annotation &annotation, const QRect &region,
                           qreal scaleX, qreal scaleY, const auto &sample) {
  const auto palette = aggregateRedactionPalette(region, sample);
  quint32 randomState = annotation.redactionSeed;
  if (randomState == 0) {
    randomState = static_cast<quint32>(region.x()) * 73856093U ^
                  static_cast<quint32>(region.y()) * 19349663U ^
                  static_cast<quint32>(region.width()) * 83492791U ^
                  static_cast<quint32>(region.height()) * 2654435761U;
  }
  RedactionMosaic mosaic;
  mosaic.columnEnds = mosaicEdges(region.width(), scaleX);
  mosaic.rowEnds = mosaicEdges(region.height(), scaleY);
  mosaic.colors.resize(mosaic.columnEnds.size() * mosaic.rowEnds.size());
  for (QRgb &color : mosaic.colors) {
    const auto index = nextRedactionRandom(randomState) %
                       static_cast<quint32>(palette.size());
    color = palette.at(index).rgb();
  }
  return mosaic;
}

constexpr QRgb kSolidRedaction = qRgb(18, 18, 22);

// Scale shared edges, never individual tile sizes. Even at fractional
// display scales this covers every pixel of the mask exactly once.
void fitMosaic(RedactionMosaic &mosaic, QSize size) {
  const auto fit = [](QVector<int> &ends, int extent) {
    if (ends.isEmpty() || ends.constLast() == extent)
      return;
    const qreal scale = static_cast<qreal>(extent) / ends.constLast();
    for (int &edge : ends)
      edge = qRound(edge * scale);
  };
  fit(mosaic.columnEnds, size.width());
  fit(mosaic.rowEnds, size.height());
}

void applyRedactions(QImage &image, const QVector<Annotation> &annotations,
                     qreal scaleX, qreal scaleY,
                     const QPointF &originOffset = {}) {
  for (const Annotation &annotation : annotations) {
    if (annotation.kind != Annotation::Kind::Redaction)
      continue;
    const QRect bounds = redactionPixelRect(annotation, scaleX, scaleY,
                                            originOffset);
    const QRect region = bounds.intersected(image.rect());
    if (region.isEmpty())
      continue;
    RedactionMosaic mosaic = annotation.redactionMosaic;
    if (annotation.redactionStyle == RedactionStyle::Pixelate &&
        mosaic.colors.isEmpty()) {
      mosaic = makeMosaic(annotation, region, scaleX, scaleY,
                          [&image](QPoint p) { return image.pixelColor(p); });
    }

    // Finish all source reads before activating a painter on the same image.
    QPainter painter(&image);
    painter.setCompositionMode(QPainter::CompositionMode_Source);
    painter.setRenderHint(QPainter::Antialiasing, false);
    if (annotation.redactionStyle == RedactionStyle::Solid) {
      painter.fillRect(region, QColor::fromRgb(kSolidRedaction));
      continue;
    }

    // A crop clips the full layer at the image boundary. Fitting its grid to
    // the visible portion would squeeze hidden tiles back into the picture.
    const QRect frame = annotation.redactionMosaic.colors.isEmpty()
                            ? region : bounds;
    fitMosaic(mosaic, frame.size());
    qsizetype cell = 0;
    int top = frame.top();
    for (const int row : std::as_const(mosaic.rowEnds)) {
      const int bottom = frame.top() + row;
      int left = frame.left();
      for (const int column : std::as_const(mosaic.columnEnds)) {
        const int right = frame.left() + column;
        if (right > left && bottom > top)
          painter.fillRect(QRect(left, top, right - left, bottom - top),
                           QColor::fromRgb(mosaic.colors.at(cell)));
        ++cell;
        left = right;
      }
      top = bottom;
    }
  }
}

QSizeF captureOutputScale(const CaptureData &capture) {
  if (capture.monitor.scale > 1.0 && !capture.preserveSourceResolution)
    return {capture.monitor.scale, capture.monitor.scale};
  return {capture.source.width() / static_cast<qreal>(capture.previewSize.width()),
          capture.source.height() / static_cast<qreal>(capture.previewSize.height())};
}

QRect pixelSelection(QSize source, QSize preview, const QRectF &selection) {
  const QRectF bounded = selection.normalized().intersected(
      QRectF(QPointF(), preview));
  const qreal scaleX = source.width() / static_cast<qreal>(preview.width());
  const qreal scaleY = source.height() / static_cast<qreal>(preview.height());
  const int left =
      std::clamp(static_cast<int>(std::floor(bounded.left() * scaleX)), 0,
                 source.width());
  const int top =
      std::clamp(static_cast<int>(std::floor(bounded.top() * scaleY)), 0,
                 source.height());
  const int right =
      std::clamp(static_cast<int>(std::ceil(bounded.right() * scaleX)), left,
                 source.width());
  const int bottom =
      std::clamp(static_cast<int>(std::ceil(bounded.bottom() * scaleY)), top,
                 source.height());
  return QRect(QPoint(left, top), QPoint(right - 1, bottom - 1));
}

QRect pixelSelection(const CaptureData &capture, const QRectF &selection) {
  return pixelSelection(capture.source.size(), capture.previewSize, selection);
}

// Replay only needs the bounded palette samples, not another full-size
// composition of the screenshot at every intermediate cut.
QColor sampleBeforeCut(const QImage &pristine, QPoint point,
                       const QVector<CutOp> &previous,
                       const QVector<SubjectOp> &subjects) {
  // Back through the steps composeSource() replays, last one first.
  QVarLengthArray<int, 4> kept;
  auto subject = subjects.crbegin();
  for (qsizetype applied = previous.size();; --applied) {
    for (; subject != subjects.crend() && subject->afterCuts >= applied; ++subject) {
      const QPoint inMask = point - subject->at;
      // What a kept subject took away must not come back as a tile's color.
      if (!subject->mask.rect().contains(inMask))
        return Qt::transparent;
      kept.push_back(qGray(subject->mask.pixel(inMask)));
    }
    if (applied == 0)
      break;
    const CutOp &cut = previous.at(applied - 1);
    int &coordinate = cut.orientation == Qt::Horizontal ? point.ry() : point.rx();
    if (coordinate < cut.sourceStart)
      continue;
    if (cut.insert && coordinate < cut.sourceEnd)
      return Qt::transparent;
    const int band = cut.sourceEnd - cut.sourceStart;
    coordinate += cut.insert ? -band : band;
  }
  // Match the premultiplied crop used for export. Straight-alpha PNGs can
  // store arbitrary RGB at alpha zero. Never turn it into an opaque tile.
  QRgb pixel = qUnpremultiply(qPremultiply(pristine.pixelColor(point).rgba()));
  for (auto alpha = kept.crbegin(); alpha != kept.crend(); ++alpha) {
    const int a = (qAlpha(pixel) * *alpha + 127) / 255;
    pixel = qUnpremultiply(
        qPremultiply(qRgba(qRed(pixel), qGreen(pixel), qBlue(pixel), a)));
  }
  return QColor::fromRgba(pixel);
}

int mosaicCell(const QVector<int> &ends, int position) {
  return static_cast<int>(std::upper_bound(ends.begin(), ends.end(), position) -
                          ends.begin());
}

} // namespace

void prepareRedactionMosaics(QVector<Annotation> &annotations,
                             const QImage &pristine, QSize sourceSize,
                             QSize logicalSize, const QRectF &selection,
                             const QVector<CutOp> &previous, const CutOp *cut,
                             const QVector<SubjectOp> &subjects) {
  if (annotations.isEmpty() || sourceSize.isEmpty() || logicalSize.isEmpty())
    return;
  const QRect crop = pixelSelection(sourceSize, logicalSize, selection);
  const qreal sx = static_cast<qreal>(sourceSize.width()) / logicalSize.width();
  const qreal sy = static_cast<qreal>(sourceSize.height()) / logicalSize.height();
  const QPointF offset(selection.left() * sx - crop.left(),
                       selection.top() * sy - crop.top());
  struct Mask {
    Annotation *layer;
    QRect bounds;
  };
  QVector<Mask> masks;
  // Sample the native pixels in layer order, even for a smaller preview.
  // Earlier masks must still have their pre-cut edges while we sample them.
  const auto sample = [&](QPoint p) {
    for (auto it = masks.crbegin(); it != masks.crend(); ++it) {
      if (!it->bounds.contains(p))
        continue;
      if (it->layer->redactionStyle == RedactionStyle::Solid)
        return QColor::fromRgb(kSolidRedaction);
      const auto &grid = it->layer->redactionMosaic;
      const int x = mosaicCell(grid.columnEnds, p.x() - it->bounds.left());
      const int y = mosaicCell(grid.rowEnds, p.y() - it->bounds.top());
      return QColor::fromRgb(grid.colors.at(y * grid.columnEnds.size() + x));
    }
    return sampleBeforeCut(pristine, p + crop.topLeft(), previous, subjects);
  };
  for (Annotation &layer : annotations) {
    if (layer.kind != Annotation::Kind::Redaction)
      continue;
    const QRect bounds = redactionPixelRect(layer, sx, sy, offset);
    const QRect visible = bounds.intersected(QRect(QPoint(), crop.size()));
    if (visible.isEmpty())
      continue;
    auto &grid = layer.redactionMosaic;
    if (layer.redactionStyle == RedactionStyle::Pixelate &&
        grid.colors.isEmpty()) {
      grid = makeMosaic(layer, visible, sx, sy, sample);
      // A mask first rendered in a cropped selection can extend beyond
      // it. Keep the grid relative to the layer without sampling off-crop.
      if (visible != bounds) {
        for (int &x : grid.columnEnds)
          x += visible.left() - bounds.left();
        for (int &y : grid.rowEnds)
          y += visible.top() - bounds.top();
        grid.columnEnds.last() = bounds.width();
        grid.rowEnds.last() = bounds.height();
      }
    } else {
      fitMosaic(grid, bounds.size());
    }
    masks.push_back({&layer, bounds});
  }
  if (!cut)
    return;
  const bool rows = cut->orientation == Qt::Horizontal;
  for (const Mask &mask : std::as_const(masks)) {
    auto &grid = mask.layer->redactionMosaic;
    if (grid.colors.isEmpty())
      continue;
    const int origin = rows ? crop.top() + mask.bounds.top()
                            : crop.left() + mask.bounds.left();
    const int extent = rows ? mask.bounds.height() : mask.bounds.width();
    const int lo = std::clamp(cut->sourceStart - origin, 0, extent);
    const int hi = std::clamp(cut->sourceEnd - origin, 0, extent);
    if (cut->insert) {
      if (lo > 0 && lo < extent)
        grid = {};
      continue;
    }
    if (hi <= lo || hi - lo == extent)
      continue;
    auto &ends = rows ? grid.rowEnds : grid.columnEnds;
    for (int &edge : ends)
      edge -= std::clamp(edge - lo, 0, hi - lo);
  }
}

QRectF arrowVisualBounds(const Annotation &annotation, qreal displayScale) {
  return arrowVisualBoundsInternal(annotation, displayScale);
}

QPointF arrowCurveHandlePoint(const Annotation &annotation) {
  return quadraticPoint(annotation.start, curveControl(annotation),
                        annotation.end, 0.5);
}

bool arrowContainsPoint(const Annotation &annotation, const QPointF &point,
                        qreal tolerance) {
  return arrowContainsPointInternal(annotation, point, tolerance);
}

void paintAnnotation(QPainter &painter, const Annotation &annotation,
                     qreal arrowDisplayScale) {
  drawAnnotation(painter, annotation, arrowDisplayScale);
}

QPainterPath spotlightPath(const Annotation &annotation) {
  const QRectF bounds = QRectF(annotation.start, annotation.end).normalized();
  QPainterPath path;
  if (annotation.spotlightShape == SpotlightShape::Ellipse) {
    path.addEllipse(bounds);
  } else if (annotation.spotlightShape == SpotlightShape::RoundedRectangle) {
    const qreal shorterEdge = std::min(bounds.width(), bounds.height());
    const qreal radius =
        std::min(shorterEdge / 2.0, std::clamp(shorterEdge * 0.12, 3.0, 28.0));
    path.addRoundedRect(bounds, radius, radius);
  } else {
    path.addRect(bounds);
  }
  return path;
}

bool spotlightOpens(const Annotation &annotation, const QRectF &bounds) {
  if (annotation.kind != Annotation::Kind::Spotlight)
    return false;
  const QRectF lens =
      QRectF(annotation.start, annotation.end).normalized().intersected(bounds);
  return lens.width() >= 1 && lens.height() >= 1;
}

namespace {
/** Source pixels a spotlight's lens magnifies, when `sourceRect` is the
 *  composed canvas that maps onto `targetBounds`. */
QRectF spotlightSample(const Annotation &annotation,
                       const QRectF &targetBounds, const QRectF &sourceRect) {
  const QRectF lens = QRectF(annotation.start, annotation.end).normalized();
  const qreal magnification = std::clamp(annotation.magnification, 1.0, 4.0);
  QSizeF sampleSize(sourceRect.width() * lens.width() / targetBounds.width() /
                        magnification,
                    sourceRect.height() * lens.height() /
                        targetBounds.height() / magnification);
  sampleSize.setWidth(std::min(sampleSize.width(), sourceRect.width()));
  sampleSize.setHeight(std::min(sampleSize.height(), sourceRect.height()));
  const QPointF normalizedCenter(
      (lens.center().x() - targetBounds.left()) / targetBounds.width(),
      (lens.center().y() - targetBounds.top()) / targetBounds.height());
  const QPointF sampleCenter(
      sourceRect.left() + normalizedCenter.x() * sourceRect.width(),
      sourceRect.top() + normalizedCenter.y() * sourceRect.height());
  QRectF sample(sampleCenter.x() - sampleSize.width() / 2.0,
                sampleCenter.y() - sampleSize.height() / 2.0,
                sampleSize.width(), sampleSize.height());
  sample.moveLeft(std::clamp(sample.left(), sourceRect.left(),
                             sourceRect.right() - sample.width()));
  sample.moveTop(std::clamp(sample.top(), sourceRect.top(),
                            sourceRect.bottom() - sample.height()));
  return sample;
}
} // namespace

QRectF spotlightSampleBounds(const QVector<Annotation> &annotations,
                             const QRectF &targetBounds,
                             const QRectF &sourceRect) {
  QRectF bounds;
  if (targetBounds.isEmpty() || sourceRect.isEmpty())
    return bounds;
  for (const Annotation &annotation : annotations) {
    if (spotlightOpens(annotation, targetBounds))
      bounds = bounds.united(
          spotlightSample(annotation, targetBounds, sourceRect));
  }
  return bounds;
}

void paintSpotlights(QPainter &painter, const QImage &source,
                     const QRectF &targetBounds, const QRectF &sourceRect,
                     const QVector<Annotation> &annotations,
                     const QPoint &sourceOrigin) {
  if (source.isNull() || targetBounds.isEmpty() || sourceRect.isEmpty())
    return;

  QVector<const Annotation *> spotlights;
  QPainterPath dimmed;
  dimmed.addRect(targetBounds);
  for (const Annotation &annotation : annotations) {
    if (!spotlightOpens(annotation, targetBounds))
      continue;
    QPainterPath opening = spotlightPath(annotation);
    QPainterPath targetClip;
    targetClip.addRect(targetBounds);
    opening = opening.intersected(targetClip);
    dimmed = dimmed.subtracted(opening);
    spotlights.push_back(&annotation);
  }
  if (spotlights.isEmpty())
    return;

  painter.save();
  painter.setClipRect(targetBounds, Qt::IntersectClip);
  painter.fillPath(dimmed, QColor(0, 0, 0, 154));
  for (const Annotation *annotation : spotlights) {
    const QRectF lens = QRectF(annotation->start, annotation->end).normalized();
    // `source` may hold only the part of the canvas the lenses read; a whole
    // pixel offset moves the sample into it without disturbing its phase.
    const QRectF sample = spotlightSample(*annotation, targetBounds, sourceRect)
                              .translated(-QPointF(sourceOrigin));

    const QPainterPath lensClip = spotlightPath(*annotation);
    painter.save();
    painter.setClipPath(lensClip, Qt::IntersectClip);
    painter.drawImage(lens, source, sample);
    painter.restore();

    // A zero border is a clean spotlight: the dimming alone isolates the
    // region, with no ring drawn over the content at its edge.
    if (annotation->size <= 0.0)
      continue;
    const QColor outline =
        annotation->color.isValid() ? annotation->color : QColor(Qt::white);
    painter.setPen(QPen(outline, std::max<qreal>(1.0, annotation->size / 2.0),
                        Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    painter.setBrush(Qt::NoBrush);
    painter.drawPath(lensClip);
  }
  painter.restore();
}

void paintDefaultLayer(QPainter &painter, const QImage &redacted,
                       const QRectF &logicalBounds,
                       const QVector<Annotation> &annotations,
                       qreal arrowDisplayScale, const QRectF &sourceRect,
                       const QPoint &sourceOrigin) {
  paintSpotlights(painter, redacted, logicalBounds,
                  sourceRect.isNull() ? QRectF(redacted.rect()) : sourceRect,
                  annotations, sourceOrigin);
  // What a capture is annotated *with* goes over what it is annotated *on*:
  // text, then counters, after everything else. A label buried under a
  // rectangle is a label nobody can read, and the number that points at it
  // belongs above even that. Within each pass the stored order holds, which is
  // the order things were drawn or last picked up in.
  const auto passOver = [&](bool (*belongs)(Annotation::Kind)) {
    for (const Annotation &annotation : annotations) {
      if (belongs(annotation.kind))
        paintAnnotation(painter, annotation, arrowDisplayScale);
    }
  };
  passOver([](Annotation::Kind kind) {
    return kind != Annotation::Kind::Text && kind != Annotation::Kind::Marker;
  });
  passOver([](Annotation::Kind kind) { return kind == Annotation::Kind::Text; });
  passOver(
      [](Annotation::Kind kind) { return kind == Annotation::Kind::Marker; });
}

void paintCaptureBackground(QPainter &painter, const QRectF &bounds,
                            BackgroundStyle backgroundStyle,
                            const QImage &customBackdrop) {
  if (backgroundStyle == BackgroundStyle::None ||
      backgroundStyle == BackgroundStyle::Off)
    return;
  if (backgroundStyle == BackgroundStyle::Custom) {
    if (customBackdrop.isNull())
      return; // configured image never loaded; behave like None
    // Cover-fit: scale to fill `bounds` and center-crop the overhang, the
    // same way a desktop wallpaper covers a screen of a different aspect.
    const QSizeF imageSize(customBackdrop.size());
    const qreal scale = std::max(bounds.width() / imageSize.width(),
                                 bounds.height() / imageSize.height());
    const QSizeF scaledSize = imageSize * scale;
    const QRectF target(
        bounds.center() -
            QPointF(scaledSize.width(), scaledSize.height()) / 2.0,
        scaledSize);
    painter.drawImage(target, customBackdrop);
    return;
  }
  if (backgroundStyle == BackgroundStyle::Slate) {
    // Slate is the opaque mat; the image shadow is painted separately.
    painter.fillRect(bounds, QColor(QStringLiteral("#242424")));
    return;
  }

  struct Blob {
    QPointF center;
    qreal radius;
    QColor color;
  };
  QColor base;
  std::array<Blob, 4> blobs;
  if (backgroundStyle == BackgroundStyle::Aurora) {
    base = QColor(QStringLiteral("#101827"));
    blobs = {Blob{QPointF(bounds.left() + bounds.width() * 0.15,
                          bounds.top() + bounds.height() * 0.18),
                  bounds.width() * 0.75, QColor(QStringLiteral("#2dd4bf"))},
             Blob{bounds.topRight(), bounds.width() * 0.78,
                  QColor(QStringLiteral("#7c3aed"))},
             Blob{QPointF(bounds.center().x(), bounds.bottom()),
                  bounds.width() * 0.72, QColor(QStringLiteral("#2563eb"))},
             Blob{bounds.bottomLeft(), bounds.width() * 0.55,
                  QColor(QStringLiteral("#0f766e"))}};
  } else if (backgroundStyle == BackgroundStyle::Sunset) {
    base = QColor(QStringLiteral("#251328"));
    blobs = {Blob{bounds.topLeft(), bounds.width() * 0.82,
                  QColor(QStringLiteral("#f97316"))},
             Blob{QPointF(bounds.right(), bounds.top() + bounds.height() * 0.2),
                  bounds.width() * 0.7, QColor(QStringLiteral("#ec4899"))},
             Blob{QPointF(bounds.center().x(), bounds.bottom()),
                  bounds.width() * 0.75, QColor(QStringLiteral("#7c3aed"))},
             Blob{bounds.bottomLeft(), bounds.width() * 0.5,
                  QColor(QStringLiteral("#ef4444"))}};
  } else if (backgroundStyle == BackgroundStyle::Lagoon) {
    base = QColor(QStringLiteral("#071c2a"));
    blobs = {
        Blob{QPointF(bounds.left() + bounds.width() * 0.12, bounds.top()),
             bounds.width() * 0.68, QColor(QStringLiteral("#06b6d4"))},
        Blob{QPointF(bounds.right(), bounds.top() + bounds.height() * 0.25),
             bounds.width() * 0.75, QColor(QStringLiteral("#1d4ed8"))},
        Blob{QPointF(bounds.center().x(), bounds.bottom()),
             bounds.width() * 0.75, QColor(QStringLiteral("#0f766e"))},
        Blob{bounds.bottomLeft(), bounds.width() * 0.5,
             QColor(QStringLiteral("#22d3ee"))}};
  } else {
    base = QColor(QStringLiteral("#171225"));
    blobs = {
        Blob{QPointF(bounds.left(), bounds.top() + bounds.height() * 0.15),
             bounds.width() * 0.7, QColor(QStringLiteral("#a855f7"))},
        Blob{bounds.topRight(), bounds.width() * 0.72,
             QColor(QStringLiteral("#4f46e5"))},
        Blob{bounds.bottomRight(), bounds.width() * 0.65,
             QColor(QStringLiteral("#db2777"))},
        Blob{QPointF(bounds.left() + bounds.width() * 0.25, bounds.bottom()),
             bounds.width() * 0.62, QColor(QStringLiteral("#4338ca"))}};
  }

  painter.fillRect(bounds, base);
  for (const Blob &blob : blobs) {
    QRadialGradient gradient(blob.center, blob.radius);
    QColor center = blob.color;
    center.setAlpha(220);
    QColor edge = blob.color;
    edge.setAlpha(0);
    gradient.setColorAt(0, center);
    gradient.setColorAt(1, edge);
    painter.fillRect(bounds, gradient);
  }
}

void paintCaptureImageShadow(QPainter &painter, const QRectF &imageRect,
                             qreal scaleX, qreal scaleY) {
  const qreal scale = std::max(scaleX, scaleY);
  painter.save();
  painter.setPen(Qt::NoPen);

  // Approximate a 40 px key shadow with a 14 px offset and a 12 px ambient
  // halo. Keep the solid contour rings faint so stacking does not darken the
  // image edge.
  for (int layer = 14; layer > 0; --layer) {
    const qreal spread = layer * scale * (40.0 / 14.0);
    painter.setBrush(QColor(0, 0, 0, 6));
    painter.drawRoundedRect(
        imageRect.adjusted(-spread, -spread + 14 * scaleY, spread,
                           spread + 14 * scaleY),
        spread, spread);
  }
  for (int layer = 8; layer > 0; --layer) {
    const qreal spread = layer * scale * (12.0 / 8.0);
    painter.setBrush(QColor(0, 0, 0, 6));
    painter.drawRoundedRect(imageRect.adjusted(-spread, -spread, spread,
                                               spread),
                            spread, spread);
  }
  painter.restore();
}

bool parseNiriMonitor(const QByteArray &outputJson,
                      const QByteArray &workspacesJson, MonitorInfo &monitor,
                      QString &error) {
  QJsonParseError parseError;
  const QJsonDocument document =
      QJsonDocument::fromJson(outputJson, &parseError);
  if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
    error = QStringLiteral("Could not parse niri focused output: %1")
                .arg(parseError.errorString());
    return false;
  }

  const QJsonObject object = document.object();
  const QString name = object.value(QStringLiteral("name")).toString();
  const QJsonObject logical = object.value(QStringLiteral("logical")).toObject();
  const int logicalWidth = logical.value(QStringLiteral("width")).toInt();
  const int logicalHeight = logical.value(QStringLiteral("height")).toInt();
  if (name.isEmpty() || logicalWidth <= 0 || logicalHeight <= 0) {
    error = QStringLiteral("niri did not report a focused monitor");
    return false;
  }

  const qreal scale = logical.value(QStringLiteral("scale")).toDouble(1.0);
  int rawWidth = qRound(logicalWidth * std::max<qreal>(scale, 0.01));
  int rawHeight = qRound(logicalHeight * std::max<qreal>(scale, 0.01));
  const QJsonArray modes = object.value(QStringLiteral("modes")).toArray();
  const int currentMode = object.value(QStringLiteral("current_mode")).toInt(-1);
  if (currentMode >= 0 && currentMode < modes.size()) {
    const QJsonObject mode = modes.at(currentMode).toObject();
    const int modeW = mode.value(QStringLiteral("width")).toInt();
    const int modeH = mode.value(QStringLiteral("height")).toInt();
    if (modeW > 0 && modeH > 0) {
      rawWidth = modeW;
      rawHeight = modeH;
    }
  }

  int workspaceId = 0;
  const QJsonDocument wsDoc = QJsonDocument::fromJson(workspacesJson);
  if (wsDoc.isArray()) {
    for (const QJsonValue value : wsDoc.array()) {
      const QJsonObject ws = value.toObject();
      if (ws.value(QStringLiteral("output")).toString() == name &&
          ws.value(QStringLiteral("is_active")).toBool()) {
        workspaceId = ws.value(QStringLiteral("id")).toInt();
        break;
      }
      if (workspaceId == 0 && ws.value(QStringLiteral("is_focused")).toBool())
        workspaceId = ws.value(QStringLiteral("id")).toInt();
    }
  }

  monitor.name = name;
  monitor.geometry = {logical.value(QStringLiteral("x")).toInt(),
                      logical.value(QStringLiteral("y")).toInt(), logicalWidth,
                      logicalHeight};
  monitor.pixelSize = {rawWidth, rawHeight};
  monitor.scale = scale;
  monitor.workspaceId = workspaceId;
  return true;
}

QVector<WindowTarget> parseNiriWindows(const QByteArray &json,
                                       const MonitorInfo &monitor) {
  QVector<WindowTarget> result;
  const QJsonDocument document = QJsonDocument::fromJson(json);
  if (!document.isArray())
    return result;

  for (const QJsonValue value : document.array()) {
    const QJsonObject object = value.toObject();
    if (monitor.workspaceId > 0 &&
        object.value(QStringLiteral("workspace_id")).toInt() !=
            monitor.workspaceId)
      continue;

    const QJsonObject layout = object.value(QStringLiteral("layout")).toObject();
    const QJsonArray tilePos =
        layout.value(QStringLiteral("tile_pos_in_workspace_view")).toArray();
    const QJsonArray windowSize =
        layout.value(QStringLiteral("window_size")).toArray();
    if (tilePos.size() < 2 || windowSize.size() < 2)
      continue;
    const QJsonArray offset =
        layout.value(QStringLiteral("window_offset_in_tile")).toArray();
    const double offX = offset.size() >= 2 ? offset.at(0).toDouble() : 0.0;
    const double offY = offset.size() >= 2 ? offset.at(1).toDouble() : 0.0;

    QRect rect(qRound(tilePos.at(0).toDouble() + offX),
               qRound(tilePos.at(1).toDouble() + offY),
               windowSize.at(0).toInt(), windowSize.at(1).toInt());
    rect = rect.intersected(QRect(QPoint(), monitor.geometry.size()));
    if (rect.isEmpty())
      continue;

    QString appClass = object.value(QStringLiteral("app_id")).toString();
    QString title = object.value(QStringLiteral("title")).toString();
    if (title.isEmpty())
      title = appClass.isEmpty() ? QStringLiteral("window") : appClass;
    result.push_back(
        {rect, QString::number(object.value(QStringLiteral("id")).toInteger()),
         std::move(title), std::move(appClass)});
  }
  return result;
}

bool probeFocusedMonitor(MonitorInfo &monitor, QString &error, int timeoutMs) {
  if (isNiriSession()) {
    StartupTimingScope timing("niri focused-output + parse");
    QProcess workspaces;
    const auto reapWorkspaces = qScopeGuard([&workspaces] {
      if (workspaces.state() != QProcess::NotRunning) {
        workspaces.kill();
        workspaces.waitForFinished(500);
      }
    });
    workspaces.setProcessChannelMode(QProcess::SeparateChannels);
    workspaces.start(QStringLiteral("niri"),
                     {QStringLiteral("msg"), QStringLiteral("-j"),
                      QStringLiteral("workspaces")});
    workspaces.closeWriteChannel();

    const ProcessResult output =
        runProcess(QStringLiteral("niri"),
                   {QStringLiteral("msg"), QStringLiteral("-j"),
                    QStringLiteral("focused-output")},
                   {}, timeoutMs);
    QByteArray workspacesOutput;
    if (workspaces.waitForFinished(timeoutMs) &&
        workspaces.exitStatus() == QProcess::NormalExit &&
        workspaces.exitCode() == 0) {
      workspacesOutput = workspaces.readAllStandardOutput();
    }
    if (!output.finished || output.exitCode != 0 ||
        !parseNiriMonitor(output.output, workspacesOutput, monitor, error)) {
      if (error.isEmpty())
        error = QString::fromUtf8(output.error).trimmed();
      return false;
    }
    return true;
  }

  StartupTimingScope timing("hyprctl monitors + parse");
  const ProcessResult monitors =
      runProcess(QStringLiteral("hyprctl"),
                 {QStringLiteral("monitors"), QStringLiteral("-j")}, {},
                 timeoutMs);
  if (!monitors.finished || monitors.exitCode != 0 ||
      !parseMonitor(monitors.output, monitor, error)) {
    if (error.isEmpty())
      error = QString::fromUtf8(monitors.error).trimmed();
    return false;
  }
  return true;
}

bool captureMonitorPixels(const MonitorInfo &monitor, CaptureData &capture,
                          bool includeWindows, QString &error) {
  StartupTimingScope timing("monitor pixels + window discovery");
  capture.monitor = monitor;
  capture.preserveSourceResolution = false;
  const QRect geometry = capture.monitor.geometry;
  if (geometry.size().isEmpty()) {
    error = QStringLiteral("Focused monitor reported an empty geometry");
    return false;
  }

  // Window discovery is independent of the screen grab, so let the compositor
  // round trip overlap the in-process output capture.
  const bool niri = isNiriSession();
  QProcess clients;
  const auto reapClients = qScopeGuard([&clients] {
    if (clients.state() != QProcess::NotRunning) {
      clients.kill();
      clients.waitForFinished(1000);
    }
  });
  if (includeWindows) {
    clients.setProcessChannelMode(QProcess::SeparateChannels);
    if (niri) {
      clients.start(QStringLiteral("niri"),
                    {QStringLiteral("msg"), QStringLiteral("-j"),
                     QStringLiteral("windows")});
    } else {
      clients.start(QStringLiteral("hyprctl"),
                    {QStringLiteral("clients"), QStringLiteral("-j")});
    }
    clients.closeWriteChannel();
    startupTimingMark("compositor clients launched");
  }

  const QString testCapture = qEnvironmentVariable("OMASNAP_TEST_CAPTURE");
  if (!testCapture.isEmpty()) {
    if (!capture.source.load(testCapture)) {
      error = QStringLiteral("Screen capture failed: could not load test "
                             "capture %1")
                  .arg(testCapture);
      return false;
    }
  } else if (!captureOutputSurface(monitor, capture.source, error)) {
    if (!error.startsWith(QStringLiteral("Screen capture failed:")))
      error = QStringLiteral("Screen capture failed: %1").arg(error);
    return false;
  }
  startupTimingMark("output pixels available");

  capture.previewSize = geometry.size();

  if (includeWindows) {
    if (!clients.waitForFinished(10000)) {
      clients.kill();
      clients.waitForFinished(1000);
    } else if (clients.exitStatus() == QProcess::NormalExit &&
               clients.exitCode() == 0) {
      const QByteArray payload = clients.readAllStandardOutput();
      capture.windows = niri ? parseNiriWindows(payload, capture.monitor)
                             : parseWindows(payload, capture.monitor);
    }
    startupTimingMark("compositor clients collected");
  }
  return true;
}

bool captureFocusedMonitor(CaptureData &capture, bool includeWindows,
                           QString &error) {
  if (!probeFocusedMonitor(capture.monitor, error))
    return false;
  return captureMonitorPixels(capture.monitor, capture, includeWindows, error);
}

QRect capturePixels(const CaptureData &capture, const QRectF &selection) {
  return pixelSelection(capture, selection);
}

QImage redactedCrop(const CaptureData &capture, const QRectF &selection,
                    const QVector<Annotation> &annotations) {
  const QRect pixels = pixelSelection(capture, selection);
  if (pixels.isEmpty())
    return {};
  QImage cropped = capture.source.copy(pixels).convertToFormat(
      QImage::Format_ARGB32_Premultiplied);
  const qreal scaleX =
      capture.source.width() / static_cast<qreal>(capture.previewSize.width());
  const qreal scaleY =
      capture.source.height() / static_cast<qreal>(capture.previewSize.height());
  applyRedactions(cropped, annotations, scaleX, scaleY,
                  QPointF(selection.left() * scaleX - pixels.left(),
                          selection.top() * scaleY - pixels.top()));
  return cropped;
}

QImage renderCapture(const CaptureData &capture, const QRectF &selection,
                     const QVector<Annotation> &annotations,
                     BackgroundStyle backgroundStyle, bool imageShadow,
                     CanvasBoundaryMode boundaryMode,
                     const QImage &customBackdrop) {
  const QRect pixels = pixelSelection(capture, selection);
  if (pixels.isEmpty())
    return {};

  QImage cropped = capture.source.copy(pixels).convertToFormat(
      QImage::Format_ARGB32_Premultiplied);
  const qreal sourceScaleX =
      capture.source.width() / static_cast<qreal>(capture.previewSize.width());
  const qreal sourceScaleY =
      capture.source.height() / static_cast<qreal>(capture.previewSize.height());
  // Loaded documents keep their own density; fresh buffers may differ by
  // one pixel because the monitor's logical dimensions are rounded.
  const bool highDpi =
      capture.monitor.scale > 1.0 && !capture.preserveSourceResolution;
  const QSize nativeSize(
      qRound(capture.previewSize.width() * capture.monitor.scale),
      qRound(capture.previewSize.height() * capture.monitor.scale));
  const bool nativeDensity =
      !highDpi ||
      (std::abs(capture.source.width() - nativeSize.width()) <= 1 &&
       std::abs(capture.source.height() - nativeSize.height()) <= 1);
  // Keep an unedited native crop intact instead of resampling its rounded
  // edges. Other source densities retain the existing normalization path.
  if (nativeDensity && annotations.isEmpty() &&
      (backgroundStyle == BackgroundStyle::None ||
       backgroundStyle == BackgroundStyle::Off)) {
    setPngLogicalSize(cropped,
                      renderedCaptureLogicalSize(capture, cropped.size()));
    return cropped;
  }
  const QSizeF outputScale = captureOutputScale(capture);
  const qreal scaleX = outputScale.width();
  const qreal scaleY = outputScale.height();
  const QPointF sourceOriginOffset(
      selection.left() * sourceScaleX - pixels.left(),
      selection.top() * sourceScaleY - pixels.top());
  bool resized = false;
  if (highDpi) {
    const QSize impliedSize(std::max(1, qRound(selection.width() * scaleX)),
                            std::max(1, qRound(selection.height() * scaleY)));
    if (cropped.size() != impliedSize) {
      // Remove sensitive source pixels before SmoothTransformation can blend
      // them outside the final redaction boundary. The crop may begin between
      // native pixels, so preserve that fractional origin in local coordinates.
      applyRedactions(cropped, annotations, sourceScaleX, sourceScaleY,
                      sourceOriginOffset);
      cropped = cropped.scaled(impliedSize, Qt::IgnoreAspectRatio,
                               Qt::SmoothTransformation);
      resized = true;
    }
  }
  applyRedactions(cropped, annotations, resized ? scaleX : sourceScaleX,
                  resized ? scaleY : sourceScaleY,
                  resized ? QPointF{} : sourceOriginOffset);
  const QRectF sourceFrame(QPointF(), selection.size());
  const QRectF canvas =
      captureCanvasRect(selection.size(), annotations, boundaryMode);
  const bool canvasGrown = canvas.left() < sourceFrame.left() - 0.001 ||
                           canvas.top() < sourceFrame.top() - 0.001 ||
                           canvas.right() > sourceFrame.right() + 0.001 ||
                           canvas.bottom() > sourceFrame.bottom() + 0.001;
  const bool automaticFramedBackground =
      boundaryMode == CanvasBoundaryMode::Framed && canvasGrown &&
      backgroundStyle == BackgroundStyle::None;
  const BackgroundStyle effectiveBackground =
      automaticFramedBackground ? BackgroundStyle::Slate : backgroundStyle;
  const bool hasBackground =
      effectiveBackground != BackgroundStyle::None &&
      effectiveBackground != BackgroundStyle::Off &&
      (effectiveBackground != BackgroundStyle::Custom ||
       !customBackdrop.isNull());

  if (canvasGrown) {
    // The source frame and annotation canvas are intentionally separate.
    // New strips are rendered from the stable source on every frame instead
    // of copying an already-expanded raster, so repeated growth cannot leave
    // seams or drift existing pixels. Integer logical canvas edges make the
    // settle after a drag deterministic at every display scale.
    const int growLeft = std::max(
        0, static_cast<int>(std::ceil(-canvas.left() * scaleX)));
    const int growTop =
        std::max(0, static_cast<int>(std::ceil(-canvas.top() * scaleY)));
    const int growRight = std::max(
        0, static_cast<int>(std::ceil(
               (canvas.right() - sourceFrame.right()) * scaleX)));
    const int growBottom = std::max(
        0, static_cast<int>(std::ceil(
               (canvas.bottom() - sourceFrame.bottom()) * scaleY)));
    QImage output(cropped.width() + growLeft + growRight,
                  cropped.height() + growTop + growBottom,
                  QImage::Format_ARGB32_Premultiplied);
    output.fill(Qt::transparent);

    QPainter painter(&output);
    painter.setRenderHints(QPainter::Antialiasing |
                           QPainter::SmoothPixmapTransform |
                           QPainter::TextAntialiasing);
    paintCaptureBackground(painter, output.rect(), effectiveBackground,
                           customBackdrop);
    // The extension is one continuous mat. Its shadow belongs only to the
    // original source card; annotations paint over both in the next pass.
    const QRectF imageRect(growLeft, growTop, cropped.width(), cropped.height());
    if (imageShadow && hasBackground)
      paintCaptureImageShadow(painter, imageRect, scaleX, scaleY);
    painter.drawImage(imageRect.topLeft(), cropped);
    painter.end();

    const bool hasSpotlight = std::any_of(
        annotations.cbegin(), annotations.cend(), [](const Annotation &item) {
          return item.kind == Annotation::Kind::Spotlight;
        });
    // A spotlight samples the fully composed mat. Avoid detaching/copying the
    // full grown image for the common case where annotations only paint over
    // it, and never copy an image while a painter is active on that device.
    const QImage layerSource = hasSpotlight ? output.copy() : cropped;
    const QRectF layerBounds = hasSpotlight ? canvas : sourceFrame;
    QPainter layerPainter(&output);
    layerPainter.setRenderHints(QPainter::Antialiasing |
                                QPainter::SmoothPixmapTransform |
                                QPainter::TextAntialiasing);
    layerPainter.translate(growLeft, growTop);
    layerPainter.scale(scaleX, scaleY);
    layerPainter.setClipRect(canvas);
    paintDefaultLayer(layerPainter, layerSource, layerBounds, annotations);
    layerPainter.end();
    setPngLogicalSize(output, renderedCaptureLogicalSize(capture, output.size()));
    return output;
  }

  const bool framedBackground =
      hasBackground && boundaryMode == CanvasBoundaryMode::Framed;
  const int marginX =
      framedBackground
          ? static_cast<int>(std::round(kBackdropMargin * scaleX))
          : 0;
  const int marginY =
      framedBackground
          ? static_cast<int>(std::round(kBackdropMargin * scaleY))
          : 0;
  QImage output(cropped.width() + marginX * 2, cropped.height() + marginY * 2,
                QImage::Format_ARGB32_Premultiplied);
  output.fill(Qt::transparent);

  QPainter painter(&output);
  painter.setRenderHints(QPainter::Antialiasing |
                         QPainter::SmoothPixmapTransform |
                         QPainter::TextAntialiasing);
  if (framedBackground) {
    paintCaptureBackground(painter, output.rect(), effectiveBackground,
                           customBackdrop);
    const QRectF imageRect(marginX, marginY, cropped.width(), cropped.height());
    if (imageShadow)
      paintCaptureImageShadow(painter, imageRect, scaleX, scaleY);
    QPainterPath clip;
    clip.addRoundedRect(imageRect, kCaptureImageRadius * scaleX,
                        kCaptureImageRadius * scaleY);
    painter.save();
    painter.setClipPath(clip);
    painter.drawImage(imageRect.topLeft(), cropped);
    painter.restore();
  } else {
    painter.drawImage(QPoint(0, 0), cropped);
  }

  painter.save();
  painter.translate(marginX, marginY);
  painter.scale(scaleX, scaleY);
  if (framedBackground) {
    QPainterPath cardClip;
    cardClip.addRoundedRect(QRectF(QPointF(), selection.size()),
                            kCaptureImageRadius, kCaptureImageRadius);
    painter.setClipPath(cardClip);
  } else {
    painter.setClipRect(QRectF(QPointF(), selection.size()));
  }
  paintDefaultLayer(painter, cropped, QRectF(QPointF(), selection.size()),
                    annotations);
  painter.restore();
  painter.end();
  setPngLogicalSize(output, renderedCaptureLogicalSize(capture, output.size()));
  return output;
}

QSize renderedCaptureLogicalSize(const CaptureData &capture,
                                 const QSize &renderedSize) {
  if (renderedSize.isEmpty() || capture.source.isNull() ||
      capture.previewSize.isEmpty())
    return {};
  const QSizeF scale = captureOutputScale(capture);
  return QSizeF(renderedSize.width() / scale.width(),
                renderedSize.height() / scale.height()).toSize();
}

QImage renderSelectionBase(const CaptureData &capture, const QRectF &selection,
                           const QSize &targetSize) {
  const QRect pixels = pixelSelection(capture, selection);
  if (pixels.isEmpty() || targetSize.isEmpty())
    return {};
  QImage cropped = capture.source.copy(pixels).convertToFormat(
      QImage::Format_ARGB32_Premultiplied);
  if (cropped.size() != targetSize)
    cropped = cropped.scaled(targetSize, Qt::IgnoreAspectRatio,
                             Qt::SmoothTransformation);
  return cropped;
}

QImage applyRedactionsScaled(QImage image, const QVector<Annotation> &redactions,
                             const QRectF &selection, const QSizeF &targetSize) {
  if (image.isNull() || redactions.isEmpty() || selection.isEmpty() ||
      targetSize.isEmpty())
    return image;
  const qreal scaleX = targetSize.width() / selection.width();
  const qreal scaleY = targetSize.height() / selection.height();
  // The image already starts at the selection origin and redactions are
  // selection-relative, so scaling alone maps them onto the layer.
  applyRedactions(image, redactions, scaleX, scaleY);
  return image;
}

bool loadClipboardImage(QImage &image, QString &error, qint64 maxImageBytes) {
  image = {};
  error.clear();

  const ProcessResult listed =
      runProcess(QStringLiteral("wl-paste"), {QStringLiteral("--list-types")},
                 {}, 5000);
  if (!listed.finished || listed.exitCode != 0) {
    const QString detail = QString::fromUtf8(listed.error).trimmed();
    error = detail.isEmpty()
                ? QStringLiteral("Could not read the Wayland clipboard")
                : QStringLiteral("Could not read the Wayland clipboard: %1")
                      .arg(detail);
    return false;
  }

  const QStringList offered =
      QString::fromUtf8(listed.output)
          .split('\n', Qt::SkipEmptyParts, Qt::CaseSensitive);
  QStringList imageTypes;
  const QStringList preferred{QStringLiteral("image/png"),
                              QStringLiteral("image/jpeg"),
                              QStringLiteral("image/webp"),
                              QStringLiteral("image/bmp")};
  for (const QString &mimeType : preferred) {
    if (offered.contains(mimeType))
      imageTypes.append(mimeType);
  }
  for (const QString &mimeType : offered) {
    const QString trimmed = mimeType.trimmed();
    if (trimmed.startsWith(QStringLiteral("image/")) &&
        !imageTypes.contains(trimmed))
      imageTypes.append(trimmed);
  }
  if (imageTypes.isEmpty()) {
    error = QStringLiteral("Clipboard does not contain an image");
    return false;
  }

  bool receivedImageData = false;
  bool refusedTooLarge = false;
  QString readError;
  for (const QString &mimeType : imageTypes) {
    // The clipboard owner decides how much wl-paste delivers; stop reading
    // at the limit and try the next, perhaps smaller, offered format.
    const ProcessResult pasted = runProcess(
        QStringLiteral("wl-paste"),
        {QStringLiteral("--no-newline"), QStringLiteral("--type"), mimeType},
        {}, 5000, {}, maxImageBytes);
    if (pasted.outputTooLarge) {
      refusedTooLarge = true;
      continue;
    }
    if (!pasted.finished || pasted.exitCode != 0) {
      const QString detail = QString::fromUtf8(pasted.error).trimmed();
      if (!detail.isEmpty())
        readError = detail;
      continue;
    }
    receivedImageData = true;
    image = QImage::fromData(pasted.output);
    if (!image.isNull())
      return true;
  }

  if (refusedTooLarge) {
    error = QStringLiteral("Clipboard image is too large to open (over %1 MiB)")
                .arg(maxImageBytes >> 20);
    return false;
  }
  if (!receivedImageData) {
    error = readError.isEmpty()
                ? QStringLiteral("Could not read clipboard image")
                : QStringLiteral("Could not read clipboard image: %1")
                      .arg(readError);
    return false;
  }
  error = QStringLiteral("Clipboard image could not be decoded");
  return false;
}

bool copyPngFileToClipboard(const QString &path, QString &error) {
  StartupTimingScope timing("copy PNG to clipboard");
  QFile input(path);
  if (!input.open(QIODevice::ReadOnly)) {
    error = QStringLiteral("Could not read screenshot snapshot: %1").arg(path);
    return false;
  }
  const QByteArray png = input.readAll();
  if (png.isEmpty()) {
    error = QStringLiteral("Screenshot snapshot is empty: %1").arg(path);
    return false;
  }
  return copyToWaylandClipboard(QStringLiteral("image/png"), png, error);
}

bool copyImageToClipboard(const QImage &image, QString &error) {
  QByteArray png;
  QBuffer buffer(&png);
  if (!buffer.open(QIODevice::WriteOnly) || !writePng(image, buffer)) {
    error = QStringLiteral("Could not encode screenshot as PNG");
    return false;
  }
  return copyToWaylandClipboard(QStringLiteral("image/png"), png, error);
}

bool quickOutput(QImage image, QuickOutputMode mode, QString &error,
                 const QSize &logicalSize) {
  if (image.isNull() || mode == QuickOutputMode::None ||
      mode == QuickOutputMode::CopyAndPreview) {
    error = QStringLiteral("Could not prepare screenshot snapshot");
    return false;
  }
  OperationLog log;
  log.previewSize = logicalSize.isEmpty() ? image.size() : logicalSize;
  log.recentId = QUuid::createUuid().toString(QUuid::Id128);
  setPngLogicalSize(image, log.previewSize);
  QString recentError;
  if (!recordRecentSnap(image, log, image, recentError))
    qWarning().noquote() << recentError;
  if (mode == QuickOutputMode::Copy) {
    if (!copyImageToClipboard(image, error))
      return false;
    sendCaptureNotification(QStringLiteral("Screenshot copied to clipboard"));
    return true;
  }
  const QString path = temporarySnapshotPath();
  if (path.isEmpty() || !saveTemporarySnapshot(image, path, error))
    return false;

  if (mode == QuickOutputMode::Both) {
    if (!copyPngFileToClipboard(path, error)) {
      QFile::remove(path);
      return false;
    }
  }
  const QString saved = moveSnapshotToScreenshots(path, error);
  if (saved.isEmpty())
    return false;
  sendCaptureNotification(mode == QuickOutputMode::Save
                              ? QStringLiteral("Screenshot saved")
                              : QStringLiteral("Screenshot saved and copied"),
                          saved, log.recentId);
  return true;
}

QString appFilenameSlug(const QString &appClass) {
  // Reverse-DNS classes (org.gnome.Nautilus) name the app in their last
  // segment; everything before it is noise in a filename.
  QString base = appClass;
  if (const qsizetype dot = base.lastIndexOf(QLatin1Char('.')); dot >= 0)
    base = base.mid(dot + 1);
  QString slug;
  bool pendingDash = false;
  for (const QChar ch : base.toLower()) {
    const bool keep = (ch >= QLatin1Char('a') && ch <= QLatin1Char('z')) ||
                      (ch >= QLatin1Char('0') && ch <= QLatin1Char('9'));
    if (keep) {
      if (pendingDash && !slug.isEmpty())
        slug += QLatin1Char('-');
      pendingDash = false;
      slug += ch;
    } else {
      pendingDash = true;
    }
  }
  slug.truncate(24);
  while (slug.endsWith(QLatin1Char('-')))
    slug.chop(1);
  return slug;
}

QString dominantAppClass(const QVector<WindowTarget> &windows,
                         const QRectF &selection) {
  QString best;
  qreal bestArea = 0.0;
  for (const WindowTarget &window : windows) {
    if (window.appClass.isEmpty())
      continue;
    const QRectF overlap = QRectF(window.rect).intersected(selection);
    const qreal area = overlap.width() * overlap.height();
    if (area > bestArea) {
      bestArea = area;
      best = window.appClass;
    }
  }
  return best;
}

QString suggestedScreenshotPath(const QString &appSlug) {
  return suggestedScreenshotPathImpl(appSlug);
}

QString moveSnapshotToScreenshots(const QString &sourcePath, QString &error,
                                  const QString &appSlug) {
  const QString targetPath = screenshotTargetPath(error, appSlug);
  if (targetPath.isEmpty())
    return {};
  if (QFile::rename(sourcePath, targetPath))
    return targetPath;
  if (QFile::copy(sourcePath, targetPath)) {
    QFile::remove(sourcePath);
    return targetPath;
  }
  error = QStringLiteral("Could not move screenshot snapshot to: %1")
              .arg(targetPath);
  return {};
}

QString copySnapshotToScreenshots(const QString &sourcePath, QString &error) {
  const QString targetPath = screenshotTargetPath(error, {});
  if (targetPath.isEmpty())
    return {};
  if (QFile::copy(sourcePath, targetPath))
    return targetPath;
  error = QStringLiteral("Could not save screenshot to: %1").arg(targetPath);
  return {};
}

QString temporarySnapshotPath() {
  // Stable per process so repeated saves overwrite one working snapshot.
  static const quint32 nonce = QRandomGenerator::global()->generate();
  return runtimePath(QStringLiteral("snapshot-%1-%2.png")
                         .arg(QCoreApplication::applicationPid())
                         .arg(nonce, 8, 16, QChar('0')));
}

QString temporaryExportPath() {
  return runtimePath(QStringLiteral("export-%1-%2.png")
                         .arg(QCoreApplication::applicationPid())
                         .arg(QRandomGenerator::global()->generate64(), 16, 16,
                              QChar('0')));
}

QString operationLogPath(const QString &imagePath) {
  const QFileInfo info(imagePath);
  return info.dir().filePath(info.completeBaseName() + QStringLiteral(".json"));
}

QString pinnedSnapshotPath(int index) {
  // A fresh nonce prevents collisions when the editor PID is recycled.
  return runtimePath(QStringLiteral("pin-%1-%2-%3.png")
                         .arg(QCoreApplication::applicationPid())
                         .arg(index)
                         .arg(QRandomGenerator::global()->generate64(), 16, 16,
                              QChar('0')));
}

void prunePinnedSnapshots() {
  const QString runtime = secureRuntimeDirectory();
  if (runtime.isEmpty())
    return;
  const QDateTime cutoff = QDateTime::currentDateTime().addDays(-1);
  const QFileInfoList stale =
      QDir(runtime).entryInfoList({QStringLiteral("pin-*.png")}, QDir::Files);
  for (const QFileInfo &entry : stale) {
    if (entry.lastModified() >= cutoff || !PinSnapshotFile::isOwnedPath(entry.absoluteFilePath()))
      continue;
    // The source lock protects the entire document, including its sidecar
    // and edited preview. Never prune those independently of an active pin.
    const PinSnapshotFile snapshot(entry.absoluteFilePath());
  }
}

QString editorHandoffPath() {
  return runtimePath(QStringLiteral("edit-%1-%2.png")
                         .arg(QCoreApplication::applicationPid())
                         .arg(QRandomGenerator::global()->generate64(), 16, 16,
                              QChar('0')));
}

bool saveEditorHandoff(const QImage &source, const QString &path,
                       const OperationLog &log, const QString &token,
                       QString &error) {
  if (!saveTemporarySnapshot(source, path, error))
    return false;
  const QString logPath = operationLogPath(path);
  if (!saveOperationLog(logPath, log, error)) {
    QFile::remove(path);
    return false;
  }
  QSaveFile marker(path + QStringLiteral(".handoff"));
  const QByteArray bytes = token.toUtf8();
  if (bytes.size() != 32 || !marker.open(QIODevice::WriteOnly) ||
      !marker.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner) ||
      marker.write(bytes) != bytes.size() || !marker.commit()) {
    QFile::remove(path);
    QFile::remove(logPath);
    error = QStringLiteral("Could not record editor handoff ownership");
    return false;
  }
  return true;
}

bool removeEditorHandoff(const QString &path, const QString &token) {
  const QString runtime = secureRuntimeDirectory();
  const QFileInfo file(path);
  static const QRegularExpression name(QStringLiteral("^edit-[0-9]+-[0-9a-f]{16}\\.png$"));
  if (token.size() != 32 || runtime.isEmpty() || file.absolutePath() != runtime ||
      !name.match(file.fileName()).hasMatch())
    return false;
  QFile marker(path + QStringLiteral(".handoff"));
  if (!marker.open(QIODevice::ReadOnly) || marker.read(33) != token.toUtf8())
    return false;
  marker.close();
  const QString log = operationLogPath(path);
  const bool sourceRemoved = !QFile::exists(path) || QFile::remove(path);
  const bool logRemoved = !QFile::exists(log) || QFile::remove(log);
  return sourceRemoved && logRemoved && marker.remove();
}

void pruneEditorHandoffs() {
  const QString runtime = secureRuntimeDirectory();
  if (runtime.isEmpty())
    return;
  const QDateTime cutoff = QDateTime::currentDateTime().addDays(-1);
  const QFileInfoList stale =
      QDir(runtime).entryInfoList({QStringLiteral("edit-*.png"),
                                   QStringLiteral("edit-*.json"),
                                   QStringLiteral("edit-*.png.handoff")},
                                  QDir::Files);
  for (const QFileInfo &entry : stale) {
    if (entry.lastModified() < cutoff)
      QFile::remove(entry.absoluteFilePath());
  }
}

QSize editorWindowSize(const QSize &preview, const QSize &available,
                       int legendHeight) {
  // The capture at its natural size plus the editor's chrome: the key
  // guide band as measured, the toolbar and handle clearance, the status
  // band below, and the mat margins, so the image reads at 100% in a
  // window that hugs it and the guide never covers anything. Clamped to
  // the screen for captures too large to hug.
  QSize size(preview.width() + 128, preview.height() + legendHeight + 210);
  const QSize room = available.isEmpty()
                         ? QSize(1728, 1080)
                         : QSize(qRound(available.width() * 0.9),
                                 qRound(available.height() * 0.9));
  if (size.width() > room.width() || size.height() > room.height())
    size.scale(room, Qt::KeepAspectRatio);
  return {std::max(size.width(), 640), std::max(size.height(), 420)};
}

bool savePinnedSnapshot(QImage image, const QString &path,
                        const QSize &logicalSize, QString &error,
                        const QString &recentId, const QString &savedPath) {
  if (savedPath.isEmpty()) {
    setPngLogicalSize(image, logicalSize);
    if (!saveTemporarySnapshot(image, path, error))
      return false;
  } else {
    // Reuse the PNG that was just saved instead of encoding it a second time.
    // An owned runtime copy lets expiry/drag-out leave the user's file intact.
    if (!QFile::copy(savedPath, path)) {
      error = QStringLiteral("Screenshot saved, but could not prepare its preview");
      return false;
    }
  }
  // The snapshot holds device pixels; the sidecar records the logical size
  // the capture was presented at, the same way a shelf entry's log does, so
  // a later edit of the pin reconstructs the scale instead of opening the
  // image blown up.
  OperationLog sidecar;
  sidecar.previewSize = logicalSize;
  sidecar.recentId = recentId;
  if (!savedPath.isEmpty())
    sidecar.savedPath = QFileInfo(savedPath).absoluteFilePath();
  if ((!logicalSize.isEmpty() || !recentId.isEmpty() ||
       !savedPath.isEmpty()) &&
      !saveOperationLog(operationLogPath(path), sidecar, error)) {
    QFile::remove(path);
    return false;
  }
  return true;
}

QString launchPinnedCapture(
    const QImage &image, const QSize &logicalSize, bool copy,
    PinLifetime lifetime, QString &error,
    const std::function<bool(const QString &, const QStringList &)> &launcher,
    const QString &recentId, const QString &savedPath) {
  StartupTimingScope timing("prepare and launch pin");
  prunePinnedSnapshots();
  const QString path = pinnedSnapshotPath(1);
  if (path.isEmpty()) {
    error = QStringLiteral("Could not create private runtime directory");
    return {};
  }
  if (!savePinnedSnapshot(image, path, logicalSize, error, recentId, savedPath))
    return {};
  const auto cleanup = [&] {
    QFile::remove(path);
    QFile::remove(operationLogPath(path));
    QFile::remove(PinSnapshotFile::thumbnailPath(path));
  };
  // The child only needs card-sized pixels to map its first frame. Its
  // clipboard, file sharing, and editor still use the full-resolution PNG.
  if (!saveTemporarySnapshot(pinDisplayImage(image),
                             PinSnapshotFile::thumbnailPath(path), error)) {
    cleanup();
    return {};
  }
  if (copy && !copyPngFileToClipboard(path, error)) {
    cleanup();
    return {};
  }
  const QString program = QCoreApplication::applicationFilePath();
  const QStringList arguments{lifetime == PinLifetime::Timed
                                  ? QStringLiteral("--preview") : QStringLiteral("--pin"), path};
  if (!(launcher ? launcher(program, arguments)
                 : QProcess::startDetached(program, arguments))) {
    cleanup();
    error = copy ? QStringLiteral("Screenshot copied, but could not start pinned capture")
                 : QStringLiteral("Could not start pinned capture");
    return {};
  }
  return path;
}

bool saveTemporarySnapshot(const QImage &image, QString path, QString &error) {
  StartupTimingScope timing("encode and save PNG");
  if (image.isNull()) {
    error = QStringLiteral("Temporary snapshot is empty");
    return false;
  }
  const QString runtime = secureRuntimeDirectory();
  if (runtime.isEmpty()) {
    error = QStringLiteral("Could not create private runtime directory");
    return false;
  }
  if (path.isEmpty())
    path = temporarySnapshotPath();
  path = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
  if (QFileInfo(path).absolutePath() != runtime) {
    error =
        QStringLiteral("Temporary snapshots must stay inside %1").arg(runtime);
    return false;
  }

  return savePngFile(image, path, error);
}

bool savePngFile(const QImage &image, const QString &path, QString &error) {
  if (image.isNull() || path.isEmpty()) {
    error = QStringLiteral("Cannot save an empty image or filename");
    return false;
  }
  QSaveFile file(path);
  file.setDirectWriteFallback(false);
  if (!file.open(QIODevice::WriteOnly) ||
      !file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)) {
    error = QStringLiteral("Could not open PNG file: %1")
                .arg(file.errorString());
    return false;
  }

  if (!writePng(image, file)) {
    file.cancelWriting();
    error = QStringLiteral("Could not save PNG: %1").arg(path);
    return false;
  }
  if (!file.commit()) {
    error = QStringLiteral("Could not replace PNG: %1")
                .arg(file.errorString());
    return false;
  }
  return true;
}

namespace {
QJsonArray pointArray(const QPointF &point) {
  return QJsonArray{point.x(), point.y()};
}

QJsonArray rectArray(const QRectF &rect) {
  return QJsonArray{rect.x(), rect.y(), rect.width(), rect.height()};
}

QPointF pointFromArray(const QJsonValue &value) {
  const QJsonArray array = value.toArray();
  if (array.size() < 2)
    return {};
  return {array.at(0).toDouble(), array.at(1).toDouble()};
}

QRectF rectFromArray(const QJsonValue &value) {
  const QJsonArray array = value.toArray();
  if (array.size() < 4)
    return {};
  return {array.at(0).toDouble(), array.at(1).toDouble(), array.at(2).toDouble(),
          array.at(3).toDouble()};
}

QString annotationToolName(Annotation::Kind kind) {
  switch (kind) {
  case Annotation::Kind::Arrow:
    return QStringLiteral("arrow");
  case Annotation::Kind::Line:
    return QStringLiteral("line");
  case Annotation::Kind::Freehand:
    return QStringLiteral("freehand");
  case Annotation::Kind::Highlighter:
    return QStringLiteral("highlighter");
  case Annotation::Kind::Marker:
    return QStringLiteral("marker");
  case Annotation::Kind::Rectangle:
    return QStringLiteral("rectangle");
  case Annotation::Kind::Ellipse:
    return QStringLiteral("ellipse");
  case Annotation::Kind::Text:
    return QStringLiteral("text");
  case Annotation::Kind::Redaction:
    return QStringLiteral("redaction");
  case Annotation::Kind::Spotlight:
    return QStringLiteral("spotlight");
  }
  return QStringLiteral("arrow");
}

bool annotationKindFromName(const QString &name, Annotation::Kind &kind) {
  if (name == QStringLiteral("arrow"))
    kind = Annotation::Kind::Arrow;
  else if (name == QStringLiteral("line"))
    kind = Annotation::Kind::Line;
  else if (name == QStringLiteral("freehand"))
    kind = Annotation::Kind::Freehand;
  else if (name == QStringLiteral("highlighter"))
    kind = Annotation::Kind::Highlighter;
  else if (name == QStringLiteral("marker"))
    kind = Annotation::Kind::Marker;
  else if (name == QStringLiteral("rectangle"))
    kind = Annotation::Kind::Rectangle;
  else if (name == QStringLiteral("ellipse"))
    kind = Annotation::Kind::Ellipse;
  else if (name == QStringLiteral("text"))
    kind = Annotation::Kind::Text;
  else if (name == QStringLiteral("redaction"))
    kind = Annotation::Kind::Redaction;
  else if (name == QStringLiteral("spotlight"))
    kind = Annotation::Kind::Spotlight;
  else
    return false;
  return true;
}

QString arrowStyleName(ArrowStyle style) {
  switch (style) {
  case ArrowStyle::Standard:
    return QStringLiteral("standard");
  case ArrowStyle::Pointy:
    return QStringLiteral("pointy");
  case ArrowStyle::Curved:
    return QStringLiteral("curved");
  case ArrowStyle::Double:
    return QStringLiteral("double");
  }
  return QStringLiteral("standard");
}

ArrowStyle arrowStyleFromName(const QString &name) {
  if (name == QStringLiteral("pointy"))
    return ArrowStyle::Pointy;
  if (name == QStringLiteral("curved"))
    return ArrowStyle::Curved;
  if (name == QStringLiteral("double"))
    return ArrowStyle::Double;
  return ArrowStyle::Standard;
}

} // namespace

QString backgroundStyleName(BackgroundStyle style) {
  switch (style) {
  case BackgroundStyle::None:
    return QStringLiteral("none");
  case BackgroundStyle::Off:
    return QStringLiteral("off");
  case BackgroundStyle::Slate:
    return QStringLiteral("slate");
  case BackgroundStyle::Aurora:
    return QStringLiteral("aurora");
  case BackgroundStyle::Sunset:
    return QStringLiteral("sunset");
  case BackgroundStyle::Lagoon:
    return QStringLiteral("lagoon");
  case BackgroundStyle::Violet:
    return QStringLiteral("violet");
  case BackgroundStyle::Custom:
    return QStringLiteral("custom");
  }
  return QStringLiteral("none");
}

bool backgroundStyleFromName(const QString &name, BackgroundStyle &style) {
  if (name == QStringLiteral("none"))
    style = BackgroundStyle::None;
  else if (name == QStringLiteral("off"))
    style = BackgroundStyle::Off;
  else if (name == QStringLiteral("slate"))
    style = BackgroundStyle::Slate;
  else if (name == QStringLiteral("aurora"))
    style = BackgroundStyle::Aurora;
  else if (name == QStringLiteral("sunset"))
    style = BackgroundStyle::Sunset;
  else if (name == QStringLiteral("lagoon"))
    style = BackgroundStyle::Lagoon;
  else if (name == QStringLiteral("violet"))
    style = BackgroundStyle::Violet;
  else if (name == QStringLiteral("custom"))
    style = BackgroundStyle::Custom;
  else
    return false;
  return true;
}

namespace {

QString textFontStyleName(TextFont textFont) {
  switch (textFont) {
  case TextFont::Neucha:
    return QStringLiteral("neucha");
  case TextFont::JetBrainsMono:
    return QStringLiteral("jetbrains-mono");
  case TextFont::InterDisplay:
    return QStringLiteral("inter-display");
  }
  return QStringLiteral("neucha");
}

TextFont textFontFromStyleName(const QString &name) {
  if (name == QStringLiteral("jetbrains-mono"))
    return TextFont::JetBrainsMono;
  if (name == QStringLiteral("inter-display"))
    return TextFont::InterDisplay;
  return TextFont::Neucha;
}

QString canvasBoundaryModeName(CanvasBoundaryMode mode) {
  switch (mode) {
  case CanvasBoundaryMode::Framed:
    return QStringLiteral("framed");
  case CanvasBoundaryMode::Overflow:
    return QStringLiteral("overflow");
  case CanvasBoundaryMode::Image:
    return QStringLiteral("image");
  }
  return QStringLiteral("framed");
}

bool canvasBoundaryModeFromName(const QString &name,
                                CanvasBoundaryMode &mode) {
  if (name == QStringLiteral("framed"))
    mode = CanvasBoundaryMode::Framed;
  else if (name == QStringLiteral("overflow"))
    mode = CanvasBoundaryMode::Overflow;
  else if (name == QStringLiteral("image"))
    mode = CanvasBoundaryMode::Image;
  else
    return false;
  return true;
}

QJsonObject annotationToJson(const Annotation &annotation) {
  QJsonObject object;
  object.insert(QStringLiteral("id"), QString::number(annotation.id));
  object.insert(QStringLiteral("tool"), annotationToolName(annotation.kind));
  object.insert(QStringLiteral("start"), pointArray(annotation.start));
  object.insert(QStringLiteral("end"), pointArray(annotation.end));
  object.insert(QStringLiteral("color"),
                annotation.color.name(QColor::HexArgb));
  object.insert(QStringLiteral("size"), annotation.size);
  if (annotation.kind == Annotation::Kind::Arrow) {
    object.insert(QStringLiteral("arrowStyle"),
                  arrowStyleName(annotation.arrowStyle));
    if (annotation.curveControl)
      object.insert(QStringLiteral("curveControl"),
                    pointArray(*annotation.curveControl));
  }
  if (annotation.kind == Annotation::Kind::Text)
    object.insert(QStringLiteral("textWidth"), annotation.textWidth);
  if (!annotation.text.isEmpty())
    object.insert(QStringLiteral("text"), annotation.text);
  if (annotation.kind == Annotation::Kind::Text)
    object.insert(QStringLiteral("textFont"),
                  textFontStyleName(annotation.textFont));
  if (annotation.number > 0)
    object.insert(QStringLiteral("number"), annotation.number);
  if (!annotation.points.isEmpty()) {
    QJsonArray points;
    for (const QPointF &point : annotation.points)
      points.push_back(pointArray(point));
    object.insert(QStringLiteral("points"), points);
  }
  if (annotation.kind == Annotation::Kind::Freehand) {
    QJsonArray rawPoints;
    for (const QPointF &point : annotation.rawPoints)
      rawPoints.push_back(pointArray(point));
    object.insert(QStringLiteral("rawPoints"), rawPoints);
    object.insert(QStringLiteral("smoothingLevel"),
                  annotation.smoothingLevel);
  }
  if (annotation.kind == Annotation::Kind::Redaction) {
    object.insert(QStringLiteral("redactionStyle"),
                  annotation.redactionStyle == RedactionStyle::Solid
                      ? QStringLiteral("solid")
                      : QStringLiteral("pixelate"));
    object.insert(QStringLiteral("seed"),
                  QString::number(annotation.redactionSeed));
  }
  if (annotation.filled)
    object.insert(QStringLiteral("filled"), true);
  if (annotation.cornerRadius > 0.0)
    object.insert(QStringLiteral("cornerRadius"), annotation.cornerRadius);
  if (annotation.textBackground == TextBackground::Plain)
    object.insert(QStringLiteral("textBackground"), QStringLiteral("plain"));
  else if (annotation.textBackground == TextBackground::Outline)
    object.insert(QStringLiteral("textBackground"), QStringLiteral("outline"));
  if (annotation.kind == Annotation::Kind::Spotlight) {
    object.insert(QStringLiteral("magnification"), annotation.magnification);
    object.insert(QStringLiteral("spotlightShape"),
                  annotation.spotlightShape == SpotlightShape::Rectangle
                      ? QStringLiteral("rectangle")
                      : annotation.spotlightShape ==
                                SpotlightShape::RoundedRectangle
                            ? QStringLiteral("rounded")
                            : QStringLiteral("ellipse"));
  }
  return object;
}

bool annotationFromJson(const QJsonObject &object, Annotation &annotation,
                        QString &error) {
  if (!annotationKindFromName(object.value(QStringLiteral("tool")).toString(),
                              annotation.kind)) {
    error = QStringLiteral("Operation log has an unknown annotation tool");
    return false;
  }
  annotation.id =
      object.value(QStringLiteral("id")).toString().toULongLong();
  annotation.start = pointFromArray(object.value(QStringLiteral("start")));
  annotation.end = pointFromArray(object.value(QStringLiteral("end")));
  annotation.color = QColor(object.value(QStringLiteral("color")).toString());
  annotation.size = object.value(QStringLiteral("size")).toDouble(4.0);
  annotation.arrowStyle =
      arrowStyleFromName(object.value(QStringLiteral("arrowStyle")).toString());
  annotation.curveControl.reset();
  if (annotation.kind == Annotation::Kind::Arrow &&
      object.value(QStringLiteral("curveControl")).isArray())
    annotation.curveControl =
        pointFromArray(object.value(QStringLiteral("curveControl")));
  annotation.text = object.value(QStringLiteral("text")).toString();
  annotation.textWidth = object.value(QStringLiteral("textWidth")).toDouble(0.0);
  annotation.textFont = textFontFromStyleName(
      object.value(QStringLiteral("textFont")).toString());
  annotation.number = object.value(QStringLiteral("number")).toInt();
  annotation.points.clear();
  for (const QJsonValue point : object.value(QStringLiteral("points")).toArray())
    annotation.points.push_back(pointFromArray(point));
  annotation.rawPoints.clear();
  for (const QJsonValue point :
       object.value(QStringLiteral("rawPoints")).toArray())
    annotation.rawPoints.push_back(pointFromArray(point));
  annotation.smoothingLevel = std::clamp(
      object.value(QStringLiteral("smoothingLevel")).toInt(0),
      stroke::minimumSmoothingLevel, stroke::maximumSmoothingLevel);
  const QString redactionStyle =
      object.value(QStringLiteral("redactionStyle")).toString();
  annotation.redactionStyle = redactionStyle == QStringLiteral("solid")
                                  ? RedactionStyle::Solid
                                  : RedactionStyle::Pixelate;
  annotation.redactionSeed =
      object.value(QStringLiteral("seed")).toString().toUInt();
  annotation.filled = object.value(QStringLiteral("filled")).toBool(false);
  annotation.cornerRadius =
      object.value(QStringLiteral("cornerRadius")).toDouble(0.0);
  const QString textBackground =
      object.value(QStringLiteral("textBackground")).toString();
  annotation.textBackground =
      textBackground == QStringLiteral("plain")    ? TextBackground::Plain
      : textBackground == QStringLiteral("outline") ? TextBackground::Outline
                                                    : TextBackground::Pill;
  annotation.magnification =
      object.value(QStringLiteral("magnification")).toDouble(2.0);
  const QString spotlightShape =
      object.value(QStringLiteral("spotlightShape")).toString();
  annotation.spotlightShape =
      spotlightShape == QStringLiteral("rectangle")
          ? SpotlightShape::Rectangle
          : spotlightShape == QStringLiteral("rounded")
                ? SpotlightShape::RoundedRectangle
                : SpotlightShape::Ellipse;
  return true;
}

QJsonObject operationToJson(const Operation &operation) {
  QJsonObject object;
  switch (operation.type) {
  case Operation::Type::Crop:
    object.insert(QStringLiteral("type"), QStringLiteral("crop"));
    object.insert(QStringLiteral("rect"), rectArray(operation.crop));
    break;
  case Operation::Type::Background:
    object.insert(QStringLiteral("type"), QStringLiteral("background"));
    object.insert(QStringLiteral("style"),
                  backgroundStyleName(operation.background));
    object.insert(QStringLiteral("shadow"), operation.imageShadow);
    break;
  case Operation::Type::CanvasBoundary:
    object.insert(QStringLiteral("type"), QStringLiteral("canvas-boundary"));
    object.insert(QStringLiteral("mode"),
                  canvasBoundaryModeName(operation.canvasBoundary));
    break;
  case Operation::Type::Annotate:
    object.insert(QStringLiteral("type"), QStringLiteral("annotate"));
    if (!operation.annotations.isEmpty())
      object.insert(QStringLiteral("annotation"),
                    annotationToJson(operation.annotations.constFirst()));
    break;
  case Operation::Type::Patch: {
    object.insert(QStringLiteral("type"), QStringLiteral("patch"));
    QJsonArray annotations;
    for (const Annotation &annotation : operation.annotations)
      annotations.push_back(annotationToJson(annotation));
    object.insert(QStringLiteral("annotations"), annotations);
    break;
  }
  case Operation::Type::Delete: {
    object.insert(QStringLiteral("type"), QStringLiteral("delete"));
    QJsonArray ids;
    for (const quint64 id : operation.ids)
      ids.push_back(QString::number(id));
    object.insert(QStringLiteral("ids"), ids);
    break;
  }
  case Operation::Type::Cut:
    object.insert(QStringLiteral("type"), QStringLiteral("cut"));
    object.insert(QStringLiteral("orientation"),
                  operation.cut.orientation == Qt::Horizontal
                      ? QStringLiteral("horizontal")
                      : QStringLiteral("vertical"));
    object.insert(QStringLiteral("sourceStart"), operation.cut.sourceStart);
    object.insert(QStringLiteral("sourceEnd"), operation.cut.sourceEnd);
    object.insert(QStringLiteral("logicalStart"), operation.cut.logicalStart);
    object.insert(QStringLiteral("logicalEnd"), operation.cut.logicalEnd);
    if (operation.cut.insert)
      object.insert(QStringLiteral("insert"), true);
    break;
  case Operation::Type::Subject: {
    object.insert(QStringLiteral("type"), QStringLiteral("subject"));
    object.insert(QStringLiteral("rect"), rectArray(operation.crop));
    object.insert(QStringLiteral("x"), operation.subject.at.x());
    object.insert(QStringLiteral("y"), operation.subject.at.y());
    QByteArray png;
    QBuffer buffer(&png);
    if (buffer.open(QIODevice::WriteOnly))
      operation.subject.mask.save(&buffer, "PNG");
    object.insert(QStringLiteral("mask"), QString::fromLatin1(png.toBase64()));
    break;
  }
  }
  return object;
}

bool operationFromJson(const QJsonObject &object, Operation &operation,
                       QString &error) {
  const QString type = object.value(QStringLiteral("type")).toString();
  if (type == QStringLiteral("crop")) {
    operation.type = Operation::Type::Crop;
    operation.crop = rectFromArray(object.value(QStringLiteral("rect")));
    return true;
  }
  if (type == QStringLiteral("background")) {
    operation.type = Operation::Type::Background;
    if (!backgroundStyleFromName(object.value(QStringLiteral("style")).toString(),
                                 operation.background)) {
      error = QStringLiteral("Operation log has an unknown background style");
      return false;
    }
    operation.imageShadow = object.value(QStringLiteral("shadow")).toBool(true);
    return true;
  }
  if (type == QStringLiteral("canvas-boundary")) {
    operation.type = Operation::Type::CanvasBoundary;
    if (!canvasBoundaryModeFromName(
            object.value(QStringLiteral("mode")).toString(),
            operation.canvasBoundary)) {
      error = QStringLiteral("Operation log has an unknown canvas boundary");
      return false;
    }
    return true;
  }
  if (type == QStringLiteral("annotate")) {
    operation.type = Operation::Type::Annotate;
    Annotation annotation;
    if (!annotationFromJson(object.value(QStringLiteral("annotation")).toObject(),
                            annotation, error))
      return false;
    operation.annotations = {annotation};
    return true;
  }
  if (type == QStringLiteral("patch")) {
    operation.type = Operation::Type::Patch;
    for (const QJsonValue value :
         object.value(QStringLiteral("annotations")).toArray()) {
      Annotation annotation;
      if (!annotationFromJson(value.toObject(), annotation, error))
        return false;
      operation.annotations.push_back(annotation);
    }
    return true;
  }
  if (type == QStringLiteral("delete")) {
    operation.type = Operation::Type::Delete;
    for (const QJsonValue value : object.value(QStringLiteral("ids")).toArray())
      operation.ids.push_back(value.toString().toULongLong());
    return true;
  }
  if (type == QStringLiteral("cut")) {
    operation.type = Operation::Type::Cut;
    const QString orientation =
        object.value(QStringLiteral("orientation")).toString();
    operation.cut.orientation = orientation == QStringLiteral("vertical")
                                    ? Qt::Vertical
                                    : Qt::Horizontal;
    operation.cut.sourceStart =
        object.value(QStringLiteral("sourceStart")).toInt();
    operation.cut.sourceEnd = object.value(QStringLiteral("sourceEnd")).toInt();
    operation.cut.logicalStart =
        object.value(QStringLiteral("logicalStart")).toInt();
    operation.cut.logicalEnd =
        object.value(QStringLiteral("logicalEnd")).toInt();
    operation.cut.insert = object.value(QStringLiteral("insert")).toBool();
    return true;
  }
  if (type == QStringLiteral("subject")) {
    operation.type = Operation::Type::Subject;
    operation.crop = rectFromArray(object.value(QStringLiteral("rect")));
    operation.subject.at = QPoint(object.value(QStringLiteral("x")).toInt(),
                                  object.value(QStringLiteral("y")).toInt());
    operation.subject.mask =
        QImage::fromData(QByteArray::fromBase64(
                             object.value(QStringLiteral("mask")).toString().toLatin1()),
                         "PNG")
            .convertToFormat(QImage::Format_Grayscale8);
    // Without its mask the picture would come back whole, with what was
    // taken out of it showing.
    if (operation.subject.mask.isNull() || operation.crop.isEmpty()) {
      error = QStringLiteral("Operation log has a subject without its mask");
      return false;
    }
    return true;
  }
  error = QStringLiteral("Operation log has an unknown operation type");
  return false;
}

} // namespace

bool saveOperationLog(const QString &path, const OperationLog &log,
                      QString &error) {
  if (path.isEmpty()) {
    error = QStringLiteral("Operation log path is empty");
    return false;
  }
  QJsonArray ops;
  for (const Operation &operation : log.ops)
    ops.push_back(operationToJson(operation));
  QJsonObject root;
  root.insert(QStringLiteral("version"), 1);
  root.insert(QStringLiteral("index"), log.index);
  root.insert(QStringLiteral("nextId"), QString::number(log.nextId));
  root.insert(QStringLiteral("nextMarker"), log.nextMarker);
  if (!log.recentId.isEmpty())
    root.insert(QStringLiteral("recentId"), log.recentId);
  if (!log.savedPath.isEmpty())
    root.insert(QStringLiteral("savedPath"), log.savedPath);
  if (log.previewSize.isValid()) {
    root.insert(QStringLiteral("previewWidth"), log.previewSize.width());
    root.insert(QStringLiteral("previewHeight"), log.previewSize.height());
  }
  root.insert(QStringLiteral("ops"), ops);

  QSaveFile file(path);
  file.setDirectWriteFallback(false);
  if (!file.open(QIODevice::WriteOnly) ||
      !file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)) {
    error = QStringLiteral("Could not open operation log: %1")
                .arg(file.errorString());
    return false;
  }
  const QByteArray json = QJsonDocument(root).toJson(QJsonDocument::Compact);
  if (file.write(json) != json.size() || !file.putChar('\n')) {
    file.cancelWriting();
    error = QStringLiteral("Could not write operation log: %1")
                .arg(file.errorString());
    return false;
  }
  if (!file.commit()) {
    error = QStringLiteral("Could not write operation log: %1")
                .arg(file.errorString());
    return false;
  }
  return true;
}

bool loadOperationLog(const QString &path, OperationLog &log, QString &error,
                      bool *notOperationLog) {
  if (notOperationLog)
    *notOperationLog = false;
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly)) {
    error = QStringLiteral("Could not read operation log: %1").arg(path);
    return false;
  }
  QJsonParseError parseError;
  const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
  if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
    error = QStringLiteral("Could not parse operation log: %1")
                .arg(parseError.errorString());
    // Well-formed JSON that is not an object is another program's; text that
    // does not parse may be omasnap's own log, cut short.
    if (notOperationLog)
      *notOperationLog = parseError.error == QJsonParseError::NoError;
    return false;
  }
  const QJsonObject root = document.object();
  if (root.value(QStringLiteral("version")).toInt() != 1 ||
      !root.value(QStringLiteral("ops")).isArray()) {
    error = QStringLiteral("Unsupported operation log version");
    // Every log omasnap writes has a numeric version and an ops array; an
    // object without both is some other program's JSON sharing the name.
    if (notOperationLog)
      *notOperationLog = !root.value(QStringLiteral("version")).isDouble() ||
                         !root.value(QStringLiteral("ops")).isArray();
    return false;
  }
  OperationLog loaded;
  loaded.index = root.value(QStringLiteral("index")).toInt();
  loaded.nextId = root.value(QStringLiteral("nextId")).toString().toULongLong();
  loaded.nextMarker = root.value(QStringLiteral("nextMarker")).toInt(1);
  loaded.recentId = root.value(QStringLiteral("recentId")).toString();
  loaded.savedPath = root.value(QStringLiteral("savedPath")).toString();
  loaded.previewSize =
      QSize(root.value(QStringLiteral("previewWidth")).toInt(),
            root.value(QStringLiteral("previewHeight")).toInt());
  if (loaded.previewSize.isEmpty())
    loaded.previewSize = QSize();
  if (loaded.nextId == 0)
    loaded.nextId = 1;
  if (loaded.nextMarker < 1)
    loaded.nextMarker = 1;
  for (const QJsonValue value : root.value(QStringLiteral("ops")).toArray()) {
    Operation operation;
    if (!operationFromJson(value.toObject(), operation, error))
      return false;
    loaded.ops.push_back(std::move(operation));
  }
  loaded.index = std::clamp(loaded.index, 0, static_cast<int>(loaded.ops.size()));
  log = std::move(loaded);
  return true;
}

bool loadSidecarOperationLog(const QString &imagePath, OperationLog &log,
                             QString &error) {
  const QString sidecar = operationLogPath(imagePath);
  if (!QFile::exists(sidecar))
    return true;
  // The sidecar is only a naming convention: report.png opened from a
  // download folder can sit beside another program's report.json. That file
  // is not this image's edit history, so open the image plain instead of
  // refusing it. A damaged omasnap log is still an error.
  bool notOperationLog = false;
  OperationLog loaded;
  if (loadOperationLog(sidecar, loaded, error, &notOperationLog)) {
    log = std::move(loaded);
    return true;
  }
  if (!notOperationLog)
    return false;
  qWarning().noquote() << QStringLiteral("Ignoring %1: not an omasnap "
                                         "operation log")
                              .arg(sidecar);
  error.clear();
  return true;
}

bool copyTextToClipboard(const QString &text, QString &error) {
  if (text.isEmpty()) {
    error = QStringLiteral("No text found in selection");
    return false;
  }
  return copyToWaylandClipboard(QStringLiteral("text/plain;charset=utf-8"),
                                text.toUtf8(), error);
}

QString recognizeText(const QImage &image, QString &error) {
  QByteArray payload;
  QBuffer buffer(&payload);
  if (!buffer.open(QIODevice::WriteOnly) || !writePng(image, buffer)) {
    error = QStringLiteral("Could not prepare image for OCR");
    return {};
  }

  QString languages = qEnvironmentVariable("OMASNAP_OCR_LANGS");
  if (languages.isEmpty())
    languages =
        qEnvironmentVariable("OMARCHY_OCR_LANGS", QStringLiteral("eng"));
  languages = languages.trimmed();
  // Tesseract's OpenMP build starts a thread per core and spins them; on a
  // screenshot that costs about three times the CPU and adds wall time
  // instead of saving it. One thread reads the same text faster.
  QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
  environment.insert(QStringLiteral("OMP_THREAD_LIMIT"), QStringLiteral("1"));
  const ProcessResult result = runProcess(
      QStringLiteral("tesseract"),
      {QStringLiteral("stdin"), QStringLiteral("stdout"),
       QStringLiteral("--oem"), QStringLiteral("1"),
       QStringLiteral("--psm"), QStringLiteral("6"),
       QStringLiteral("-l"), languages,
       QStringLiteral("--dpi"), QStringLiteral("300"),
       QStringLiteral("-c"), QStringLiteral("preserve_interword_spaces=1")},
      payload, 30000, environment);
  if (!result.finished || result.exitCode != 0) {
    error = QStringLiteral("OCR failed for languages %1: %2")
                .arg(languages, QString::fromUtf8(result.error).trimmed());
    return {};
  }
  const QString text = QString::fromUtf8(result.output).trimmed();
  if (text.isEmpty())
    error = QStringLiteral("No text found in selection");
  return text;
}

QString subjectLiftUnavailable() {
  // Installed is not enough: without its model omalift can only fail.
  // `omalift --check` says, in a few milliseconds, without a picture.
  const ProcessResult checked =
      runProcess(QStringLiteral("omalift"), {QStringLiteral("--check")}, {}, 3000);
  if (!checked.started)
    return QStringLiteral("omalift was not found");
  if (!checked.finished)
    return QStringLiteral("omalift --check did not answer");
  if (checked.exitCode == 0)
    return {};
  const QStringList lines = QString::fromUtf8(checked.error)
                                .split(QLatin1Char('\n'), Qt::SkipEmptyParts);
  return lines.isEmpty() ? QStringLiteral("omalift can't lift here")
                         : lines.first().trimmed();
}

EncodedFrame encodeLiftFrame(const QImage &image) {
  EncodedFrame frame;
  QBuffer buffer(&frame.png);
  // A photo's colour profile is nothing to the model, and would send a large
  // one through Qt's slower encoder.
  QImage plain = image;
  if (plain.colorSpace().isValid())
    plain.setColorSpace({});
  if (!buffer.open(QIODevice::WriteOnly) || !writePng(plain, buffer))
    frame.png.clear();
  else
    frame.image = image;
  return frame;
}

namespace {

constexpr QLatin1StringView kLiftScratchPrefix("lift-");

/// The process a scratch directory's name says made it, or 0.
pid_t liftScratchOwner(const QString &name) {
  if (!name.startsWith(kLiftScratchPrefix))
    return 0;
  bool ok = false;
  const qint64 pid = name.mid(kLiftScratchPrefix.size())
                         .section(QLatin1Char('-'), 0, 0)
                         .toLongLong(&ok);
  return ok && pid > 0 ? static_cast<pid_t>(pid) : 0;
}

/// Removes `name` under `parent` and what is directly in it, never following
/// a link: a link in it goes as a link, a link or anything but a directory
/// of this user's under its name is left alone, and so is a directory in it
/// (omalift writes none), which then keeps it.
void removeLiftScratchAt(int parent, const QByteArray &name) {
  struct stat status {};
  if (::fstatat(parent, name.constData(), &status, AT_SYMLINK_NOFOLLOW) != 0 ||
      !S_ISDIR(status.st_mode) || status.st_uid != ::getuid())
    return;
  const int folder =
      ::openat(parent, name.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (folder < 0)
    return;
  if (DIR *entries = ::fdopendir(folder)) {
    while (const dirent *entry = ::readdir(entries)) {
      const char *child = entry->d_name;
      if (std::strcmp(child, ".") == 0 || std::strcmp(child, "..") == 0)
        continue;
      struct stat inner {};
      if (::fstatat(folder, child, &inner, AT_SYMLINK_NOFOLLOW) == 0 &&
          !S_ISDIR(inner.st_mode))
        ::unlinkat(folder, child, 0);
    }
    ::closedir(entries);  // closes `folder` too
  } else {
    ::close(folder);
  }
  ::unlinkat(parent, name.constData(), AT_REMOVEDIR);
}

}  // namespace

QString createLiftScratch() {
  const QString runtime = secureRuntimeDirectory();
  if (runtime.isEmpty())
    return {};
  // Unique to this editor: its process and a random part, made new (mkdir
  // fails on anything already there, a link included).
  for (int attempt = 0; attempt < 4; ++attempt) {
    const QString path = QDir(runtime).filePath(
        QStringLiteral("%1%2-%3")
            .arg(kLiftScratchPrefix)
            .arg(::getpid())
            .arg(QRandomGenerator::system()->generate64(), 16, 16, QLatin1Char('0')));
    if (::mkdir(QFile::encodeName(path).constData(), S_IRWXU) == 0)
      return path;
    if (errno != EEXIST)
      return {};
  }
  return {};
}

void removeLiftScratch(const QString &directory) {
  if (directory.isEmpty())
    return;
  const QFileInfo info(directory);
  const int parent = ::open(QFile::encodeName(info.path()).constData(),
                            O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (parent < 0)
    return;
  removeLiftScratchAt(parent, QFile::encodeName(info.fileName()));
  ::close(parent);
}

void sweepLiftScratch() {
  // An editor that crashed or was killed left its reading (8 MB) behind:
  // whatever no running process owns goes.
  const QString runtime = secureRuntimeDirectory();
  if (runtime.isEmpty())
    return;
  const int parent =
      ::open(QFile::encodeName(runtime).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (parent < 0)
    return;
  QList<QByteArray> stale;
  const int listing = ::dup(parent);
  if (DIR *entries = listing >= 0 ? ::fdopendir(listing) : nullptr) {
    while (const dirent *entry = ::readdir(entries)) {
      const pid_t owner = liftScratchOwner(QFile::decodeName(entry->d_name));
      if (owner > 0 && owner != ::getpid() && ::kill(owner, 0) != 0 && errno == ESRCH)
        stale << QByteArray(entry->d_name);
    }
    ::closedir(entries);
  } else if (listing >= 0) {
    ::close(listing);
  }
  for (const QByteArray &name : stale)
    removeLiftScratchAt(parent, name);
  ::close(parent);
}

LiftReading saveLiftReading(const EncodedFrame &frame, const QString &path,
                            const std::atomic_bool &cancelled) {
  LiftReading reading;
  if (frame.png.isEmpty() || path.isEmpty()) {
    reading.message = QStringLiteral("Could not prepare the screenshot");
    return reading;
  }
  // The slow half of a lift, about two seconds: the reading of the whole
  // frame, which a click then lifts from in a fraction of a second.
  const ProcessResult result =
      runProcess(QStringLiteral("omalift"),
                 {QStringLiteral("-"), QStringLiteral("--save-reading"), path},
                 frame.png, 60000, {}, 1 << 20, &cancelled);
  if (result.cancelled)
    reading.outcome = LiftReading::Outcome::Cancelled;
  else if (result.finished && !result.crashed && result.exitCode == 0)
    reading.outcome = LiftReading::Outcome::Ready;
  else
    reading.message = QString::fromUtf8(result.error).trimmed();
  return reading;
}

namespace {

/// `image` (ARGB32) through `mask`, of the same size. Whether any of it is
/// left to see.
bool maskPicture(QImage &image, const QImage &mask) {
  bool any = false;
  for (int y = 0; y < image.height(); ++y) {
    auto *line = reinterpret_cast<QRgb *>(image.scanLine(y));
    const uchar *alpha = mask.constScanLine(y);
    for (int x = 0; x < image.width(); ++x) {
      const int a = (qAlpha(line[x]) * alpha[x] + 127) / 255;
      any = any || a > 0;
      line[x] = qRgba(qRed(line[x]), qGreen(line[x]), qBlue(line[x]), a);
    }
  }
  return any;
}

QImage keepSubject(const QImage &source, const SubjectOp &subject) {
  QImage kept(source.size(), QImage::Format_ARGB32_Premultiplied);
  kept.setDevicePixelRatio(source.devicePixelRatio());
  kept.setColorSpace(source.colorSpace());
  kept.fill(Qt::transparent);
  const QRect bounds =
      QRect(subject.at, subject.mask.size()).intersected(source.rect());
  if (bounds.isEmpty())
    return kept;
  QImage part = source.copy(bounds).convertToFormat(QImage::Format_ARGB32);
  maskPicture(part, subject.mask.copy(bounds.translated(-subject.at))
                        .convertToFormat(QImage::Format_Grayscale8));
  part = part.convertToFormat(QImage::Format_ARGB32_Premultiplied);
  // Native pixels, row by row: painting would apply the image's DPR.
  for (int y = 0; y < part.height(); ++y)
    std::memcpy(reinterpret_cast<QRgb *>(kept.scanLine(bounds.top() + y)) + bounds.left(),
                part.constScanLine(y),
                static_cast<std::size_t>(part.width()) * sizeof(QRgb));
  return kept;
}

}  // namespace

QImage composeSource(const QImage &pristine, const QVector<CutOp> &cuts,
                     const QVector<SubjectOp> &subjects) {
  QImage image = pristine;
  qsizetype next = 0;
  const auto keepThrough = [&](qsizetype applied) {
    for (; next < subjects.size() && subjects.at(next).afterCuts <= applied; ++next)
      image = keepSubject(image, subjects.at(next));
  };
  keepThrough(0);
  for (qsizetype index = 0; index < cuts.size(); ++index) {
    image = applyCutOp(image, cuts.at(index));
    keepThrough(index + 1);
  }
  return image;
}

SubjectLift liftSubject(const EncodedFrame &frame, const QPoint &at,
                        const std::atomic_bool &cancelled, const QString &reading) {
  SubjectLift lift;
  if (frame.png.isEmpty()) {
    lift.message = QStringLiteral("Could not prepare the screenshot");
    return lift;
  }
  if (cancelled.load()) {
    lift.outcome = SubjectLift::Outcome::Cancelled;
    return lift;
  }
  // The mask, cropped to the subject, goes to a file of its own, so standard
  // output carries omalift's JSON alone, whatever a library logs on standard
  // error; the cutout is made here from the frame Omasnap already holds.
  // --screen: a press on a picture in a page means the thing in it, not the
  // picture's rectangle. The model takes about two seconds on a laptop; a
  // minute is a hang.
  const QString runtime = secureRuntimeDirectory();
  QTemporaryFile maskFile(QDir(runtime.isEmpty() ? QDir::tempPath() : runtime)
                              .filePath(QStringLiteral("lift-mask-XXXXXX.png")));
  if (!maskFile.open()) {
    lift.message = QStringLiteral("Could not make a file for omalift's mask");
    return lift;
  }
  maskFile.close();
  QStringList arguments{QStringLiteral("-"), QStringLiteral("--at"),
                        QStringLiteral("%1,%2").arg(at.x()).arg(at.y()),
                        QStringLiteral("--mask"), QStringLiteral("--json"),
                        QStringLiteral("--screen"), QStringLiteral("-o"),
                        maskFile.fileName()};
  // The frame already read, of these very bytes: the quick half alone.
  if (!reading.isEmpty())
    arguments << QStringLiteral("--reading") << reading;
  const ProcessResult result = runProcess(QStringLiteral("omalift"), arguments, frame.png,
                                          60000, {}, 1 << 20, &cancelled);
  if (result.cancelled) {
    lift.outcome = SubjectLift::Outcome::Cancelled;
    return lift;
  }
  if (!result.started) {
    lift.message = QStringLiteral("omalift could not start: %1")
                       .arg(QString::fromUtf8(result.error));
    return lift;
  }
  if (result.outputTooLarge) {
    lift.message = QStringLiteral("omalift said more than its answer");
    return lift;
  }
  if (result.crashed) {
    lift.message = QStringLiteral("omalift crashed");
    return lift;
  }
  if (!result.finished) {
    lift.message = QStringLiteral("omalift did not finish");
    return lift;
  }
  // Lifted or not, its answer is the JSON on standard output. Without one it
  // failed, and its reason is its last line on standard error before it
  // exited; a usage line follows only a command line it could not use.
  const QJsonDocument document = QJsonDocument::fromJson(result.output);
  const QJsonObject answer = document.isObject() ? document.object() : QJsonObject();
  QString said = answer.value(QStringLiteral("reason")).toString();
  if (said.isEmpty()) {
    const QStringList lines =
        QString::fromUtf8(result.error).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    for (auto line = lines.crbegin(); line != lines.crend(); ++line) {
      const QString trimmed = line->trimmed();
      if (!trimmed.isEmpty() && !trimmed.startsWith(QStringLiteral("Usage:"))) {
        said = trimmed;
        break;
      }
    }
  }
  // omalift's contract: 0 lifted, 1 nothing there, anything else failed.
  if (result.exitCode == 1) {
    lift.outcome = SubjectLift::Outcome::Nothing;
    lift.message = said;
    return lift;
  }
  if (result.exitCode != 0) {
    lift.message = said.isEmpty()
                       ? QStringLiteral("omalift exited with %1").arg(result.exitCode)
                       : said;
    return lift;
  }
  // Exit 0 promises the subject's mask and where it is in the frame sent;
  // anything else is omalift failing, not an empty picture.
  const QJsonObject subject = answer.value(QStringLiteral("subject")).toObject();
  const QRect bounds(subject.value(QStringLiteral("x")).toInt(-1),
                     subject.value(QStringLiteral("y")).toInt(-1),
                     subject.value(QStringLiteral("width")).toInt(),
                     subject.value(QStringLiteral("height")).toInt());
  if (!answer.value(QStringLiteral("lifted")).toBool() || bounds.isEmpty() ||
      !frame.image.rect().contains(bounds)) {
    lift.message = QStringLiteral("omalift did not say where the subject is");
    return lift;
  }
  const QImage mask =
      QImage(maskFile.fileName(), "PNG").convertToFormat(QImage::Format_Grayscale8);
  if (mask.isNull()) {
    lift.message = QStringLiteral("omalift wrote no mask");
    return lift;
  }
  if (mask.size() != bounds.size()) {
    lift.message = QStringLiteral("omalift sent a %1 × %2 mask for a %3 × %4 subject")
                       .arg(mask.width())
                       .arg(mask.height())
                       .arg(bounds.width())
                       .arg(bounds.height());
    return lift;
  }
  // The frame through the mask: a picture that was see-through already
  // stays so, as omalift's own cutout keeps it.
  QImage cutout = frame.image.copy(bounds).convertToFormat(QImage::Format_ARGB32);
  if (!maskPicture(cutout, mask)) {
    lift.message = QStringLiteral("omalift sent an empty mask");
    return lift;
  }
  lift.outcome = SubjectLift::Outcome::Lifted;
  lift.bounds = bounds;
  lift.mask = mask;
  lift.cutout = cutout.convertToFormat(QImage::Format_ARGB32_Premultiplied);
  return lift;
}

bool notifySavedCaptures() {
  return qEnvironmentVariableIntValue("OMASNAP_NOTIFY") == 1;
}

namespace {

// The --notify toast's wording lives in Omarchy's catalog under these keys.
constexpr std::array<std::pair<const char *, const char *>, 4> kOmarchyText{{
    {"Screenshot saved", "capture.screenshotSaved"},
    {"Screenshot saved and copied", "capture.screenshotSavedCopied"},
    {"Open", "capture.screenshotOpen"},
    {"Edit", "capture.screenshotEdit"},
}};

/// Looks up the toast's wording with omarchy-i18n, all at once. English
/// stays wherever a lookup fails or Omarchy has no entry and echoes the key.
std::function<QString(const QString &)> omarchyText() {
  std::array<QProcess, kOmarchyText.size()> lookups;
  for (std::size_t index = 0; index < kOmarchyText.size(); ++index)
    lookups[index].start(QStringLiteral("omarchy-i18n"),
                         {QString::fromLatin1(kOmarchyText[index].second)});
  QHash<QString, QString> words;
  for (std::size_t index = 0; index < kOmarchyText.size(); ++index) {
    QProcess &lookup = lookups[index];
    if (!lookup.waitForFinished(1000)) {
      lookup.kill();
      lookup.waitForFinished(100);
      continue;
    }
    const QString word = QString::fromUtf8(lookup.readAllStandardOutput()).trimmed();
    if (lookup.exitCode() == 0 && !word.isEmpty() &&
        word != QLatin1String(kOmarchyText[index].second))
      words.insert(QString::fromLatin1(kOmarchyText[index].first), word);
  }
  return [words](const QString &english) { return words.value(english, english); };
}

} // namespace

QStringList captureNotificationArguments(
    const QString &message, const QString &imagePath, const QString &recentId,
    bool actions, const std::function<QString(const QString &)> &text) {
  const bool toast = actions && !imagePath.isEmpty();
  const auto word = [&](const QString &english) {
    return toast && text ? text(english) : english;
  };
  QStringList arguments{QStringLiteral("-g"), QStringLiteral(""),
                        QStringLiteral("--app-name"), QStringLiteral("omasnap"),
                        QStringLiteral("-t"),
                        toast ? QStringLiteral("7000") : QStringLiteral("4500"),
                        word(message)};
  if (imagePath.isEmpty())
    return arguments;
  QString omasnap = QDir(QCoreApplication::applicationDirPath())
                        .filePath(QStringLiteral("omasnap"));
  if (!QFileInfo::exists(omasnap))
    omasnap = QStringLiteral("omasnap");
  if (!toast) {
    // --exec consumes the rest of the command line as the click command's
    // argv, which omarchy-notification-send runs without shell parsing. It
    // must come last and be given as separate words, never one quoted string.
    arguments << QStringLiteral("Click to edit") << QStringLiteral("--image")
              << imagePath << QStringLiteral("--exec") << omasnap
              << QUrl::fromLocalFile(imagePath).toString(QUrl::FullyEncoded);
    return arguments;
  }
  const QSize size = QImageReader(imagePath).size();
  const QFileInfo file(imagePath);
  if (size.isValid() && file.exists()) {
    const QLocale locale;
    arguments << QStringLiteral("%1 × %2 · %3")
                     .arg(locale.toString(size.width()),
                          locale.toString(size.height()),
                          locale.formattedDataSize(file.size(), 1,
                                                   QLocale::DataSizeSIFormat));
  }
  // Each action's argv runs without shell parsing, with the --with words
  // appended, so the path stays one word however it is spelled.
  arguments << QStringLiteral("--image") << imagePath
            << QStringLiteral("--action") << word(QStringLiteral("Open"))
            << QStringLiteral("xdg-open")
            << QStringLiteral("--action") << word(QStringLiteral("Edit")) << omasnap;
  // Edit reopens the capture's layers and undo history from the recent
  // shelf; the saved image, appended by --with, is the fallback once the
  // shelf has dropped it.
  if (!recentId.isEmpty())
    arguments << QStringLiteral("--recent") << recentId;
  arguments << QStringLiteral("--with")
            << imagePath;
  return arguments;
}

void sendCaptureNotification(
    const QString &message, const QString &imagePath, const QString &recentId,
    const std::function<bool(const QString &, const QStringList &)> &launcher) {
  const QString program = QStringLiteral("omarchy-notification-send");
  const bool toast = notifySavedCaptures() && !imagePath.isEmpty();
  const QStringList arguments = captureNotificationArguments(
      message, imagePath, recentId, toast,
      toast ? omarchyText() : std::function<QString(const QString &)>{});
  if (!(launcher ? launcher(program, arguments)
                 : QProcess::startDetached(program, arguments)))
    qWarning("Could not start %s", qPrintable(program));
}

void describeFileCapture(CaptureData &capture, QImage image,
                         const OperationLog &log) {
  capture = CaptureData();
  capture.previewSize = image.size();
  capture.monitor.scale = 1.0;
  QSize logicalSize = pngLogicalSize(image);
  // Editable documents take precedence: their operations use the source
  // canvas's coordinates, whereas a PNG tag describes its flattened pixels.
  // Both obey the same scale bound.
  if (log.previewSize.isValid() &&
      logicalScaleAllowed(image.size(), log.previewSize)) {
    logicalSize = log.previewSize;
  }
  if (!logicalSize.isEmpty()) {
    capture.previewSize = logicalSize;
    capture.monitor.scale =
        image.width() / static_cast<qreal>(logicalSize.width());
  }
  capture.monitor.pixelSize = image.size();
  capture.monitor.geometry = QRect(QPoint(0, 0), capture.previewSize);
  capture.source = std::move(image);
  capture.preserveSourceResolution = true;
}
