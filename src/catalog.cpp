#include <loom_ai/platform_tools.hpp>
#include "session_service.hpp"
#include "history_scope.hpp"
#include "workspace_review_metadata.hpp"
#include <QSet>
#include <algorithm>
#include <stdexcept>

namespace loom_ai {
using namespace ports;

namespace {
std::optional<QuestionHistoryStatus> historyStatus(HistoryUserQuestionState state, bool submitted)
{
    if (submitted) return QuestionHistoryStatus::Answered;
    switch (state) {
    case HistoryUserQuestionState::Cancelled: return QuestionHistoryStatus::Cancelled;
    case HistoryUserQuestionState::Interrupted: return QuestionHistoryStatus::Interrupted;
    case HistoryUserQuestionState::Failed: return QuestionHistoryStatus::Failed;
    case HistoryUserQuestionState::Expired: return QuestionHistoryStatus::Expired;
    default: return {};
    }
}
} // namespace

SessionService::ViewState SessionService::Catalog::read(HistoryStore& store) const
{
    ViewState state;
    state.details.historyId = store.reminderScope();
    state.details.sessionId = state.workflows.sessionId = selection;
    QSet<QString> matches;
    if (!filter.isEmpty()) {
        for (bool archived : {false, true})
            for (const auto& hit : store.searchMessages(filter, archived)) matches.insert(hit.conversationId);
    }
    for (const auto& workspace : store.workspaces())
        state.workspaces.append({workspace.id, workspace.name, workspace.rootPath, workspace.rootIdentity});
    state.selectedWorkspaceId = pendingWorkspace;
    for (const auto& conversation : store.catalogConversations()) {
        state.details.catalog.append({conversation.id, conversation.title, conversation.workspaceId,
                                      conversation.pinned, conversation.archived, conversation.sourceConversationId});
        if (conversation.id == selection) state.selectedWorkspaceId = conversation.workspaceId;
        if (!filter.isEmpty() && !conversation.title.contains(filter, Qt::CaseInsensitive)
            && !matches.contains(conversation.id)) continue;
        state.sessions.append(state.details.catalog.last());
    }
    state.selectedId = selection;
    if (selection.isEmpty()) return state;
    state.goal = store.goal(selection);
    const auto summary = store.activeSummary(selection);
    if (summary) state.active = summary->text;
    const auto turns = store.turns(selection);
    state.historyApproval = historyApprovalFor(selection, turns, summary);
    QHash<QString, int> positions;
    for (const auto& record : turns) {
        SessionTurn turn;
        turn.runId = record.runId;
        turn.prompt = record.prompt;
        turn.agent = record.mode == "agent";
        turn.presetId = record.presetId;
        turn.model = record.model;
        turn.endpoint = record.endpoint;
        if (!record.materials.isEmpty()) turn.materialName = record.materials.first().name;
        if (record.image) turn.materialName = record.image->name;
        if (record.image) state.details.imageNames.insert(turn.runId, record.image->name);
        if (record.hasWorkspaceReadArtifact) state.readArtifacts.append(turn.runId);
        turn.running = record.status == "running" || record.status == "cancelling";
        turn.cancelled = record.status == "cancelled" || record.status == "interrupted";
        if (record.status == "failed") turn.error = record.text.trimmed().isEmpty() ? tr("本轮执行失败。") : record.text;
        else turn.answer = record.text;
        if (record.status == "interrupted") turn.error = record.presetId == ports::platformPreset
            ? tr("平台操作已中断，请核实业务结果。系统不会自动重试。") : tr("上次运行已中断。");
        state.busy |= turn.running;
        positions.insert(turn.runId, state.turns.size());
        state.turns.append(turn);
    }
    if (const auto owner = store.conversation(selection)) {
        state.archived = owner->archived;
        state.review = store.planReview(selection, owner->archived, owner->workspaceId);
        auto& info = state.details;
        const auto stats = store.statistics(selection);
        info.tasks = stats.tasks;
        info.runs = stats.runs;
        info.completedRuns = stats.completedRuns;
        info.inputTokens = stats.usage.inputTokens;
        info.outputTokens = stats.usage.outputTokens;
        info.completedCalls = stats.usage.completedCalls;
        info.reportedCalls = stats.usage.reportedCalls;
        for (const auto& review : store.delegatedReviews(selection))
            info.reports.append({review.runId, review.childId, "delegated-review", review.prompt, review.report,
                                 review.model, "completed", {}});
        for (const auto& link : store.teamResultLinks(selection, owner->archived, owner->workspaceId)) {
            const auto report = store.teamRoleResult(selection, link.runId, link.childId, owner->archived, owner->workspaceId);
            if (report) info.reports.append({link.runId, link.childId, teamTextRoleId(report->role), report->prompt,
                                             report->report, report->model, report->status, report->error});
        }
        const auto running = std::find_if(state.turns.crbegin(), state.turns.crend(), [](const SessionTurn& turn) {
            return turn.running && turn.agent && turn.presetId == "team-text";
        });
        if (running != state.turns.crend()) {
            auto team = store.teamBoardRun(selection, running->runId, owner->archived, owner->workspaceId);
            if (team && team->live) state.liveTeam = std::move(team);
        }
        for (const auto& item : store.workflows(selection, owner->archived, owner->workspaceId)) {
            if (!item.revoked) state.workflows.workflows.append(item.snapshot);
        }
        auto& history = state.questionHistory;
        history = {info.historyId, selection, owner->workspaceId, owner->archived, {}};
        const auto records = store.userQuestions(selection, owner->archived, owner->workspaceId);
        for (const auto& record : records) {
            if (record.exchanges.isEmpty() || !positions.contains(record.scope.runId)) continue;
            // Only the newest validated record can own the live prompt.
            if (&record == &records.first() && (record.state == HistoryUserQuestionState::Pending ||
                                                record.state == HistoryUserQuestionState::Answered)) {
                state.turns[positions.value(record.scope.runId)].question = record.exchanges.last().batch;
                state.busy = true;
            }
            for (auto it = record.exchanges.crbegin(); it != record.exchanges.crend(); ++it) {
                const auto status = historyStatus(record.state, it->submission.has_value());
                if (status) history.items.append({it->batch, it->submission, *status});
            }
        }
    }
    if (!state.busy && !state.archived)
        state.retryRecords = retryRecordsFor(state.details.historyId, selection, state.selectedWorkspaceId, turns);
    QHash<QString, int> reviewPositions;
    for (const auto& event : store.eventsAfter(selection, 0)) {
        const int index = positions.value(event.runId, -1);
        if (index < 0) continue;
        auto& turn = state.turns[index];
        if (event.kind == "reference") turn.references.append(event.text);
        else if (event.kind == "workspace_review_requested" && event.updateId.isEmpty() && !turn.running &&
                 !reviewPositions.contains(event.runId)) {
            // An interrupted process can leave just the owner request.
            reviewPositions.insert(event.runId, state.fileReviews.size());
            state.fileReviews.append({state.details.historyId, selection, event.runId,
                                      QStringLiteral(R"({"files":[],"state":"unavailable"})")});
        } else if (event.kind == "workspace_review" && event.updateId.isEmpty() && reviewPositions.contains(event.runId) &&
                   turns.at(index).status == "completed") {
            const auto value = compactWorkspaceReviewMetadata(event.text);
            if (!value.isEmpty()) state.fileReviews[reviewPositions.value(event.runId)].metadata = value;
        }
        else if (event.kind == "workspace_search_result") {
            const auto record = store.workspaceSearchRecord(selection, event.runId);
            if (record) {
                turn.searchMetadata = record->metadata;
                turn.hasSearchArtifact = record->artifact.has_value();
            }
        }
        else if (event.kind == "model_usage") {
            const auto usage = QJsonDocument::fromJson(event.text.toUtf8()).object();
            turn.inputTokens = usage.value("inputTokens").toVariant().toLongLong();
            turn.outputTokens = usage.value("outputTokens").toVariant().toLongLong();
        } else if (!event.updateId.isEmpty()) turn.events.append({event.updateId, event.kind, event.text, event.planStepChecked});
    }
    // References are committed with the terminal event. Publish only names,
    // immutable identities and digests, never the bytes of a saved attachment.
    for (const auto& record : turns) {
        if (record.materials.isEmpty()) continue;
        const auto& turn = state.turns.at(positions.value(record.runId));
        for (const auto& material : record.materials) {
            if (!material.allowModelSend || material.approvedEndpoint != record.endpoint ||
                material.materialId.isEmpty() || material.name.isEmpty() || material.sha256.size() != 64 ||
                material.content.size() > 4 * 1024 * 1024) continue;
            state.materialReferences.append({state.details.historyId, selection, record.runId,
                material.materialId, material.name, material.sha256, turn.references.contains(material.materialId)});
        }
    }
    return state;
}

void SessionService::Catalog::apply(HistoryStore& store, const SessionCommand& command)
{
    const auto& id = command.sessionId;
    switch (command.action) {
    case SessionAction::Select:
        if (!id.isEmpty() && !store.conversation(id)) throw std::runtime_error("Unknown conversation");
        if (id.isEmpty() && !command.value.isEmpty()) {
            const auto workspaces = store.workspaces();
            if (std::none_of(workspaces.cbegin(), workspaces.cend(), [&](const HistoryWorkspace& item) {
                    return item.id == command.value;
                })) throw std::runtime_error("Unknown workspace");
        }
        pendingWorkspace = id.isEmpty() ? command.value : QString();
        selection = id;
        break;
    case SessionAction::Rename: store.renameConversation(id, command.value); break;
    case SessionAction::Pin: case SessionAction::Unpin:
        store.setPinned(id, command.action == SessionAction::Pin);
        break;
    case SessionAction::Archive: case SessionAction::Restore:
        store.setArchived(id, command.action == SessionAction::Archive);
        if (id == selection) selection.clear();
        break;
    case SessionAction::Search: filter = command.value.trimmed(); break;
    case SessionAction::Branch: {
        const auto turns = store.turns(id);
        if (std::none_of(turns.cbegin(), turns.cend(), [&](const HistoryTurn& turn) {
                return turn.runId == command.value && turn.status == "completed";
            })) throw std::runtime_error("Branch source must be a completed turn in this conversation");
        selection = store.branchFrom(command.value);
        filter.clear();
        break;
    }
    case SessionAction::CreateWorkspace:
        pendingWorkspace = store.createWorkspace(command.value);
        selection.clear();
        filter.clear();
        break;
    case SessionAction::RenameWorkspace: store.renameWorkspace(id, command.value); break;
    case SessionAction::RemoveWorkspace:
        store.removeWorkspace(id);
        if (pendingWorkspace == id) pendingWorkspace.clear();
        break;
    case SessionAction::Move: store.moveConversation(id, command.value); break;
    case SessionAction::OpenHistory: throw std::runtime_error("Directory changes require exclusive access");
    default: throw std::runtime_error("Unsupported session command");
    }
}
}
