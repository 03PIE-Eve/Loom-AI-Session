#include "session_service.hpp"
#include <QDateTime>
#include <stdexcept>

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;

namespace {
Task denied(const QString& reason)
{
    return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, reason.toStdString()));
}

}

void SessionService::agent(std::optional<pr::ServiceRef<AgentPort>> port)
{
    agent_ = std::move(port);
    enhancedChanged();
}

void SessionService::harness(std::optional<pr::ServiceRef<HarnessPort>> port)
{
    harness_ = std::move(port);
    enhancedChanged();
}

void SessionService::bindPlatform(Binding<RunToolsPort> value)
{
    platform_ = std::move(value);
    if (!platform_) {
        for (const auto& run : runs_)
            if (run->agent && run->agent->platform) run->stop.requestCancel();
    }
    refreshPresets();
}

void SessionService::enhancedChanged()
{
    refreshRetries(true);
    if (!agent_ || !harness_) {
        if (admission_ && admittingAgent_) admission_->requestCancel();
        if (admission_ && !reviewDecision_.isEmpty()) admission_->requestCancel();
        for (const auto& run : runs_) if (run->agent) run->stop.requestCancel();
    }
    workflow(workflows_);
    goalsChanged();
    refreshPresets();
    publish();
}

QVector<ToolDescription> SessionService::materialTools() const
{
    QVector<ToolDescription> tools;
    if (!harness_) return {};
    const auto status = harness_->withService([&](HarnessPort& harness) {
        for (const auto& tool : harness.tools()) {
            if (tool.name == "read_material" && !tool.generation.isEmpty() && tool.function.value("name") == tool.name)
                tools.append(tool);
        }
    });
    if (!status.hasValue() || tools.size() != 1) return {};
    return tools;
}

bool SessionService::activeAgent(const std::shared_ptr<Run>& run) const
{
    return run && run->agent && !run->finishing && !retiring() && agent_ && harness_ &&
           (!run->scheduleValid || run->scheduleValid()) &&
           !run->stop.token().isCancellationRequested() && authorized(run->agent->baseline.route);
}

void SessionService::startAgent(const std::shared_ptr<Run>& run, GatewayRequest baseline)
{
    auto& scope = *run->agent;
    if (!scope.directory.workspaceId.isEmpty() && !beginSearch(run, baseline))
        return settle(run, HistoryOutcome::Failed, tr("工作区检索服务不可用。"));
    scope.baseline = std::move(baseline);
    if (!activeAgent(run)) return settle(run, HistoryOutcome::Cancelled, {});
    if (run->question) return ask(run);
    if (run->reviewScope) return prepareReviewedPlan(run);
    if (!scope.preset.isEmpty() && !searchService<AgentPresetPort>())
        return settle(run, HistoryOutcome::Failed, tr("所选模式已停用。"));
    if (scope.preset == platformPreset) {
        if (!platform_ || !scope.materials.isEmpty() || scope.search || !scope.baseline.materialIds.isEmpty())
            return settle(run, HistoryOutcome::Failed, tr("平台能力不可用或输入包含附件。"));
        scope.platform = PlatformScope::open(*platform_, run->admission.runId, run->stop.token());
        if (!scope.platform) return settle(run, HistoryOutcome::Failed, tr("本轮没有已准入的平台能力。"));
    } else if (!scope.materials.isEmpty()) {
        scope.tools = materialTools();
        if (scope.tools.isEmpty()) return settle(run, HistoryOutcome::Failed, tr("材料读取工具已停用。"));
    }
    RunInput input{run->admission.runId, scope.baseline.messages.last().text,
                   scope.baseline.materialIds, {}, run->stop.token()};
    for (const auto& item : scope.materials) input.snapshots.append({item.id, item.name, {}, item.sha256});
    auto answer = std::make_shared<AgentReply>();
    const Delta delta = [this, run](const QString& part) { stream(run, part); };
    const Update event = [this, run](const PublicUpdate& value) { update(run, value); };
    auto pending = !scope.preset.isEmpty()
        ? searchService<AgentPresetPort>()->invoke([this, run, input, answer, delta, event](AgentPresetPort& presets) {
            if (!activeAgent(run)) return denied(tr("本次运行的授权已失效。"));
            return presets.start({input, run->agent->preset}, delta, event, answer);
        })
        : agent_->invoke([this, run, input, answer, delta, event](AgentPort& agent) {
            if (!activeAgent(run)) return denied(tr("本次运行的授权已失效。"));
            return agent.start(input, delta, event, answer);
        });
    pending.thenOn(scheduler_, [this, run, answer](const pr::Result<void>& status) {
        const auto& scope = *run->agent;
        if (retiring() || run->stop.token().isCancellationRequested() ||
            (!status.hasValue() && status.error().code == pr::ErrorCode::OperationCancelled))
            return settle(run, HistoryOutcome::Cancelled, run->draft, scope.usage);
        if (!status.hasValue())
            return settle(run, HistoryOutcome::Failed, QString::fromStdString(status.error().message), scope.usage);
        if (!scope.finalReply(*answer))
            return settle(run, HistoryOutcome::Failed, tr("智能体返回的报告与已验证的模型结果不符。"), scope.usage);
        run->references = answer->references;
        if (scope.search) collectSearchResult(run);
        settle(run, HistoryOutcome::Completed, answer->text, scope.usage);
    });
}

