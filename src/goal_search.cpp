#include "session_service.hpp"
#include <stdexcept>

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;

namespace {
pr::ErrorInfo expired()
{
    return pr::makeError(pr::ErrorCode::ConfigConflict, "Invalid goal workspace search");
}
}

Task SessionService::search(GoalWorkspaceSearchInvocation invocation, pr::CancellationToken caller,
                            std::shared_ptr<GoalWorkspaceSearchReceipt> output)
{
    const auto& call = invocation.call;
    const auto run = runs_.value(call.scope.round.runId);
    if (!output || !goalActive(run) || !run->goal->admitted.searchRequest || run->goal->invocation ||
        !run->goal->pendingSearch) return pr::failedTask(expired());
    const auto& expected = *run->goal->pendingSearch;
    const auto action = goalWorkspaceSearchAction(*run->goal->admitted.searchRequest, invocation);
    if (!action || call.step != expected.step || call.modelCallId != expected.modelCallId || call.query != expected.query)
        return pr::failedTask(expired());
    return checkGoal(run, caller, [this, run, invocation, caller, output, action = *action] {
        run->goal->invocation = invocation;
        run->agent->issueGoalSearch(run->goal->assistant.value("tool_calls").toArray());
        auto reply = std::make_shared<ToolReply>();
        const auto task = searchService<WorkspaceSearchToolPort>()->invoke([this, run, caller, action, reply](WorkspaceSearchToolPort& port) {
            return port.execute(action, caller, [this, run, action](const PublicUpdate& event) {
                if (event.kind == "approval_requested" && event.id == action.actionId) update(run, event);
            }, reply);
        });
        pr::Promise<void> done;
        task.thenOn(scheduler_, [this, run, invocation, caller, output, reply, action, done](const pr::Result<void>& status) {
            run->pendingAction.clear();
            run->pendingSummary.clear();
            if (!status.hasValue()) { done.reject(status.error()); return; }
            if (!goalActive(run) || caller.isCancellationRequested()) { done.reject(expired()); return; }
            const auto projection = run->agent->search->receiptedLiteral();
            if (!projection || !reply->references.isEmpty()) { done.reject(expired()); return; }
            const auto body = workspaceSearchToolBody(projection->matches);
            const auto request = *run->goal->admitted.searchRequest;
            const GoalWorkspaceSearchReceipt verified{invocation,
                {projection->action, request.scopeSha256, workspaceSearchArtifactDigest(body)}};
            if (!validGoalWorkspaceSearchReceipt(request, invocation, verified) || reply->text != QString::fromUtf8(body) ||
                !run->agent->search->verifyContinuation(workspaceSearchToolName, action.wireCallId, reply->text)) {
                done.reject(expired());
                return;
            }
            onDisk([this, run, request, projection, caller, verified, output, done, body](HistoryLane::Storage& db) {
                if (!db->goalWorkspaceSearchSnapshot(request, projection->scope)) throw std::runtime_error("Goal changed");
                return [this, run, request, projection, caller, verified, output, done, body] {
                    if (!goalActive(run) || caller.isCancellationRequested()) { done.reject(expired()); return; }
                    auto& goal = *run->goal;
                    goal.record(verified.invocation.call.modelCallId, goal.assistant, body);
                    goal.receipt = verified;
                    goal.search = HistoryGoalSearchResult{request, projection->scope, verified, projection->matches};
                    goal.pendingSearch.reset();
                    goal.invocation.reset();
                    *output = verified;
                    done.resolve();
                };
            }, [done](const QString&) { done.reject(expired()); });
        });
        return done.task();
    });
}

Task SessionService::approveGoalSearch(const std::shared_ptr<Run>& run, bool allow)
{
    if (!goalActive(run) || !run->goal->invocation || run->pendingAction != run->goal->invocation->actionId)
        return pr::failedTask(expired());
    const auto invocation = *run->goal->invocation;
    const auto request = *run->goal->admitted.searchRequest;
    const auto scope = run->goal->directory->scope;
    run->pendingAction.clear();
    run->pendingSummary.clear();
    pr::Promise<void> done;
    onDisk([this, run, invocation, request, scope, done, allow](HistoryLane::Storage& db) {
        if (run->stop.token().isCancellationRequested() || !db->decideGoalWorkspaceSearch(request, scope, invocation, allow))
            throw std::runtime_error("Goal search approval expired");
        return [this, run, invocation, done, allow, state = catalog_.read(*db)] {
            bool accepted = false;
            if (goalActive(run) && run->agent->decide(invocation.actionId, allow)) {
                const auto status = searchService<WorkspaceSearchToolPort>()->withService([&](WorkspaceSearchToolPort& tool) {
                    accepted = tool.answer(run->admission.runId, invocation.actionId, allow);
                });
                accepted &= status.hasValue();
            }
            if (!accepted) run->stop.requestCancel();
            replace(state);
            if (accepted) done.resolve();
            else done.reject(expired());
        };
    }, [run, done](const QString&) { run->stop.requestCancel(); done.reject(expired()); });
    return done.task();
}
}
