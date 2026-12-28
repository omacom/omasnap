#include "overlay-layer.hpp"

#include "capture.hpp"
#include "chrome-theme.hpp"
#include "overlay-chrome.hpp"

#include <LayerShellQt/Window>

#include <QColor>
#include <QEnterEvent>
#include <QGuiApplication>
#include <QMouseEvent>
#include <QObject>
#include <QPaintEvent>
#include <QPainter>
#include <QPen>
#include <QRectF>
#include <QScreen>
#include <QString>
#include <QWidget>
#include <QWindow>
#include <Qt>

#include <utility>

QScreen *screenForMonitor(const QString &name) {
  for (QScreen *screen : QGuiApplication::screens()) {
    if (screen->name() == name)
      return screen;
  }
  return nullptr;
}

LayerShellQt::Window *configureOverlayLayer(QWidget &widget, QScreen *screen,
                                            bool takesKeyboard) {
  widget.setGeometry(screen->geometry());
  widget.winId();
  QWindow *window = widget.windowHandle();
  LayerShellQt::Window *layer =
      window ? LayerShellQt::Window::get(window) : nullptr;
  if (!layer)
    return nullptr;
  // Omarchy disables map animations for this scope.
  layer->setScope(QStringLiteral("omasnap"));
  layer->setScreen(screen);
  layer->setLayer(LayerShellQt::Window::LayerOverlay);
  LayerShellQt::Window::Anchors anchors;
  anchors.setFlag(LayerShellQt::Window::AnchorTop);
  anchors.setFlag(LayerShellQt::Window::AnchorBottom);
  anchors.setFlag(LayerShellQt::Window::AnchorLeft);
  anchors.setFlag(LayerShellQt::Window::AnchorRight);
  layer->setAnchors(anchors);
  layer->setExclusiveZone(-1);
  layer->setKeyboardInteractivity(
      takesKeyboard ? LayerShellQt::Window::KeyboardInteractivityExclusive
                    : LayerShellQt::Window::KeyboardInteractivityNone);
  layer->setActivateOnShow(takesKeyboard);
  return layer;
}

MonitorVeil::MonitorVeil(CaptureData capture, QColor scrim)
    : capture_(std::move(capture)), scrim_(scrim) {
  setWindowFlags(Qt::Window | Qt::FramelessWindowHint);
  // Only the overlay decides when the capture is over.
  setAttribute(Qt::WA_QuitOnClose, false);
  setAttribute(Qt::WA_OpaquePaintEvent);
  setMouseTracking(true);
  if (!capture_.monitor.geometry.size().isEmpty())
    resize(capture_.monitor.geometry.size());
  repaintTimer_.setSingleShot(true);
  repaintTimer_.setInterval(16);
  connect(&repaintTimer_, &QTimer::timeout, this, [this] {
    const QRegion damage = std::exchange(pendingDamage_, {});
    if (!damage.isEmpty())
      update(damage);
  });
}

bool MonitorVeil::present() {
  QScreen *target = screenForMonitor(capture_.monitor.name);
  if (!target)
    return false;
  setScreen(target);
  if (!configureOverlayLayer(*this, target, false))
    return false;
  show();
  return true;
}

void MonitorVeil::refreshBackdropCache() {
  if (size().isEmpty() || capture_.source.isNull())
    return;
  if (!dimmedBackdrop_.isNull() && backdropSize_ == size())
    return;
  QPixmap backdrop(size());
  QPainter painter(&backdrop);
  painter.setRenderHint(QPainter::SmoothPixmapTransform);
  painter.drawImage(QRectF(QPointF(), QSizeF(size())), capture_.source);
  painter.fillRect(QRect(QPoint(), size()), scrim_);
  dimmedBackdrop_ = std::move(backdrop);
  backdropSize_ = size();
}

QRegion MonitorVeil::overlayDamageFor(const QRectF &selection,
                                      const QPointF &cursor,
                                      bool hasBadge) const {
  QRegion damage;
  const QRect bounds = rect();
  if (!selection.isEmpty()) {
    const QRectF visible = selection.normalized().intersected(QRectF(bounds));
    if (!visible.isEmpty()) {
      const QRegion outer(visible.adjusted(-5, -5, 5, 5).toAlignedRect());
      const QRegion inner(visible.adjusted(5, 5, -5, -5).toAlignedRect());
      damage |= outer.subtracted(inner) & QRegion(bounds);
    }
  }
  if (hasBadge && QRectF(bounds).contains(cursor)) {
    damage |= QRegion(QRectF(cursor.x() - 230, cursor.y() - 70, 460, 140)
                          .toAlignedRect()) &
              QRegion(bounds);
  }
  return damage;
}

