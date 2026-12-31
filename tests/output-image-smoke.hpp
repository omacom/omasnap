#pragma once

#include <QString>

class QApplication;
bool runOutputImageSmoke(QApplication &application, const QString &outputRoot,
                         QString &error);
