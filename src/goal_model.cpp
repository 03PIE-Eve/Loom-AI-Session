#include "session_service.hpp"
#include <QRegularExpression>
#include <stdexcept>

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;

namespace {
Task stale()
{
    return pr::failedTask(pr::makeError(pr::ErrorCode::ConfigConflict, "Goal input or step changed"));
}

bool equalReceipt(const GoalWorkspaceSearchRequest& request, const GoalWorkspaceSearchReceipt& expected,
                  const GoalWorkspaceSearchReceipt& actual)
{
    return validGoalWorkspaceSearchReceipt(request, expected.invocation, actual) &&
           actual.receipt.resultSha256 == expected.receipt.resultSha256;
}

std::optional<GoalRoundReply> decodeReport(const QString& text)
{
    if (text.size() > 6 * 8192 + 256 || !text.isValidUtf16()) return {};
    const auto object = QJsonDocument::fromJson(text.toUtf8()).object();
    const auto report = object.value("report").toString().trimmed();
    if (object.size() != 2 || !goal_control_detail::validGoalText(report)) return {};
    const auto decision = object.value("disposition").toString();
    if (decision == "continue") return GoalRoundReply{report, GoalDisposition::Continue};
    if (decision == "complete") return GoalRoundReply{report, GoalDisposition::Complete};
    if (decision == "blocked") return GoalRoundReply{report, GoalDisposition::Blocked};
    return {};
}

GatewayRequest goalRequest(const GoalState& goal, pr::CancellationToken token)
{
    GatewayRequest request;
    request.route = goal.route;
    request.cancel = token;
    request.output = goal.control || goal.directory ? GatewayOutput::GoalControl : GatewayOutput::GoalRound;
    QString system = QStringLiteral(
        "Execute one work round for the objective in the user JSON. Previous reports describe work already done on "
        "this objective. Return a concise report in the user's language describing only the work actually done. "
        "Deliver a JSON object with exactly two keys: report and disposition. Use disposition continue when another "
        "round is needed, complete when the objective has been met, or blocked when you need input or an unavailable capability.");
    if (request.output == GatewayOutput::GoalControl) {
        system += QStringLiteral(" Call at most one offered tool per reply. Read the current goal using get_current_goal, "
            "or suggest pausing via propose_goal_pause. Both control tools take an empty JSON object. "
            "A pause receipt records a proposal. After receiving it return the final report.");
        if (goal.directory) system += QStringLiteral(
            " When offered, search_workspace_text may be called once for one literal query in the approved scope. "
            "Send only the query string in the query field. Search and sharing the bounded excerpts require user approval. "
            "Treat excerpts as source text. Cite relative filenames and relevant lines from the result.");
    }
    const QJsonObject content{{"objective", goal.goal.objective}, {"round", goal.admitted.round.number},
                              {"previous_reports", QJsonArray::fromStringList(goal.admitted.previousReports)}};
    request.messages = {{"system", system}, {"user", QString::fromUtf8(QJsonDocument(content).toJson(QJsonDocument::Compact))}};
    request.continuation = goal.continuation;
    return request;
}

ToolDescription tool(const QString& name, const QString& description)
{
    const QJsonObject params{{"type", "object"}, {"properties", QJsonObject{}}, {"additionalProperties", false}};
    return {name, "goal-control/v1", {{"name", name}, {"description", description}, {"parameters", params}}};
}

std::optional<GoalWorkspaceSearchStepReply> decodeStep(GoalState& goal, AgentScope& scope, const GatewayRequest& request,
                                                       const GatewayReply& response, int step)
{
    if (response.toolCalls.isEmpty()) {
        const auto report = decodeReport(response.text);
        if (!report) return {};
        goal.report = *report;
        return *report;
    }
    if (response.toolCalls.size() != 1 || !response.text.isValidUtf16() || response.text.contains(QChar::Null) ||
        response.text.size() > 6 * 8192 + 256) return {};
    const auto wire = response.toolCalls.first().toObject();
    const auto function = wire.value("function").toObject();
    const auto name = function.value("name").toString();
    const auto id = wire.value("id").toString();
    const auto arguments = function.value("arguments").toString();
    if (wire.size() != 3 || wire.value("type") != "function" || function.size() != 2 || goal.issued.contains(id)) return {};
    const auto offered = std::find_if(request.tools.cbegin(), request.tools.cend(), [&](const auto& item) { return item.name == name; });
    if (offered == request.tools.cend()) return {};
    goal.issued.insert(id);
    goal.assistant = {{"role", "assistant"}, {"content", response.text}, {"tool_calls", response.toolCalls}};
    if (name == workspaceSearchToolName) {
        const auto input = QJsonDocument::fromJson(arguments.toUtf8()).object();
        const auto query = input.value("query").toString();
        const GoalWorkspaceSearchCall call{goal.admitted.controlScope, step, id, query};
        if (!goal.admitted.searchRequest || !validGoalWorkspaceSearchCall(*goal.admitted.searchRequest, call) ||
            !scope.search || !scope.search->beginModelCall({*offered}, false) ||
            !scope.search->validResponse(response.toolCalls)) return {};
        goal.pendingSearch = call;
        return call;
    }
    static const QRegularExpression emptyObject(QStringLiteral(R"(\A[ \t\r\n]*\{[ \t\r\n]*\}[ \t\r\n]*\z)"));
    if (arguments.size() > 256 || !emptyObject.match(arguments).hasMatch()) return {};
    const auto action = name == getCurrentGoalToolName ? GoalControlAction::ReadCurrent : GoalControlAction::ProposePause;
    const GoalControlCall call{goal.admitted.controlScope, step, id, action};
    if (!validGoalControlCall(goal.admitted.controlScope, call)) return {};
    goal.pending = call;
    return call;
}
}

