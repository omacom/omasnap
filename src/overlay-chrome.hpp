/** @fileoverview Shared overlay chrome: pinned fonts, the mode badge, hotkey
 *  guide, and status pill. */
#pragma once

#include <QColor>
#include <QPair>
#include <QRect>
#include <QRectF>
#include <QSize>
#include <QString>
#include <QVector>

class QFont;
class QPainter;

/// The typeface for overlay chrome text (toolbar labels, hotkey legend,
/// tooltips): pinned in code, never the platform theme's system font, so
/// startup does not depend on a theme plugin and the look is the same on
/// every install. Adwaita Sans is the stock Omarchy UI font; Noto Sans is
/// the bundled fallback.
[[nodiscard]] QFont chromeFont(int pixelSize, bool bold = false);
/// The application-wide default font, installed by main() before any widget
/// exists: the same face and 11 pt size the gtk3 platform theme used to
/// supply, so text drawn with a painter's or widget's default font (such as
/// scroll-panel buttons) does not shrink or change family now that
/// the external desktop theme is bypassed.
[[nodiscard]] QFont chromeDefaultFont();
/// Monospace counterpart for numeric readouts: fontconfig's `monospace`
/// alias, which is what the fixed-font lookup resolved to under every theme
/// (on Omarchy, the face `omarchy-font-set` chose).
[[nodiscard]] QFont chromeMonoFont(int pixelSize, bool bold = false);

/// The badge naming what the overlay is doing, centered at the top, with the ×
/// that leaves it. Returns the whole badge; `closeRect` is the × alone, for
/// hit-testing the click that closes.
QRectF drawModeBadge(QPainter &painter, const QRect &bounds,
                     const QString &label, const QColor &accent,
                     QRectF *closeRect = nullptr);

/// A single, backgroundless column of `key  action` pairs along the bottom
/// left, growing upward, in low-opacity text. Hotkeys are a reference, not
/// UI: there is no card, no border, and no attempt to dodge the pointer or
/// dodge anything else — draw it early (right after the overlay's initial
/// dim fill, before the image, toolbar, or any popup) and
/// normal paint order does the rest, since whatever is drawn afterward
/// simply covers it wherever the two overlap.
void drawHotkeyLegend(QPainter &painter, const QRect &bounds,
                      const QVector<QPair<QString, QString>> &entries);

/// The size the key guide takes in its wide anchored form (a windowed
/// editor's toolbar band) when it may be at most `maxWidth` wide: rows are
/// added until the card fits.
[[nodiscard]] QSize hotkeyLegendAnchoredSize(
    const QVector<QPair<QString, QString>> &entries, qreal maxWidth);

/// A wide key card a few rows tall, centered over `anchorAbove`: a compact
/// window has no clear margin for the overlay's backgroundless column, so
/// the windowed layout reserves this card room instead.
void drawAnchoredHotkeyLegend(QPainter &painter, const QRect &bounds,
                              const QVector<QPair<QString, QString>> &entries,
                              const QRectF &anchorAbove);

/// The pill's own size for `text`: caller computes it, then hands the
/// finished rect to drawStatusPill.
[[nodiscard]] QSize statusPillSize(const QString &text,
                                  int pixelSize = 13, int padding = 28);
/// The instruction line along the bottom of `bounds`, editor-style.
void drawStatusPill(QPainter &painter, const QRect &bounds,
                    const QString &text);
/// The same pill at an exact rect, for callers that place it themselves:
/// the scroll overlay puts it in the button row, which is laid out clear of
/// the capture region, so the status line is never captured and never
/// covers a control.
void drawStatusPillAt(QPainter &painter, const QRect &pillRect,
                      const QString &text);
