#pragma once
#include "history/history_store.hpp"
#include <loom_ai/workspace_search_tool.hpp>
#include <loom_ai/platform_tools.hpp>
#include <loom_ai/workspace_search_skill.hpp>
#include <algorithm>

namespace loom_ai {
// A public answer may itself quote earlier sensitive material. Bind consent to
// the whole ordered public transcript and summary, never to a reusable setting.
inline QByteArray historyApprovalFor(const QString& id, const QVector<HistoryTurn>& turns,
                                     const std::optional<HistorySummary>& summary)
{
    if (std::none_of(turns.cbegin(), turns.cend(), [](const HistoryTurn& turn) {
            return turn.status == "completed" && (turn.image || !turn.materials.isEmpty() ||
                turn.hasWorkspaceReadArtifact || turn.presetId == ports::platformPreset ||
                turn.presetId == ports::workspaceSearchPreset ||
                ports::isWorkspaceSearchSkillPreset(turn.presetId));
        })) return {};
    QVector<ContextSummaryTurn> text;
    for (const auto& turn : turns)
        if (turn.status == "completed") text.append({turn.runId, turn.prompt, turn.text});
    auto scope = contextSummaryDigest(id, text);
    if (summary) {
        scope += QJsonDocument(QJsonArray{summary->endRunId, summary->text,
                                          summary->model, summary->endpoint}).toJson(QJsonDocument::Compact);
    }
    return QCryptographicHash::hash(scope, QCryptographicHash::Sha256).toHex();
}
} // namespace loom_ai
