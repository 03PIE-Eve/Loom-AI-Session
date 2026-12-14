#pragma once

#include <plugin_runtime/result.hpp>
#include <QStringList>

namespace loom_ai {

bool registerSessionHistoryDirectory(const QString& appData, const QString& directory);

// The factory calls this only after the host has confirmed a data uninstall.
plugin_runtime::Result<void> deleteSessionLocalData(const QString& appData, const QStringList& configurations);

} // namespace loom_ai
