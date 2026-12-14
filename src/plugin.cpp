#include "session_service.hpp"
#include "local_data_uninstall.hpp"
#include <plugin_runtime/module/qt_plugin.hpp>
#include <QCoreApplication>
#include <QDir>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>

namespace pr = plugin_runtime;

class SessionInstance final : public QObject, public pr::module::IQtInstanceV1 {
    Q_OBJECT
    Q_INTERFACES(plugin_runtime::module::IQtInstanceV1)
public:
    pr::Task<void> activate(pr::Context context) override
    {
        const auto bytes = QByteArray::fromStdString(context.config());
        const auto config = bytes.trimmed().isEmpty() ? QJsonDocument(QJsonObject{}) : QJsonDocument::fromJson(bytes);
        const auto directory = config.object().value("historyDir");
        if (!config.isObject() || (!directory.isUndefined()
            && (!directory.isString() || !QDir::isAbsolutePath(directory.toString()))))
            return pr::failedTask(pr::makeError(pr::ErrorCode::ConfigInvalid, "historyDir must be an absolute directory"));
        const auto profile = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
        auto location = directory.isUndefined() ? loom_ai::defaultHistoryLocation(profile, QCoreApplication::arguments())
                                               : loom_ai::HistoryLocation{directory.toString(), {}};
        std::shared_ptr<loom_ai::RunDiagnostics> diagnostics;
#ifdef LOOM_AI_SESSION_HAS_OUTPUT
        diagnostics = loom_ai::attachDiagnosticOutput(context);
#endif
        return loom_ai::activateSession(std::move(context), std::move(location), profile, std::move(diagnostics));
    }
};

class SessionFactory final : public QObject, public pr::module::IQtPluginV1, public pr::module::IQtPluginDataUninstallV1 {
    Q_OBJECT
    Q_PLUGIN_METADATA(IID "org.pluginruntime.IQtPluginV1/1.0" FILE "plugin_runtime_plugin_metadata.json")
    Q_INTERFACES(plugin_runtime::module::IQtPluginV1 plugin_runtime::module::IQtPluginDataUninstallV1)
public:
    QStringList pluginIds() const override { return {QStringLiteral(PLUGIN_RUNTIME_QT_UI_PLUGIN_ID)}; }
    QObject* create(const QString& id) override
    { return id == QStringLiteral(PLUGIN_RUNTIME_QT_UI_PLUGIN_ID) ? new SessionInstance : nullptr; }
    pr::Result<void> deleteLocalData(const QString& pluginId, const QStringList& configurations) override
    {
        if (pluginId != QStringLiteral(PLUGIN_RUNTIME_QT_UI_PLUGIN_ID))
            return pr::Result<void>::failure(pr::makeError(pr::ErrorCode::ConfigInvalid, "Wrong plugin ID for Session data removal"));
        return loom_ai::deleteSessionLocalData(
            QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation), configurations);
    }
};
#include "plugin.moc"
