#pragma once
#include "model_usage.hpp"
#include <loom_ai/gateway.hpp>
#include <loom_ai/ports.hpp>
#include <QHash>
#include <QSet>
#include <optional>

namespace loom_ai {

// One admitted run, owned by Session on the application thread. Never exposed
// over the service boundary. A material ticket is scoped to one wire call.
struct AgentScope {
    ports::GatewayRequest baseline;
    QVector<ports::Material> materials;
    QVector<ports::ToolDescription> tools;
    ModelUsage usage;
    bool calling = false;

    bool accepts(const ports::ModelStep&) const;
    bool record(const ports::ModelStep&, const ports::ModelReply&, qint64 inputTokens, qint64 outputTokens);
    bool finalReply(const ports::AgentReply&) const;
    QString reserve(const QString& action, const ports::Material& metadata);
    QString approval(const QString& action) const;
    bool decide(const QString& action, bool allow);
    std::optional<ports::Material> checkout(const QString& action, const QString& ticket);
    void discard(const QString& action, const QString& ticket);

private:
    struct Read { QString id, wire, ticket; bool approved = false; };
    const ports::Material* material(const QString& id) const;
    QHash<QString, Read> reads_;
    QSet<QString> used_, reserved_, checked_, references_;
    QJsonArray prefix_, calls_;
    QString finalText_;
    bool completed_ = false;
};
}