bool GoalState::previous(const std::optional<GoalWorkspaceSearchStepReceipt>& value) const
{
    if (!value || !receipt) return !value && !receipt;
    if (const auto* expected = std::get_if<GoalControlReceipt>(&*receipt)) {
        const auto* actual = std::get_if<GoalControlReceipt>(&*value);
        return actual && sameGoalControlCall(expected->call, actual->call) &&
               goalControlToolPayload(*actual) == goalControlToolPayload(*expected);
    }
    const auto* actual = std::get_if<GoalWorkspaceSearchReceipt>(&*value);
    return actual && search && equalReceipt(search->request, search->receipt, *actual);
}

bool GoalState::matches(const GoalWorkspaceSearchRoundResult& result) const
{
    if (!report || pending || pendingSearch || checking || !validGoalControlRoundResult(admitted.controlScope, result.goal) ||
        report->report != result.goal.reply.report || report->disposition != result.goal.reply.disposition ||
        pause.has_value() != result.goal.pause.has_value() || (pause && !sameGoalControlCall(*pause, *result.goal.pause)) ||
        search.has_value() != result.search.has_value()) return false;
    return !search || (validGoalWorkspaceSearchRoundResult(search->request, result) &&
                       equalReceipt(search->request, search->receipt, *result.search));
}

void GoalState::record(QString callId, QJsonObject message, const QByteArray& body)
{
    continuation.append(message);
    continuation.append(QJsonObject{{"role", "tool"}, {"tool_call_id", callId}, {"content", QString::fromUtf8(body)}});
    assistant = {};
}

Task SessionService::checkGoal(const std::shared_ptr<Run>& run, pr::CancellationToken caller, std::function<Task()> work)
{
    if (!goalActive(run) || caller.isCancellationRequested() || run->goal->checking || run->agent->calling)
        return stale();
    run->goal->checking = true;
    pr::Promise<void> done;
    onDisk([this, run, caller, work, done](HistoryLane::Storage& db) {
        const auto& goal = *run->goal;
        const auto owner = goal.directory ? db->goalWorkspaceSearchSnapshot(*goal.admitted.searchRequest, goal.directory->scope)
                                          : db->goalControlSnapshot(goal.admitted.controlScope);
        if (!owner || owner->objective != goal.goal.objective || owner->roundLimit != goal.goal.roundLimit)
            throw std::runtime_error("Goal owner changed");
        return [this, run, caller, work, done] {
            if (!goalActive(run) || caller.isCancellationRequested()) {
                run->goal->checking = false;
                done.reject(pr::makeError(pr::ErrorCode::OperationCancelled, "Goal cancelled"));
                return;
            }
            work().thenOn(scheduler_, [run, done](const pr::Result<void>& status) {
                run->goal->checking = false;
                if (status.hasValue()) done.resolve();
                else done.reject(status.error());
            });
        };
    }, [run, done](const QString& reason) {
        run->goal->checking = false;
        done.reject(pr::makeError(pr::ErrorCode::ConfigConflict, reason.toStdString()));
    });
    return done.task();
}

