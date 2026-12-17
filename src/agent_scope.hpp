#pragma once
#include "model_usage.hpp"
#include "platform_scope.hpp"
#include "workspace_search_admission.hpp"
#include <loom_ai/gateway.hpp>
#include <loom_ai/ports.hpp>
#include <loom_ai/skill_routing.hpp>
#include <QHash>
#include <QSet>
#include <optional>

namespace loom_ai {

bool sameTools(const QVector<ports::ToolDescription>& expected, const QVector<ports::ToolDescription>& offered);

// One admitted run, owned by Session on the application thread. Never exposed
// over the service boundary. A material ticket is scoped to one wire call.
struct AgentScope {
    struct Prepared {
        QString id;
        int omitted = 0;
        ports::ModelStep step;
        ports::GatewayRequest request;
    };
    std::optional<Prepared> prepared;
    bool measured = false;
    int contextLimit = 0;
    ports::GatewayRequest baseline;
    QVector<ports::Material> materials;
    QVector<ports::ToolDescription> tools;
    ModelUsage usage;
    QString preset, selectedSkill;
    QVector<ports::SkillRouteChoice> choices;
    std::optional<QString> featureFinal;
    bool choiceMade = false, textConsumed = false;
    bool meter(qint64 inputTokens, qint64 outputTokens);
    std::shared_ptr<PlatformScope> platform;
    std::shared_ptr<WorkspaceSearchAdmission> search;
    struct SearchSkill {
        ports::ToolDescription tool;
        bool activated = false;
        plugin_runtime::CancellationToken lifetime;
    };
    std::shared_ptr<SearchSkill> searchSkill;
    ports::WorkspaceSearchScope directory;
    bool calling = false;
    bool workflowRead = false;
    // Filled on the history lane for a confirmed retry. No inherited live tickets.
    QSet<QString> earlierWorkflowRuns;
    QString approvedWorkflowRun;
    bool workflowChecked() const { return workflowRead && checked_.contains("workflow-read"); }
    const QJsonArray& issuedCalls() const { return calls_; }
    void issueGoalSearch(QJsonArray calls) { calls_ = std::move(calls); }
    bool followup() const { return !calls_.isEmpty(); }

    bool accepts(const ports::ModelStep&) const;
    bool record(const ports::ModelStep&, const ports::ModelReply&, qint64 inputTokens, qint64 outputTokens);
    bool finalReply(const ports::AgentReply&) const;
    QString reserve(const QString& action, const ports::Material& metadata);
    QString approval(const QString& action) const;
    bool decide(const QString& action, bool allow, bool retainOriginal = false);
    std::optional<ports::Material> checkout(const QString& action, const QString& ticket);
    void discard(const QString& action, const QString& ticket);

private:
    struct Read { QString id, wire, ticket; bool approved = false; };
    const ports::Material* material(const QString& id) const;
    QHash<QString, Read> reads_;
    QSet<QString> issued_, used_, reserved_, checked_, references_;
    QJsonArray prefix_, calls_;
    QString finalText_;
    bool completed_ = false;
};
}
