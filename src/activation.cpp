/** @file activation.cpp
 * @brief 将会话服务、持久化资源和各自可撤销的增强绑定到当前网关代次。
 */
#include "session_service.hpp"
#include "reminders.hpp"
#include "schedules.hpp"
#include "workspace_authorization.hpp"
#include <plugin_runtime/composition.hpp>

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;

/** @brief 网关就绪后启动会话，网关换代前等待旧历史库写入者退出。 */
pr::Task<void> activateSession(pr::Context root, HistoryLocation location, QString profile,
                               std::shared_ptr<RunDiagnostics> diagnostics)
{
    pr::Runtime publisher([location = std::move(location), profile = std::move(profile),
                           diagnostics = std::move(diagnostics)](pr::Context context) {
        const auto gateway = context.consume<GatewayPort>({gatewayKey});
        if (!gateway.hasValue()) return pr::failedTask(gateway.error());
        auto session = std::make_shared<SessionService>(gateway.value(), location, profile, diagnostics);
        const auto setter = [session](auto set) {
            return [session, set](auto source) { (session.get()->*set)(std::move(source)); };
        };
        auto effect = context.effect([session](pr::EffectSetupContext setup) {
            auto cleanup = setup.addCleanup([session] { return session->stop(); });
            if (!cleanup.hasValue()) return pr::failedTask(cleanup.error());
            return session->open(setup.cancellation());
        }, "loom.ai.session.storage");
        if (!effect.hasValue()) return pr::failedTask(effect.error());
        auto provided = context.provide<SessionPort>({sessionKey}, session);
        if (!provided.hasValue()) return pr::failedTask(provided.error());
        auto directories = context.provide<DirectoryReferenceSessionPort>({directoryReferenceSessionKey}, session);
        if (!directories.hasValue()) return pr::failedTask(directories.error());
        auto previewsOfMaterials = context.provide<MaterialPreviewSessionPort>({materialPreviewSessionKey}, session);
        if (!previewsOfMaterials.hasValue()) return pr::failedTask(previewsOfMaterials.error());
        const auto reviewSession = context.provide<WorkspaceReviewSessionPort>({workspaceReviewSessionKey}, session);
        if (!reviewSession.hasValue()) return pr::failedTask(reviewSession.error());
        const auto fileReviews = pr::observeService<WorkspaceReviewPort>(context, {workspaceReviewKey},
            setter(&SessionService::bindWorkspaceReviews));
        if (!fileReviews.hasValue()) return pr::failedTask(fileReviews.error());
        auto skillUi = context.provide<WorkspaceSearchSkillSessionPort>({workspaceSearchSkillSessionKey}, session);
        if (!skillUi.hasValue()) return pr::failedTask(skillUi.error());
        auto skillModel = context.provide<WorkspaceSearchSkillModelPort>({workspaceSearchSkillModelKey}, session);
        if (!skillModel.hasValue()) return pr::failedTask(skillModel.error());
        auto retry = context.provide<RetrySessionPort>({retrySessionKey}, session);
        if (!retry.hasValue()) return pr::failedTask(retry.error());
        auto meter = context.provide<AgentContextPort>({agentContextKey}, session);
        if (!meter.hasValue()) return pr::failedTask(meter.error());
        auto summary = context.provide<SessionSummaryPort>({sessionSummaryKey}, session);
        if (!summary.hasValue()) return pr::failedTask(summary.error());
        auto automatic = context.provide<AutoCompactionSessionPort>({autoCompactionSessionKey}, session);
        if (!automatic.hasValue()) return pr::failedTask(automatic.error());
        auto model = context.provide<ModelPort>({modelKey}, session);
        if (!model.hasValue()) return pr::failedTask(model.error());
        auto source = context.provide<MaterialSourcePort>({materialSourceKey}, session);
        if (!source.hasValue()) return pr::failedTask(source.error());
        auto planning = context.provide<PlanningPort>({planningKey}, session);
        if (!planning.hasValue()) return pr::failedTask(planning.error());
        auto reviewUi = context.provide<PlanReviewSessionPort>({planReviewSessionKey}, session);
        if (!reviewUi.hasValue()) return pr::failedTask(reviewUi.error());
        const auto reviewAgent = pr::observeService<PlanReviewPort>(context, {planReviewKey},
            setter(&SessionService::bindPlanReviews));
        if (!reviewAgent.hasValue()) return pr::failedTask(reviewAgent.error());
        auto skill = context.provide<SkillModelPort>({skillModelKey}, session);
        if (!skill.hasValue()) return pr::failedTask(skill.error());
        auto routing = context.provide<SkillRoutingPort>({skillRoutingKey}, session);
        if (!routing.hasValue()) return pr::failedTask(routing.error());
        auto questions = context.provide<UserQuestionModelPort>({userQuestionModelKey}, session);
        if (!questions.hasValue()) return pr::failedTask(questions.error());
        auto details = context.provide<SessionDetailsPort>({sessionDetailsKey}, session);
        if (!details.hasValue()) return pr::failedTask(details.error());
        auto historySearch = context.provide<HistorySearchSessionPort>({historySearchSessionKey}, session);
        if (!historySearch.hasValue()) return pr::failedTask(historySearch.error());
        auto titles = context.provide<TitleSessionPort>({titleSessionKey}, session);
        if (!titles.hasValue()) return pr::failedTask(titles.error());
        auto goals = context.provide<GoalSessionPort>({goalSessionKey}, session);
        if (!goals.hasValue()) return pr::failedTask(goals.error());
        auto simpleGoal = context.provide<GoalModelPort>({goalModelKey}, session);
        if (!simpleGoal.hasValue()) return pr::failedTask(simpleGoal.error());
        auto controlGoal = context.provide<GoalControlModelPort>({goalControlModelKey}, session);
        if (!controlGoal.hasValue()) return pr::failedTask(controlGoal.error());
        auto searchGoal = context.provide<GoalWorkspaceSearchModelPort>({goalWorkspaceSearchModelKey}, session);
        if (!searchGoal.hasValue()) return pr::failedTask(searchGoal.error());
        auto basic = pr::observeService<GoalRoundPort>(context, {goalRoundKey},
            setter(&SessionService::bindGoals<GoalRoundPort>));
        if (!basic.hasValue()) return pr::failedTask(basic.error());
        auto control = pr::observeService<GoalControlRoundPort>(context, {goalControlRoundKey},
            setter(&SessionService::bindGoals<GoalControlRoundPort>));
        if (!control.hasValue()) return pr::failedTask(control.error());
        auto scoped = pr::observeService<GoalWorkspaceSearchRoundPort>(context, {goalWorkspaceSearchRoundKey},
            setter(&SessionService::bindGoals<GoalWorkspaceSearchRoundPort>));
        if (!scoped.hasValue()) return pr::failedTask(scoped.error());
        auto workflow = context.provide<WorkflowSessionPort>({workflowSessionKey}, session);
        if (!workflow.hasValue()) return pr::failedTask(workflow.error());
        auto questionHistory = context.provide<QuestionHistorySessionPort>({questionHistorySessionKey}, session);
        if (!questionHistory.hasValue()) return pr::failedTask(questionHistory.error());
        auto stages = context.provide<WorkflowStageModelPort>({workflowStageModelKey}, session);
        if (!stages.hasValue()) return pr::failedTask(stages.error());
        auto review = context.provide<DelegatedReviewPort>({delegatedReviewKey}, session);
        if (!review.hasValue()) return pr::failedTask(review.error());
        auto roles = context.provide<TeamTextModelPort>({teamTextModelKey}, session);
        if (!roles.hasValue()) return pr::failedTask(roles.error());
        auto materialFlow = context.provide<WorkflowMaterialPort>({workflowMaterialKey}, session);
        if (!materialFlow.hasValue()) return pr::failedTask(materialFlow.error());
        const auto receipts = pr::observeService<ActionReceiptPort>(context, {actionReceiptsKey},
            setter(&SessionService::receipts));
        if (!receipts.hasValue()) return pr::failedTask(receipts.error());
        const auto schedules = attachSchedules(context, session);
        if (!schedules.hasValue()) return pr::failedTask(schedules.error());
        const auto team = pr::observeService<TeamTextPort>(context, {teamTextKey},
            setter(&SessionService::team));
        if (!team.hasValue()) return pr::failedTask(team.error());
        const auto board = pr::observeService<TeamTextBoardPort>(context, {teamTextBoardKey},
            setter(&SessionService::teamBoard));
        if (!board.hasValue()) return pr::failedTask(board.error());
        const auto templates = pr::observeService<WorkflowTemplatePort>(context, {workflowTemplateKey},
            setter(&SessionService::workflow));
        if (!templates.hasValue()) return pr::failedTask(templates.error());
        const auto question = pr::observeService<UserQuestionPort>(context, {userQuestionKey},
            setter(&SessionService::questions));
        if (!question.hasValue()) return pr::failedTask(question.error());
        const auto lookup = [session](const QString& id) { return session->searchScope(id); };
        auto literal = context.provide<WorkspaceSearchAuthorizationPort>({workspaceSearchAuthorizationKey},
                std::make_shared<workspace::Literal>(lookup));
        if (!literal.hasValue()) return pr::failedTask(literal.error());
        const auto retention = context.provide<WorkspaceSearchRetentionPort>({workspaceSearchRetentionKey}, session);
        if (!retention.hasValue()) return pr::failedTask(retention.error());
        auto pattern = context.provide<WorkspaceQueryAuthorizationPort>({workspaceQueryAuthorizationKey},
                std::make_shared<workspace::Pattern>(lookup));
        if (!pattern.hasValue()) return pr::failedTask(pattern.error());
        auto read = context.provide<WorkspaceReadAuthorizationPort>({workspaceReadAuthorizationKey},
                std::make_shared<workspace::Read>(lookup));
        if (!read.hasValue()) return pr::failedTask(read.error());
        auto retain = context.provide<WorkspaceReadArtifactAuthorizationPort>({workspaceReadArtifactAuthorizationKey}, session);
        if (!retain.hasValue()) return pr::failedTask(retain.error());
        auto previews = context.provide<ReadArtifactSessionPort>({readArtifactSessionKey}, session);
        if (!previews.hasValue()) return pr::failedTask(previews.error());
        const auto originals = pr::observeService<WorkspaceReadArtifactPort>(context, {workspaceReadArtifactKey},
            setter(&SessionService::bindReadArtifacts));
        if (!originals.hasValue()) return pr::failedTask(originals.error());
        const auto presets = pr::observeService<AgentPresetPort>(context, {agentPresetsKey},
            setter(&SessionService::bindSearch<AgentPresetPort>));
        if (!presets.hasValue()) return pr::failedTask(presets.error());
        const auto platform = pr::observeService<RunToolsPort>(context, {runToolsKey},
            setter(&SessionService::bindPlatform));
        if (!platform.hasValue()) return pr::failedTask(platform.error());
        const auto search = pr::observeService<WorkspaceSearchToolPort>(context, {workspaceSearchToolKey},
            setter(&SessionService::bindSearch<WorkspaceSearchToolPort>));
        if (!search.hasValue()) return pr::failedTask(search.error());
        const auto query = pr::observeService<WorkspaceQueryToolPort>(context, {workspaceQueryToolKey},
            setter(&SessionService::bindSearch<WorkspaceQueryToolPort>));
        if (!query.hasValue()) return pr::failedTask(query.error());
        const auto excerpt = pr::observeService<WorkspaceReadToolPort>(context, {workspaceReadToolKey},
            setter(&SessionService::bindSearch<WorkspaceReadToolPort>));
        if (!excerpt.hasValue()) return pr::failedTask(excerpt.error());
        const auto artifacts = pr::observeService<WorkspaceSearchArtifactPort>(context, {workspaceSearchArtifactKey},
            setter(&SessionService::bindSearch<WorkspaceSearchArtifactPort>));
        if (!artifacts.hasValue()) return pr::failedTask(artifacts.error());
        const auto reminders = attachReminders(context, session);
        if (!reminders.hasValue()) return pr::failedTask(reminders.error());
        const auto agent = pr::observeService<AgentPort>(context, {agentKey},
            setter(&SessionService::agent));
        if (!agent.hasValue()) return pr::failedTask(agent.error());
        const auto harness = pr::observeService<HarnessPort>(context, {harnessKey},
            setter(&SessionService::harness));
        if (!harness.hasValue()) return pr::failedTask(harness.error());
        const auto strategy = pr::observeService<CompactionPort>(context, {compactionKey},
            setter(&SessionService::strategy));
        if (!strategy.hasValue()) return pr::failedTask(strategy.error());
        const auto measured = pr::observeService<MeasuredCompactionPort>(context, {measuredCompactionKey},
            setter(&SessionService::measuredStrategy));
        if (!measured.hasValue()) return pr::failedTask(measured.error());
        const auto files = pr::observeService<WorkspaceFilesPort>(context, {workspaceFilesKey},
            setter(&SessionService::files));
        if (!files.hasValue()) return pr::failedTask(files.error());
        return effect.value().ready();
    }, {pr::ServiceRequirement::of<GatewayPort>({gatewayKey})},
       {pr::ServiceOutput::of<SessionPort>({sessionKey}), pr::ServiceOutput::of<SessionSummaryPort>({sessionSummaryKey}),
        pr::ServiceOutput::of<ModelPort>({modelKey}), pr::ServiceOutput::of<MaterialSourcePort>({materialSourceKey}),
        pr::ServiceOutput::of<PlanningPort>({planningKey}), pr::ServiceOutput::of<SkillModelPort>({skillModelKey}),
        pr::ServiceOutput::of<SkillRoutingPort>({skillRoutingKey}), pr::ServiceOutput::of<UserQuestionModelPort>({userQuestionModelKey}),
        pr::ServiceOutput::of<SessionDetailsPort>({sessionDetailsKey}), pr::ServiceOutput::of<WorkflowSessionPort>({workflowSessionKey}),
        pr::ServiceOutput::of<QuestionHistorySessionPort>({questionHistorySessionKey}),
        pr::ServiceOutput::of<HistorySearchSessionPort>({historySearchSessionKey}),
        pr::ServiceOutput::of<RetrySessionPort>({retrySessionKey}),
        pr::ServiceOutput::of<AutoCompactionSessionPort>({autoCompactionSessionKey}),
        pr::ServiceOutput::of<DirectoryReferenceSessionPort>({directoryReferenceSessionKey}),
        pr::ServiceOutput::of<MaterialPreviewSessionPort>({materialPreviewSessionKey}),
        pr::ServiceOutput::of<WorkspaceReviewSessionPort>({workspaceReviewSessionKey}),
        pr::ServiceOutput::of<WorkspaceSearchSkillSessionPort>({workspaceSearchSkillSessionKey}),
        pr::ServiceOutput::of<WorkspaceSearchSkillModelPort>({workspaceSearchSkillModelKey}),
        pr::ServiceOutput::of<WorkflowStageModelPort>({workflowStageModelKey}), pr::ServiceOutput::of<DelegatedReviewPort>({delegatedReviewKey}),
        pr::ServiceOutput::of<TeamTextModelPort>({teamTextModelKey}),
        pr::ServiceOutput::of<WorkflowMaterialPort>({workflowMaterialKey}),
        pr::ServiceOutput::of<AgentContextPort>({agentContextKey}),
        pr::ServiceOutput::of<PlanReviewSessionPort>({planReviewSessionKey}),
        pr::ServiceOutput::of<TitleSessionPort>({titleSessionKey}),
        pr::ServiceOutput::of<GoalSessionPort>({goalSessionKey}), pr::ServiceOutput::of<GoalModelPort>({goalModelKey}),
        pr::ServiceOutput::of<GoalControlModelPort>({goalControlModelKey}),
        pr::ServiceOutput::of<GoalWorkspaceSearchModelPort>({goalWorkspaceSearchModelKey}),
        pr::ServiceOutput::of<WorkspaceSearchAuthorizationPort>({workspaceSearchAuthorizationKey}),
        pr::ServiceOutput::of<WorkspaceSearchRetentionPort>({workspaceSearchRetentionKey}),
        pr::ServiceOutput::of<WorkspaceQueryAuthorizationPort>({workspaceQueryAuthorizationKey}),
        pr::ServiceOutput::of<WorkspaceReadArtifactAuthorizationPort>({workspaceReadArtifactAuthorizationKey}),
        pr::ServiceOutput::of<ReadArtifactSessionPort>({readArtifactSessionKey}),
        pr::ServiceOutput::of<WorkspaceReadAuthorizationPort>({workspaceReadAuthorizationKey})});
    const auto child = root.inject(publisher);
    return child.hasValue() ? pr::completedTask() : pr::failedTask(child.error());
}
}
