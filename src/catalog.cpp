#include "session_service.hpp"
#include <QSet>
#include <algorithm>
#include <stdexcept>

namespace loom_ai {
using namespace ports;

SessionService::ViewState SessionService::Catalog::read(HistoryStore& store) const
{
    ViewState state;
    QSet<QString> matches;
    if (!filter.isEmpty()) {
        for (bool archived : {false, true})
            for (const auto& hit : store.searchMessages(filter, archived)) matches.insert(hit.conversationId);
    }
    for (const auto& workspace : store.workspaces())
        state.workspaces.append({workspace.id, workspace.name, workspace.rootPath, workspace.rootIdentity});
    state.selectedWorkspaceId = pendingWorkspace;
    for (const auto& conversation : store.catalogConversations()) {
        if (conversation.id == selection) state.selectedWorkspaceId = conversation.workspaceId;
        if (!filter.isEmpty() && !conversation.title.contains(filter, Qt::CaseInsensitive)
            && !matches.contains(conversation.id)) continue;
        state.sessions.append({conversation.id, conversation.title, conversation.workspaceId,
                               conversation.pinned, conversation.archived, conversation.sourceConversationId});
    }
    state.selectedId = selection;
    if (selection.isEmpty()) return state;
    if (const auto summary = store.activeSummary(selection)) state.active = summary->text;
    QHash<QString, int> positions;
    for (const auto& record : store.turns(selection)) {
        SessionTurn turn;
        turn.runId = record.runId;
        turn.prompt = record.prompt;
        turn.agent = record.mode == "agent";
        turn.presetId = record.presetId;
        turn.model = record.model;
        turn.endpoint = record.endpoint;
        if (!record.materials.isEmpty()) turn.materialName = record.materials.first().name;
        if (record.image) turn.materialName = record.image->name;
        turn.running = record.status == "running" || record.status == "cancelling";
        turn.cancelled = record.status == "cancelled" || record.status == "interrupted";
        if (record.status == "failed") turn.error = record.text;
        else turn.answer = record.text;
        if (record.status == "interrupted") turn.error = tr("上次运行已中断。");
        state.busy |= turn.running;
        positions.insert(turn.runId, state.turns.size());
        state.turns.append(turn);
    }
    if (const auto owner = store.conversation(selection)) {
        const auto record = store.userQuestion(selection, owner->archived, owner->workspaceId);
        if (record && !record->exchanges.isEmpty() && positions.contains(record->scope.runId) &&
            (record->state == HistoryUserQuestionState::Pending || record->state == HistoryUserQuestionState::Answered)) {
            state.turns[positions.value(record->scope.runId)].question = record->exchanges.last().batch;
            state.busy = true;
        }
    }
    for (const auto& event : store.eventsAfter(selection, 0)) {
        const int index = positions.value(event.runId, -1);
        if (index < 0) continue;
        auto& turn = state.turns[index];
        if (event.kind == "reference") turn.references.append(event.text);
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
