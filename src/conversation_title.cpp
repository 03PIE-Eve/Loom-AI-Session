#include "session_service.hpp"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QSaveFile>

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
    return pr::failedTask(pr::makeError(pr::ErrorCode::ConfigIo, "Cannot save title generation preference"));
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
    if (retiring() || !QDir::isAbsolutePath(profile_) || !QDir().mkpath(profile_)) return settingsFailure();
    // Revoke in-flight requests immediately, including when persisting the
    // preference fails. Re-enabling must never revive an older request.
    if (!enabled) {
        titlePermission_.requestCancel();
        titlePermission_ = pr::CancellationSource{};
        autoTitle_ = false;
    }
    const auto path = settingsPath(profile_);
    QLockFile lock(path + ".lock");
    if (!lock.tryLock()) return settingsFailure();
    auto settings = readSettings(path);
    if (!settings) return settingsFailure();
    auto profiles = settings->value("autoTitle").toObject();
    if (enabled) profiles.insert(ownerKey(location_), true);
    else profiles.remove(ownerKey(location_));
    settings->insert("autoTitle", profiles);
    const auto bytes = QJsonDocument(*settings).toJson(QJsonDocument::Compact);
    QSaveFile file(path);
    if (bytes.size() > 1024 * 1024 || !file.open(QIODevice::WriteOnly) ||
        file.write(bytes) != bytes.size() || !file.commit()) return settingsFailure();
    autoTitle_ = enabled;
    return pr::completedTask();
}

void SessionService::requestTitle(HistoryAdmission admission, ModelRoute route, QString prompt,
                                  pr::CancellationToken permission)
{
    if (retiring() || switching_ || !autoTitle_ || permission.isCancellationRequested() || !authorized(route)) return;
    GatewayRequest request{route, {{"user", prompt}}, permission};
    request.output = GatewayOutput::ConversationTitle;
    auto title = std::make_shared<QString>();
    ++pending_; // The public answer is already committed. Drain the auxiliary call on retirement.
    auto task = gateway_.invoke([this, request = std::move(request), title](GatewayPort& gateway) mutable {
        if (retiring() || request.cancel.isCancellationRequested())
            return pr::failedTask(pr::makeError(pr::ErrorCode::OperationCancelled, "Title permission revoked"));
        auto response = gateway.generate(std::move(request), {});
        return response.thenOn(scheduler_, [title](const pr::Result<GatewayReply>& result) {
            if (result.hasValue() && !result.value().cancelled && result.value().toolCalls.isEmpty())
                *title = result.value().text;
        });
    });
    task.thenOn(scheduler_, [this, admission, route, permission, title](const pr::Result<void>& status) {
        if (!retiring() && !switching_ && !permission.isCancellationRequested()) {
            const auto verified = status.hasValue() && autoTitle_ && authorized(route) ? *title : QString{};
            onDisk([this, admission, route, permission, verified](HistoryLane::Storage& db) -> HistoryLane::Delivered {
                if (!db->applyFirstTurnTitle(admission, route.model, route.endpoint, verified,
                                              [&] { return permission.isCancellationRequested(); })) return {};
                return [this, state = catalog_.read(*db)] { replace(state); };
            }, [](const QString&) { qWarning("Session title was not applied"); });
        }
        --pending_;
        closeWhenIdle();
    });
}
}
