/** @fileoverview Remembered overlay choices, each a small file in omasnap's
 *  state directory: present means the choice is set, and its contents, if
 *  any, carry the chosen value. */
#pragma once

#include <QString>

/// Whether the marker `name` exists. A cheap stat, fine on the UI thread.
[[nodiscard]] bool stateMarkerSet(const QString &name);

/// The marker's trimmed contents, or empty when it is missing. A read of a
/// few bytes, fine on the UI thread.
[[nodiscard]] QString stateMarkerValue(const QString &name);

/// Creates or removes the marker on a worker. Each write applies the latest
/// choice for its marker, so quick toggles cannot land out of order.
void setStateMarker(const QString &name, bool set);

/// Writes `value` into the marker on a worker, with the same latest-wins
/// ordering as setStateMarker.
void setStateMarkerValue(const QString &name, const QString &value);

/// Blocks until every choice is on disk, so the next capture reads it. Call
/// before releasing the instance lock.
void finishSavingStateMarkers();
