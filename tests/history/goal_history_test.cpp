#include "history_store.hpp"
#include "schema_fixture.hpp"
#include "../../src/context_scope.hpp"
#include <QCryptographicHash>
#include <QDir>
#include <QJsonObject>
#include <QTemporaryDir>
#include <sqlite3.h>
#include <iostream>
#include <stdexcept>

using namespace loom_ai;
using ports::GoalDisposition;

namespace {
const QString provider = QStringLiteral("openai-compatible");
const QString model = QStringLiteral("synthetic-model");
const QString endpoint = QStringLiteral("http://127.0.0.1:8000/v1/chat/completions");
const QString alternate = QStringLiteral("http://127.0.0.1:8001/v1/chat/completions");

void check(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

template<class Work> void rejected(Work execute, const char* message)
{
    try { execute(); }
    catch (const std::runtime_error&) { return; }
    throw std::runtime_error(message);
}

HistoryAdmission ordinary(HistoryStore& store, const QString& conversation, const QString& key)
{
    return store.submit({conversation, key, QStringLiteral("Ordinary conversation prompt"), provider, model, endpoint});
}

HistoryGoalAdmission run(HistoryStore& store, const HistoryGoal& goal, bool resume = false, const QString& url = endpoint)
{
    return store.submitGoalRound(goal, provider, model, url, resume);
}

bool complete(HistoryStore& store, const HistoryGoalAdmission& admission, const QString& report, GoalDisposition disposition)
{
    return store.finishGoalControlRound(admission.controlScope, HistoryOutcome::Completed, report, disposition);
}

void roundTransactionsAndIsolation()
{
    QTemporaryDir dir;
    check(dir.isValid(), "Goal test directory unavailable");
    HistoryStore store(dir.path());
    const auto workspace = store.createWorkspace("Goal workspace");
    const auto goal = store.createGoal({}, "  Scoped text goal  ", 2, workspace);
    check(store.conversation(goal.conversationId)->workspaceId == workspace && goal.id.size() == 36 &&
          goal.revision == 1 && goal.objective == "Scoped text goal" && goal.status == HistoryGoalStatus::Paused,
          "Creating a goal for a new conversation did not initialize durable scope");
    rejected([&] { store.createGoal(goal.conversationId, "Replace it", 2); }, "Creation silently replaced an existing goal");
    rejected([&] { store.createGoal({}, QString(8193, 'x'), 2, workspace); }, "Over-limit objective accepted");
    rejected([&] { run(store, goal); }, "Unconfirmed goal was admitted");
    const auto normal = ordinary(store, goal.conversationId, "normal");
    rejected([&] { run(store, goal, true); }, "Goal admitted while ordinary work was running");
    check(store.turns(goal.conversationId).size() == 1 && store.goal(goal.conversationId)->admittedRounds == 0,
          "Rejected admission left a run or charge");
    store.finish(normal.runId, normal.attemptId, HistoryOutcome::Completed, "Ordinary reply");
    const auto neighbor = store.createConversation("Outside goal conversation", workspace);
    const auto neighborQuestion = ordinary(store, neighbor, "newer prompt");
    check(store.finish(neighborQuestion.runId, neighborQuestion.attemptId, HistoryOutcome::Completed, "Outside reply"),
          "Could not settle neighbor question");

    auto substitutedObjective = goal;
    substitutedObjective.objective = "Unexpected text for the same revision";
    rejected([&] { run(store, substitutedObjective, true); }, "Admission accepted an altered objective");

    const auto first = run(store, goal, true);
    check(store.searchConversations({}, false, workspace).front().id == neighbor,
          "Goal round displaced the latest user question");
    check(first.round.runId == first.admission.runId && first.round.number == 1 && first.round.goalId == goal.id &&
          first.previousReports.isEmpty() && store.goal(goal.conversationId)->activeRunId == first.round.runId,
          "First work round did not acquire its own durable identity");
    check(!store.finish(first.round.runId, first.admission.attemptId, HistoryOutcome::Completed, "Ordinary finish"),
          "Ordinary settlement bypassed goal validation");
    rejected([&] { store.retry(first.admission.taskId, "retry-as-chat"); }, "Ordinary retry replayed a goal task");
    auto wrongRound = first.controlScope;
    ++wrongRound.round.number;
    check(!store.finishGoalControlRound(wrongRound, HistoryOutcome::Completed, "Wrong round", GoalDisposition::Complete),
          "A different round number finalized the run");
    ModelUsage invalidUsage;
    invalidUsage.reportedCalls = 1;
    rejected([&] {
        store.finishGoalControlRound(first.controlScope, HistoryOutcome::Completed,
                                     "Rollback on invalid usage", GoalDisposition::Continue, invalidUsage);
    }, "Invalid usage accepted");
    check(store.goal(goal.conversationId)->status == HistoryGoalStatus::Running && store.turns(goal.conversationId).last().status == "running",
          "Failure to write usage partially finalized the goal");
    check(complete(store, first, "Private draft", GoalDisposition::Continue), "Goal report did not settle");
    check(!complete(store, first, "Late duplicate", GoalDisposition::Complete), "A duplicate report changed a settled run");
    const auto ready = *store.goal(goal.conversationId);
    check(ready.status == HistoryGoalStatus::Ready && ready.activeRunId.isEmpty() && ready.admittedRounds == 1,
          "Continuable goal failed to release the first run");
    rejected([&] { run(store, ready, false, alternate); }, "Automatic admission switched the approved endpoint");
    const auto second = run(store, ready);
    check(second.round.number == 2 && second.previousReports.size() == 1 && second.previousReports.front() == "Private draft",
          "A subsequent round lost its approved report");
    check(complete(store, second, "Revised draft", GoalDisposition::Continue), "Second goal settlement failed");
    const auto exhausted = *store.goal(goal.conversationId);
    check(exhausted.status == HistoryGoalStatus::Blocked && exhausted.statusDetail == "round_limit" && exhausted.admittedRounds == 2,
          "Goal continued after exhausting its round budget");
    rejected([&] { run(store, exhausted, true); }, "Resume bypassed the round limit");

    const auto nextChat = ordinary(store, goal.conversationId, "later-question");
    store.finish(nextChat.runId, nextChat.attemptId, HistoryOutcome::Completed, "Second ordinary reply");
    const auto transcript = store.turns(goal.conversationId);
    const auto context = store.turns(goal.conversationId, HistoryTurnScope::OrdinaryContext);
    check(transcript.size() == 4 && transcript[1].text == "Private draft" && context.size() == 2 && context[0].runId == normal.runId,
          "Goal report exposed to ordinary context or absent from visible transcript");
    const auto digest = contextSummaryDigest(goal.conversationId, {{normal.runId, context[0].prompt, context[0].text},
                                                                   {nextChat.runId, context[1].prompt, context[1].text}});
    store.applySummary({goal.conversationId, nextChat.runId, "Verified context summary", endpoint, model, digest});
    rejected([&] { store.applySummary({goal.conversationId, second.round.runId, "Private", endpoint, model, digest}); },
             "Goal work became selectable as ordinary summary context");
    const auto branch = store.branchFrom(second.round.runId);
    check(!store.goal(branch) && store.turns(branch).size() == 3 && store.turns(branch, HistoryTurnScope::OrdinaryContext).size() == 1,
          "Branch inherited an active goal or exposed copied goal context");
}

void revisionAndEndpointChanges()
{
    QTemporaryDir dir;
    check(dir.isValid(), "Goal test directory unavailable");
    HistoryStore store(dir.path());
    const auto goal = store.createGoal({}, "Initial objective", 4);
    const auto first = run(store, goal, true);
    check(complete(store, first, "Report under initial endpoint", GoalDisposition::Continue), "Initial report failed");
    check(store.pauseGoal(*store.goal(goal.conversationId)), "Could not disarm the run");
    const auto second = run(store, *store.goal(goal.conversationId), true, alternate);
    check(second.previousReports.isEmpty(), "Report crossed an endpoint boundary");
    const auto replacement = store.editGoal(*store.goal(goal.conversationId), "Replacement objective", 2);
    check(replacement.revision == 2 && replacement.admittedRounds == 0 && replacement.status == HistoryGoalStatus::Paused,
          "Editing did not create a new disarmed revision");
    check(!store.pauseGoal(goal) && !store.clearGoal(goal), "Old revision deleted or paused the replacement");
    check(complete(store, second, "Revoked late result", GoalDisposition::Complete) &&
          store.turns(goal.conversationId).last().status == "cancelled" && store.turns(goal.conversationId).last().text.isEmpty(),
          "Revoked result was saved to the transcript");
    const auto third = run(store, replacement, true);
    check(third.round.number == 1 && third.round.revision == 2 && third.previousReports.isEmpty(),
          "New revision inherited previous reports or budget");
    check(store.clearGoal(replacement) && !store.goal(goal.conversationId), "Failed to clear the current goal");
    check(complete(store, third, "Revoked after deletion", GoalDisposition::Complete) && !store.goal(goal.conversationId),
          "Cleared goal revived after a later result");
    check(store.turns(goal.conversationId).last().text.isEmpty(), "Clearing did not revoke the old model results");
}

void scopedPauseSettlement()
{
    QTemporaryDir dir;
    check(dir.isValid(), "Goal test directory unavailable");
    ports::GoalControlScope scope;
    const ModelUsage usage{{12, 4, 16}, 2, 2};
    {
        HistoryStore store(dir.path());
        HistoryStore anotherHistory(QDir(dir.path()).filePath("different-history"));
        const auto workspace = store.createWorkspace("Actual workspace");
        const auto conversation = store.createConversation("Goal conversation", workspace);
        const auto goal = store.createGoal(conversation, "Get the final wording", 4);
        const auto first = run(store, goal, true);
        scope = first.controlScope;
        check(scope.historyId == store.reminderScope() && scope.conversationId == conversation && scope.workspaceId == workspace &&
              scope.attemptId == first.admission.attemptId && scope.round.runId == first.round.runId &&
              scope.round.goalId == goal.id && scope.round.revision == goal.revision && scope.round.number == 1,
              "Admission did not capture the stored goal owner");
        const auto snapshot = store.goalControlSnapshot(scope);
        check(snapshot && snapshot->objective == goal.objective && snapshot->roundLimit == goal.roundLimit,
              "Admitted goal could not read its current snapshot");
        check(!anotherHistory.goalControlSnapshot(scope), "A different history returned the goal snapshot");
        const auto denied = [&](const ports::GoalControlScope& wrong) {
            check(!store.goalControlSnapshot(wrong) &&
                  !store.finishGoalControlRound(wrong, HistoryOutcome::Completed, "Wrong owner", GoalDisposition::Complete),
                  "A goal operation accepted a stale owner");
        };
        auto wrong = scope;
        wrong.historyId = anotherHistory.reminderScope();
        denied(wrong);
        wrong = scope;
        wrong.workspaceId.clear();
        denied(wrong);
        wrong = scope;
        wrong.conversationId = store.createConversation("Neighbor", workspace);
        denied(wrong);
        wrong = scope;
        wrong.attemptId = "another-attempt";
        denied(wrong);
        wrong = scope;
        ++wrong.round.number;
        denied(wrong);
        wrong = scope;
        ++wrong.round.revision;
        denied(wrong);

        const ports::GoalControlCall accepted{scope, 2, "provider-call-yes", ports::GoalControlAction::ProposePause};
        rejected([&] { store.appendPublicEvent(scope.round.runId, "forged", "goal_control_paused", "spoof"); },
                 "Public events could spoof goal pause audit metadata");
        auto unrelated = accepted;
        unrelated.scope = wrong;
        check(!store.finishGoalControlRound(scope, HistoryOutcome::Completed, "Unrelated proposal", GoalDisposition::Continue,
                                           usage, unrelated), "A proposal for another revision finalized the active goal");
        const auto cursor = store.eventsAfter(conversation, 0).last().seq;
        auto invalidUsage = usage;
        ++invalidUsage.reportedCalls;
        rejected([&] { store.finishGoalControlRound(scope, HistoryOutcome::Completed, "Rollback report", GoalDisposition::Continue,
                                                   invalidUsage, accepted); }, "Invalid usage finalized a model pause");
        check(store.eventsAfter(conversation, cursor).isEmpty() && store.goalControlSnapshot(scope).has_value() &&
              store.turns(conversation).last().status == "running", "Invalid usage partially committed a goal report or audit");
        check(store.finishGoalControlRound(scope, HistoryOutcome::Completed, "Verified final report", GoalDisposition::Continue,
                                           usage, accepted), "The accepted pause and final report did not settle");
        const auto paused = *store.goal(conversation);
        check(paused.status == HistoryGoalStatus::Paused && paused.statusDetail == "model_paused" && paused.admittedRounds == 1 &&
              paused.activeRunId.isEmpty() && !store.goalControlSnapshot(scope), "A paused goal retained authority for its previous round");
        check(!store.finishGoalControlRound(scope, HistoryOutcome::Completed, "Repeated report", GoalDisposition::Complete,
                                            usage, accepted), "A repeat added a second report or pause audit");
        rejected([&] { run(store, paused); }, "A model pause allowed another automatic round");

        const auto branch = store.branchFrom(scope.round.runId);
        for (const auto& event : store.eventsAfter(branch, 0))
            check(event.kind != "goal_control_paused", "Branch attributed the original proposal to a copied run");
    }
    {
        HistoryStore store(dir.path());
        const auto paused = *store.goal(scope.conversationId);
        check(paused.status == HistoryGoalStatus::Paused && paused.statusDetail == "model_paused" &&
              store.turns(scope.conversationId).last().text == "Verified final report", "Restart lost a committed model pause or report");
        int auditCount = 0;
        int usageCount = 0;
        for (const auto& event : store.eventsAfter(scope.conversationId, 0)) {
            if (event.kind == "goal_control_paused") {
                ++auditCount;
                const auto audit = QJsonDocument::fromJson(event.text.toUtf8()).object();
                check(event.runId == scope.round.runId && audit.value("action").toString() == "propose_goal_pause" &&
                      audit.value("call_id").toString() == "provider-call-yes" && audit.value("step").toInt() == 2,
                      "Pause audit lost the original proposal provenance");
            } else if (event.kind == "model_usage") {
                ++usageCount;
                const auto summary = QJsonDocument::fromJson(event.text.toUtf8()).object();
                check(event.runId == scope.round.runId && summary.value("completedCalls").toInt() == 2 &&
                      summary.value("totalTokens").toInt() == 16, "Pause history lost its settled model usage");
            }
        }
        check(auditCount == 1 && usageCount == 1, "Pause and usage audit were not committed once");
        rejected([&] { run(store, paused); }, "Cold launch allowed an automatic round after a model pause");
        const auto resumed = run(store, paused, true);
        check(resumed.controlScope.attemptId != scope.attemptId && resumed.round.runId != scope.round.runId &&
              resumed.round.number == 2 && resumed.previousReports == QStringList{"Verified final report"},
              "Explicit resume did not begin a fresh round with the settled report");
        const ports::GoalControlCall latePause{resumed.controlScope, 1, "too-late", ports::GoalControlAction::ProposePause};
        check(store.pauseGoal(*store.goal(scope.conversationId)) && !store.goalControlSnapshot(resumed.controlScope) &&
              store.finishGoalControlRound(resumed.controlScope, HistoryOutcome::Completed, "Revoked final report",
                                           GoalDisposition::Continue, usage, latePause),
              "User revocation did not take precedence over the model proposal");
        const auto cancelled = store.turns(scope.conversationId).last();
        check(cancelled.status == "cancelled" && cancelled.text.isEmpty() &&
              store.goal(scope.conversationId)->statusDetail == "paused", "A revoked proposal overwrote the user pause");
        for (const auto& event : store.eventsAfter(scope.conversationId, 0)) {
            if (event.runId == resumed.round.runId)
                check(event.kind != "goal_control_paused" && event.kind != "model_usage", "A revoked report left audit or usage");
        }
        const auto final = run(store, *store.goal(scope.conversationId), true);
        check(complete(store, final, "Done", GoalDisposition::Complete), "Resumed goal could not complete");
    }
}

void revokeAfterWorkspaceChanges()
{
    QTemporaryDir dir;
    check(dir.isValid(), "Goal test directory unavailable");
    HistoryStore store(dir.path());
    const auto original = store.createWorkspace("Original workspace");
    const auto destination = store.createWorkspace("Destination workspace");
    const auto goal = store.createGoal({}, "Workspace-scoped goal", 5, original);
    const auto session = goal.conversationId;
    const auto first = run(store, goal, true);
    store.moveConversation(session, original);
    store.renameWorkspace(original, "New workspace title");
    rejected([&] { store.moveConversation(session, "unknown-workspace"); }, "Unknown destination did not reject the catalogue move");
    check(store.goalControlSnapshot(first.controlScope).has_value() && store.turns(session).last().status == "running",
          "A no-op, metadata edit or rejected move revoked a running goal");

    store.moveConversation(session, destination);
    store.moveConversation(session, original);
    const auto paused = *store.goal(session);
    const ports::GoalControlCall stale{first.controlScope, 1, "stale-provider-call", ports::GoalControlAction::ProposePause};
    check(paused.status == HistoryGoalStatus::Paused && paused.statusDetail == "scope_changed" && paused.activeRunId.isEmpty() &&
          paused.admittedRounds == 1 && store.turns(session).last().status == "cancelled" &&
          !store.goalControlSnapshot(first.controlScope) &&
          !store.finishGoalControlRound(first.controlScope, HistoryOutcome::Completed, "Late report", GoalDisposition::Continue, {}, stale),
          "Moving away and back revived an old round or left a stale run in flight");
    const auto second = run(store, paused, true);
    check(complete(store, second, "New workspace report", GoalDisposition::Continue), "Resumed goal did not settle normally");
    store.moveConversation(session, original);
    check(store.goal(session)->status == HistoryGoalStatus::Ready, "A no-op move disarmed a ready goal");
    store.moveConversation(session, destination);
    check(store.goal(session)->status == HistoryGoalStatus::Paused, "A moved ready goal retained automatic continuation");

    const auto third = run(store, *store.goal(session), true);
    check(third.controlScope.workspaceId == destination, "Newly admitted round retained the old workspace");
    const auto readyGoal = store.createGoal({}, "Ready to continue", 3, destination);
    check(complete(store, run(store, readyGoal, true), "Prepared", GoalDisposition::Continue), "Could not seed a ready goal");
    const auto stoppingGoal = store.createGoal({}, "Stop before removal", 2, destination);
    const auto stopping = run(store, stoppingGoal, true);
    check(store.pauseGoal(*store.goal(stoppingGoal.conversationId)) &&
          store.turns(stoppingGoal.conversationId).last().status == "cancelling", "Could not seed a goal that was already cancelling");
    const auto separateGoal = store.createGoal({}, "Keep working", 2, original);
    const auto separate = run(store, separateGoal, true);
    store.removeWorkspace(destination);
    const auto afterRemoval = *store.goal(session);
    check(store.conversation(session)->workspaceId.isEmpty() && afterRemoval.status == HistoryGoalStatus::Paused &&
          store.turns(session).last().status == "cancelled" && !store.goalControlSnapshot(third.controlScope) &&
          store.goal(readyGoal.conversationId)->status == HistoryGoalStatus::Paused &&
          store.goalControlSnapshot(separate.controlScope).has_value(), "Removing a workspace failed to revoke exactly its goals");
    check(store.turns(stoppingGoal.conversationId).last().status == "cancelled" &&
          !complete(store, stopping, "Untrusted late completion", GoalDisposition::Complete),
          "Workspace removal did not settle a goal whose user pause already released the active pointer");
    const auto unassigned = run(store, afterRemoval, true);
    check(unassigned.controlScope.workspaceId.isEmpty() && store.goalControlSnapshot(unassigned.controlScope).has_value(),
          "A manually resumed unassigned conversation has no current goal scope");
}

HistoryGoalSearchResult admittedSearch(const HistoryGoalAdmission& admission, const HistoryGoalSearchSelection& selection)
{
    check(admission.searchRequest.has_value(), "Search authority was not returned with the admitted round");
    const auto request = *admission.searchRequest;
    const ports::GoalWorkspaceSearchInvocation invocation{{request.scope, 1, "provider-call", "literal needle"}, "step-1-action-1"};
    const auto action = ports::goalWorkspaceSearchAction(request, invocation);
    check(action.has_value(), "Could not construct the search action for the admitted round");
    const ports::WorkspaceMatches matches{{{"selected/answer.txt", 2, "literal needle in approved excerpt", QByteArray(64, 'a')}}, 1, false};
    const auto resultDigest = QCryptographicHash::hash(ports::workspaceSearchToolBody(matches), QCryptographicHash::Sha256).toHex();
    return {request, selection.scope, {invocation, {*action, request.scopeSha256, resultDigest}}, matches};
}

void goalSearchDecisionAndSettlement()
{
    QTemporaryDir dir;
    check(dir.isValid(), "Goal search test directory unavailable");
    QString conversation, runId;
    {
        HistoryStore store(dir.path());
        const auto workspace = store.createWorkspace("Goal search workspace");
        const HistoryGoalSearchSelection selection{{workspace, {"C:/synthetic-root", "real-root-identity"}, "selected"}, "harness-generation-1"};
        store.changeWorkspaceRoot(store.workspaces().front(), selection.scope.root.path, selection.scope.root.identity);
        const auto initial = store.createGoal({}, "Search in this directory", 4, workspace);
        conversation = initial.conversationId;
        const auto admitted = store.submitGoalRound(initial, provider, model, endpoint, true, selection);
        runId = admitted.round.runId;
        const auto search = admittedSearch(admitted, selection);
        const auto& request = search.request;
        const auto& invocation = search.receipt.invocation;
        const auto snapshot = store.goalWorkspaceSearchSnapshot(request, selection.scope);
        check(snapshot && snapshot->objective == initial.objective && snapshot->roundLimit == initial.roundLimit,
              "Search snapshot did not bind the admitted goal and directory");
        auto forged = request;
        forged.generation = "other-harness-generation";
        check(!store.goalWorkspaceSearchSnapshot(forged, selection.scope) &&
              !store.decideGoalWorkspaceSearch(forged, selection.scope, invocation, true), "A different Harness generation inherited search authority");
        auto otherScope = selection.scope;
        otherScope.relativeDirectory = "sibling";
        check(!store.goalWorkspaceSearchSnapshot(request, otherScope) &&
              !store.decideGoalWorkspaceSearch(request, otherScope, invocation, true), "A different directory inherited search authority");
        rejected([&] { store.appendPublicEvent(runId, "false-approval", "goal_workspace_search_decision", "tampered"); },
                 "Public events forged a goal search decision");
        rejected([&] { store.appendPublicEvent(runId, "false-result", "goal_workspace_search_result", "tampered"); },
                 "Public events forged a goal search result");

        const auto finish = [&](const auto& result, const ModelUsage& usage = {}) {
            return store.finishGoalControlRound(admitted.controlScope, HistoryOutcome::Completed, "Verified report",
                                                GoalDisposition::Continue, usage, {}, result);
        };
        check(!finish(search), "A result bypassed the durable approval");
        check(store.decideGoalWorkspaceSearch(request, selection.scope, invocation, true) &&
              !store.decideGoalWorkspaceSearch(request, selection.scope, invocation, true) &&
              !store.decideGoalWorkspaceSearch(request, selection.scope, invocation, false), "Approval was replayed or overwritten");
        check(!finish(std::nullopt), "A goal with an approved search discarded its receipt");
        auto mismatched = search;
        mismatched.receipt.invocation.call.modelCallId = mismatched.receipt.receipt.action.wireCallId = "different-wire-call";
        check(!finish(mismatched), "A different wire call used the approved receipt");
        auto changedBody = search;
        changedBody.matches.matches.front().excerpt += " forged";
        check(!finish(changedBody), "Result body did not match the provider receipt digest");
        auto outside = search;
        outside.matches.matches.front().relativeFile = "sibling/answer.txt";
        outside.receipt.receipt.resultSha256 = QCryptographicHash::hash(ports::workspaceSearchToolBody(outside.matches),
                                                                       QCryptographicHash::Sha256).toHex();
        check(!finish(outside), "A valid digest exposed hits outside the approved directory");
        ModelUsage invalidUsage;
        invalidUsage.reportedCalls = 1;
        rejected([&] { finish(search, invalidUsage); }, "A search record escaped failed usage validation");
        check(!store.workspaceSearchRecord(conversation, runId) && store.turns(conversation).back().status == "running",
              "Rejected settlements changed history before a valid report");

        const ports::GoalControlCall pause{admitted.controlScope, 2, "provider-pause", ports::GoalControlAction::ProposePause};
        check(store.finishGoalControlRound(admitted.controlScope, HistoryOutcome::Completed, "Verified report",
                                          GoalDisposition::Continue, {{8, 2, 10}, 3, 3}, pause, search),
              "Verified search and pause did not commit with the report");
        const auto record = store.workspaceSearchRecord(conversation, runId);
        check(record && !record->artifact && record->metadata.contains("selected/answer.txt") &&
              record->metadata.contains("provider-call") && !record->metadata.contains("synthetic-root") &&
              !record->metadata.contains("approved excerpt") && store.goal(conversation)->statusDetail == "model_paused",
              "Goal report did not retain exactly the original search index and pause");
        const auto branch = store.branchFrom(runId);
        check(!store.workspaceSearchRecord(branch, runId), "Branch read a source Run's search record");
        for (const auto& event : store.eventsAfter(branch, 0))
            check(!event.kind.startsWith("goal_workspace_search_"), "Branch inherited the original search authorization or result");

        const auto resumed = store.submitGoalRound(*store.goal(conversation), provider, model, endpoint, true, selection);
        const auto denied = admittedSearch(resumed, selection);
        check(resumed.round.runId != runId && store.decideGoalWorkspaceSearch(denied.request, selection.scope, denied.receipt.invocation, false) &&
              !store.decideGoalWorkspaceSearch(denied.request, selection.scope, denied.receipt.invocation, true) &&
              !store.finishGoalControlRound(resumed.controlScope, HistoryOutcome::Completed, "Rejected report", GoalDisposition::Continue, {}, {}, denied) &&
              store.finishGoalControlRound(resumed.controlScope, HistoryOutcome::Cancelled, {}, GoalDisposition::Continue),
              "Denied search continued or reused the previous round's approval");
    }
    HistoryStore reopened(dir.path());
    const auto record = reopened.workspaceSearchRecord(conversation, runId);
    check(record && record->metadata.contains("provider-call") && reopened.turns(conversation).front().text == "Verified report" &&
          reopened.turns(conversation).back().status == "cancelled", "Cold reopen lost the completed search or revived denied work");
}

void revokeAfterGoalSearchRootChanges()
{
    QTemporaryDir dir;
    check(dir.isValid(), "Goal root test directory unavailable");
    HistoryStore store(dir.path());
    const auto workspace = store.createWorkspace("Root replacement workspace");
    const HistoryGoalSearchSelection selection{{workspace, {"C:/root-a", "identity-a"}, "selected"}, "generation-a"};
    store.changeWorkspaceRoot(store.workspaces().front(), selection.scope.root.path, selection.scope.root.identity);
    const auto active = store.createGoal({}, "Authorized active search", 4, workspace);
    const auto held = store.submitGoalRound(active, provider, model, endpoint, true, selection);
    const auto heldSearch = admittedSearch(held, selection);
    const auto ready = store.createGoal({}, "Authorized next search", 4, workspace);
    const auto earlier = store.submitGoalRound(ready, provider, model, endpoint, true, selection);
    check(complete(store, earlier, "Report without a tool", GoalDisposition::Continue), "Could not seed a ready scoped goal");
    const auto plain = store.createGoal({}, "Unrelated text goal", 4, workspace);
    const auto plainRound = run(store, plain, true);

    const auto before = store.workspaces().front();
    store.changeWorkspaceRoot(before, before.rootPath, before.rootIdentity);
    auto staleUpdate = before;
    staleUpdate.rootIdentity = "not-the-current-root";
    rejected([&] { store.changeWorkspaceRoot(staleUpdate, "C:/root-b", "identity-b"); }, "Stale root change succeeded");
    check(store.goalWorkspaceSearchSnapshot(heldSearch.request, selection.scope).has_value() &&
          store.goal(ready.conversationId)->status == HistoryGoalStatus::Ready,
          "Same-root or failed root update revoked the existing search scope");
    rejected([&] { store.submitGoalRound(*store.goal(ready.conversationId), provider, model, endpoint); },
             "Automatic continuation switched from search to an unconfirmed route");

    check(store.decideGoalWorkspaceSearch(heldSearch.request, selection.scope, heldSearch.receipt.invocation, true),
          "Could not seed an approved search before changing roots");
    store.changeWorkspaceRoot(before, "C:/root-b", "identity-b");
    store.changeWorkspaceRoot(store.workspaces().front(), before.rootPath, before.rootIdentity);
    check(store.goal(active.conversationId)->statusDetail == "scope_changed" &&
          store.goal(ready.conversationId)->statusDetail == "scope_changed" &&
          store.turns(active.conversationId).back().status == "cancelled" &&
          !store.goalWorkspaceSearchSnapshot(heldSearch.request, selection.scope) &&
          !store.finishGoalControlRound(held.controlScope, HistoryOutcome::Completed, "Late result", GoalDisposition::Continue, {}, {}, heldSearch) &&
          store.goalControlSnapshot(plainRound.controlScope).has_value(), "Replacing and restoring the root revived or over-revoked work");
    const auto resumed = store.submitGoalRound(*store.goal(active.conversationId), provider, model, endpoint, true, selection);
    check(resumed.round.runId != held.round.runId && resumed.searchRequest &&
          store.goalWorkspaceSearchSnapshot(*resumed.searchRequest, selection.scope).has_value(),
          "Explicit resume did not authorize search under the current root");
}

void recovery()
{
    QTemporaryDir dir;
    check(dir.isValid(), "Goal test directory unavailable");
    QString session;
    QString interrupted;
    {
        HistoryStore store(dir.path());
        session = store.createConversation("Old conversation");
    }
    sqlite3* old = nullptr;
    const auto database = QDir(dir.path()).filePath("history.sqlite3").toUtf8();
    const int opened = sqlite3_open(database.constData(), &old);
    const int migrated = opened == SQLITE_OK ? sqlite3_exec(old, "BEGIN;" LOOM_TEST_REMOVE_GOALS_SQL "PRAGMA user_version=9; COMMIT;",
                                                            nullptr, nullptr, nullptr) : opened;
    sqlite3_close(old);
    check(migrated == SQLITE_OK, "Could not construct an old history fixture");
    {
        HistoryStore store(dir.path());
        check(store.conversation(session).has_value() && !store.goal(session), "Migration lost an ordinary conversation");
        const auto goal = store.createGoal(session, "Resume after interruption", 4);
        const auto first = run(store, goal, true);
        check(complete(store, first, "Prior durable report", GoalDisposition::Continue), "Could not create a revised first report");
        interrupted = run(store, *store.goal(session)).round.runId;
    }
    {
        HistoryStore store(dir.path());
        const auto paused = *store.goal(session);
        check(paused.status == HistoryGoalStatus::Paused && paused.statusDetail == "interrupted" && paused.admittedRounds == 2 &&
              paused.activeRunId.isEmpty() && store.turns(session).last().status == "interrupted", "Recovered goal restarted or forgot an admitted round");
        rejected([&] { run(store, paused); }, "Cold launch permitted an automatic round");
        const auto third = run(store, paused, true);
        check(third.round.number == 3 && third.round.runId != interrupted && third.previousReports.size() == 1 &&
              third.previousReports[0] == "Prior durable report", "Resumed work reused an interrupted attempt or lost an earlier report");
        check(complete(store, third, "Third committed report", GoalDisposition::Continue), "Could not finish resumed work");
        store.setArchived(session, true);
        store.setArchived(session, false);
        check(store.goal(session)->status == HistoryGoalStatus::Paused, "Archiving retained an automatic continuation");
        const auto fourth = run(store, *store.goal(session), true);
        check(complete(store, fourth, "Final report", GoalDisposition::Complete) &&
              store.goal(session)->status == HistoryGoalStatus::Completed, "Completion at the budget boundary was not preserved");
    }
}
}

int main()
{
    try {
        roundTransactionsAndIsolation();
        revisionAndEndpointChanges();
        scopedPauseSettlement();
        revokeAfterWorkspaceChanges();
        goalSearchDecisionAndSettlement();
        revokeAfterGoalSearchRootChanges();
        recovery();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
