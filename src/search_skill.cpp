#include "session_service.hpp"

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;

namespace {
Task rejected()
{
    return pr::failedTask(pr::makeError(pr::ErrorCode::ConfigConflict,
        "请重新确认工作区检索技能版本、目录、检索工具和本机模型。"));
}
}

std::optional<ToolDescription> SessionService::literalSkillTool() const
{
    const auto& provider = searchService<WorkspaceSearchToolPort>();
    if (retiring() || !agent_ || !harness_ || !searchService<AgentPresetPort>() || !files_ || !provider ||
        !agent_->withService([](AgentPort&) {}).hasValue() || !harness_->withService([](HarnessPort&) {}).hasValue() ||
        !files_->withService([](WorkspaceFilesPort&) {}).hasValue()) return {};
    ToolDescription tool;
    const auto access = provider->withService([&](WorkspaceSearchToolPort& port) { tool = port.describe(); });
    if (!access.hasValue() || tool.name != workspaceSearchToolName || tool.function.value("name") != tool.name ||
        !goal_control_detail::validId(tool.generation)) return {};
    return tool;
}

QString SessionService::generation() const
{
    const auto tool = literalSkillTool();
    return tool ? tool->generation : QString{};
}

Task SessionService::submitSkill(SubmitIntent input, QString generation)
{
    const auto tool = literalSkillTool();
    if (!tool || tool->generation != generation || !input.agent || !isWorkspaceSearchSkillPreset(input.presetId) ||
        !input.currentOnly || !input.historyApproval.isEmpty() || input.file || input.image || input.document ||
        !input.search || input.sessionId != snapshot_.selectedId || archived_ || snapshot_.busy ||
        input.search->workspaceId.isEmpty() || input.search->workspaceId != snapshot_.selectedWorkspaceId ||
        (!input.workspaceId.isEmpty() && input.workspaceId != input.search->workspaceId) ||
        !localModelRouteValid({"vllm", input.route.model, input.route.endpoint})) return rejected();
    return submitChecked(std::move(input), {}, {}, tool);
}

Task SessionService::activate(WorkspaceSearchSkillActivation activation, pr::CancellationToken stop)
{
    const auto run = runs_.value(activation.runId);
    if (stop.isCancellationRequested() || !activeAgent(run)) return rejected();
    auto& scope = *run->agent;
    const auto& skill = scope.searchSkill;
    if (!skill || skill->activated || scope.calling || !scope.search || !scope.search->current() ||
        !matchesWorkspaceSearchSkillActivation(activation, run->admission.runId, scope.preset, skill->tool.generation) ||
        scope.baseline.messages.size() != 2 || scope.baseline.messages.first().role != "system") return rejected();
    scope.baseline.messages.first().text += QStringLiteral("\n\n") + activation.instructions;
    skill->lifetime = stop;
    skill->activated = true;
    return pr::completedTask();
}
} // namespace loom_ai
