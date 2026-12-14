#pragma once
#include "history_store.hpp"
#include <loom_ai/retry_session.hpp>
#include <loom_ai/skill_routing.hpp>

namespace loom_ai {
// Private identity for one visible offer. Keep attachment metadata only.
// The HistoryLane reloads the canonical bytes when the user confirms.
struct RetryRecord {
    ports::RetryOffer offer;
    QString historyId, workspaceId, taskId, status, prompt;
    QString materialId, mimeType;
    QByteArray attachmentDigest;
    QVector<ports::SkillRouteChoice> choices;
    QVector<ports::ToolDescription> tools;
};

QVector<RetryRecord> retryRecordsFor(const QString& history, const QString& session,
                                    const QString& workspace, const QVector<HistoryTurn>& turns);
struct AgentScope;
void restoreRetry(HistoryStore&, const RetryRecord&, HistorySubmission&, ports::GatewayRequest&, AgentScope*);
}
