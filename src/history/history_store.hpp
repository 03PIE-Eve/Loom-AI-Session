#pragma once
#include "../context_scope.hpp"
#include "../model_usage.hpp"
#include <loom_ai/goal_workspace_search.hpp>
#include <loom_ai/material_preview_session.hpp>
#include <loom_ai/plan_review.hpp>
#include <loom_ai/scheduled_workflow.hpp>
#include <loom_ai/scheduled_workflow_calendar.hpp>
#include <loom_ai/team_text.hpp>
#include <loom_ai/user_question.hpp>
#include <loom_ai/workflow_template.hpp>
#include <loom_ai/workspace_read_artifact.hpp>
#include <loom_ai/workspace_search_artifact.hpp>

#include <QByteArray>
#include <QJsonDocument>
#include <QString>
#include <QStringList>
#include <QVector>
#include <functional>
#include <memory>
#include <optional>
#include <variant>

namespace loom_ai {

inline constexpr char teamTextPreset[] = "team-text";

struct HistoryConversation {
    QString id, title;
    bool pinned = false;
    bool archived = false;
    QString sourceRunId;
    QString preferredPreset;
    QString workspaceId;
    QString sourceConversationId;
};

struct HistoryWorkspace {
    QString id, name, rootPath, rootIdentity;
};

struct HistoryWorkspaceSearchReference {
    ports::WorkspaceSearchArtifactKey key;
    QByteArray sha256;
};

struct HistoryWorkspaceSearchRecord {
    QString metadata;
    std::optional<HistoryWorkspaceSearchReference> artifact;
};

struct HistoryWorkspaceReadReference {
    QString historyOwner, workspaceId, relativeFile;
    QByteArray scopeSha256;
    ports::WorkspaceReadArtifactKey key;
};

enum class HistorySearchKind { Prompt, Answer };

struct HistorySearchHit {
    QString conversationId, title, workspaceId, runId, snippet;
    HistorySearchKind kind = HistorySearchKind::Prompt;
};

struct HistoryIndexedSearchResult {
    QVector<HistorySearchHit> hits;
    bool ranked = false;
};

struct HistoryMaterial {
    QString name;
    QByteArray content;
    bool allowModelSend = false;
    QString approvedEndpoint;
    QString materialId;
    QByteArray sha256;  // Lowercase hex, calculated by the store.
};

struct HistoryImage {
    QString name;
    QByteArray content;
    QString mimeType;
    QByteArray sha256; // Lowercase hex, calculated by the store.
};

struct HistoryWorkspaceSearchSkillSelection {
    ports::WorkspaceSearchScope scope;
    QString generation;
};

struct HistorySubmission {
    QString conversationId, requestKey, prompt, provider, model, endpoint;
    QVector<HistoryMaterial> materials;
    QString mode = QStringLiteral("direct");
    QString presetId;
    QString workspaceId; // Used only on first submission, before a conversation exists.
    bool reviewFiles = false;
    std::optional<HistoryImage> image;
    bool allowAutomaticTitle = false;
    std::optional<HistoryWorkspaceSearchSkillSelection> workspaceSearchSkill;
    QByteArray searchScopeSha256;
};

struct HistoryAdmission {
    QString taskId, runId, attemptId;
    bool replayed = false;
    QString conversationId;
    QString diagnosticCode; // Issued only when a new Run is committed.
};

enum class HistoryPlanReviewState { Pending, Decided, Approved, Rejected, Expired };

struct HistoryPlanReview {
    ports::PlanReviewDraft draft;
    QByteArray digest;
    HistoryPlanReviewState state = HistoryPlanReviewState::Pending;
    ports::PlanReviewChoice choice = ports::PlanReviewChoice::Unspecified;
};

enum class HistoryUserQuestionState { Pending, Answered, Running, Completed, Cancelled, Failed, Interrupted, Expired };

struct HistoryUserQuestionWire {
    QString assistantText;
    QJsonObject toolCall;
};

struct HistoryUserQuestionExchange {
    ports::UserQuestionBatch batch;
    HistoryUserQuestionWire wire;
    std::optional<ports::UserQuestionSubmission> submission;
};

struct HistoryUserQuestion {
    ports::UserQuestionScope scope;
    HistoryAdmission admission;
    QString provider, model, endpoint;
    QJsonArray baseline;
    QVector<HistoryUserQuestionExchange> exchanges;
    HistoryUserQuestionState state = HistoryUserQuestionState::Running;
};

struct TemplateScheduleOccurrence {
    QString scope, scheduleId;
    qint64 dueAtUtcMs = 0;
};

struct HistoryWorkflowSchedule {
    TemplateScheduleOccurrence occurrence;
    qint64 expiresAtUtcMs = 0;
    bool dispatchStarted = false;
};

struct HistoryWorkflow {
    HistoryAdmission admission;
    ports::WorkflowRunRequest request;
    ports::WorkflowRunSnapshot snapshot;
    QString provider, model, endpoint;
    bool revoked = false;
    std::optional<HistoryWorkflowSchedule> schedule;
};

struct HistoryWorkflowStageAdmission {
    std::optional<QJsonObject> cached;
};

struct HistoryTurn {
    QString taskId, runId, attemptId, prompt, provider, model, endpoint, status, text;
    QVector<HistoryMaterial> materials;
    QString mode;
    QString presetId;
    std::optional<HistoryImage> image; // Transcript metadata only. Preview and retry load bytes on demand.
    bool hasWorkspaceReadArtifact = false;
    // Only an original, manual one-material workflow may authorize recovery.
    enum class ReadDecision { NotManual, None, Allowed, Blocked };
    ReadDecision workflowDecision = ReadDecision::NotManual;
};

struct HistoryEvent {
    qint64 seq;
    QString taskId, runId, kind, text;
    QString updateId;
    bool planStepChecked = false;
};

struct RunDiagnostic {
    enum class State { Started, Completed, Cancelled, Failed, Interrupted };
    QString code;
    State state;
};

struct HistoryDelegatedReview {
    QString runId, childId, prompt, report, model;
    bool copied = false;
};

struct HistoryTeamResultLink {
    QString runId, childId;
    ports::TeamTextRole role;
};

struct HistoryTeamRoleResult {
    QString prompt, report, model, status, error;
    ports::TeamTextRole role;
};

struct HistoryTeamBoardRun {
    ports::TeamTextIdentity identity;
    QString prompt, model;
    bool live;
};

enum class HistoryOutcome { Completed, Cancelled, Failed };
enum class HistoryTeamStop { Cancelled, Interrupted };
enum class HistoryTurnScope { Transcript, OrdinaryContext };

struct ConversationStatistics {
    qint64 tasks = 0, runs = 0, completedRuns = 0;
    ModelUsage usage;
};

class ConversationDiagnostics final {
public:
    QJsonDocument toJson() const;
    QVector<QString> correlationCodes() const;

private:
    friend class HistoryStore;

