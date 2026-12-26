/** @fileoverview Tests stacked pin slots and compositor dispatch strings. */
#include "pin-layout-smoke.hpp"

#include "card-stack.hpp"
#include "output-config.hpp"
#include "pin-layout.hpp"
#include "cli-path.hpp"
#include <QCommandLineParser>
#include <QFile>
#include <QJsonArray>
#include <QImage>
#include <QRectF>
#include <QPainter>
#include <QTemporaryDir>
#include <QTransform>
#include <QtTypes>
#include <Qt>
#include <cmath>

#include <QSet>

bool runPinLayoutSmoke(QString &error) {
  // Keep the entire area any card can show. Long scrolls must not turn into
  // a one-pixel-wide thumbnail, and ultrawides keep their centered crop.
  QImage tallImage(80, 2000, QImage::Format_RGB32);
  tallImage.fill(Qt::red);
  QImage wideImage(2000, 80, QImage::Format_RGB32);
  wideImage.fill(Qt::red);
  {
    QPainter painter(&tallImage);
    painter.fillRect(0, 0, 80, 160, Qt::green);
  }
  {
    QPainter painter(&wideImage);
    painter.fillRect(840, 0, 320, 80, Qt::green);
  }
  QImage tallExpected(80, 160, QImage::Format_RGB32);
  tallExpected.fill(Qt::green);
  QImage wideExpected(320, 80, QImage::Format_RGB32);
  wideExpected.fill(Qt::green);
  QImage monitorImage(1920, 1080, QImage::Format_RGB32);
  monitorImage.fill(Qt::blue);
  if (pinDisplayImage(tallImage) != tallExpected ||
      pinDisplayImage(wideImage) != wideExpected ||
      pinDisplayImage(monitorImage).size() != QSize(800, 450) ||
      !pinDisplayImage({}).isNull()) {
    error = QStringLiteral("Pin thumbnails changed the visible crop or lost their size bound");
    return false;
  }

  // The frame follows the display's shape at a fixed width, clamps the
  // extremes, and guesses 16:9 when the display cannot be asked.
  if (pinFrameSize(QSize(2560, 1600)) != QSize(200, 125) ||
      pinFrameSize(QSize(3440, 1440)) != QSize(200, 84) ||
      pinFrameSize(QSize(1080, 1920)) != QSize(200, 356) ||
      pinFrameSize(QSize(1000, 5000)) != QSize(200, 400) ||
      pinFrameSize(QSize(5000, 500)) != QSize(200, 50) ||
      pinFrameSize(QSize()) != QSize(200, 113)) {
    error = QStringLiteral("Pin frames did not follow the display's shape");
    return false;
  }

  // Free drops must keep the whole pin reachable on every screen edge,
  // including the reported case where only three pixels remain visible.
  const QRect mainScreen(0, 0, 3072, 1728);
  const QSize preview(200, 113);
  const QList<QPair<QRect, QRect>> drops{
      {{3069, 1629, 200, 113}, {2858, 1601, 200, 113}},
      {{-197, 600, 200, 113}, {14, 600, 200, 113}},
      {{1200, -110, 200, 113}, {1200, 14, 200, 113}},
      {{1200, 1725, 200, 113}, {1200, 1601, 200, 113}},
      {{1200, 600, 200, 113}, {1200, 600, 200, 113}},
      {{5000, 3000, 200, 113}, {2858, 1601, 200, 113}}};
  for (const auto &[drop, expected] : drops) {
    const QRect visible = pinVisibleRect(drop, mainScreen, 14);
    if (visible != expected || !mainScreen.contains(visible) ||
        visible.size() != preview) {
      error = QStringLiteral("An edge drop left the pin clipped or changed its size");
      return false;
    }
  }
  const QRect leftScreen(-1024, 0, 1024, 600);
  if (pinVisibleRect(QRect(-1150, 580, 200, 113), leftScreen, 14) !=
          QRect(-1010, 473, 200, 113) ||
      pinVisibleRect(QRect(-150, 150, 200, 113), mainScreen, 14) !=
          QRect(14, 150, 200, 113) ||
      pinVisibleRect(QRect(2400, 1800, 200, 113), mainScreen, 14) !=
          QRect(2400, 1601, 200, 113)) {
    error = QStringLiteral("Drop bounds did not restore the starting monitor");
    return false;
  }
  // A tiny output cannot hold the image, but its controls stay at the
  // output's top-left. Missing geometry leaves the pin alone.
  if (pinVisibleRect(QRect(60, 80, 200, 113), QRect(10, 20, 80, 60), 14) !=
          QRect(10, 20, 200, 113) ||
      pinVisibleRect(QRect(60, 80, 200, 113), {}, 14) != QRect(60, 80, 200, 113)) {
    error = QStringLiteral("Drop bounds mishandled tiny or unavailable outputs");
    return false;
  }

  // A bar may reserve any edge (or several). Insets are already logical
  // pixels even on a scaled monitor; both free drops and stacks respect them.
  struct BarCase {
    QJsonArray reserved;
    QRect area;
    QPoint drop;
    QPoint restored;
    QPoint packed;
  };
  const QList<BarCase> bars{
      {{36, 0, 0, 0}, {36, 0, 3036, 1728}, {-50, 500}, {50, 500}, {2858, 1601}},
      {{0, 26, 0, 0}, {0, 26, 3072, 1702}, {500, 10}, {500, 40}, {2858, 1601}},
      {{0, 0, 30, 0}, {0, 0, 3042, 1728}, {2900, 500}, {2828, 500}, {2828, 1601}},
      {{0, 0, 0, 40}, {0, 0, 3072, 1688}, {500, 1640}, {500, 1561}, {2858, 1561}},
      {{36, 26, 30, 40}, {36, 26, 3006, 1662}, {-50, 1640}, {50, 1561}, {2828, 1561}},
      {{0, 0, 0, 0}, {0, 0, 3072, 1728}, {500, -50}, {500, 14}, {2858, 1601}}};
  QJsonObject monitor{{QStringLiteral("width"), 6144},
                      {QStringLiteral("height"), 3456},
                      {QStringLiteral("scale"), 2}};
  for (const auto &bar : bars) {
    monitor.insert(QStringLiteral("reserved"), bar.reserved);
    const QRect area = pinMonitorWorkArea(monitor);
    const auto packed = pinPackedPosition({}, area.size(), preview, 10, 14);
    if (area != bar.area ||
        pinVisibleRect(QRect(bar.drop, preview), area, 14) != QRect(bar.restored, preview) ||
        !packed || *packed + area.topLeft() != bar.packed ||
        pinFrameSize(pinMonitorGeometry(monitor).size()) != preview) {
      error = QStringLiteral("Pin placement ignored a reserved edge or changed its aspect ratio");
      return false;
    }
  }

  // Controls remain distinct click targets even on a 50-pixel-tall preview.
  for (const int height : {50, 75, 76, 113, 356, 400}) {
    const QSize frame(200, height);
    const QRectF bounds{QPointF(), QSizeF(frame)};
    for (int control = 0; control < 7; ++control) {
      const QRectF rect = pinControlRect(frame, control);
      if (rect.isEmpty() || !bounds.contains(rect)) {
        error = QStringLiteral("A pin control fell outside the preview");
        return false;
      }
      for (int other = control + 1; other < 7; ++other) {
        if (rect.intersects(pinControlRect(frame, other))) {
          error = QStringLiteral("Pin controls overlap on a short preview");
          return false;
        }
      }
    }
    const QRectF edit = pinControlRect(frame, 3);
    const QRectF copy = pinControlRect(frame, 1);
    const QRectF pin = pinControlRect(frame, 5);
    const QRectF close = pinControlRect(frame, 0);
    const QRectF path = pinControlRect(frame, 2);
    const QRectF folder = pinControlRect(frame, 6);
    if (edit.right() >= copy.left() ||
        edit.united(copy).center().x() != frame.width() / 2.0 ||
        (height >= 113 && edit.center().y() != height / 2.0) ||
        pin.right() >= close.left() || pin.top() != close.top() ||
        path.right() >= folder.left() || path.top() != folder.top()) {
      error = QStringLiteral("Pin controls lost their centered actions or paired icons");
      return false;
    }
  }
  if (!pinControlRect(preview, -1).isEmpty() ||
      !pinControlRect(preview, 7).isEmpty()) {
    error = QStringLiteral("An unknown pin control has a click target");
    return false;
  }

  // Edit and Copy explain themselves with labels; only icons need hover tips.
  QSet<QString> tips;
  for (const int control : {0, 2, 4, 5, 6}) {
    if (pinControlTip(control).isEmpty()) {
      error = QStringLiteral("A pin control has no tooltip");
      return false;
    }
    tips.insert(pinControlTip(control));
  }
  if (tips.size() != 5 || !pinControlTip(1).isEmpty() ||
      !pinControlTip(3).isEmpty() || !pinControlTip(7).isEmpty() ||
      !pinControlTip(-1).isEmpty() || pinControlTip(5, true) == pinControlTip(5, false)) {
    error = QStringLiteral("Pin control tooltips repeat or overflow");
    return false;
  }

  const QList<QPair<QStringList, bool>> invocations{
      {{QStringLiteral("--pin"), QStringLiteral("image.png")}, true},
      {{QStringLiteral("--pin=image.png")}, true},
      {{QStringLiteral("--preview=image.png")}, true},
      {{QStringLiteral("-platform"), QStringLiteral("offscreen"),
         QStringLiteral("--preview"), QStringLiteral("image.png")}, true},
      {{QStringLiteral("-platform"), QStringLiteral("offscreen"),
         QStringLiteral("--pin=image.png")}, true},
      {{QStringLiteral("--pin"), QStringLiteral("image.png"),
         QStringLiteral("-platformtheme"), QStringLiteral("gtk3")}, true},
      {{QStringLiteral("--"), QStringLiteral("--pin")}, false},
      {{QStringLiteral("--"), QStringLiteral("--pin=image.png")}, false},
      {{QStringLiteral("--"), QStringLiteral("--preview=image.png")}, false},
      {{QStringLiteral("--file"), QStringLiteral("--pin")}, false}};
  for (const auto &[arguments, pinned] : invocations) {
    QCommandLineParser parser;
    configureCaptureCommandLine(parser, true);
    if (!parser.parse(QStringList{QStringLiteral("omasnap")} + arguments) ||
        (parser.isSet(QStringLiteral("pin")) || parser.isSet(QStringLiteral("preview"))) != pinned) {
      error = QStringLiteral("Pin argv selected the wrong Wayland shell");
      return false;
    }
  }

  const QSize screen(400, 300);
  const QSize pin(100, 80);

  const QVector<QPair<QString, QRect>> deck{
      {QStringLiteral("newest"), QRect(QPoint(), pin)},
      {QStringLiteral("middle"), QRect(QPoint(), pin)},
      {QStringLiteral("oldest"), QRect(QPoint(), pin)}};
  const auto folded = pinStackLayout(deck, {}, screen, 10, 14, false);
  const auto fanned = pinStackLayout(deck, {}, screen, 10, 14, true);
  for (int depth = 0; depth < 20; ++depth) {
    const qreal tilt = stackCardTilt(depth);
    if (stackCardTilt(depth, 1.0) != 0.0 || (depth == 0 && tilt != 0.0) ||
        (depth > 0 && (std::abs(tilt) <= std::abs(stackCardTilt(depth - 1)) ||
                       (depth % 2 == 0 ? tilt <= 0.0 : tilt >= 0.0)))) {
      error = QStringLiteral("The card deck tilt did not grow and alternate beneath a straight front card");
      return false;
    }
  }
  for (const QSize frame : {QSize(200, 50), QSize(200, 113), QSize(200, 400)}) {
    const QRectF card = QRectF(QPointF(), frame).adjusted(1, 1, -1, -1);
    for (int depth = 0; depth < 20; ++depth) {
      const qreal tilt = stackCardTilt(depth);
      const QTransform transform = pinCardTransform(frame, tilt);
      if (!QRectF(QPointF(), frame).contains(transform.mapRect(card)) ||
          (tilt == 0.0 && !transform.isIdentity())) {
        error = QStringLiteral("A tilted pin clips a corner or resizes an upright card");
        return false;
      }
    }
  }
  if (folded.size() != 3 || fanned.size() != 3 ||
      folded.at(0).second != fanned.at(0).second ||
      folded.at(0).second.top() - folded.at(1).second.top() != 12 ||
      folded.at(1).second.top() - folded.at(2).second.top() != 12 ||
      folded.at(0).second.bottom() != screen.height() - 15) {
    error = QStringLiteral("The idle pin deck moved its front card or lost its compact lips");
    return false;
  }
  for (qsizetype index = 0; index < fanned.size(); ++index) {
    if (fanned.at(index).first != deck.at(index).first ||
        !QRect(QPoint(14, 14), screen - QSize(28, 28)).contains(fanned.at(index).second)) {
      error = QStringLiteral("The pin fan changed card order or crossed an edge inset");
      return false;
    }
    for (qsizetype other = index + 1; other < fanned.size(); ++other) {
      if (fanned.at(index).second.intersects(fanned.at(other).second)) {
        error = QStringLiteral("The pin fan left a card covered");
        return false;
      }
    }
  }
  if (pinStackLayout(fanned, {}, screen, 10, 14, false) != folded ||
      pinStackLayout(folded, {}, screen, 10, 14, true) != fanned) {
    error = QStringLiteral("Opening and closing the pin fan drifted its layout");
    return false;
  }
  auto wrappedDeck = deck;
  wrappedDeck.push_back({QStringLiteral("fourth"), QRect(QPoint(), pin)});
  const auto wrappedFan = pinStackLayout(wrappedDeck, {}, screen, 10, 14, true);
  const auto wrappedFold = pinStackLayout(wrappedDeck, {}, screen, 10, 14, false);
  if (wrappedFan.size() != 4 || wrappedFold.size() != 4 ||
      wrappedFan.at(3).second != QRect(176, 206, 100, 80) ||
      wrappedFold.at(3).second != wrappedFan.at(3).second) {
    error = QStringLiteral("The pin deck did not keep wrapped columns on screen");
    return false;
  }
  const QVector<QRect> freePins{QRect(260, 195, 40, 20)};
  for (const bool expanded : {false, true}) {
    const auto besideFree = pinStackLayout(deck, freePins, screen, 10, 14, expanded);
    if (besideFree.size() != 3) {
      error = QStringLiteral("A free pin prevented an otherwise fitting deck");
      return false;
    }
    for (const auto &card : besideFree) {
      if (card.second.intersects(freePins.constFirst())) {
        error = QStringLiteral("Folding or fanning a deck covered a freely placed pin");
        return false;
      }
    }
  }
  const QRect workArea(-400, 26, screen.width(), screen.height());
  QVector<QRect> globalFan;
  for (const auto &card : fanned)
    globalFan.push_back(card.second.translated(workArea.topLeft()));
  const QRect hotZone = pinStackHotZone(globalFan, workArea);
  const QPoint gapPoint(globalFan.at(0).center().x(), globalFan.at(0).top() - 5);
  if (!hotZone.contains(gapPoint) || !workArea.contains(hotZone) ||
      hotZone.contains(QPoint(workArea.left() + 20, workArea.top() + 20)) ||
      !pinStackHotZone({}, workArea).isEmpty()) {
    error = QStringLiteral("The pin fan hover zone lost a gap or covered unrelated desktop");
    return false;
  }
  if (!pinStackLayout(deck, {}, QSize(90, 70), 10, 14, false).isEmpty() ||
      !pinStackLayout(deck, {}, QSize(120, 100), 10, 14, true).isEmpty()) {
    error = QStringLiteral("An overflowing deck returned a partial layout");
    return false;
  }

  // An empty corner takes the first pin snug against the margins; the next
  // ones pack one gap above whatever is there, whatever its size, and a
  // full column starts a new one to the left.
  const QPoint first = pinPackedPosition({}, screen, pin, 10, 14).value_or(QPoint());
  if (first != QPoint(286, 206)) {
    error = QStringLiteral("The first pin did not land in the corner");
    return false;
  }
  const QPoint second =
      pinPackedPosition({QRect(first, pin)}, screen, pin, 10, 14).value_or(QPoint());
  if (second != QPoint(286, 116)) {
    error = QStringLiteral("The second pin did not pack above the first");
    return false;
  }
  const QRect oddSize(QPoint(280, 150), QSize(110, 130));
  if (pinPackedPosition({oddSize}, screen, pin, 10, 14) != QPoint(286, 60)) {
    error = QStringLiteral("An odd-sized pin was not packed above snugly");
    return false;
  }
  const QVector<QRect> fullColumn{QRect(286, 206, 100, 80),
                                  QRect(286, 116, 100, 80),
                                  QRect(286, 26, 100, 80)};
  if (pinPackedPosition(fullColumn, screen, pin, 10, 14) !=
      QPoint(176, 206)) {
    error = QStringLiteral("A full column did not wrap to a new one");
    return false;
  }
  const QRect negativeTop(280, -20, 110, 310);
  const auto besideNegative = pinPackedPosition({negativeTop}, screen, pin, 10, 14);
  if (!besideNegative || QRect(*besideNegative, pin).intersects(negativeTop)) {
    error = QStringLiteral("A negative-top blocker was ignored during packing");
    return false;
  }
  const QRect elsewhere(QPoint(20, 20), QSize(100, 80));
  if (pinPackedPosition({elsewhere}, screen, pin, 10, 14) !=
      QPoint(286, 206)) {
    error = QStringLiteral("A pin away from the column blocked the corner");
    return false;
  }

  // Column membership is hugging the right edge; dragging a pin away from
  // it takes the pin out of the column, whatever its height.
  if (!pinInColumn(QRect(286, 26, 100, 80), screen, 14, 10) ||
      !pinInColumn(QRect(282, 140, 104, 120), screen, 14, 10) ||
      pinInColumn(QRect(200, 26, 100, 80), screen, 14, 10)) {
    error = QStringLiteral("Column membership did not follow the right edge");
    return false;
  }

  if (!pinInColumn(QRect(176, 206, 100, 80), screen, 14, 10)) {
    error = QStringLiteral("A wrapped pin was excluded from compaction");
    return false;
  }
  const QVector<QPair<QString, QRect>> wrappedColumn{
      {QStringLiteral("a"), QRect(286, 206, 100, 80)},
      {QStringLiteral("b"), QRect(286, 116, 100, 80)},
      {QStringLiteral("c"), QRect(286, 26, 100, 80)},
      {QStringLiteral("d"), QRect(176, 206, 100, 80)}};
  const auto wrappedPlan = pinInsertionPlan(
      wrappedColumn, {}, QRect(176, 110, 100, 80), screen, 10, 14);
  if (wrappedPlan.index != 4 || wrappedPlan.spot != QRect(176, 116, 100, 80)) {
    error = QStringLiteral("Insertion did not target the wrapped column");
    return false;
  }

  // Dragging a pin over the column spreads the others around a hole where
  // it would land; any overlap with that column is close enough to snap.
  const QVector<QPair<QString, QRect>> column{
      {QStringLiteral("low"), QRect(286, 206, 100, 80)},
      {QStringLiteral("high"), QRect(286, 116, 100, 80)}};
  const PinInsertionPlan between = pinInsertionPlan(
      column, {}, QRect(286, 140, 100, 80), screen, 10, 14);
  if (between.index != 1 || between.spot != QRect(286, 116, 100, 80) ||
      between.spread.size() != 2 ||
      between.spread.at(0) !=
          QPair(QStringLiteral("low"), QRect(286, 206, 100, 80)) ||
      between.spread.at(1) !=
          QPair(QStringLiteral("high"), QRect(286, 26, 100, 80))) {
    error = QStringLiteral("Hovering between pins did not open a hole there");
    return false;
  }
  // Any overlap with the stack joins it, however slight; a drag that
  // clears the stack entirely, even right beside it, stays out.
  const PinInsertionPlan grazing = pinInsertionPlan(
      column, {}, QRect(200, 140, 100, 80), screen, 10, 14);
  if (grazing.index != 1) {
    error = QStringLiteral("A partial overlap with the stack did not join it");
    return false;
  }
  if (pinInsertionPlan(column, {}, QRect(120, 140, 100, 80), screen, 10, 14)
          .index != -1) {
    error = QStringLiteral("A drag clear of the stack joined it anyway");
    return false;
  }
  const QVector<QPair<QString, QRect>> emptyColumn;
  if (pinInsertionPlan(emptyColumn, {}, QRect(240, 180, 100, 80), screen, 10,
                       14)
          .index != 0 ||
      pinInsertionPlan(emptyColumn, {}, QRect(60, 60, 100, 80), screen, 10,
                       14)
          .index != -1) {
    error = QStringLiteral("An empty stack's corner spot did not gate joining");
    return false;
  }
  // A pin nudged off the top of the stack still overlaps the spot it came
  // from and snaps back there; dragged fully past it, it is free.
  const PinInsertionPlan nudged = pinInsertionPlan(
      column, {}, QRect(250, 10, 100, 80), screen, 10, 14);
  if (nudged.index != 2 || nudged.spot != QRect(286, 26, 100, 80)) {
    error = QStringLiteral("A nudged top pin did not snap back to its seat");
    return false;
  }
  if (pinInsertionPlan(column, {}, QRect(150, 20, 100, 80), screen, 10, 14)
          .index != -1) {
    error = QStringLiteral("A pin dragged past its seat was still captured");
    return false;
  }
  // A stack that has not packed down yet is still the stack the user sees:
  // overlapping a pin's live position joins even when the packed baseline
  // is elsewhere.
  const QVector<QPair<QString, QRect>> floating{
      {QStringLiteral("high"), QRect(286, 40, 100, 80)}};
  if (pinInsertionPlan(floating, {}, QRect(240, 20, 100, 80), screen, 10, 14)
          .index == -1) {
    error = QStringLiteral("Overlapping a live pin did not join the stack");
    return false;
  }
  // The band spans the vacancies too: with one pin floating high on a
  // tall screen, a drag into the empty stretch between it and the bottom
  // seats still folds in; beside the band it stays out.
  const QSize tall(400, 600);
  const QVector<QPair<QString, QRect>> lofty{
      {QStringLiteral("high"), QRect(286, 30, 100, 80)}};
  if (pinInsertionPlan(lofty, {}, QRect(240, 200, 100, 80), tall, 10, 14)
          .index == -1) {
    error = QStringLiteral("A drag into the column's vacancy stayed out");
    return false;
  }
  if (pinInsertionPlan(lofty, {}, QRect(100, 200, 100, 80), tall, 10, 14)
          .index != -1) {
    error = QStringLiteral("A drag beside the column folded in");
    return false;
  }
  const PinInsertionPlan below = pinInsertionPlan(
      column, {}, QRect(286, 216, 100, 80), screen, 10, 14);
  if (below.index != 0 || below.spot != QRect(286, 206, 100, 80) ||
      below.spread.at(0) !=
          QPair(QStringLiteral("low"), QRect(286, 116, 100, 80))) {
    error = QStringLiteral("Hovering the corner did not open the bottom slot");
    return false;
  }
  if (pinInsertionPlan(column, {}, QRect(60, 140, 100, 80), screen, 10, 14)
          .index != -1) {
    error = QStringLiteral("A drag far from the column planned an insertion");
    return false;
  }

  // The dispatch expressions are Lua for a Lua-configured Hyprland;
  // a placement that silently does nothing is exactly the failure these guard.
  const QString title = QStringLiteral("0x1234");
  if (pinFloatDispatch(title) !=
          QStringLiteral(
              "hl.dsp.window.float({ window = \"address:0x1234\" })") ||
      pinPinDispatch(title) !=
          QStringLiteral(
              "hl.dsp.window.pin({ window = \"address:0x1234\" })") ||
      pinMoveDispatch(title, 120, 40) !=
          QStringLiteral("hl.dsp.window.move({ x = 120, y = 40, relative = "
                         "false, window = \"address:0x1234\" })") ||
      pinFocusDispatch(title) !=
          QStringLiteral("hl.dsp.focus({ window = \"address:0x1234\" })")) {
    error = QStringLiteral("Hyprland dispatch expressions were malformed");
    return false;
  }
  QVector<QRect> occupied;
  const QSize wide(2400, 110);
  for (int index = 0; index < 21; ++index) {
    const auto at = pinPackedPosition(occupied, wide, pin, 10, 14);
    if (!at || !QRect(QPoint(), wide).contains(QRect(*at, pin))) {
      error = QStringLiteral("Packing stopped before all visible columns were used");
      return false;
    }
    for (const QRect &blocker : occupied) {
      if (blocker.intersects(QRect(*at, pin))) {
        error = QStringLiteral("Packing reused an occupied slot");
        return false;
      }
    }
    occupied.push_back(QRect(*at, pin));
  }
  if (pinPackedPosition(occupied, wide, pin, 10, 14) ||
      pinPackedPosition({}, QSize(90, 70), pin, 10, 14)) {
    error = QStringLiteral("A full or undersized output returned an unsafe slot");
    return false;
  }
  QJsonObject rotated{{QStringLiteral("x"), -1080},
                             {QStringLiteral("y"), 200},
                             {QStringLiteral("width"), 3840},
                             {QStringLiteral("height"), 2160},
                             {QStringLiteral("scale"), 2},
                             {QStringLiteral("transform"), 1}};
  if (pinMonitorGeometry(rotated) != QRect(-1080, 200, 1080, 1920) ||
      pinMonitorWorkArea(rotated) != pinMonitorGeometry(rotated)) {
    error = QStringLiteral("Pin monitor geometry lost origin, scale or transform");
    return false;
  }
  rotated.insert(QStringLiteral("reserved"), QJsonArray{40, 30, 20, 10});
  if (pinMonitorWorkArea(rotated) != QRect(-1040, 230, 1020, 1880)) {
    error = QStringLiteral("Reserved edges were scaled or rotated a second time");
    return false;
  }

  // [preview] corner config parsing: missing, default, all four corners,
  // case/whitespace normalization, and invalid fallbacks.
  QTemporaryDir configDir;
  if (!configDir.isValid()) {
    error = QStringLiteral("Could not create temporary directory for preview corner config tests");
    return false;
  }
  if (loadPreviewCorner(configDir.filePath(QStringLiteral("missing.conf"))) !=
      PinCorner::BottomRight) {
    error = QStringLiteral("Missing config did not default to bottom-right preview corner");
    return false;
  }
  struct CornerConfigCase {
    QByteArray content;
    PinCorner expected;
  };
  const QList<CornerConfigCase> configCases{
      {"", PinCorner::BottomRight},
      {"[output]\nautosave = true\n", PinCorner::BottomRight},
      {"[preview]\ncorner =\n", PinCorner::BottomRight},
      {"[preview]\ncorner = bottom-right\n", PinCorner::BottomRight},
      {"[preview]\ncorner = bottom-left\n", PinCorner::BottomLeft},
      {"[preview]\ncorner = top-right\n", PinCorner::TopRight},
      {"[preview]\ncorner = top-left\n", PinCorner::TopLeft},
      {"[preview]\ncorner =   BOTTOM-RIGHT  \n", PinCorner::BottomRight},
      {"[preview]\ncorner =   Bottom-Left\t\n", PinCorner::BottomLeft},
      {"[preview]\ncorner = Top-Right\n", PinCorner::TopRight},
      {"[preview]\ncorner =  TOP-LEFT \n", PinCorner::TopLeft},
      {"[preview]\ncorner = center\n", PinCorner::BottomRight},
      {"[preview]\ncorner = bottom_left\n", PinCorner::BottomRight},
  };
  for (qsizetype index = 0; index < configCases.size(); ++index) {
    const QString path =
        configDir.filePath(QStringLiteral("corner-%1.conf").arg(index));
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) ||
        file.write(configCases.at(index).content) !=
            configCases.at(index).content.size()) {
      error = QStringLiteral("Could not write temporary preview corner config");
      return false;
    }
    file.close();
    if (loadPreviewCorner(path) != configCases.at(index).expected) {
      error = QStringLiteral("loadPreviewCorner returned an unexpected corner");
      return false;
    }
  }

  // All four corners share mirrored packing, folding, column wrap,
  // column membership, and drag-insertion behavior.
  struct CornerLayoutCase {
    PinCorner corner;
    QPoint slot0;
    QPoint slot1;
    QPoint slot2;
    QPoint wrapSlot;
    QPoint folded1;
    QPoint folded2;
    QPoint nearColumn;
    QPoint oppositeEdge;
    QPoint dragBetween;
    QPoint dragOutside;
    QPoint dragWrapped;
    QPoint wrappedSpot;
    QPoint dragEmptyHit;
    QPoint dragEmptyMiss;
  };
  const QList<CornerLayoutCase> cornerCases{
      {PinCorner::BottomRight, {286, 206}, {286, 116}, {286, 26}, {176, 206},
       {286, 194}, {286, 182}, {282, 116}, {14, 116}, {286, 140}, {60, 140},
       {176, 110}, {176, 116}, {240, 180}, {60, 60}},
      {PinCorner::BottomLeft, {14, 206}, {14, 116}, {14, 26}, {124, 206},
       {14, 194}, {14, 182}, {18, 116}, {286, 116}, {14, 140}, {240, 140},
       {124, 110}, {124, 116}, {60, 180}, {240, 60}},
      {PinCorner::TopRight, {286, 14}, {286, 104}, {286, 194}, {176, 14},
       {286, 26}, {286, 38}, {282, 104}, {14, 104}, {286, 80}, {60, 80},
       {176, 110}, {176, 104}, {240, 40}, {60, 160}},
      {PinCorner::TopLeft, {14, 14}, {14, 104}, {14, 194}, {124, 14},
       {14, 26}, {14, 38}, {18, 104}, {286, 104}, {14, 80}, {240, 80},
       {124, 110}, {124, 104}, {60, 40}, {240, 160}},
  };
  for (const auto &c : cornerCases) {
    // Packing into slots 0..2 and wrapping to the next column.
    const auto p0 = pinPackedPosition({}, screen, pin, 10, 14, c.corner);
    const auto p1 =
        pinPackedPosition({QRect(c.slot0, pin)}, screen, pin, 10, 14, c.corner);
    const auto p2 = pinPackedPosition(
        {QRect(c.slot0, pin), QRect(c.slot1, pin)}, screen, pin, 10, 14,
        c.corner);
    const auto pWrap = pinPackedPosition(
        {QRect(c.slot0, pin), QRect(c.slot1, pin), QRect(c.slot2, pin)}, screen,
        pin, 10, 14, c.corner);
    if (p0 != c.slot0 || p1 != c.slot1 || p2 != c.slot2 ||
        pWrap != c.wrapSlot ||
        pinPackedPosition({}, QSize(90, 70), pin, 10, 14, c.corner)) {
      error = QStringLiteral("pinPackedPosition did not mirror cleanly for all corners");
      return false;
    }

    // Stack layout: expanded, folded (12px lips), round-trip, and column wrap.
    const auto cornerFan =
        pinStackLayout(deck, {}, screen, 10, 14, true, c.corner);
    const auto cornerFold =
        pinStackLayout(deck, {}, screen, 10, 14, false, c.corner);
    if (cornerFan.size() != 3 || cornerFold.size() != 3 ||
        cornerFan.at(0).second != QRect(c.slot0, pin) ||
        cornerFan.at(1).second != QRect(c.slot1, pin) ||
        cornerFan.at(2).second != QRect(c.slot2, pin) ||
        cornerFold.at(0).second != QRect(c.slot0, pin) ||
        cornerFold.at(1).second != QRect(c.folded1, pin) ||
        cornerFold.at(2).second != QRect(c.folded2, pin) ||
        pinStackLayout(cornerFan, {}, screen, 10, 14, false, c.corner) !=
            cornerFold ||
        pinStackLayout(cornerFold, {}, screen, 10, 14, true, c.corner) !=
            cornerFan) {
      error = QStringLiteral("pinStackLayout did not mirror expanded and folded stacks");
      return false;
    }
    const auto cornerWrapFan =
        pinStackLayout(wrappedDeck, {}, screen, 10, 14, true, c.corner);
    const auto cornerWrapFold =
        pinStackLayout(wrappedDeck, {}, screen, 10, 14, false, c.corner);
    if (cornerWrapFan.size() != 4 || cornerWrapFold.size() != 4 ||
        cornerWrapFan.at(3).second != QRect(c.wrapSlot, pin) ||
        cornerWrapFold.at(3).second != QRect(c.wrapSlot, pin) ||
        cornerWrapFold.at(1).second != QRect(c.folded1, pin) ||
        cornerWrapFold.at(2).second != QRect(c.folded2, pin)) {
      error = QStringLiteral("pinStackLayout did not mirror wrapped columns");
      return false;
    }

    // Column membership: primary, tolerance, wrapped, middle, and opposite edge.
    if (!pinInColumn(QRect(c.slot0, pin), screen, 14, 10, c.corner) ||
        !pinInColumn(QRect(c.nearColumn, pin), screen, 14, 10, c.corner) ||
        !pinInColumn(QRect(c.wrapSlot, pin), screen, 14, 10, c.corner) ||
        pinInColumn(QRect(190, c.slot1.y(), pin.width(), pin.height()), screen,
                    14, 10, c.corner) ||
        pinInColumn(QRect(c.oppositeEdge, pin), screen, 14, 10, c.corner)) {
      error = QStringLiteral("pinInColumn did not mirror column membership");
      return false;
    }

    // Drag insertion: between cards, outside, empty corner hit/miss, and wrap.
    const QVector<QPair<QString, QRect>> twoCards{
        {QStringLiteral("first"), QRect(c.slot0, pin)},
        {QStringLiteral("second"), QRect(c.slot1, pin)}};
    const PinInsertionPlan midPlan = pinInsertionPlan(
        twoCards, {}, QRect(c.dragBetween, pin), screen, 10, 14, c.corner);
    if (midPlan.index != 1 || midPlan.spot != QRect(c.slot1, pin) ||
        midPlan.spread.size() != 2 ||
        midPlan.spread.at(0) !=
            QPair(QStringLiteral("first"), QRect(c.slot0, pin)) ||
        midPlan.spread.at(1) !=
            QPair(QStringLiteral("second"), QRect(c.slot2, pin))) {
      error = QStringLiteral("pinInsertionPlan did not open a mirrored middle slot");
      return false;
    }
    if (pinInsertionPlan(twoCards, {}, QRect(c.dragOutside, pin), screen, 10,
                         14, c.corner)
            .index != -1) {
      error = QStringLiteral("pinInsertionPlan joined a drag outside the mirrored stack");
      return false;
    }
    const PinInsertionPlan emptyHit = pinInsertionPlan(
        emptyColumn, {}, QRect(c.dragEmptyHit, pin), screen, 10, 14, c.corner);
    if (emptyHit.index != 0 || emptyHit.spot != QRect(c.slot0, pin) ||
        pinInsertionPlan(emptyColumn, {}, QRect(c.dragEmptyMiss, pin), screen,
                         10, 14, c.corner)
                .index != -1) {
      error = QStringLiteral("pinInsertionPlan did not gate the empty mirrored corner");
      return false;
    }
    const QVector<QPair<QString, QRect>> fourCards{
        {QStringLiteral("a"), QRect(c.slot0, pin)},
        {QStringLiteral("b"), QRect(c.slot1, pin)},
        {QStringLiteral("c"), QRect(c.slot2, pin)},
        {QStringLiteral("d"), QRect(c.wrapSlot, pin)}};
    const PinInsertionPlan wrapPlan = pinInsertionPlan(
        fourCards, {}, QRect(c.dragWrapped, pin), screen, 10, 14, c.corner);
    if (wrapPlan.index != 4 || wrapPlan.spot != QRect(c.wrappedSpot, pin)) {
      error = QStringLiteral("pinInsertionPlan did not target the mirrored wrapped column");
      return false;
    }
  }
  return true;
}
