#include "session_service.hpp"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QSaveFile>
#include <QUrl>

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;

namespace {
QString settingsPath(const QString& profile)
{
    return QDir(profile).filePath("loom-ai-session.json");
}

QString ownerKey(const HistoryLocation& location)
{
    const auto identity = location.choiceFile.isEmpty() ? location.directory : location.choiceFile;
    return QString::fromLatin1(QCryptographicHash::hash(QDir::cleanPath(identity).toCaseFolded().toUtf8(),
                                                        QCryptographicHash::Sha256).toHex());
}

std::optional<QJsonObject> readSettings(const QString& path)
{
    QFile file(path);
    if (!file.exists()) return QJsonObject{};
    if (QFileInfo(file).isSymLink() || !file.open(QIODevice::ReadOnly) || file.size() > 1024 * 1024) return {};
    const auto document = QJsonDocument::fromJson(file.readAll());
    if (!document.isObject()) return {};
    return document.object();
}

Task settingsFailure()
{
    return pr::failedTask(pr::makeError(pr::ErrorCode::ConfigIo, "无法保存会话设置。"));
}

bool writePreference(const QString& profile, const QString& group, const QString& key, QJsonValue value)
{
    if (!QDir::isAbsolutePath(profile) || !QDir().mkpath(profile) || key.isEmpty()) return false;
    const auto path = settingsPath(profile);
    QLockFile lock(path + ".lock");
    if (!lock.tryLock()) return false;
    auto settings = readSettings(path);
    if (!settings) return false;
    auto profiles = settings->value(group).toObject();
    if (value.isNull()) profiles.remove(key);
    else profiles.insert(key, value);
    settings->insert(group, profiles);
    const auto bytes = QJsonDocument(*settings).toJson(QJsonDocument::Compact);
    QSaveFile file(path);
    return bytes.size() <= 1024 * 1024 && file.open(QIODevice::WriteOnly) &&
           file.write(bytes) == bytes.size() && file.commit();
}

bool localChat(const ModelRoute& route)
{
    return localModelRouteValid({"vllm", route.model, route.endpoint}) &&
           QUrl(route.endpoint).path(QUrl::FullyEncoded) == "/v1/chat/completions";
}
}

void SessionService::loadTitlePolicy()
{
    if (!QDir::isAbsolutePath(profile_)) return;
    const auto settings = readSettings(settingsPath(profile_));
    autoTitle_ = settings && settings->value("autoTitle").toObject().value(ownerKey(location_)).toBool();
}

Task SessionService::setAutoTitle(bool enabled)
{
    if (retiring()) return settingsFailure();
    if (!enabled) {
        titlePermission_.requestCancel();
        titlePermission_ = pr::CancellationSource{};
        autoTitle_ = false;
    }
    if (!writePreference(profile_, "autoTitle", ownerKey(location_), enabled ? QJsonValue(true) : QJsonValue()))
        return settingsFailure();
    autoTitle_ = enabled;
    return pr::completedTask();
}

void SessionService::loadCompactionPolicy(const QString& history)
{
    flushCompactionRevocations();
    historyId_ = history;
    autoRoute_.reset();
    if (history.isEmpty() || revokedAuto_.contains(history) || !QDir::isAbsolutePath(profile_)) return;
    const auto settings = readSettings(settingsPath(profile_));
    if (!settings) return;
    const auto saved = settings->value("autoCompaction").toObject().value(history).toObject();
    ModelRoute route{saved.value("model").toString(), saved.value("endpoint").toString()};
    if (!localChat(route)) return;
    autoRoute_ = route;
    // No credentials or runtime revision are persisted. Pin the actual
    // revision on activation, even if the UI is not currently mounted.
    gateway_.withService([this](GatewayPort& gateway) { observeCompactionRoute(gateway.current()); });
}

// Keep the grant revoked in memory if another instance is writing the
// shared file. Retry on status reads, history changes and shutdown.
void SessionService::flushCompactionRevocations() const
{
    for (auto it = revokedAuto_.begin(); it != revokedAuto_.end();) {
        if (!writePreference(profile_, "autoCompaction", *it, {})) break;
        it = revokedAuto_.erase(it);
    }
}

void SessionService::observeCompactionRoute(const ModelRoute& route) const
{
    if (!autoRoute_) return;
    if (autoRoute_->model == route.model && autoRoute_->endpoint == route.endpoint &&
        autoRevisions_.value(historyId_, route.revision) == route.revision) {
        autoRevisions_.insert(historyId_, route.revision);
        return;
    }
    if (admittingAutomatic_ && admission_) admission_->requestCancel();
    autoRoute_.reset();
    autoRevisions_.remove(historyId_);
    if (!writePreference(profile_, "autoCompaction", historyId_, {})) {
        revokedAuto_.insert(historyId_);
        qWarning("Session could not persist automatic compaction revocation");
    }
}

bool SessionService::automaticAvailable() const
{
    if (measured_) return measured_->withService([](MeasuredCompactionPort&) {}).hasValue();
    return strategy_ && strategy_->withService([](CompactionPort&) {}).hasValue();
}

AutoCompactionState SessionService::autoCompaction(ModelRoute route) const
{
    if (retiring() || switching_ || historyId_.isEmpty() || !authorized(route)) return {};
    flushCompactionRevocations();
    const bool supported = localChat(route) && automaticAvailable();
    // Keep a persisted grant visible and revocable while the strategy is disabled.
    return {historyId_, supported, autoRoute_.has_value()};
}

Task SessionService::setAutoCompaction(QString history, ModelRoute route, bool enabled)
{
    const auto state = autoCompaction(route);
    if (history.isEmpty() || history != state.historyId || (enabled && !state.supported))
        return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, "请重新确认历史库、压缩服务和本机模型。"));
    QJsonValue value;
    if (!enabled) {
        if (admittingAutomatic_ && admission_) admission_->requestCancel();
        autoRoute_.reset();
        autoRevisions_.remove(history);
        revokedAuto_.insert(history);
    } else value = QJsonObject{{"model", route.model}, {"endpoint", route.endpoint}};
    if (!writePreference(profile_, "autoCompaction", history, value)) return settingsFailure();
    revokedAuto_.remove(history);
    if (enabled) {
        autoRoute_ = route;
        autoRevisions_.insert(history, route.revision);
    }
    return pr::completedTask();
}
} // namespace loom_ai