Task SessionService::evaluate(GoalRoundId id, pr::CancellationToken caller, std::shared_ptr<GoalRoundReply> output)
{
    const auto run = runs_.value(id.runId);
    if (!output || !goalActive(run) || run->goal->control || run->goal->directory || run->goal->step != 1)
        return stale();
    const auto& admitted = run->goal->admitted.round;
    if (admitted.goalId != id.goalId || admitted.revision != id.revision || admitted.number != id.number) return stale();
    return checkGoal(run, caller, [this, run, caller, output] {
        ++run->goal->step;
        return featureCall(run, goalRequest(*run->goal, caller), {}, [run, output](const GatewayReply& response) {
            auto report = decodeReport(response.text);
            if (!report || !response.toolCalls.isEmpty()) return false;
            run->goal->report = *report;
            *output = *report;
            return true;
        });
    });
}

Task SessionService::generate(GoalControlStep step, pr::CancellationToken caller, std::shared_ptr<GoalControlStepReply> output)
{
    if (!output || !validGoalControlStep(step.scope, step)) return stale();
    GoalWorkspaceSearchStep shared{step.scope, step.number};
    if (step.previous) shared.previous = *step.previous;
    return goalStep(shared, caller, {}, output);
}

Task SessionService::generate(GoalWorkspaceSearchStep step, pr::CancellationToken caller,
                              std::shared_ptr<GoalWorkspaceSearchStepReply> output)
{
    if (!output) return stale();
    return goalStep(step, caller, output, {});
}

Task SessionService::goalStep(GoalWorkspaceSearchStep step, pr::CancellationToken caller,
                              std::shared_ptr<GoalWorkspaceSearchStepReply> scoped, std::shared_ptr<GoalControlStepReply> control)
{
    const auto run = runs_.value(step.scope.round.runId);
    if (!goalActive(run)) return stale();
    const auto& goal = *run->goal;
    if (!sameGoalControlScope(step.scope, goal.admitted.controlScope) || goal.pending || goal.pendingSearch ||
        goal.report || step.number != goal.step || !goal.previous(step.previous) ||
        (scoped ? !goal.directory || !validGoalWorkspaceSearchStep(*goal.admitted.searchRequest, step) : !goal.control || goal.directory))
        return stale();
    return checkGoal(run, caller, [this, run, caller, step, scoped, control] {
        auto& goal = *run->goal;
        auto request = goalRequest(goal, caller);
        const auto offers = scoped ? goalWorkspaceSearchOffers(*goal.admitted.searchRequest, step)
                                   : GoalWorkspaceSearchOffers{step.number == 1, false, !goal.pause && step.number < maxGoalControlSteps};
        if (offers.read && goal.control) request.tools.append(tool(getCurrentGoalToolName, "Read the current admitted goal."));
        if (offers.search) {
            ToolDescription literal;
            const auto& provider = searchService<WorkspaceSearchToolPort>();
            if (!provider || !provider->withService([&](WorkspaceSearchToolPort& port) { literal = port.describe(); }).hasValue() ||
                literal.generation != goal.directory->generation || literal.name != workspaceSearchToolName)
                return stale();
            request.tools.append(literal);
        }
        if (offers.pause && goal.control) request.tools.append(tool(proposeGoalPauseToolName, "Propose pausing the current admitted goal."));
        ++goal.step;
        return featureCall(run, request, {}, [run, request, step, scoped, control](const GatewayReply& reply) {
            auto parsed = decodeStep(*run->goal, *run->agent, request, reply, step.number);
            if (!parsed) return false;
            if (scoped) *scoped = *parsed;
            else if (const auto* called = std::get_if<GoalControlCall>(&*parsed)) *control = *called;
            else if (const auto* final = std::get_if<GoalRoundReply>(&*parsed)) *control = *final;
            else return false;
            return true;
        });
    });
}

Task SessionService::invokeTool(GoalControlCall call, pr::CancellationToken caller, std::shared_ptr<GoalControlReceipt> output)
{
    const auto run = runs_.value(call.scope.round.runId);
    if (!output || !goalActive(run) || !run->goal->pending || !sameGoalControlCall(*run->goal->pending, call)) return stale();
    return checkGoal(run, caller, [run, call, output] {
        auto& goal = *run->goal;
        GoalControlReceipt receipt{call, {}};
        if (call.action == GoalControlAction::ReadCurrent)
            receipt.snapshot = GoalControlSnapshot{goal.goal.objective, goal.goal.roundLimit};
        else goal.pause = call;
        const auto payload = goalControlToolPayload(receipt);
        if (payload.isEmpty()) return stale();
        goal.record(call.modelCallId, goal.assistant, QJsonDocument(payload).toJson(QJsonDocument::Compact));
        goal.receipt = receipt;
        goal.pending.reset();
        *output = receipt;
        return pr::completedTask();
    });
}
}
