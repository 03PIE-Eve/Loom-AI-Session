#pragma once
#include "history_store.hpp"
#include <loom_ai/goal_session.hpp>
#include <QSet>

namespace loom_ai {
struct GoalState {
    HistoryGoal goal;
    HistoryGoalAdmission admitted;
    ports::ModelRoute route;
    bool control = false;
    bool cancelled = false;
    bool checking = false;
    int step = 1;
    std::optional<HistoryGoalSearchSelection> directory;
    std::optional<ports::GoalWorkspaceSearchInvocation> invocation;
    std::optional<HistoryGoalSearchResult> search;
    std::optional<ports::GoalControlCall> pending;
    std::optional<ports::GoalWorkspaceSearchCall> pendingSearch;
    std::optional<ports::GoalWorkspaceSearchStepReceipt> receipt;
    std::optional<ports::GoalControlCall> pause;
    std::optional<ports::GoalRoundReply> report;
    QSet<QString> issued;
    QJsonArray continuation;
    QJsonObject assistant;
    bool matches(const ports::GoalWorkspaceSearchRoundResult&) const;
    bool previous(const std::optional<ports::GoalWorkspaceSearchStepReceipt>&) const;
    void record(QString callId, QJsonObject assistantMessage, const QByteArray& body);
};
}
