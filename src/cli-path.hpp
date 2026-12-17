/** @fileoverview Resolves local image targets accepted by the command line. */
#pragma once

#include <QString>

/** Returns an existing local path for a raw path or local file URL. */
QString resolveLocalImagePath(const QString &target);
/** Folder an opened image's edits save to: its own, as spelled, when
 *  writable and not under the state or cache folders; empty otherwise, so
 *  saves use the screenshots folder. */
QString openedImageSaveDirectory(const QString &imagePath);

class QCommandLineParser;
/** Shared by the pre-QApplication shell choice and normal CLI validation. */
void configureCaptureCommandLine(QCommandLineParser &parser, bool beforeQt = false);
bool windowedEditorRequested(const QCommandLineParser &parser, bool defaultWindow);
