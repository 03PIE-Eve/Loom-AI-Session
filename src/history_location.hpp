#pragma once

#include <QString>
#include <QStringList>

namespace loom_ai {

struct HistoryLocation {
    QString directory;
    QString choiceFile;
};

HistoryLocation defaultHistoryLocation(const QString& appData, const QStringList& arguments);
bool saveHistoryLocation(const QString& choiceFile, const QString& directory);

} // namespace loom_ai
