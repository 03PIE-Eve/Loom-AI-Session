#include "session_service.hpp"
#include <QUuid>
#include <QUrl>
#include <algorithm>

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;

namespace {
Task invalidContext()
{
    return pr::failedTask(pr::makeError(pr::ErrorCode::ConfigConflict, "Agent context or authority changed"));
}

struct HistoryPairs { int first = 0, omittable = 0; };

HistoryPairs historyPairs(const QVector<ChatMessage>& messages)
{
    if (messages.isEmpty() || messages.last().role != "user") return {};
    // Leading summaries and system instructions are never counted as pairs.
    int first = messages.size() - 1;
    while (first >= 2 && messages.at(first - 2).role == "user" && messages.at(first - 1).role == "assistant") first -= 2;
    return {first, std::max(0, (messages.size() - first - 1) / 2 - 1)};
}
}

std::optional<GatewayRequest> SessionService::composeAgentStep(const std::shared_ptr<Run>& run, ModelStep& step,
                                                               int omitted, int& available) const
{
    if (!activeAgent(run) || run->goal || run->admission.runId != step.runId) return {};
    auto& scope = *run->agent;
    if (!scope.search && !scope.platform && !scope.preset.isEmpty() && scope.preset != "analysis") return {};
    if (!scope.searchSkill && scope.search && scope.search->omitOptionalReadOffer() && step.tools.size() == 1 &&
        step.tools.first().name == workspaceReadToolName) step.tools.clear();
    if (!scope.accepts(step) || (!scope.tools.isEmpty() && !sameTools(scope.tools, materialTools()))) return {};
    auto request = scope.baseline;
    const auto pairs = historyPairs(request.messages);
    if (omitted < 0 || omitted > pairs.omittable) return {};
    available = pairs.omittable;
    if (omitted) request.messages.remove(pairs.first, omitted * 2);
    request.tools = scope.platform ? step.tools : scope.tools;
    if (scope.search && !searchTools(step, request, scope)) return {};
    request.continuation = step.continuation;
    request.cancel = step.cancel;
    return request;
}

Task SessionService::measure(ModelStep step, int omitted, std::shared_ptr<AgentContextMeasurement> output)
{
    const auto run = runs_.value(step.runId);
    if (!output || !activeAgent(run)) return invalidContext();
    *output = {};
    auto& scope = *run->agent;
    scope.prepared.reset();
    int available = 0;
    const auto request = composeAgentStep(run, step, omitted, available);
    if (!request) return invalidContext();
    // Only Gateway's deterministic vLLM tokenizer route supports the meter.
    // An error from an admitted tokenizer must never trigger an unmetered retry.
    if (QUrl(request->route.endpoint, QUrl::StrictMode).path(QUrl::FullyEncoded) != "/v1/chat/completions")
        return scope.platform ? invalidContext() : pr::completedTask();
    scope.measured = true;
    scope.calling = true;
    auto budget = std::make_shared<std::optional<pr::Result<TokenBudget>>>();
    auto pending = gateway_.invoke([this, run, wire = *request, budget](GatewayPort& gateway) mutable {
        if (!activeAgent(run) || wire.cancel.isCancellationRequested() ||
            (run->agent->searchSkill && !run->agent->search->current())) return invalidContext();
        auto task = gateway.measure(std::move(wire));
        return task.thenOn(scheduler_, [budget](const pr::Result<TokenBudget>& value) { budget->emplace(value); });
    });
    pr::Promise<void> done;
    pending.thenOn(scheduler_, [this, run, request, step, available, omitted, budget, output, done](const pr::Result<void>& status) {
        auto& scope = *run->agent;
        scope.calling = false;
        if (!status.hasValue()) { done.reject(status.error()); return; }
        if (*budget && !(*budget)->hasValue()) { done.reject((*budget)->error()); return; }
        if (!*budget || !activeAgent(run) || step.cancel.isCancellationRequested() || (scope.search && !scope.search->current())) {
            done.reject(pr::makeError(pr::ErrorCode::OperationCancelled, "Agent measurement cancelled"));
            return;
        }
        const auto& value = (*budget)->value();
        if (value.promptTokens < 1 || value.contextLimit < 1 || (scope.contextLimit && scope.contextLimit != value.contextLimit)) {
            done.reject(pr::makeError(pr::ErrorCode::AbiProtocol, "Missing or inconsistent tokenizer budget"));
            return;
        }
        scope.contextLimit = value.contextLimit;
        AgentContextMeasurement result{true, value.promptTokens, value.contextLimit, available, {}};
        if (value.promptTokens < value.contextLimit) {
            result.preparedCall = QUuid::createUuid().toString(QUuid::WithoutBraces);
            scope.prepared = AgentScope::Prepared{result.preparedCall, omitted, step, *request};
        }
        *output = result;
        done.resolve();
    });
    return done.task();
}

Task SessionService::generateMeasured(QString id, QString receipt, pr::CancellationToken caller, Delta delta,
                                      std::shared_ptr<ModelReply> output)
{
    const auto run = runs_.value(id);
    if (!activeAgent(run) || !run->agent->prepared || receipt.isEmpty() || run->agent->prepared->id != receipt)
        return invalidContext();
    auto prepared = std::move(*run->agent->prepared);
    run->agent->prepared.reset();
    if (!output || caller.isCancellationRequested() || prepared.step.cancel.isCancellationRequested()) return invalidContext();
    int available = 0;
    auto step = prepared.step;
    const auto renewed = composeAgentStep(run, step, prepared.omitted, available);
    if (!renewed || !sameTools(renewed->tools, prepared.request.tools)) return invalidContext();
    return dispatchAgentStep(run, std::move(prepared.step), std::move(prepared.request), caller,
                             std::move(delta), std::move(output));
}
}