Task SessionService::generate(ModelStep step, Delta delta, std::shared_ptr<ModelReply> output)
{
    const auto run = runs_.value(step.runId);
    if (!output || !activeAgent(run) || run->agent->measured || run->agent->platform)
        return denied(tr("模型输入与本次运行或已批准的工具结果不符。"));
    int available = 0;
    auto request = composeAgentStep(run, step, 0, available);
    if (!request) return denied(tr("模型步骤与已批准的工具结果不符。"));
    return dispatchAgentStep(run, std::move(step), std::move(*request), {}, std::move(delta), std::move(output));
}

Task SessionService::dispatchAgentStep(const std::shared_ptr<Run>& run, ModelStep step, GatewayRequest request,
                                       pr::CancellationToken caller, Delta delta, std::shared_ptr<ModelReply> output)
{
    auto& scope = *run->agent;
    if (scope.search && !scope.search->beginModelCall(request.tools, scope.followup()))
        return denied(tr("工作区工具作用范围已变更。"));
    scope.calling = true;
    auto reply = std::make_shared<std::optional<pr::Result<GatewayReply>>>();
    auto task = gateway_.invoke([this, run, caller, request = std::move(request), delta, reply](GatewayPort& gateway) mutable {
        if (!activeAgent(run) || caller.isCancellationRequested() || request.cancel.isCancellationRequested() ||
            (run->agent->searchSkill && !run->agent->search->current()))
            return denied(tr("模型步骤已取消。"));
        auto pending = gateway.generate(std::move(request), delta);
        return pending.thenOn(scheduler_, [reply](const pr::Result<GatewayReply>& value) { reply->emplace(value); });
    });
    pr::Promise<void> done;
    task.thenOn(scheduler_, [this, run, caller, step = std::move(step), output, reply, done](const pr::Result<void>& status) {
        auto& scope = *run->agent;
        scope.calling = false;
        if (!status.hasValue()) done.reject(status.error());
        else if (*reply && !(*reply)->hasValue()) done.reject((*reply)->error());
        else if (!*reply || (*reply)->value().cancelled || !activeAgent(run) || step.cancel.isCancellationRequested() ||
                 caller.isCancellationRequested())
            done.reject(pr::makeError(pr::ErrorCode::OperationCancelled, "Agent generation cancelled"));
        else {
            const auto& response = (*reply)->value();
            const ModelReply result{response.text, response.toolCalls};
            if (!scope.record(step, result, response.inputTokens, response.outputTokens)) {
                done.reject(pr::makeError(pr::ErrorCode::AbiProtocol, "Unverified model action"));
                return;
            }
            *output = result;
            done.resolve();
        }
    });
    return done.task();
}

pr::Result<QString> SessionService::prepare(const QString& id, const QString& action, const Material& metadata)
{
    const auto run = runs_.value(id);
    if (activeAgent(run) && sameTools(run->agent->tools, materialTools())) {
        const auto ticket = run->agent->reserve(action, metadata);
        if (!ticket.isEmpty()) return pr::Result<QString>::success(ticket);
    }
    return pr::Result<QString>::failure(pr::makeError(pr::ErrorCode::InvalidArgument, "Unverified material action"));
}

pr::Result<Material> SessionService::checkout(const QString& id, const QString& action, const QString& ticket)
{
    const auto run = runs_.value(id);
    if (activeAgent(run) && sameTools(run->agent->tools, materialTools())) {
        const auto item = run->agent->checkout(action, ticket);
        if (item) return pr::Result<Material>::success(*item);
    }
    return pr::Result<Material>::failure(pr::makeError(pr::ErrorCode::InvalidArgument, "Material approval expired"));
}

void SessionService::discard(const QString& id, const QString& action, const QString& ticket)
{
    const auto run = runs_.value(id);
    if (run && run->agent) run->agent->discard(action, ticket);
}

