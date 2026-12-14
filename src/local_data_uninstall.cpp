#include "local_data_uninstall.hpp"

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSettings>
#include <QtEndian>
#include <map>
#include <memory>
#include <stdexcept>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>


namespace loom_ai {
namespace {
constexpr auto registryName = "history-locations.json";
constexpr auto databaseName = "history.sqlite3";
constexpr quint32 historyApplicationId = 1280529230;
constexpr int maximumRegistryBytes = 1024 * 1024;
constexpr int maximumLocations = 4096;

[[noreturn]] void fail(const QString& message)
{
    throw std::runtime_error(message.toStdString());
}

struct CloseHandleOnExit {
    void operator()(void* handle) const { CloseHandle(handle); }
};
using File = std::unique_ptr<void, CloseHandleOnExit>;

QString fixedDrivePath(const QString& path)
{
    const auto clean = QDir::cleanPath(QDir::fromNativeSeparators(path));
    static const QRegularExpression drivePath(QStringLiteral("\\A[A-Za-z]:/[^:\\x00]*\\z"));
    if (!drivePath.match(clean).hasMatch() ||
        GetDriveTypeW(QDir::toNativeSeparators(clean.left(3)).toStdWString().c_str()) != DRIVE_FIXED)
        fail(QStringLiteral("AI 历史必须位于本机磁盘：%1").arg(path));
    return clean;
}

File openExisting(const QString& path, DWORD access, DWORD share)
{
    const auto native = QDir::toNativeSeparators(path).toStdWString();
    const auto opened = CreateFileW(native.c_str(), access, share, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (opened != INVALID_HANDLE_VALUE) return File(opened);
    const auto error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return {};
    fail(QStringLiteral("无法安全打开 AI 数据，请关闭正在使用该目录的 Loom 实例：%1").arg(path));
}

BY_HANDLE_FILE_INFORMATION information(const File& file, const QString& path, bool directory)
{
    BY_HANDLE_FILE_INFORMATION details{};
    if (!GetFileInformationByHandle(file.get(), &details) ||
        bool(details.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory ||
        (details.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || (!directory && details.nNumberOfLinks != 1))
        fail(QStringLiteral("AI 数据路径包含重定向或共享文件：%1").arg(path));
    return details;
}

bool sameFile(const BY_HANDLE_FILE_INFORMATION& first, const BY_HANDLE_FILE_INFORMATION& second)
{
    return first.dwVolumeSerialNumber == second.dwVolumeSerialNumber &&
        first.nFileIndexHigh == second.nFileIndexHigh && first.nFileIndexLow == second.nFileIndexLow &&
        first.nFileSizeHigh == second.nFileSizeHigh && first.nFileSizeLow == second.nFileSizeLow &&
        CompareFileTime(&first.ftLastWriteTime, &second.ftLastWriteTime) == 0;
}

File openFile(const QString& path, bool remove)
{
    auto file = openExisting(path, remove ? GENERIC_READ | DELETE : GENERIC_READ, remove ? 0 : FILE_SHARE_READ);
    if (file) {
        const auto details = information(file, path, false);
        if (remove && (details.dwFileAttributes & FILE_ATTRIBUTE_READONLY))
            fail(QStringLiteral("AI 数据文件为只读：%1").arg(path));
    }
    return file;
}

// Keep directory handles open without delete sharing so ancestor directories cannot be moved
// to another location between validation and unlinking their exact child file handles.
class DirectoryPins {
public:
    bool hold(const QString& absolute)
    {
        auto path = absolute.left(3);
        for (const auto& part : absolute.mid(3).split('/', Qt::SkipEmptyParts)) {
            if (!path.endsWith('/')) path += '/';
            path += part;
            if (pins_.count(path)) continue;
            auto directory = openExisting(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE);
            if (!directory) return false;
            information(directory, path, true);
            pins_.emplace(path, std::move(directory));
        }
        return true;
    }
private:
    std::map<QString, File> pins_;
};

QByteArray readBytes(const File& file, DWORD limit, const QString& path)
{
    QByteArray bytes(static_cast<int>(limit), '\0');
    DWORD size = 0;
    if (!ReadFile(file.get(), bytes.data(), limit, &size, nullptr))
        fail(QStringLiteral("无法读取 AI 数据：%1").arg(path));
    bytes.resize(static_cast<int>(size));
    return bytes;
}

QStringList readRegistry(const File& file, const QString& path)
{
    if (!file) return {};
    const auto bytes = readBytes(file, maximumRegistryBytes + 1, path);
    const auto registry = QJsonDocument::fromJson(bytes).object();
    const auto directories = registry.value("directories");
    if (bytes.size() > maximumRegistryBytes || registry.value("version") != 1 ||
        !directories.isArray() || directories.toArray().size() > maximumLocations)
        fail(QStringLiteral("AI 历史目录记录无法验证。"));
    QStringList result;
    for (const auto& item : directories.toArray()) {
        if (!item.isString() || !QDir::isAbsolutePath(item.toString()))
            fail(QStringLiteral("AI 历史目录记录无效。"));
        result.append(item.toString());
    }
    return result;
}

void requestDisposition(File& file)
{
    if (!file) return;
    FILE_DISPOSITION_INFO disposition{TRUE};
    if (!SetFileInformationByHandle(file.get(), FileDispositionInfo, &disposition, sizeof(disposition)))
        fail(QStringLiteral("无法完成 AI 数据删除。请检查文件权限后重试。"));
    file.reset();
}

bool isHistoryDatabase(const File& file, const QString& path)
{
    const auto header = readBytes(file, 100, path);
    // SQLite database header: application_id is the big-endian field at bytes 68–71.
    return header.size() == 100 && header.startsWith(QByteArray("SQLite format 3\0", 16)) &&
        qFromBigEndian<quint32>(header.constData() + 68) == historyApplicationId;
}

QStringList configuredDirectories(const QStringList& configurations)
{
    QStringList result;
    for (const auto& configuration : configurations) {
        if (configuration.trimmed().isEmpty()) continue;
        const auto document = QJsonDocument::fromJson(configuration.toUtf8());
        const auto directory = document.object().value("historyDir");
        if (!document.isObject() || (!directory.isUndefined() &&
            (!directory.isString() || !QDir::isAbsolutePath(directory.toString()))))
            fail(QStringLiteral("无法核验工作区中配置的 AI 历史目录。"));
        if (!directory.isUndefined()) result.append(directory.toString());
    }
    return result;
}

struct HistoryDirectory {
    QString path;
    bool managed = false;
};

void addHistoryDirectory(std::map<QString, HistoryDirectory>& directories, const QString& value, bool managed)
{
    const auto path = fixedDrivePath(value);
    const auto key = path.toCaseFolded();
    const auto [entry, inserted] = directories.try_emplace(key, HistoryDirectory{path, managed});
    if (!inserted && managed) entry->second.managed = true;
}

void addHistoryFiles(DirectoryPins& pins, const HistoryDirectory& history, std::vector<File>& files)
{
    if (!pins.hold(history.path)) return;
    const QDir directory(history.path);
    const auto path = directory.filePath(databaseName);
    auto database = openFile(path, false);
    if (database) {
        if (!isHistoryDatabase(database, path)) {
            if (history.managed) fail(QStringLiteral("无法核验 AI 历史数据库：%1").arg(path));
            return;
        }
        const auto original = information(database, path, false);
        database.reset();
        database = openFile(path, true);
        if (!database || !sameFile(original, information(database, path, false)) || !isHistoryDatabase(database, path))
            fail(QStringLiteral("AI 历史数据库在检查期间已改变：%1").arg(path));
    } else if (!history.managed) {
        return;
    }
    // Remove sidecars before removing the main file which proves external ownership.
    for (const auto name : {"history.sqlite3-journal", "history.sqlite3-wal", "history.sqlite3-shm"}) {
        if (auto file = openFile(directory.filePath(name), true)) files.push_back(std::move(file));
    }
    if (database) files.push_back(std::move(database));
}
}

bool registerSessionHistoryDirectory(const QString& appData, const QString& directory)
{
    try {
        const auto root = QDir(fixedDrivePath(appData)).filePath("loom-ai-session");
        const auto path = QDir::cleanPath(QDir::fromNativeSeparators(directory));
        if (!QDir::isAbsolutePath(path)) return false;
        // Default profile histories are found directly during uninstall.
        static const QRegularExpression profileHistory(QStringLiteral("\\A[0-9a-f]{64}/history\\z"));
        if (path.startsWith(root + '/', Qt::CaseInsensitive) && profileHistory.match(path.mid(root.size() + 1)).hasMatch())
            return true;
        DirectoryPins pins;
        if (!pins.hold(root) && (!QDir().mkpath(root) || !pins.hold(root))) return false;
        QLockFile lock(QDir(root).filePath("history-locations.lock"));
        if (!lock.tryLock()) return false;
        const auto registry = QDir(root).filePath(registryName);
        auto current = openFile(registry, false);
        auto stored = readRegistry(current, registry);
        current.reset();
        if (stored.contains(path, Qt::CaseInsensitive)) return true;
        if (stored.size() >= maximumLocations) return false;
        stored.append(path);
        const auto bytes = QJsonDocument(QJsonObject{{"version", 1}, {"directories", QJsonArray::fromStringList(stored)}})
            .toJson(QJsonDocument::Compact);
        if (bytes.size() > maximumRegistryBytes) return false;
        QSaveFile output(registry);
        return output.open(QIODevice::WriteOnly) && output.write(bytes) == bytes.size() && output.commit();
    } catch (const std::runtime_error&) {
        return false;
    }
}

plugin_runtime::Result<void> deleteSessionLocalData(const QString& appData, const QStringList& configurations)
{
    using Result = plugin_runtime::Result<void>;
    try {
        const QDir root(QDir(fixedDrivePath(appData)).filePath("loom-ai-session"));
        DirectoryPins pins;
        std::unique_ptr<QLockFile> lock;
        std::map<QString, HistoryDirectory> directories;
        std::vector<File> markers;
        if (pins.hold(fixedDrivePath(appData))) {
            auto settings = openFile(QDir(appData).filePath("loom-ai-session.json"), true);
            if (settings) markers.push_back(std::move(settings));
        }
        for (const auto& path : configuredDirectories(configurations)) addHistoryDirectory(directories, path, false);
        if (pins.hold(root.absolutePath())) {
            lock = std::make_unique<QLockFile>(root.filePath("history-locations.lock"));
            if (!lock->tryLock()) fail(QStringLiteral("AI 历史目录正在使用，请稍后重试。"));
            const auto registryPath = root.filePath(registryName);
            auto registry = openFile(registryPath, true);
            for (const auto& path : readRegistry(registry, registryPath)) addHistoryDirectory(directories, path, false);
            if (registry) markers.push_back(std::move(registry));

            static const QRegularExpression profile(QStringLiteral("\\A[0-9a-f]{64}\\z"));
            for (const auto& entry : root.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System)) {
                if (!profile.match(entry.fileName()).hasMatch()) continue;
                if (directories.size() >= maximumLocations) fail(QStringLiteral("AI 历史目录数量超过处理上限。"));
                const QDir location(entry.absoluteFilePath());
                if (!pins.hold(location.absolutePath())) continue;
                addHistoryDirectory(directories, location.filePath("history"), true);
                const auto path = location.filePath("history-location.ini");
                auto choice = openFile(path, false);
                if (!choice) continue;
                const auto index = information(choice, path, false);
                if (index.nFileSizeHigh || index.nFileSizeLow > maximumRegistryBytes)
                    fail(QStringLiteral("AI 历史目录设置过大。"));
                QString external;
                {
                    const QSettings settings(path, QSettings::IniFormat);
                    external = settings.value("directory").toString();
                    if (settings.status() != QSettings::NoError) fail(QStringLiteral("无法读取 AI 历史目录设置。"));
                }
                choice.reset();
                choice = openFile(path, true);
                if (!choice || !sameFile(index, information(choice, path, false)))
                    fail(QStringLiteral("AI 历史目录设置在检查期间已改变。"));
                if (!external.isEmpty()) addHistoryDirectory(directories, external, false);
                markers.push_back(std::move(choice));
            }
        }

        std::vector<File> files;
        for (const auto& entry : directories) addHistoryFiles(pins, entry.second, files);
        for (auto& file : files) requestDisposition(file);
        // Keep discovery metadata until the history cleanup succeeded.
        for (auto& file : markers) requestDisposition(file);
        return Result::success();
    } catch (const std::runtime_error& error) {
        return Result::failure(plugin_runtime::makeError(plugin_runtime::ErrorCode::ConfigIo, error.what()));
    }
}

} // namespace loom_ai
