/** @fileoverview Loads the default text annotation font and style from the
 *  user's INI config. */
#pragma once

#include "capture.hpp"

#include <QString>

/** Default text annotation settings, loaded from the user's INI config or
 *  defaults. */
struct TextConfig {
  /** Typeface a fresh editor session starts with. */
  TextFont defaultFont = TextFont::Neucha;
  /** Style a fresh editor session starts with. */
  TextBackground defaultStyle = TextBackground::Pill;
};

/** Reads `[text] font` (neucha, jetbrains-mono, jetbrainsmono, inter, or
 *  inter-display) and `[text] style` (pill, plain, outlined, or outline) from
 *  an INI file. A missing file, missing key, blank value, or unrecognized
 *  value leaves defaults untouched. */
[[nodiscard]] TextConfig loadTextConfig(const QString &filePath);