void MonitorVeil::queueRepaint(const QRegion &damage) {
  pendingDamage_ |= damage & QRegion(rect());
  if (!pendingDamage_.isEmpty() && !repaintTimer_.isActive())
    repaintTimer_.start();
}

void MonitorVeil::setSelectionOverlay(const QRectF &globalSelection,
                                      const QPointF &globalCursor,
                                      const QString &measurementText) {
  const QPoint origin = capture_.monitor.geometry.topLeft();
  const QRectF nextSelection =
      globalSelection.isEmpty() ? QRectF()
                                : globalSelection.normalized().translated(-origin);
  const QPointF nextCursor = globalCursor - QPointF(origin);
  const QString nextBadge =
      !nextSelection.isEmpty() && QRectF(rect()).contains(nextCursor)
          ? measurementText
          : QString();

  if (nextSelection == localSelection_ && nextCursor == localCursor_ &&
      nextBadge == measurementText_)
    return;

  const QRect bounds = rect();
  const QRegion oldHole(
      localSelection_.intersected(QRectF(bounds)).toAlignedRect());
  const QRegion newHole(
      nextSelection.intersected(QRectF(bounds)).toAlignedRect());
  QRegion damage = oldHole.xored(newHole);
  damage |= overlayDamageFor(localSelection_, localCursor_,
                             !measurementText_.isEmpty());
  damage |= overlayDamageFor(nextSelection, nextCursor, !nextBadge.isEmpty());

  localSelection_ = nextSelection;
  localCursor_ = nextCursor;
  measurementText_ = nextBadge;
  if (!damage.isEmpty())
    queueRepaint(damage);
}

void MonitorVeil::clearSelectionOverlay() {
  if (localSelection_.isEmpty() && measurementText_.isEmpty())
    return;
  const QRect bounds = rect();
  QRegion damage(localSelection_.intersected(QRectF(bounds)).toAlignedRect());
  damage |= overlayDamageFor(localSelection_, localCursor_,
                             !measurementText_.isEmpty());
  localSelection_ = {};
  localCursor_ = {};
  measurementText_.clear();
  repaintTimer_.stop();
  pendingDamage_ = {};
  if (!damage.isEmpty())
    update(damage);
}

void MonitorVeil::paintEvent(QPaintEvent *event) {
  QPainter painter(this);
  painter.setClipRegion(event->region());
  refreshBackdropCache();
  if (!dimmedBackdrop_.isNull()) {
    painter.drawPixmap(rect(), dimmedBackdrop_);
  } else {
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    painter.drawImage(QRectF(rect()), capture_.source);
    painter.fillRect(rect(), scrim_);
  }

  if (!localSelection_.isEmpty() && !capture_.source.isNull() &&
      !size().isEmpty()) {
    const QRectF visibleHole =
        localSelection_.intersected(QRectF(QPointF(), QSizeF(size())));
    if (!visibleHole.isEmpty()) {
      const qreal scaleX =
          capture_.source.width() / static_cast<qreal>(width());
      const qreal scaleY =
          capture_.source.height() / static_cast<qreal>(height());
      const QRectF sourceHole(visibleHole.x() * scaleX,
                              visibleHole.y() * scaleY,
                              visibleHole.width() * scaleX,
                              visibleHole.height() * scaleY);
      painter.save();
      painter.setClipRect(visibleHole, Qt::IntersectClip);
      painter.drawImage(visibleHole, capture_.source, sourceHole);
      painter.restore();

      // Draw the unclipped local selection rect so edges that extend onto an
      // adjacent monitor are clipped cleanly by the widget instead of drawing
      // a seam at the bezel.
      painter.setPen(
          QPen(chromeTheme().selectionBorder.brush(localSelection_), 2));
      painter.setBrush(Qt::NoBrush);
      painter.drawRect(localSelection_);
    }
  }

  if (!measurementText_.isEmpty() && QRectF(rect()).contains(localCursor_))
    drawMeasureBadge(painter, rect(), localCursor_, measurementText_);

  if (!painted_) {
    painted_ = true;
    emit firstPainted();
  }
}

void MonitorVeil::mouseMoveEvent(QMouseEvent *event) {
  emit pointerMoved(event->position());
}

void MonitorVeil::enterEvent(QEnterEvent *event) {
  emit pointerMoved(event->position());
}
