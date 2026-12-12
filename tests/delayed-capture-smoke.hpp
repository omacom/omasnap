#pragma once

#include <QString>

class QApplication;

bool runDelayedCaptureSmoke(QApplication &application, QString &error);
bool runDelayedCaptureCliSmoke(QString &error);
