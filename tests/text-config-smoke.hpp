/** @fileoverview Declares the text-config smoke test. */
#pragma once

#include <QString>

class QApplication;

[[nodiscard]] bool runTextConfigSmoke(QApplication &application,
                                      QString &error);