    static constexpr int maximumRuns = 100;

    struct Run {
        QString status, mode;
        bool inherited, retry, approvalRequested, approvalDenied, toolFailure;
        std::optional<ModelUsage> usage;
        QString diagnosticCode;
    };
    QVector<Run> runs_;
    bool truncated_ = false;
};

struct HistorySummary {
    QString conversationId, endRunId, text, endpoint, model;
    QByteArray digest;

    bool operator==(const HistorySummary& other) const
    {
        return conversationId == other.conversationId && endRunId == other.endRunId && text == other.text &&
            endpoint == other.endpoint && model == other.model && digest == other.digest;
    }
};

struct HistorySummaryUpdate {
    HistorySummary replacement;
    std::optional<HistorySummary> expected;
    QByteArray contextDigest;
    bool allowAttachedHistoryText = false;
    QByteArray currentInputDigest;
};

// Automatic summaries use only the question and answer from each eligible turn.
std::optional<QVector<ContextSummaryTurn>> contextTextTurns(const QVector<HistoryTurn>&, const HistorySubmission&,
                                                            bool allowAttachedHistoryText = false,
                                                            bool allowCurrentAttachment = false);
QByteArray contextCompactionInputDigest(const HistorySubmission&);

struct HistoryReminder {
    QString id, conversationId, title, prompt;
    qint64 dueAtUtcMs = 0;
};

struct HistoryScheduledRoute {
    QString provider, model, endpoint;
};
bool localModelRouteValid(const HistoryScheduledRoute&);

struct HistoryWorkflowExecution {
    HistoryScheduledRoute route;
    qint64 nowUtcMs = 0;
};

using TemplateScheduleDefinition = std::variant<ports::ScheduledWorkflowDefinition, ports::RecurringWorkflowDefinition>;
using TemplateScheduleEntry = std::variant<ports::ScheduledWorkflowEntry, ports::RecurringWorkflowEntry>;

enum class HistoryTemplateScheduleState { Arming, Armed, Cancelled, Expired, Exhausted, RouteChanged, ScopeChanged, InvalidRule, Missed };

struct HistoryTemplateScheduleGrant {
    TemplateScheduleDefinition definition;
    QString workspaceId, title, templateId;
    QVector<ports::WorkflowTextField> fields;
    HistoryScheduledRoute route;
    qint64 expiresAtUtcMs = 0;
    int maxAdmitted = 1;
};

struct HistoryTemplateSchedule {
    TemplateScheduleDefinition definition;
    QString workspaceId, title, templateId;
    HistoryScheduledRoute route;
    qint64 expiresAtUtcMs = 0;
    int maxAdmitted = 1, admittedCount = 0;
    HistoryTemplateScheduleState state = HistoryTemplateScheduleState::Arming;
    bool unsettledRun = false;
};

struct TemplateScheduleResolution {
    enum class Decision { Wait, AckSkipped, AckExisting, AckAdmitted };
    Decision decision = Decision::Wait;
    TemplateScheduleOccurrence occurrence;
};

struct PendingTemplateScheduleDispatch {
    TemplateScheduleOccurrence occurrence;
    bool acknowledged = false;
};

enum class HistoryScheduledWorkflowState { Arming, Armed, Due, Admitted, Cancelled, Missed, Expired, RouteChanged };

struct HistoryScheduledWorkflowGrant {
    ports::ScheduledWorkflowDefinition definition;
    QString title, prompt;
    HistoryScheduledRoute route;
    QString materialName;
    QByteArray materialBytes;
    qint64 expiresAtUtcMs = 0;
};

struct HistoryScheduledWorkflow {
    ports::ScheduledWorkflowDefinition definition;
    QString title, prompt;
    HistoryScheduledRoute route;
    QString materialName;
    QByteArray materialSha256;
    qint64 expiresAtUtcMs = 0;
    HistoryScheduledWorkflowState state = HistoryScheduledWorkflowState::Arming;
    QString runId;
};

struct HistoryScheduledWorkflowAdmission {
    HistoryAdmission admission;
    HistorySubmission input;
};

enum class HistoryRecurringWorkflowState { Arming, Armed, Cancelled, Expired, RouteChanged, Exhausted, InvalidRule };

struct HistoryRecurringWorkflowGrant {
    ports::RecurringWorkflowDefinition definition;
    QString title, prompt;
    HistoryScheduledRoute route;
    QString materialName;
    QByteArray materialBytes;
    qint64 expiresAtUtcMs = 0;
    int approvedRuns = 0;
};

struct HistoryRecurringWorkflow {
    ports::RecurringWorkflowDefinition definition;
    QString title, prompt;
    HistoryScheduledRoute route;
    QString materialName;
    QByteArray materialSha256;
    qint64 expiresAtUtcMs = 0;
    int approvedRuns = 0, admittedRuns = 0;
    HistoryRecurringWorkflowState state = HistoryRecurringWorkflowState::Arming;
    QString runId;
};

struct RecurringResolution {
    enum class Decision { Wait, AckSkipped, AckExisting, AckThenDispatch };
    Decision decision = Decision::Wait;
    std::optional<HistoryScheduledWorkflowAdmission> launch;
};

enum class HistoryGoalStatus { Paused, Ready, Running, Completed, Blocked };

struct HistoryGoal {
    QString conversationId, id, objective, activeRunId;
    quint64 revision = 0;
    int roundLimit = 0, admittedRounds = 0;
    HistoryGoalStatus status = HistoryGoalStatus::Paused;
    QString statusDetail;
};

struct HistoryGoalSearchSelection {
    ports::WorkspaceSearchScope scope;
    QString generation;
};

struct HistoryGoalAdmission {
    HistoryAdmission admission;
    ports::GoalRoundId round;
    QStringList previousReports;
    ports::GoalControlScope controlScope;
    std::optional<ports::GoalWorkspaceSearchRequest> searchRequest;
};

struct HistoryGoalSearchResult {
    ports::GoalWorkspaceSearchRequest request;
    ports::WorkspaceSearchScope scope;
    ports::GoalWorkspaceSearchReceipt receipt;
    ports::WorkspaceMatches matches;
};

// Synchronous. Create, use and destroy on the controller's serial worker.
// Storage, authorization metadata and admission errors throw std::runtime_error.
class HistoryStore final {
public:
    explicit HistoryStore(const QString& directory);
    ~HistoryStore();
    HistoryStore(const HistoryStore&) = delete;
    HistoryStore& operator=(const HistoryStore&) = delete;

