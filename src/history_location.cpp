#include "history_location.hpp"

#include <QCommandLineParser>
#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QSettings>

namespace loom_ai {

HistoryLocation defaultHistoryLocation(const QString& appData, const QStringList& arguments)
{
    if (!QDir::isAbsolutePath(appData)) return {};

    QCommandLineParser launch;
    launch.addOption({{"w", "workspace"}, {}, "directory"});
    launch.addOption({{"m", "module"}, {}, "manifest"});
    launch.parse(arguments);
    const QDir local(appData);
    const auto workspace = launch.isSet("workspace") ? launch.value("workspace")
        : local.filePath(launch.isSet("module") ? QStringLiteral(".") : QStringLiteral("platform-workspace"));
    const QDir workspaceDir(workspace);
    auto normalized = workspaceDir.canonicalPath();
    if (normalized.isEmpty()) normalized = QDir::cleanPath(workspaceDir.absolutePath());
#ifdef Q_OS_WIN
    normalized = normalized.toCaseFolded();
#endif
    const auto key = QCryptographicHash::hash(normalized.toUtf8(), QCryptographicHash::Sha256).toHex();
    const QDir profile(local.filePath(QStringLiteral("loom-ai-session/%1").arg(QString::fromLatin1(key))));
    const auto choiceFile = profile.filePath(QStringLiteral("history-location.ini"));
    const QSettings settings(choiceFile, QSettings::IniFormat);
    const auto chosen = settings.value(QStringLiteral("directory")).toString();
    return {QDir::isAbsolutePath(chosen) ? chosen : profile.filePath(QStringLiteral("history")), choiceFile};
}

bool saveHistoryLocation(const QString& choiceFile, const QString& directory)
{
    if (!QDir::isAbsolutePath(choiceFile) || !QDir::isAbsolutePath(directory) ||
        !QDir().mkpath(QFileInfo(choiceFile).absolutePath())) return false;
    QSettings settings(choiceFile, QSettings::IniFormat);
    settings.setValue(QStringLiteral("directory"), QDir::cleanPath(directory));
    settings.sync();
    return settings.status() == QSettings::NoError;
}

} // namespace loom_ai
