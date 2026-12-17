#pragma once

#include "history_lane.hpp"
#include "history_location.hpp"
#include "run_diagnostics.hpp"
#include "agent_scope.hpp"
#include "goal_state.hpp"
#include "team_progress.hpp"
#include "retries.hpp"
#include <loom_ai/compaction.hpp>
#include <loom_ai/auto_compaction.hpp>
#include <loom_ai/directory_reference_session.hpp>
#include <loom_ai/material_preview_session.hpp>
#include <loom_ai/agent_presets.hpp>
#include <loom_ai/agent_context.hpp>
#include <loom_ai/material_source.hpp>
#include <loom_ai/planning.hpp>
#include <loom_ai/plan_review_session.hpp>
#include <loom_ai/history_search_session.hpp>
#include <loom_ai/read_artifact_session.hpp>
#include <loom_ai/workflow_session.hpp>
#include <loom_ai/question_history_session.hpp>
#include <loom_ai/title_session.hpp>
#include <loom_ai/workflow_material.hpp>
#include <loom_ai/action_receipts.hpp>
#include <loom_ai/delegated_review.hpp>
#include <loom_ai/workspace_files.hpp>
#include <loom_ai/workspace_review_session.hpp>
#include <loom_ai/workspace_search_retention.hpp>
#include <loom_ai/workspace_search_skill_session.hpp>
#include <plugin_runtime/qt/scheduler.hpp>
#include <QCache>
#include <QHash>
#include <QSet>
#include <QTimer>
#include <tuple>
#include <type_traits>

