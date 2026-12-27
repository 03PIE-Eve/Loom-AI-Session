/** @file presets.cpp
 * @brief 维护会话可见的模式和模型步骤。
 */
#include "session_service.hpp"
#include "skill_route.hpp"
#include <loom_ai/workspace_search_skill.hpp>
#include <algorithm>
#include <stdexcept>

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;
namespace {
Task denied(const QString& message)
{
    return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, message.toStdString()));
}

bool decodePlan(const QString& text, PlanReply& plan)
{
    if (text.size() > 16384 || !text.isValidUtf16()) return false;
    const auto object = QJsonDocument::fromJson(text.toUtf8()).object();
    if (object.size() != 1 || !object.value("steps").isArray()) return false;
    PlanReply result;
    for (const auto& item : object.value("steps").toArray()) {
        const auto step = item.toObject();
        if (step.size() != 1 || !step.value("text").isString()) return false;
        result.steps.append({step.value("text").toString()});
    }
    if (!validPlan(result)) return false;
    plan = std::move(result);
    return true;
}

GatewayRequest textRequest(const AgentScope& scope, pr::CancellationToken cancel, const QString& instructions)
{
    GatewayRequest request = scope.baseline;
    request.cancel = cancel;
    request.messages = {{"system", QStringLiteral("Apply the selected text skill to this user message. "
                           "Follow the user's requested language and format.\n\n") + instructions},
                        scope.baseline.messages.last()};
    return request;
}
}

QVector<AgentPreset> SessionService::presets() const
{
    QVector<AgentPreset> supported;
    const auto& provider = searchService<AgentPresetPort>();
    if (retiring() || !agent_ || !harness_) return supported;
    if (provider) provider->withService([&](AgentPresetPort& catalog) {
        for (const auto& item : catalog.presets()) {
            const auto& id = item.id;
            if (id == "analysis" || id == "plan" || id == "skill-routing" || id == "delegated-review" ||
                (id == platformPreset && platform_) ||
                (id == "material-workflow" && receipts_ && !materialTools().isEmpty()) ||
                (isSkillPreset(id) && (!isWorkspaceSearchSkillPreset(id) || literalSkillTool()))) supported.append(item);
        }
    });
    if (reviewAvailable()) supported.append({"plan-review", tr("制定计划并审核")});
    if (const auto definition = teamDefinition()) supported.append({teamTextPreset, definition->label});
    return supported;
}

bool SessionService::offers(const QString& preset) const
{
    for (const auto& item : presets()) if (item.id == preset) return true;
    return false;
}

/** @brief 目录变化都通知界面，只有重试范围或工具变化才撤回原确认。 */
void SessionService::refreshPresets()
{
    const auto choices = presets();
    const auto& old = snapshot_.presets;
    const bool toolsChanged = retryTools_ && !sameTools(*retryTools_, materialTools());
    if (!toolsChanged && std::equal(choices.cbegin(), choices.cend(), old.cbegin(), old.cend(),
            [](const AgentPreset& a, const AgentPreset& b) { return a.id == b.id && a.label == b.label; })) return;
    const bool retryChanged = toolsChanged || !sameRetryPresets(old, choices);
    snapshot_.presets = choices;
    if (retryChanged) refreshRetries(true);
    publish();
}

Task SessionService::featureCall(const std::shared_ptr<Run>& run, GatewayRequest request, Delta delta,
                                 std::function<bool(const GatewayReply&)> accept)
{
    if (!activeAgent(run) || run->agent->calling || request.cancel.isCancellationRequested())
        return denied(tr("此模型步骤已失效。"));
    run->agent->calling = true;
    const auto token = request.cancel;
    auto reply = std::make_shared<std::optional<pr::Result<GatewayReply>>>();
    auto task = gateway_.invoke([this, request = std::move(request), delta, reply](GatewayPort& gateway) mutable {
        if (retiring() || request.cancel.isCancellationRequested()) return denied(tr("模型步骤已取消。"));
        auto pending = gateway.generate(std::move(request), delta);
        return pending.thenOn(scheduler_, [reply](const pr::Result<GatewayReply>& value) { reply->emplace(value); });
    });
    pr::Promise<void> done;
    task.thenOn(scheduler_, [this, run, token, accept = std::move(accept), reply, done](const pr::Result<void>& status) {
        auto& scope = *run->agent;
        scope.calling = false;
        if (!status.hasValue()) done.reject(status.error());
        else if (*reply && !(*reply)->hasValue()) done.reject((*reply)->error());
        else if (!*reply || (*reply)->value().cancelled || !activeAgent(run) || token.isCancellationRequested())
            done.reject(pr::makeError(pr::ErrorCode::OperationCancelled, "Model call cancelled"));
        else {
            const auto& response = (*reply)->value();
            if (!scope.meter(response.inputTokens, response.outputTokens) || !accept(response))
                done.reject(pr::makeError(pr::ErrorCode::AbiProtocol, "Model result does not match the admitted mode"));
            else done.resolve();
        }
    });
    return done.task();
}

