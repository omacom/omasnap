/** @fileoverview Loads the default text annotation font and style from the
 *  user's INI config. */
#include "text-config.hpp"

#include <QSettings>

namespace {

bool parseTextFont(const QString &name, TextFont &font) {
  if (name == QStringLiteral("neucha"))
    font = TextFont::Neucha;
  else if (name == QStringLiteral("jetbrains-mono") ||
           name == QStringLiteral("jetbrainsmono"))
    font = TextFont::JetBrainsMono;
  else if (name == QStringLiteral("inter") ||
           name == QStringLiteral("inter-display"))
    font = TextFont::InterDisplay;
  else
    return false;
  return true;
}

bool parseTextStyle(const QString &name, TextBackground &style) {
  if (name == QStringLiteral("pill"))
    style = TextBackground::Pill;
  else if (name == QStringLiteral("plain"))
    style = TextBackground::Plain;
  else if (name == QStringLiteral("outlined") ||
           name == QStringLiteral("outline"))
    style = TextBackground::Outline;
  else
    return false;
  return true;
}

} // namespace

TextConfig loadTextConfig(const QString &filePath) {
  TextConfig config;
  if (filePath.isEmpty())
    return config;
  QSettings settings(filePath, QSettings::IniFormat);
  TextFont font = config.defaultFont;
  if (parseTextFont(settings.value(QStringLiteral("text/font"))
                        .toString()
                        .trimmed()
                        .toLower(),
                    font))
    config.defaultFont = font;
  TextBackground style = config.defaultStyle;
  if (parseTextStyle(settings.value(QStringLiteral("text/style"))
                         .toString()
                         .trimmed()
                         .toLower(),
                     style))
    config.defaultStyle = style;
  return config;
}
