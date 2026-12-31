#pragma once

#include <QString>

class QApplication;

[[nodiscard]] bool runStatusPillSmoke(QApplication &application,
                                      QString &error);