void SessionService::update(const std::shared_ptr<Run>& run, PublicUpdate event)
{
    if (!activeAgent(run)) {
        run->stop.requestCancel();
        return;
    }
    if (event.id.isEmpty() || event.id.startsWith("session.decision/") || event.kind.startsWith("decision_") ||
        event.kind.startsWith("workspace_review")) return;
    const auto& scope = *run->agent;
    if (event.kind == "delegation_started" || event.kind == "delegation_completed") {
        const auto expected = event.kind == "delegation_started" ? "delegation.started" : "delegation.completed";
        if (scope.preset != "delegated-review" || event.id != expected ||
            event.text != delegatedReviewChildId(run->admission.runId)) return;
    }
    if (event.kind == "plan_step") {
        if (scope.preset != "plan" || !scope.featureFinal) return;
        const auto lines = scope.featureFinal->split('\n');
        const int number = event.id.section('.', -1).toInt();
        if (number < 1 || number > lines.size() || event.id != "plan.step." + QString::number(number) ||
            lines.at(number - 1) != "- [ ] " + event.text) return;
    }
    if (event.kind == "skill_activated" || event.id == "skill.activated") {
        if (scope.searchSkill && !scope.searchSkill->activated) return;
        const auto& selected = scope.preset == "skill-routing" ? scope.selectedSkill : scope.preset;
        if (event.kind != "skill_activated" || event.id != "skill.activated" || !isSkillPreset(selected) ||
            event.text != selected) return;
    }
    if (event.kind == "approval_requested") {
        // Never display an approval scope supplied by the requesting agent.
        event.text = run->agent->approval(event.id);
        if (event.text.isEmpty()) {
            run->stop.requestCancel();
            return;
        }
    }
    onDisk([this, run, event = std::move(event)](HistoryLane::Storage& db) {
        const auto inserted = db->appendPublicEvent(run->admission.runId, event.id, event.kind, event.text);
        if (inserted && !run->scheduleId.isEmpty() && event.kind == "approval_requested") {
            const auto& route = run->agent->baseline.route;
            const auto& material = run->agent->materials.front();
            if (event.id != "workflow-read" || !db->recordScheduledWorkflowRead(run->admission, {"vllm", route.model, route.endpoint},
                material.id, material.sha256, event.text, QDateTime::currentMSecsSinceEpoch()))
                throw std::runtime_error("Scheduled material grant expired");
        }
        return [this, run, event, inserted, state = catalog_.read(*db)] {
            if (!inserted) return;
            if (event.kind == "approval_requested" && activeAgent(run)) {
                if (run->scheduleId.isEmpty()) {
                    run->pendingAction = event.id;
                    run->pendingSummary = event.text;
                } else {
                    bool accepted = false;
                    if (run->agent->decide(event.id, true)) {
                        const auto status = agent_->withService([&](AgentPort& agent) {
                            accepted = agent.answer(run->admission.runId, event.id, true);
                        });
                        accepted &= status.hasValue();
                    }
                    if (!accepted) run->stop.requestCancel();
                }
            }
            replace(state);
        };
    }, [this, run](const QString& reason) {
        run->stop.requestCancel();
        snapshot_.error = reason;
        publish();
    });
}

Task SessionService::answer(QString id, QString action, bool allow)
{
    return answerChecked(std::move(id), std::move(action), allow, false);
}

Task SessionService::answerChecked(QString id, QString action, bool allow, bool retainOriginal)
{
    const auto run = runs_.value(id);
    if (!run || !run->agent || action.isEmpty() || action != run->pendingAction ||
        snapshot_.selectedId != run->admission.conversationId) return denied(tr("审批已失效。"));
    if (!activeAgent(run) || run->agent->approval(action) != run->pendingSummary) {
        run->stop.requestCancel();
        return denied(tr("审批范围或模型设置已变更。"));
    }
    if (retainOriginal) {
        if (!allow || readArtifacts().pendingReads.value(id) != action)
            return denied(tr("原文留存授权已失效。"));
        run->retainPermission = readLifetime_.token();
    }
    if (run->goal) return approveGoalSearch(run, allow);
    const auto summary = run->pendingSummary + (retainOriginal ? tr("\n已另行同意在本机保留超出片段上限的原文。") : QString{});
    run->pendingAction.clear();
    run->pendingSummary.clear();
    for (auto& turn : snapshot_.turns) {
        if (turn.runId != id) continue;
        turn.pendingActionId.clear();
        turn.pendingActionSummary.clear();
    }
    publish();
    pr::Promise<void> done;
    onDisk([this, id, action, allow, retainOriginal, summary, run, done, directory = run->agent->directory,
            preset = run->agent->preset](HistoryLane::Storage& db) {
        if (run->stop.token().isCancellationRequested()) throw std::runtime_error("Approval expired");
        const bool stored = isWorkspaceSearchSkillPreset(preset)
            ? db->recordWorkspaceSearchSkillDecision(run->admission, directory, preset, action, allow, summary)
            : db->appendPublicEvent(id, "session.decision/" + action, allow ? "decision_allowed" : "decision_denied", summary);
        if (!stored) throw std::runtime_error("Approval expired");
        return [this, run, id, action, allow, retainOriginal, done, state = catalog_.read(*db)] {
            bool accepted = false;
            if (activeAgent(run) && (!retainOriginal || (readAvailable() && run->retainPermission &&
                    !run->retainPermission->isCancellationRequested())) && run->agent->decide(action, allow, retainOriginal)) {
                const auto result = agent_->withService([&](AgentPort& agent) { accepted = agent.answer(id, action, allow); });
                accepted &= result.hasValue();
            }
            if (!accepted) run->stop.requestCancel();
            replace(state);
            if (accepted) done.resolve();
            else done.reject(pr::makeError(pr::ErrorCode::InvalidArgument, "Approval is no longer active"));
        };
    }, [run, done](const QString& reason) {
        run->stop.requestCancel();
        done.reject(pr::makeError(pr::ErrorCode::ConfigIo, reason.toStdString()));
    });
    return done.task();
}
}
