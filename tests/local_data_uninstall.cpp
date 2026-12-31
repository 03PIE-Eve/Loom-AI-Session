/** @file local_data_uninstall.cpp
 * @brief 在临时目录中验证会话库的归属、占用和清理顺序。
 */
#include "history_location.hpp"
#include "history_store.hpp"
#include "local_data_uninstall.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

#include <cstdio>
#include <stdexcept>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace {
using namespace loom_ai;

void check(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

void writeFile(const QString& path, const QByteArray& data)
{
    QFile file(path);
    check(file.open(QIODevice::WriteOnly) && file.write(data) == data.size(), "Cannot write isolated purge fixture");
}

QString pathIn(const QString& directory, const QString& name) { return QDir(directory).filePath(name); }
bool exists(const QString& directory, const QString& name) { return QFileInfo::exists(pathIn(directory, name)); }

void createHistory(const QString& directory)
{
    {
        HistoryStore history(directory);
    }
    writeFile(pathIn(directory, "models.ini"), "model=test");
}

void purgeAllDiscoveredHistories()
{
    QTemporaryDir sandbox;
    check(sandbox.isValid(), "Cannot create isolated purge fixture");
    const auto profile = pathIn(sandbox.path(), "app");
    const auto workspace = pathIn(sandbox.path(), "another-workspace");
    const auto standard = defaultHistoryLocation(profile, {"loom"});
    const auto named = defaultHistoryLocation(profile, {"loom", "-w", workspace});
    const auto chosen = pathIn(sandbox.path(), "legacy-choice");
    const auto configured = pathIn(sandbox.path(), "configured");
    const auto previouslyOpened = pathIn(sandbox.path(), "previously-opened");
    const auto foreign = pathIn(sandbox.path(), "foreign");
    const auto irrelevant = pathIn(sandbox.path(), "unrelated");
    const auto orphaned = pathIn(QFileInfo(named.choiceFile).absolutePath(), "history");

    for (const auto& directory : {standard.directory, named.directory, chosen, configured, previouslyOpened, irrelevant})
        createHistory(directory);
    check(named.directory == orphaned && standard.directory != named.directory, "Fixture did not create distinct profiles");
    for (const auto sidecar : {"history.sqlite3-journal", "history.sqlite3-wal", "history.sqlite3-shm"})
        writeFile(pathIn(chosen, sidecar), "owned SQLite companion");
    writeFile(pathIn(chosen, "export.md"), "user export");
    writeFile(pathIn(profile, "loom-ai-session.json"), "{}");
    writeFile(pathIn(configured, "user-source.txt"), "source document");
    check(QDir().mkpath(foreign), "Cannot create unrelated database fixture");
    writeFile(pathIn(foreign, "history.sqlite3"), "unrelated file with the database basename");
    writeFile(pathIn(foreign, "models.ini"), "unrelated settings");

    check(saveHistoryLocation(standard.choiceFile, chosen), "Cannot create old history choice");
    check(saveHistoryLocation(named.choiceFile, foreign), "Cannot create unrelated history choice");
    check(registerSessionHistoryDirectory(profile, previouslyOpened), "Cannot record an external history directory");
    check(registerSessionHistoryDirectory(profile, previouslyOpened), "Repeated external directory registration failed");

    const auto config = QString::fromUtf8(QJsonDocument(QJsonObject{{"historyDir", configured}}).toJson(QJsonDocument::Compact));
    const QStringList configs{QString{}, "{}", config};
    const auto result = deleteSessionLocalData(profile, configs);
    if (!result.hasValue()) throw std::runtime_error(result.error().message);
    check(!exists(profile, "loom-ai-session.json"), "Session preferences were retained");
    for (const auto& directory : {standard.directory, named.directory, chosen, configured, previouslyOpened})
        check(!exists(directory, "history.sqlite3") && exists(directory, "models.ini"), "Unexpected session data or missing model settings");
    for (const auto sidecar : {"history.sqlite3-journal", "history.sqlite3-wal", "history.sqlite3-shm"})
        check(!exists(chosen, sidecar), "Owned SQLite companion still exists");
    check(!QFile::exists(standard.choiceFile) && !QFile::exists(named.choiceFile) &&
          !exists(pathIn(profile, "loom-ai-session"), "history-locations.json"), "Old history directory discovery metadata still exists");
    check(exists(chosen, "export.md") && exists(configured, "user-source.txt"), "Source or user export was deleted");
    check(exists(foreign, "history.sqlite3") && exists(foreign, "models.ini"), "Unrelated same-named files were deleted");
    check(exists(irrelevant, "history.sqlite3") && exists(irrelevant, "models.ini"), "Purge scanned outside known directories");
    check(deleteSessionLocalData(profile, configs).hasValue(), "A second purge was not safe");

    HistoryStore fresh(standard.directory);
    check(exists(standard.directory, "models.ini") && fresh.searchConversations({}, false).isEmpty() &&
          defaultHistoryLocation(profile, {"loom"}).directory == standard.directory,
          "Reopened history recovered the previously selected directory or plugin data");
}

void rejectLockedOrSharedDataBeforeDeletion()
{
    QTemporaryDir sandbox;
    check(sandbox.isValid(), "Cannot create isolated lock fixture");
    const auto profile = pathIn(sandbox.path(), "app");
    const auto first = pathIn(sandbox.path(), "a-first");
    const auto last = pathIn(sandbox.path(), "z-last");
    createHistory(first);
    createHistory(last);
    check(registerSessionHistoryDirectory(profile, first) && registerSessionHistoryDirectory(profile, last),
          "Cannot register isolated lock fixtures");
    const auto registry = pathIn(profile, "loom-ai-session/history-locations.json");
    {
        HistoryStore active(last);
        check(!deleteSessionLocalData(profile, {}).hasValue(), "Purge accepted an open history database");
        check(exists(first, "history.sqlite3") && QFileInfo::exists(registry), "Lock preflight partially removed data");
    }
    const auto ownedDatabase = pathIn(last, "history.sqlite3");
    const auto hardlink = pathIn(sandbox.path(), "unrelated-settings.txt");
    check(CreateHardLinkW(QDir::toNativeSeparators(hardlink).toStdWString().c_str(),
                          QDir::toNativeSeparators(ownedDatabase).toStdWString().c_str(), nullptr),
          "Cannot create isolated hardlink");
    check(!deleteSessionLocalData(profile, {}).hasValue(), "Purge accepted a shared file");
    check(exists(first, "history.sqlite3") && QFileInfo::exists(registry) && QFileInfo::exists(hardlink),
          "Shared file preflight partially removed data");
    check(QFile::remove(hardlink), "Could not release isolated hardlink fixture");
    check(deleteSessionLocalData(profile, {}).hasValue() && !exists(first, "history.sqlite3") &&
          !exists(last, "history.sqlite3") && !QFileInfo::exists(registry), "Purge could not retry after removing the obstruction");
}

/** @brief 覆盖事务日志先越界、本机默认库及多字节自选库的写入、重开和完全卸载。 */
void longHistoryPaths()
{
    QTemporaryDir sandbox;
    check(sandbox.isValid(), "Cannot create long path fixture");
    const auto profile = pathIn(sandbox.path(), QString(160, QLatin1Char('p')));
    const auto managed = defaultHistoryLocation(profile, {"loom"});
    // 正常临时目录下主文件长 252，追加 -journal 才会触及 MAX_PATH。
    const auto base = pathIn(sandbox.path(), "history.sqlite3");
    const auto boundary = pathIn(sandbox.path(), QString(qMax(1, 252 - base.size() - 1), QLatin1Char('b')));
    auto chosen = sandbox.path();
    for (int i = 0; i < 5; ++i) chosen = pathIn(chosen, QString(76, QChar(u'库')));
    // 旧版本在建立事务日志前可能已经创建了空主文件。
    check(QDir().mkpath(boundary), "Cannot seed database at journal boundary");
    writeFile(pathIn(boundary, "history.sqlite3"), {});
    const auto foreign = pathIn(chosen, "foreign");
    check(QDir().mkpath(foreign), "Cannot create unrelated database fixture");
    writeFile(pathIn(foreign, "history.sqlite3"), "not a Loom database");
    writeFile(pathIn(foreign, "history.sqlite3-wal"), "unrelated sidecar");

    for (const auto& directory : {boundary, managed.directory, chosen}) {
        QString conversation, scope;
        {
            HistoryStore store(directory);
            scope = store.reminderScope();
            conversation = store.createConversation(QStringLiteral("长路径"));
            const auto run = store.submit({conversation, "req", "hello", "replay", "fixed", "replay://local"});
            check(store.finish(run.runId, run.attemptId, HistoryOutcome::Completed, "saved"), "Write failed");
        }
        HistoryStore reopened(directory);
        const auto turns = reopened.turns(conversation);
        check(!scope.isEmpty() && reopened.reminderScope() == scope && turns.size() == 1 &&
              turns.front().text == "saved", "Reopened history changed");
    }
    check(registerSessionHistoryDirectory(profile, boundary), "Boundary registration failed");
    check(registerSessionHistoryDirectory(profile, foreign), "Foreign directory registration failed");
    check(saveHistoryLocation(managed.choiceFile, chosen) &&
          defaultHistoryLocation(profile, {"loom"}).directory == chosen, "Long path selection failed");
    writeFile(pathIn(chosen, "export.md"), "user export");
    writeFile(pathIn(boundary, "history.sqlite3-journal"), "owned journal");
    {
        HistoryStore active(chosen);
        check(!deleteSessionLocalData(profile, {}).hasValue(), "Open long history was skipped");
        check(exists(managed.directory, "history.sqlite3") && exists(boundary, "history.sqlite3-journal") &&
              QFileInfo::exists(managed.choiceFile), "Long path preflight removed data");
    }
    check(deleteSessionLocalData(profile, {}).hasValue(), "Long history cleanup failed");
    for (const auto& directory : {boundary, managed.directory, chosen})
        check(!exists(directory, "history.sqlite3"), "Long database survived cleanup");
    check(!exists(boundary, "history.sqlite3-journal") && !QFileInfo::exists(managed.choiceFile) &&
          exists(chosen, "export.md"), "Cleanup removed an export or retained metadata");
    check(deleteSessionLocalData(profile, {}).hasValue(), "Repeated long path cleanup failed");
    check(exists(foreign, "history.sqlite3") && exists(foreign, "history.sqlite3-wal"),
          "Cleanup removed an unrelated long path database or sidecar");
}
} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try {
        purgeAllDiscoveredHistories();
        rejectLockedOrSharedDataBeforeDeletion();
        longHistoryPaths();
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