Task SessionService::plan(const QString& id, pr::CancellationToken cancel, std::shared_ptr<PlanReply> output)
{
    const auto run = runs_.value(id);
    if (!output || !activeAgent(run) || run->agent->textConsumed ||
        (run->agent->preset != "plan" && (!run->reviewScope || run->reviewLifetime.isCancellationRequested())))
        return denied(tr("计划请求已失效。"));
    run->agent->textConsumed = true;
    auto request = run->agent->baseline;
    request.output = GatewayOutput::Plan;
    request.cancel = cancel;
    request.messages.prepend({"system", QStringLiteral(
        "Propose a concrete ordered plan for the last user's request in their language. Return only a JSON object "
        "with a steps array of 1 to 12 items, each with exactly one text property. Each action must be distinct, "
        "on one line, at most 240 characters. Describe proposed work without claiming it is already done.")});
    return featureCall(run, std::move(request), {}, [output, run](const GatewayReply& value) {
        if (!value.toolCalls.isEmpty() || !decodePlan(value.text, *output)) return false;
        if (run->reviewScope) {
            run->plannedDigest = planReviewDigest({*run->reviewScope, *output});
            return !run->plannedDigest.isEmpty();
        }
        QStringList lines;
        for (const auto& step : output->steps) lines.append(QStringLiteral("- [ ] ") + step.text);
        run->agent->featureFinal = lines.join('\n');
        return true;
    });
}

Task SessionService::checkStep(QString id, QString eventId, bool checked)
{
    if (retiring() || switching_ || snapshot_.selectedId.isEmpty() || !eventId.startsWith("plan.step."))
        return denied(tr("请选择计划步骤。"));
    pr::Promise<void> done;
    onDisk([this, id, eventId, checked, selected = snapshot_.selectedId, done](HistoryLane::Storage& db) {
        if (catalog_.selection != selected) throw std::runtime_error("Selection changed");
        db->setPlanStepChecked(selected, id, eventId, checked);
        return [this, done, state = catalog_.read(*db)] {
            replace(state);
            done.resolve();
        };
    }, [done](const QString& reason) {
        done.reject(pr::makeError(pr::ErrorCode::InvalidArgument, reason.toStdString()));
    });
    return done.task();
}

Task SessionService::generateWithSkill(QString id, QString preset, QString instructions, pr::CancellationToken cancel,
                                       Delta delta, std::shared_ptr<AgentReply> output)
{
    const auto run = runs_.value(id);
    if (!output || !activeAgent(run) || run->agent->preset != preset || run->agent->textConsumed ||
        isWorkspaceSearchSkillPreset(preset) || !matchesSkillInstructions(preset, instructions) || !offers(preset))
        return denied(tr("当前技能版本已失效。"));
    run->agent->textConsumed = true;
    return featureCall(run, textRequest(*run->agent, cancel, instructions), std::move(delta),
        [this, preset, output, run](const GatewayReply& reply) {
            if (!offers(preset) || !reply.toolCalls.isEmpty() || reply.text.trimmed().isEmpty()) return false;
            run->agent->featureFinal = reply.text;
            *output = {reply.text, {}};
            return true;
        });
}

Task SessionService::choose(QString id, QVector<SkillRouteChoice> choices, pr::CancellationToken cancel,
                            Delta delta, std::shared_ptr<ModelReply> output)
{
    const auto run = runs_.value(id);
    if (!output || !activeAgent(run) || run->agent->preset != "skill-routing" || run->agent->choiceMade ||
        !sameRouteDirectory(choices, run->agent->choices) || !sameRouteDirectory(choices, routeDirectory(presets())))
        return denied(tr("技能目录已变更。"));
    run->agent->choiceMade = true;
    auto request = run->agent->baseline;
    request.cancel = cancel;
    request.messages.prepend({"system", QStringLiteral(
        "Answer directly, or call skill exactly once to select a published text skill. "
        "The catalog contains names and titles only.\n")});
    setRouteDirectory(request, choices);
    return featureCall(run, std::move(request), {}, [this, run, output, delta](const GatewayReply& reply) {
        auto& scope = *run->agent;
        if (!sameRouteDirectory(scope.choices, routeDirectory(presets()))) return false;
        const auto selected = selectedSkill(reply, scope.choices);
        if (!selected) return false;
        scope.selectedSkill = *selected;
        if (selected->isEmpty()) {
            scope.featureFinal = reply.text;
            update(run, {"skill.direct", "skill_direct", {}});
            if (delta) delta(reply.text);
        } else update(run, {"skill.selected", "skill_selected", *selected});
        *output = {selected->isEmpty() ? reply.text : QString(), reply.toolCalls};
        return true;
    });
}

Task SessionService::apply(QString id, QString preset, QString instructions, pr::CancellationToken cancel,
                           Delta delta, std::shared_ptr<ModelReply> output)
{
    const auto run = runs_.value(id);
    if (!output || !activeAgent(run) || run->agent->preset != "skill-routing" || run->agent->textConsumed ||
        preset.isEmpty() || run->agent->selectedSkill != preset || !matchesSkillInstructions(preset, instructions) ||
        !sameRouteDirectory(run->agent->choices, routeDirectory(presets()))) return denied(tr("所选技能已失效。"));
    run->agent->textConsumed = true;
    return featureCall(run, textRequest(*run->agent, cancel, instructions), std::move(delta),
        [this, run, output](const GatewayReply& reply) {
            if (!sameRouteDirectory(run->agent->choices, routeDirectory(presets())) ||
                !reply.toolCalls.isEmpty() || reply.text.trimmed().isEmpty()) return false;
            run->agent->featureFinal = reply.text;
            *output = {reply.text, {}};
            return true;
        });
}
}