    QString createWorkspace(const QString& name);
    QVector<HistoryWorkspace> workspaces() const;
    bool workspaceRootMatches(const QString& workspaceId, const QString& path, const QString& identity) const;
    void changeWorkspaceRoot(const HistoryWorkspace& expected, const QString& path, const QString& identity);
    void renameWorkspace(const QString& id, const QString& name);
    void removeWorkspace(const QString& id);
    void moveConversation(const QString& conversationId, const QString& workspaceId);
    QString createConversation(const QString& title, const QString& workspaceId = {});
    std::optional<HistoryConversation> conversation(const QString& id) const;
    QVector<HistoryConversation> conversations() const;
    // Includes archived and unassigned conversations for the complete catalog order.
    QVector<HistoryConversation> catalogConversations() const;
    // Nullopt selects every workspace; an empty ID selects unassigned conversations.
    QVector<HistoryConversation> searchConversations(const QString& title, bool archived = false,
                                                     std::optional<QString> workspace = {}) const;
    QVector<HistorySearchHit> searchMessages(const QString& literal, bool archived = false,
                                              std::optional<QString> workspace = {},
                                              const std::function<bool()>& cancelled = {}) const;
    HistoryIndexedSearchResult searchIndexedMessages(const QString& literal, bool archived = false,
                                                      std::optional<QString> workspace = {},
                                                      const std::function<bool()>& cancelled = {});
    void releaseSearchIndex();
    bool matchesSearchHit(const HistorySearchHit&, const QString& literal, bool archived) const;
    void renameConversation(const QString& id, const QString& title);
    void setPinned(const QString& id, bool pinned);
    void setArchived(const QString& id, bool archived);
    void setPreferredPreset(const QString& id, const QString& presetId);
    QString branchFrom(const QString& completedRunId, const QString& title = {});
    // A repeated command must not trigger a second model call to prepare context.
    std::optional<HistoryAdmission> priorSubmission(const HistorySubmission&) const;
    HistoryAdmission submit(const HistorySubmission& submission, const std::optional<HistorySummaryUpdate>& = {},
                            const std::function<bool()>& cancelled = {});
    HistoryAdmission retry(const QString& taskId, const QString& requestKey, const QByteArray& approvedImageSha256 = {});
    std::optional<QByteArray> materialForPreview(const ports::MaterialReference&, bool archived,
                                                 const QString& workspace) const;
    std::optional<HistoryImage> imageForPreview(const QString& conversationId, const QString& runId,
                                                bool archived, const std::optional<QString>& workspace) const;
    std::optional<HistoryImage> imageForRetry(const QString& conversationId, const QString& taskId,
                                              const QString& model, const QString& endpoint) const;
    bool requestCancel(const QString& runId);
    bool recordWorkspaceSearchSkillDecision(const HistoryAdmission&, const ports::WorkspaceSearchScope&, const QString& selectedPreset,
                                           const QString& action, bool allow, const QString& displayedSummary);
    bool finish(const QString& runId, const QString& attemptId, HistoryOutcome outcome, const QString& text,
                const QStringList& references = {}, const ModelUsage& usage = {}, const QString& reviewMetadata = {},
                const QString& searchMetadata = {}, const std::optional<HistoryWorkspaceSearchReference>& artifact = {},
                const std::optional<HistoryWorkspaceReadReference>& readArtifact = {});
    std::optional<QString> firstTurnTitlePrompt(const HistoryAdmission&, const QString& model, const QString& endpoint) const;
    // An empty or invalid result consumes the candidate and keeps the fallback.
    bool applyFirstTurnTitle(const HistoryAdmission&, const QString& model, const QString& endpoint, const QString& title,
                             const std::function<bool()>& cancelled = {});
    ConversationStatistics statistics(const QString& conversationId) const;
    std::optional<ConversationDiagnostics> diagnostics(const QString& conversationId, bool archived,
                                                        const std::optional<QString>& workspace) const;
    bool appendPublicEvent(const QString& runId, const QString& updateId, const QString& kind, const QString& text);
    void setPlanStepChecked(const QString& conversationId, const QString& runId, const QString& stepId, bool checked);
    std::optional<HistoryPlanReview> planReview(const QString& conversationId, bool archived, const QString& actualWorkspace) const;
    bool savePlanReviewDraft(const HistoryAdmission&, const ports::PlanReviewDraft&, const ModelUsage&);
    std::optional<HistoryPlanReview> recordPlanReviewDecision(const ports::PlanReviewScope&, const ports::PlanReviewDecision&);
    bool finishPlanReviewDecision(const ports::PlanReviewScope&, const ports::PlanReviewDecision&);
    bool openUserQuestion(const HistoryAdmission&, const ports::UserQuestionScope&, const QJsonArray& baseline);
    std::optional<HistoryUserQuestion> userQuestion(const QString& conversation, bool archived, const QString& actualWorkspace) const;
    QVector<HistoryUserQuestion> userQuestions(const QString& conversation, bool archived, const QString& actualWorkspace) const;
    bool saveUserQuestionBatch(const ports::UserQuestionScope&, const ports::UserQuestionBatch&,
                               const HistoryUserQuestionWire&, const ModelUsage&);
    std::optional<HistoryUserQuestion> answerUserQuestion(const ports::UserQuestionScope&, const ports::UserQuestionSubmission&);
    std::optional<HistoryUserQuestion> claimUserQuestion(const ports::UserQuestionScope&, const QByteArray& batchDigest);
    bool cancelUserQuestion(const ports::UserQuestionScope&, const QByteArray& batchDigest);
    bool finishUserQuestion(const ports::UserQuestionScope&, HistoryOutcome, const QString& text, const ModelUsage&);
    std::optional<HistoryWorkflow> startWorkflow(HistorySubmission, QString templateId, QVector<ports::WorkflowTextField>);
    QVector<HistoryWorkflow> workflows(const QString& conversation, bool archived, const QString& actualWorkspace) const;
    std::optional<HistoryWorkflow> claimWorkflow(const ports::WorkflowRunIdentity&, const std::optional<HistoryWorkflowExecution>& = {});
    bool canExecuteWorkflow(const ports::WorkflowRunIdentity&, const HistoryWorkflowExecution&) const;
    bool saveWorkflowSnapshot(const ports::WorkflowRunSnapshot&, bool inspectedTerminal = false);
    bool cancelWorkflow(const ports::WorkflowRunIdentity&);
    std::optional<QJsonObject> workflowExtraction(const ports::WorkflowRunIdentity&) const;
    bool workflowHasAttempts(const ports::WorkflowRunIdentity&) const;
    std::optional<HistoryWorkflowStageAdmission> reserveWorkflowStage(
        const ports::WorkflowRunIdentity&, const QString& stageId, int attempt, const QByteArray& payloadDigest,
        const std::optional<HistoryWorkflowExecution>& = {});
    bool finishWorkflowStage(const ports::WorkflowRunIdentity&, const QString& stageId, int attempt,
                             const QByteArray& payloadDigest, QJsonObject, const ModelUsage&,
                             const std::optional<HistoryWorkflowExecution>& = {});
    HistoryAdmission submitTeamText(const QString& conversationId, const QString& requestKey, const QString& text,
                                    const QString& summarySkillToken, const QString& provider, const QString& model,
                                    const QString& endpoint, ports::TeamTextIdentity*, const QString& workspaceId = {});
    bool claimTeamTextRole(const ports::TeamTextChild&);
    bool settleTeamTextRole(const ports::TeamTextRoleResult&, const ModelUsage&);
    bool finishTeamText(const ports::TeamTextIdentity&, const ports::TeamTextResult&);
    bool requestTeamTextStop(const ports::TeamTextIdentity&, HistoryTeamStop);
    bool interruptTeamText(const ports::TeamTextIdentity&);
    bool teamTextCurrent(const ports::TeamTextIdentity&) const;
    QString templateScheduleScope(bool recurring = false) const;
    std::optional<HistoryTemplateSchedule> saveTemplateSchedule(const HistoryTemplateScheduleGrant&, qint64 nowUtcMs);
    QVector<HistoryTemplateSchedule> templateSchedules(const QString& conversation = {}) const;
    bool markTemplateScheduleArmed(const TemplateScheduleDefinition&);
    bool markTemplateScheduleUnavailable(const TemplateScheduleDefinition&, HistoryTemplateScheduleState);
    TemplateScheduleResolution resolveTemplateSchedule(const TemplateScheduleEntry&, const HistoryScheduledRoute&,
                                                       bool mayAdmit, qint64 nowUtcMs);
    QVector<PendingTemplateScheduleDispatch> pendingTemplateScheduleDispatches() const;
    bool confirmTemplateScheduleAck(const TemplateScheduleOccurrence&);
    std::optional<HistoryWorkflow> claimTemplateScheduleDispatch(const TemplateScheduleOccurrence&,
                                                                 const HistoryScheduledRoute&, qint64 nowUtcMs);
    std::optional<QVector<ports::WorkflowRunIdentity>> revokeTemplateSchedule(
        const QString& conversation, const QString& actualWorkspace, const QString& id);
    QVector<ports::WorkflowRunIdentity> expireTemplateSchedules(qint64 nowUtcMs);
    QVector<ports::WorkflowRunIdentity> invalidateTemplateScheduleRoutes(const std::optional<HistoryScheduledRoute>& current = {});
    std::optional<HistorySummary> activeSummary(const QString& conversationId) const;
    void applySummary(const HistorySummary& summary);
    void restoreFullHistory(const QString& conversationId);
    QVector<HistoryTurn> turns(const QString& conversationId, HistoryTurnScope scope = HistoryTurnScope::Transcript) const;
    QVector<HistoryEvent> eventsAfter(const QString& conversationId, qint64 cursor) const;
    qint64 diagnosticCursor() const;
    QVector<RunDiagnostic> runDiagnosticsAfter(qint64 cursor) const;
    QVector<HistoryDelegatedReview> delegatedReviews(const QString& conversationId) const;
    QVector<HistoryTeamResultLink> teamResultLinks(const QString& conversationId, bool archived,
                                                   const QString& workspaceId) const;
    std::optional<HistoryTeamBoardRun> teamBoardRun(const QString& conversationId, const QString& runId,
                                                   bool archived, const QString& workspaceId) const;
    std::optional<HistoryTeamRoleResult> teamRoleResult(const QString& conversationId, const QString& runId,
                                                        const QString& childId, bool archived,
                                                        const QString& workspaceId) const;
    std::optional<HistoryWorkspaceSearchRecord> workspaceSearchRecord(const QString& conversationId, const QString& runId) const;
    std::optional<HistoryWorkspaceReadReference> workspaceReadArtifact(
        const QString& conversationId, const QString& runId, bool archived, const QString& workspaceId) const;
    QString reminderScope() const;
    bool recordReminder(const QString& scope, const HistoryReminder& reminder);
    QVector<HistoryReminder> reminderInbox(const QString& conversationId = {}) const;
    QString scheduledWorkflowScope() const;
    HistoryScheduledWorkflow saveScheduledWorkflow(const HistoryScheduledWorkflowGrant&, qint64 nowUtcMs);
    QVector<HistoryScheduledWorkflow> scheduledWorkflows(const QString& conversationId = {}) const;
    bool markScheduledWorkflowArmed(const ports::ScheduledWorkflowDefinition&);
    bool markScheduledWorkflowDue(const ports::ScheduledWorkflowEntry&, qint64 nowUtcMs);
    bool markScheduledWorkflowMissed(const ports::ScheduledWorkflowDefinition&, qint64 nowUtcMs);
    bool markScheduledWorkflowRouteChanged(const ports::ScheduledWorkflowDefinition&, const HistoryScheduledRoute&);
    void expireScheduledWorkflows(qint64 nowUtcMs);
    bool cancelScheduledWorkflow(const QString& conversationId, const QString& id);
    // A replay can acknowledge the existing Run; it never authorizes dispatch.
    std::optional<HistoryScheduledWorkflowAdmission> admitScheduledWorkflow(
        const ports::ScheduledWorkflowEntry&, const HistoryScheduledRoute&, qint64 nowUtcMs);
    bool canDispatchScheduledWorkflow(const HistoryAdmission&, const HistoryScheduledRoute&, qint64 nowUtcMs) const;
    bool recordScheduledWorkflowRead(const HistoryAdmission&, const HistoryScheduledRoute&, const QString& materialId,
                                     const QByteArray& materialSha256, const QString& approvalText, qint64 nowUtcMs);
    QString recurringWorkflowScope() const;
    HistoryRecurringWorkflow saveRecurringWorkflow(const HistoryRecurringWorkflowGrant&, qint64 nowUtcMs);
    QVector<HistoryRecurringWorkflow> recurringWorkflows(const QString& conversationId = {}) const;
    bool markRecurringWorkflowArmed(const ports::RecurringWorkflowDefinition&);
    bool markRecurringWorkflowInvalidRule(const ports::RecurringWorkflowDefinition&);
    void expireRecurringWorkflows(qint64 nowUtcMs);
    std::optional<QString> cancelRecurringWorkflow(const QString& conversationId, const QString& id);
    RecurringResolution resolveRecurringWorkflow(const ports::RecurringWorkflowEntry&, const HistoryScheduledRoute&,
                                                bool mayAdmit, qint64 nowUtcMs);
    std::optional<HistoryGoal> goal(const QString& conversationId) const;
    HistoryGoal createGoal(const QString& conversationId, const QString& objective, int roundLimit,
                           const QString& workspaceId = {});
    HistoryGoal editGoal(const HistoryGoal& expected, const QString& objective, int roundLimit);
    bool pauseGoal(const HistoryGoal& expected);
    bool clearGoal(const HistoryGoal& expected);
    HistoryGoalAdmission submitGoalRound(const HistoryGoal& expected, const QString& provider, const QString& model,
                                         const QString& endpoint, bool resume = false,
                                         const std::optional<HistoryGoalSearchSelection>& search = {});
    std::optional<ports::GoalControlSnapshot> goalControlSnapshot(const ports::GoalControlScope&) const;
    std::optional<ports::GoalControlSnapshot> goalWorkspaceSearchSnapshot(const ports::GoalWorkspaceSearchRequest&,
                                                                       const ports::WorkspaceSearchScope&) const;
    bool decideGoalWorkspaceSearch(const ports::GoalWorkspaceSearchRequest&, const ports::WorkspaceSearchScope&,
                                   const ports::GoalWorkspaceSearchInvocation&, bool allow);
    bool finishGoalControlRound(const ports::GoalControlScope&, HistoryOutcome, const QString& text,
                                ports::GoalDisposition, const ModelUsage& usage = {},
                                const std::optional<ports::GoalControlCall>& pause = {},
                                const std::optional<HistoryGoalSearchResult>& search = {});

private:
    void writeSummary(const HistorySummary& summary);
    struct Database;
    std::unique_ptr<Database> database_;
};

} // namespace loom_ai
