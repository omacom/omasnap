/** @fileoverview Declares native Wayland capture smoke checks. */
#pragma once

class QString;

/** Verifies CaptureState destroys every owned Wayland object in order. */
bool runWaylandCleanupChecks();

/** Checks packed 10-bit capture negotiation and pixel conversion. */
bool runWaylandPackedCaptureChecks(QString &error);