namespace loom_ai {

class SessionService final : public QObject, public ports::SessionPort, public ports::SessionSummaryPort,
                             public ports::ModelPort, public ports::MaterialSourcePort, public ports::PlanningPort,
                             public ports::SkillModelPort, public ports::SkillRoutingPort, public ports::UserQuestionModelPort,
                             public ports::SessionDetailsPort, public ports::WorkflowSessionPort, public ports::WorkflowStageModelPort,
                             public ports::QuestionHistorySessionPort,
                             public ports::DelegatedReviewPort, public ports::TeamTextModelPort, public ports::TitleSessionPort,
                             public ports::GoalSessionPort, public ports::GoalModelPort, public ports::GoalControlModelPort,
                             public ports::GoalWorkspaceSearchModelPort, public ports::WorkflowMaterialPort,
                             public ports::AgentContextPort, public ports::ReadArtifactSessionPort,
                             public ports::WorkspaceReadArtifactAuthorizationPort, public ports::PlanReviewSessionPort,
                             public ports::HistorySearchSessionPort, public ports::RetrySessionPort,
                             public ports::AutoCompactionSessionPort, public ports::DirectoryReferenceSessionPort,
                             public ports::MaterialPreviewSessionPort, public ports::WorkspaceReviewSessionPort,
                             public ports::WorkspaceSearchRetentionPort,
                             public ports::WorkspaceSearchSkillSessionPort, public ports::WorkspaceSearchSkillModelPort {
public:
    SessionService(plugin_runtime::ServiceRef<ports::GatewayPort>, HistoryLocation, QString profile,
                   std::shared_ptr<RunDiagnostics> = {});
    plugin_runtime::Task<void> open(plugin_runtime::CancellationToken);
    plugin_runtime::Task<void> stop();
    bool autoTitle() const override { return autoTitle_; }
    ports::Task setAutoTitle(bool) override;
    ports::AutoCompactionState autoCompaction(ports::ModelRoute) const override;
    ports::Task setAutoCompaction(QString, ports::ModelRoute, bool) override;
    ports::Task submitWithDirectories(ports::SubmitIntent, QVector<ports::DirectoryReference>,
                                      plugin_runtime::CancellationToken) override;
    QVector<ports::MaterialReference> materials(QString) const override;
    ports::Task preview(ports::MaterialReference, std::shared_ptr<QByteArray>) override;
    QString reviewGeneration() const override;
    ports::Task submitWithReview(ports::SubmitIntent, ports::WorkspaceReviewGrant, QVector<ports::DirectoryReference>,
                                plugin_runtime::CancellationToken) override;
    QVector<ports::WorkspaceReviewInfo> reviews(QString) const override;
    ports::Task previewReview(ports::WorkspaceReviewInfo, std::shared_ptr<ports::WorkspaceReviewReport>) override;
    QString generation() const override;
    ports::Task submitSkill(ports::SubmitIntent, QString) override;
    ports::Task activate(ports::WorkspaceSearchSkillActivation, plugin_runtime::CancellationToken) override;
    std::unique_ptr<ports::SessionSubscription> subscribe(
        std::function<void(const ports::SessionSnapshot&)>) override;
    plugin_runtime::Task<void> command(ports::SessionCommand) override;
    ports::Task search(ports::HistoryQuery, plugin_runtime::CancellationToken, std::shared_ptr<ports::HistoryResults>) override;
    ports::Task openHit(QString historyId, QString resultId, int index) override;
    ports::Task releaseIndex() override;
    QVector<ports::RetryOffer> retries() const override;
    ports::Task retry(QByteArray token, QString requestId, ports::ModelRoute route) override;
    plugin_runtime::Task<void> submit(ports::SubmitIntent) override;
    plugin_runtime::Task<void> cancel(QString runId) override;
    plugin_runtime::Task<void> answer(QString runId, QString actionId, bool allow) override;
    void agent(std::optional<plugin_runtime::ServiceRef<ports::AgentPort>>);
    void harness(std::optional<plugin_runtime::ServiceRef<ports::HarnessPort>>);
    plugin_runtime::Task<void> generate(ports::ModelStep, ports::Delta, std::shared_ptr<ports::ModelReply>) override;
    ports::Task measure(ports::ModelStep, int, std::shared_ptr<ports::AgentContextMeasurement>) override;
    ports::Task generateMeasured(QString, QString, plugin_runtime::CancellationToken, ports::Delta,
                                 std::shared_ptr<ports::ModelReply>) override;
    plugin_runtime::Result<QString> prepare(const QString&, const QString&, const ports::Material&) override;
    plugin_runtime::Result<ports::Material> checkout(const QString&, const QString&, const QString&) override;
    void discard(const QString&, const QString&, const QString&) override;
    plugin_runtime::Task<void> openSearchArtifact(QString, QString, std::shared_ptr<ports::WorkspaceSearchArtifact>) override;
    ports::Task checkStep(QString, QString, bool) override;
    ports::Task plan(const QString&, plugin_runtime::CancellationToken, std::shared_ptr<ports::PlanReply>) override;
    ports::Task generateWithSkill(QString, QString, QString, plugin_runtime::CancellationToken, ports::Delta,
                                  std::shared_ptr<ports::AgentReply>) override;
    ports::Task choose(QString, QVector<ports::SkillRouteChoice>, plugin_runtime::CancellationToken, ports::Delta,
                       std::shared_ptr<ports::ModelReply>) override;
    ports::Task apply(QString, QString, QString, plugin_runtime::CancellationToken, ports::Delta,
                      std::shared_ptr<ports::ModelReply>) override;
    ports::Task respond(ports::UserQuestionBatch, ports::UserQuestionSubmission, ports::ModelRoute) override;
    ports::Task generate(ports::UserQuestionScope, ports::ModelStep, ports::Delta, std::shared_ptr<ports::ModelReply>) override;
    std::shared_ptr<AgentScope> searchScope(const QString&) const;
    bool allowExtendedMatches(const ports::WorkspaceSearchArtifactKey&) const override;
    template<class Port> using Binding = std::optional<plugin_runtime::ServiceRef<Port>>;
    void bindWorkspaceReviews(Binding<ports::WorkspaceReviewPort>);
    void bindPlanReviews(Binding<ports::PlanReviewPort>);
    ports::PlanReviewSnapshot planReview() const override;
    ports::Task decidePlan(ports::PlanReviewScope, ports::PlanReviewDecision) override;
    void bindReadArtifacts(Binding<ports::WorkspaceReadArtifactPort>);
    ports::ReadArtifactSnapshot readArtifacts() const override;
    ports::Task approveAndRetain(QString, QString) override;
    ports::Task openReadArtifact(QString, QString, std::shared_ptr<ports::ReadArtifactPreview>) override;
    ports::Task submitReadExcerpt(ports::SubmitIntent, ports::ReadArtifactExcerpt) override;
    plugin_runtime::Result<bool> retain(const ports::WorkspaceReadAction&, const ports::WorkspaceReadTicket&,
                                        const ports::WorkspaceReadSelection&) override;
    plugin_runtime::Result<void> publish(const ports::WorkspaceReadReceipt&, const QString&,
                                         const ports::WorkspaceReadArtifactKey&) override;
    plugin_runtime::Result<void> authorizeOpen(const ports::WorkspaceReadArtifactKey&) override;
    void questions(Binding<ports::UserQuestionPort>);
    void team(Binding<ports::TeamTextPort>);
    void teamBoard(TeamProgress::Binding);
    void receipts(Binding<ports::ActionReceiptPort>);
    plugin_runtime::Result<ports::WorkflowScope> scope(const QString&) const override;
    plugin_runtime::Result<void> proposeRead(const QString&, const QString&) override;
    ports::Task summarize(const QString&, const QString&, const QString&, ports::Delta,
                          std::shared_ptr<ports::AgentReply>) override;
    void workflow(Binding<ports::WorkflowTemplatePort>);
    std::unique_ptr<ports::SessionSubscription> watch(std::function<void(const ports::GoalSessionSnapshot&)>) override;
    ports::Task command(ports::GoalCommand) override;
    ports::Task evaluate(ports::GoalRoundId, plugin_runtime::CancellationToken, std::shared_ptr<ports::GoalRoundReply>) override;
    ports::Task generate(ports::GoalControlStep, plugin_runtime::CancellationToken,
                         std::shared_ptr<ports::GoalControlStepReply>) override;
    ports::Task generate(ports::GoalWorkspaceSearchStep, plugin_runtime::CancellationToken,
                         std::shared_ptr<ports::GoalWorkspaceSearchStepReply>) override;
    ports::Task invokeTool(ports::GoalControlCall, plugin_runtime::CancellationToken,
                           std::shared_ptr<ports::GoalControlReceipt>) override;
    ports::Task search(ports::GoalWorkspaceSearchInvocation, plugin_runtime::CancellationToken,
                       std::shared_ptr<ports::GoalWorkspaceSearchReceipt>) override;
    template<class Port> void bindGoals(Binding<Port> value)
    {
        std::get<Binding<Port>>(goalServices_) = std::move(value);
        goalsChanged();
    }
    std::unique_ptr<ports::SessionSubscription> watch(std::function<void(const ports::SessionDetailsSnapshot&)>) override;
    std::unique_ptr<ports::SessionSubscription> watch(std::function<void(const ports::WorkflowSessionSnapshot&)>) override;
    std::unique_ptr<ports::SessionSubscription> watch(std::function<void(const ports::QuestionHistorySnapshot&)>) override;
    ports::Task diagnostics(QString, std::shared_ptr<ports::SessionDiagnostic>) override;
    ports::Task historyImage(QString, QString, std::shared_ptr<ports::SessionImage>) override;
    ports::Task review(QString, QString, plugin_runtime::CancellationToken, ports::Delta,
                       std::shared_ptr<ports::AgentReply>) override;
    ports::Task generate(ports::TeamTextModelRequest, plugin_runtime::CancellationToken,
                         std::shared_ptr<ports::TeamTextModelReply>) override;
    ports::Task start(ports::SubmitIntent, QString, QVector<ports::WorkflowTextField>) override;
    ports::Task resume(ports::WorkflowRunIdentity, ports::ModelRoute) override;
    ports::Task cancel(ports::WorkflowRunIdentity) override;
    ports::Task generate(ports::WorkflowStagePrompt, plugin_runtime::CancellationToken,
                         std::shared_ptr<QJsonObject>) override;
    /** @brief 能力桥撤回只影响平台模式，普通检索和直接问答保持原样。 */
    void bindPlatform(Binding<ports::RunToolsPort> value);
    template<class Port> void bindSearch(Binding<Port> value)
    {
        std::get<Binding<Port>>(searchServices_) = std::move(value);
        if constexpr (std::is_same_v<Port, ports::AgentPresetPort>) {
            snapshot_.presets = presets();
            refreshRetries(true);
        }
        searchChanged();
    }
    void strategy(std::optional<plugin_runtime::ServiceRef<ports::CompactionPort>>);
    void measuredStrategy(Binding<ports::MeasuredCompactionPort>);
    void files(std::optional<plugin_runtime::ServiceRef<ports::WorkspaceFilesPort>>);
    std::unique_ptr<ports::SessionSubscription> watch(std::function<void(const ports::SummarySnapshot&)>) override;
    plugin_runtime::Task<void> preview(QString, QString, ports::ModelRoute) override;
    plugin_runtime::Task<void> apply(QString, QString) override;
    plugin_runtime::Task<void> restore(QString) override;
    plugin_runtime::Task<void> cancelPreview(QString) override;

private:
    friend class Reminders;
    friend class Schedules;
    using Observer = std::function<void(const ports::SessionSnapshot&)>;
    using SummaryObserver = std::function<void(const ports::SummarySnapshot&)>;
    struct ViewState : ports::SessionSnapshot {
        QString active;
        QVector<RetryRecord> retryRecords;
        QVector<ports::MaterialReference> materialReferences;
        QVector<ports::WorkspaceReviewInfo> fileReviews;
        QStringList readArtifacts;
        bool archived = false;
        ports::SessionDetailsSnapshot details;
        std::optional<HistoryTeamBoardRun> liveTeam;
        ports::WorkflowSessionSnapshot workflows;
        ports::QuestionHistorySnapshot questionHistory;
        std::optional<HistoryGoal> goal;
        std::optional<HistoryPlanReview> review;
    };
    template<class State> struct Channel {
        using Callback = std::function<void(const State&)>;
        QVector<std::weak_ptr<Callback>> observers;
        State value;
        quint64 revision = 0;
        std::unique_ptr<ports::SessionSubscription> subscribe(Callback);
        void publish(State);
    };
    struct Question {
        ports::UserQuestionScope scope;
        QJsonArray continuation;
        std::optional<ports::UserQuestionBatch> offered;
        HistoryUserQuestionWire wire;
    };
    struct FileReview {
        QString workspace;
        ports::WorkspaceRoot root;
        plugin_runtime::CancellationToken binding;
        plugin_runtime::CancellationSource stop;
        std::shared_ptr<ports::WorkspaceReviewSnapshot> before;
        qint64 started = 0;
        bool comparing = false;
        QString metadata;
        std::shared_ptr<ports::WorkspaceReviewReport> report;
        void cancel() { stop.requestCancel(); before.reset(); }
    };
    struct Run {
        HistoryAdmission admission;
        std::shared_ptr<FileReview> fileReview;
        plugin_runtime::CancellationSource stop;
        QString draft;
        QStringList references;
        std::shared_ptr<AgentScope> agent;
        std::shared_ptr<Question> question;
        std::optional<ports::PlanReviewScope> reviewScope;
        QByteArray plannedDigest;
        plugin_runtime::CancellationToken reviewLifetime;
        std::optional<ports::TeamTextIdentity> team;
        std::optional<HistoryWorkflow> workflow;
        std::shared_ptr<GoalState> goal;
        QString scheduleId;
        std::function<bool()> scheduleValid;
        std::optional<ports::ModelRoute> titleRoute;
        plugin_runtime::CancellationToken titlePermission;
        QSet<QString> requestedStages;
        bool userCancelled = false;
        QString pendingAction, pendingSummary;
        QString searchMetadata;
        std::optional<HistoryWorkspaceSearchReference> artifact;
        std::optional<plugin_runtime::CancellationToken> retainPermission;
        ModelUsage preparation;
        bool finishing = false;
    };
    struct Admission;
    struct SearchPage {
        QString id;
        ports::HistoryQuery query;
        QVector<HistorySearchHit> hits;
        plugin_runtime::CancellationToken caller;
    };
    void invalidateSearch();
    struct ReadGrant {
        QString sessionId;
        HistoryWorkspaceReadReference reference;
        QByteArray permit;
        ports::ModelRoute route;
    };
    ports::Task answerChecked(QString, QString, bool allow, bool retainOriginal);
    struct DirectoryGrant {
        QString workspace;
        ports::WorkspaceRoot root;
        QStringList paths;
        plugin_runtime::CancellationToken revoked;
        std::shared_ptr<FileReview> review;
    };
    ports::Task submitReferenced(ports::SubmitIntent, QVector<ports::DirectoryReference>,
                                 plugin_runtime::CancellationToken, std::optional<ports::WorkspaceReviewGrant>);
    bool currentReview(const FileReview&) const;
    void captureReview(std::shared_ptr<FileReview>,
                       std::function<void(std::shared_ptr<ports::WorkspaceReviewSnapshot>)>);
    void beginReview(std::shared_ptr<Run>, ports::GatewayRequest);
    void endReview(std::shared_ptr<FileReview>, std::function<void()>);
    void rememberReview(const QString&);
    bool currentMaterial(const ports::MaterialReference&) const;
    void cancelMaterialPreviews();
    ports::Task submitChecked(ports::SubmitIntent, std::optional<HistoryWorkspaceReadReference> source,
                              std::optional<RetryRecord> retry = {}, std::optional<ports::ToolDescription> skill = {},
                              std::optional<DirectoryGrant> directories = {});
    void refreshRetries(bool agentChanged = false);
    bool retryServicesCurrent(const RetryRecord&) const;
    void revokeReadGrant();
    QString readOriginal(const ports::WorkspaceReadArtifactKey&);
    bool readAvailable() const;
    using ReadDelivery = std::function<ports::Task(HistoryWorkspaceReadReference, QString)>;
    ports::Task resolveRead(QString sessionId, QString runId, ReadDelivery);
    struct Catalog {
        QString directory, selection, filter, pendingWorkspace;
        ViewState read(HistoryStore&) const;
        void apply(HistoryStore&, const ports::SessionCommand&);
    };

    void publish();
    void loadTitlePolicy();
    void loadCompactionPolicy(const QString&);
    void flushCompactionRevocations() const;
    void observeCompactionRoute(const ports::ModelRoute&) const;
    bool automaticAvailable() const;
    void requestTitle(HistoryAdmission, ports::ModelRoute, QString, plugin_runtime::CancellationToken);
    void replace(ViewState);
    bool authorized(const ports::ModelRoute&) const;
    void publishSummary();
    void invalidatePreview();
    plugin_runtime::Task<void> writeSummary(std::optional<HistorySummary>);
    plugin_runtime::Task<void> changeRoot(ports::SessionCommand);
    void dispatch(const std::shared_ptr<Run>&, ports::GatewayRequest);
    void stream(const std::shared_ptr<Run>&, const QString&);
    void enhancedChanged();
    QVector<ports::ToolDescription> materialTools() const;
    bool activeAgent(const std::shared_ptr<Run>&) const;
    void startAgent(const std::shared_ptr<Run>&, ports::GatewayRequest);
    void prepareReviewedPlan(const std::shared_ptr<Run>&);
    bool reviewAvailable() const;
    std::optional<ports::GatewayRequest> composeAgentStep(const std::shared_ptr<Run>&, ports::ModelStep&, int, int&) const;
    ports::Task dispatchAgentStep(const std::shared_ptr<Run>&, ports::ModelStep, ports::GatewayRequest,
                                  plugin_runtime::CancellationToken, ports::Delta, std::shared_ptr<ports::ModelReply>);
    void update(const std::shared_ptr<Run>&, ports::PublicUpdate);
    template<class Port> const Binding<Port>& searchService() const { return std::get<Binding<Port>>(searchServices_); }
    void searchChanged();
    std::optional<ports::ToolDescription> literalSkillTool() const;
    bool beginSearch(const std::shared_ptr<Run>&, ports::GatewayRequest&);
    bool searchTools(ports::ModelStep&, ports::GatewayRequest&, AgentScope&) const;
    void collectSearchResult(const std::shared_ptr<Run>&);
    void refreshPresets();
    QVector<ports::AgentPreset> presets() const;
    bool offers(const QString&) const;
    ports::Task featureCall(const std::shared_ptr<Run>&, ports::GatewayRequest, ports::Delta,
                            std::function<bool(const ports::GatewayReply&)>);
    void ask(const std::shared_ptr<Run>&, std::optional<ports::UserQuestionBatch> = {},
             std::optional<ports::UserQuestionSubmission> = {});
    ports::Task cancelQuestion(ports::UserQuestionBatch);
    std::optional<ports::TeamTextDefinition> teamDefinition() const;
    void startTeam(const std::shared_ptr<Run>&, ports::GatewayRequest);
    void runWorkflow(const std::shared_ptr<Run>&, bool resume);
    void admitWorkflow(HistoryWorkflow, ports::ModelRoute, bool resume, ViewState, plugin_runtime::Promise<void>);
    void workflowUpdate(const std::shared_ptr<Run>&, ports::WorkflowRunSnapshot, bool final);
    void workflowFailure(const std::shared_ptr<Run>&, QString);
    void refreshTemplates(ports::WorkflowSessionSnapshot&) const;
    template<class Port> const Binding<Port>& goalService() const { return std::get<Binding<Port>>(goalServices_); }
    void goalsChanged();
    void publishGoal();
    bool goalActive(const std::shared_ptr<Run>&) const;
    QString goalSearchGeneration() const;
    void beginGoal(std::shared_ptr<GoalState>, ViewState);
    void finishGoal(const std::shared_ptr<Run>&, HistoryOutcome);
    ports::Task checkGoal(const std::shared_ptr<Run>&, plugin_runtime::CancellationToken, std::function<ports::Task()>);
    ports::Task goalStep(ports::GoalWorkspaceSearchStep, plugin_runtime::CancellationToken,
                         std::shared_ptr<ports::GoalWorkspaceSearchStepReply>, std::shared_ptr<ports::GoalControlStepReply>);
    ports::Task approveGoalSearch(const std::shared_ptr<Run>&, bool);
    std::optional<ports::WorkspaceSearchArtifact> artifact(const ports::WorkspaceSearchArtifactKey&) const;
    void settle(const std::shared_ptr<Run>&, HistoryOutcome, QString, ModelUsage = {});
    void saveResult(const std::shared_ptr<Run>&, HistoryOutcome, QString, ModelUsage);
    void closeWhenIdle();
    bool retiring() const;
    plugin_runtime::Task<void> openDirectory(QString path, bool initial);
    void onDisk(HistoryLane::Work, HistoryLane::Error);

    // This state and the SQLite connection are used exclusively by HistoryLane.
    Catalog catalog_;
    HistoryLane lane_;
    std::shared_ptr<RunDiagnostics> diagnostics_;
    const HistoryLocation location_;
    const QString profile_;

    plugin_runtime::ServiceRef<ports::GatewayPort> gateway_;
    std::shared_ptr<plugin_runtime::qt::QtScheduler> scheduler_;
    plugin_runtime::CancellationToken lifetime_;
    plugin_runtime::Promise<void> closed_;
    QTimer retirementCheck_;
    QTimer presetCheck_;
    bool switching_ = false, stopping_ = false, closing_ = false;
    int scheduleClaims_ = 0;
    bool autoTitle_ = false;
    QString historyId_;
    mutable std::optional<ports::ModelRoute> autoRoute_;
    mutable QHash<QString, quint64> autoRevisions_;
    mutable QSet<QString> revokedAuto_;
    plugin_runtime::CancellationSource titlePermission_;
    plugin_runtime::CancellationSource searchLifetime_;
    std::optional<SearchPage> searchPage_;
    QVector<RetryRecord> retryRecords_;
    QVector<ports::MaterialReference> materialReferences_;
    Binding<ports::WorkspaceReviewPort> fileReviewService_;
    QString fileReviewGeneration_;
    plugin_runtime::CancellationSource fileReviewBinding_;
    QVector<ports::WorkspaceReviewInfo> fileReviews_;
    QCache<QString, ports::WorkspaceReviewReport> fileReviewCache_{8192};
    plugin_runtime::CancellationSource previewLifetime_;
    plugin_runtime::CancellationToken directoryLifetime_;
    QVector<ports::RetryOffer> retryOffers_;
    std::optional<QVector<ports::ToolDescription>> retryTools_;
    plugin_runtime::CancellationSource retryAgentLifetime_;
    int pending_ = 0;
    std::shared_ptr<plugin_runtime::CancellationSource> admission_;
    bool preparingSummary_ = false, reading_ = false;
    bool admittingAutomatic_ = false;
    bool admittingAgent_ = false;
    std::optional<plugin_runtime::ServiceRef<ports::AgentPort>> agent_;
    std::optional<plugin_runtime::ServiceRef<ports::HarnessPort>> harness_;
    Binding<ports::RunToolsPort> platform_;
    std::tuple<Binding<ports::AgentPresetPort>, Binding<ports::WorkspaceSearchToolPort>,
               Binding<ports::WorkspaceQueryToolPort>, Binding<ports::WorkspaceReadToolPort>,
               Binding<ports::WorkspaceSearchArtifactPort>> searchServices_;
    bool admittingSearch_ = false;
    bool admittingExcerpt_ = false, archived_ = false, openingRead_ = false;
    quint64 readEpoch_ = 0;
    QStringList readArtifacts_;
    std::optional<ReadGrant> readGrant_;
    Binding<ports::WorkspaceReadArtifactPort> readStore_;
    std::optional<ports::WorkspaceReadArtifactKey> openPermission_;
    plugin_runtime::CancellationSource readLifetime_;
    Binding<ports::UserQuestionPort> questions_;
    Binding<ports::PlanReviewPort> reviews_;
    std::optional<HistoryPlanReview> reviewRecord_;
    QString reviewDecision_;
    plugin_runtime::CancellationSource reviewLifetime_;
    Binding<ports::TeamTextPort> team_;
    TeamProgress teamProgress_;
    void projectTeamProgress();
    Binding<ports::WorkflowTemplatePort> workflows_;
    Binding<ports::ActionReceiptPort> receipts_;
    Channel<ports::SessionDetailsSnapshot> details_;
    Channel<ports::WorkflowSessionSnapshot> workflowView_;
    Channel<ports::QuestionHistorySnapshot> questionHistory_;
    Channel<ports::GoalSessionSnapshot> goalView_;
    std::optional<HistoryGoal> goal_;
    std::tuple<Binding<ports::GoalRoundPort>, Binding<ports::GoalControlRoundPort>,
               Binding<ports::GoalWorkspaceSearchRoundPort>> goalServices_;
    ports::SessionSnapshot snapshot_;
    QVector<std::weak_ptr<Observer>> observers_;
    QHash<QString, std::shared_ptr<Run>> runs_;
    std::optional<plugin_runtime::ServiceRef<ports::CompactionPort>> strategy_;
    Binding<ports::MeasuredCompactionPort> measured_;
    std::optional<plugin_runtime::ServiceRef<ports::WorkspaceFilesPort>> files_;
    ports::SummarySnapshot summaries_;
    QVector<std::weak_ptr<SummaryObserver>> summaryObservers_;
    std::optional<HistorySummary> candidate_;
    ports::ModelRoute candidateRoute_;
    std::shared_ptr<plugin_runtime::CancellationSource> manual_, rootChange_;
    quint64 summaryRevision_ = 0;
};

plugin_runtime::Task<void> activateSession(plugin_runtime::Context, HistoryLocation, QString profile,
                                          std::shared_ptr<RunDiagnostics> = {});
}
