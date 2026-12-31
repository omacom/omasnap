#pragma once

class QApplication;
class QString;

[[nodiscard]] bool runFullscreenOverlaySmoke(QApplication &application,
                                             QString &error);
