#pragma once

#include <QString>
#include <QStringList>

namespace iris {

// Runs the installed matugen and Iris Theme on the same inputs and diffs every role.
int runCompare(const QStringList& hexes, const QString& image, const QString& scheme, const QString& matugen);

}  // namespace iris