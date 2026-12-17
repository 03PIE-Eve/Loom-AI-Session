#include "session_service.hpp"
#include "local_data_uninstall.hpp"
#include <QDir>
#include <QFileInfo>
#include <algorithm>
#include <limits>
#include <stdexcept>

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;

namespace {
using Task = pr::Task<void>;

Task invalid(const QString& message)
{
    return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, message.toStdString()));
}

bool sameRoute(const ModelRoute& a, const ModelRoute& b)
{
    return a.model == b.model && a.endpoint == b.endpoint && a.revision == b.revision
        && a.imageInputEnabled == b.imageInputEnabled && a.hasCredential == b.hasCredential;
}

}

SessionService::SessionService(pr::ServiceRef<GatewayPort> gateway, HistoryLocation location, QString profile,
                               std::shared_ptr<RunDiagnostics> diagnostics)
    : diagnostics_(std::move(diagnostics)), location_(std::move(location)), profile_(std::move(profile)), gateway_(std::move(gateway)),
      scheduler_(std::make_shared<pr::qt::QtScheduler>(this))
{
    // The runtime can revoke a lease before our cleanup runs. Signal the worker
    // at revocation, even when retirement is waiting for that very invocation.
    connect(&retirementCheck_, &QTimer::timeout, this, [this] {
        if (admission_ && directoryLifetime_.isCancellationRequested()) admission_->requestCancel();
        for (const auto& run : std::as_const(runs_))
            if (run->fileReview && (run->stop.token().isCancellationRequested() || !currentReview(*run->fileReview)))
                run->fileReview->cancel();
        if (retiring()) stop();
        else if (teamProgress_.active()) {
            const auto observed = std::any_of(details_.observers.cbegin(), details_.observers.cend(),
                                              [](const auto& weak) { return !weak.expired(); });
            if (teamProgress_.poll(observed)) projectTeamProgress();
        }
    });
    connect(&presetCheck_, &QTimer::timeout, this, &SessionService::refreshPresets);
}

Task SessionService::open(pr::CancellationToken lifetime)
{
    lifetime_ = lifetime;
    loadTitlePolicy();
    retirementCheck_.start(25);
    presetCheck_.start(350);
    return openDirectory(location_.directory, true);
}

bool SessionService::retiring() const { return stopping_ || lifetime_.isCancellationRequested(); }

bool SessionService::authorized(const ModelRoute& expected) const
{
    bool matches = false;
    auto result = gateway_.withService([&](GatewayPort& gateway) {
        const auto current = gateway.current();
        observeCompactionRoute(current);
        matches = sameRoute(current, expected);
    });
    return result.hasValue() && matches;
}

Task SessionService::stop()
{
    if (!stopping_) {
        stopping_ = true;
        retirementCheck_.stop();
        presetCheck_.stop();
        observers_.clear();
        summaryObservers_.clear();
        details_.observers.clear();
        teamProgress_.select({});
        workflowView_.observers.clear();
        questionHistory_.observers.clear();
        goalView_.observers.clear();
        titlePermission_.requestCancel();
        flushCompactionRevocations();
        invalidateSearch();
        readLifetime_.requestCancel();
        previewLifetime_.requestCancel();
        fileReviewBinding_.requestCancel();
        fileReviewCache_.clear();
        reviewLifetime_.requestCancel();
        retryAgentLifetime_.requestCancel();
        revokeReadGrant();
        invalidatePreview();
        if (admission_) admission_->requestCancel();
        if (rootChange_) rootChange_->requestCancel();
        for (const auto& run : runs_) {
            run->stop.requestCancel();
            if (run->fileReview) run->fileReview->cancel();
        }
        closeWhenIdle();
    }
    return closed_.task();
}

void SessionService::closeWhenIdle()
{
    if (!stopping_ || closing_ || pending_ || admission_ || manual_ || rootChange_ || !runs_.isEmpty()) return;
    closing_ = true;
    lane_.close().thenOn(scheduler_, [closed = closed_](const pr::Result<void>& result) {
        if (result.hasValue()) closed.resolve();
        else closed.reject(result.error());
    });
}

void SessionService::onDisk(HistoryLane::Work work, HistoryLane::Error error)
{
    if (diagnostics_) work = diagnostics_->observe(lane_, std::move(work));
    ++pending_;
    lane_.post([this, work = std::move(work)](HistoryLane::Storage& db) {
        auto delivered = work(db);
        return [this, delivered = std::move(delivered)] {
            if (delivered) delivered();
            --pending_;
            closeWhenIdle();
        };
    }, [this, error = std::move(error)](const QString& reason) {
        error(reason);
        --pending_;
        closeWhenIdle();
    });
}

Task SessionService::openDirectory(QString directory, bool initial)
{
    if (!QDir::isAbsolutePath(directory)) return invalid(tr("请选择绝对路径。"));
    if (switching_ || admission_ || manual_ || rootChange_ || scheduleClaims_ || !runs_.isEmpty())
        return invalid(tr("请等当前操作结束后再切换历史库。"));
    if (!initial && location_.choiceFile.isEmpty()) return invalid(tr("当前实例已指定历史目录。"));
    pr::Promise<void> done;
    switching_ = true;
    cancelMaterialPreviews();
    invalidateSearch();
    revokeReadGrant();
    if (!initial) {
        titlePermission_.requestCancel();
        titlePermission_ = pr::CancellationSource{};
    }
    onDisk([this, directory = QDir::cleanPath(directory), initial, done](HistoryLane::Storage& db) {
        if (!db || QFileInfo(catalog_.directory) != QFileInfo(directory)) {
            // Keep the old writer live until the replacement and its selection
            // are valid. A failed open must leave the previous history usable.
            auto next = std::make_unique<HistoryStore>(directory);
            if (!registerSessionHistoryDirectory(profile_, directory))
                throw std::runtime_error("无法登记会话历史路径。");
            if (!initial && !saveHistoryLocation(location_.choiceFile, directory))
                throw std::runtime_error("无法保存会话历史目录。");
            db = std::move(next);
            catalog_ = {directory, {}, {}};
        }
        return [this, done, state = catalog_.read(*db)] {
            switching_ = false;
            replace(state);
            done.resolve();
        };
    }, [this, done](const QString& reason) {
        switching_ = false;
        done.reject(pr::makeError(pr::ErrorCode::ConfigIo, reason.toStdString()));
    });
    return done.task();
}

std::unique_ptr<SessionSubscription> SessionService::subscribe(Observer observer)
{
    if (!observer || retiring()) return {};
    struct Subscription final : SessionSubscription { std::shared_ptr<Observer> observer; };
    auto result = std::make_unique<Subscription>();
    result->observer = std::make_shared<Observer>(std::move(observer));
    observers_.erase(std::remove_if(observers_.begin(), observers_.end(),
        [](const auto& weak) { return weak.expired(); }), observers_.end());
    observers_.append(result->observer);
    const auto initial = snapshot_;
    (*result->observer)(initial);
    return result;
}

void SessionService::publish()
{
    if (retiring()) return;
    ++snapshot_.revision;
    snapshot_.agentAvailable = agent_ && harness_;
    snapshot_.questionAvailable = snapshot_.agentAvailable && questions_;
    snapshot_.searchAvailable = snapshot_.agentAvailable && files_ && searchService<AgentPresetPort>()
        && searchService<WorkspaceSearchToolPort>();
    // Observers can detach themselves or open a new view from this callback.
    const auto values = snapshot_;
    const auto listeners = observers_;
    for (const auto& weak : listeners) {
        if (retiring() || snapshot_.revision != values.revision) break;
        if (auto callback = weak.lock()) {
            try { (*callback)(values); }
            catch (...) { qWarning("Loom AI Session: observer failed"); }
        }
    }
}

void SessionService::replace(ViewState state)
{
    if (historyId_ != state.details.historyId || snapshot_.selectedId != state.selectedId ||
        snapshot_.selectedWorkspaceId != state.selectedWorkspaceId || archived_ != state.archived)
        cancelMaterialPreviews();
    if (historyId_ != state.details.historyId) {
        fileReviewCache_.clear();
        loadCompactionPolicy(state.details.historyId);
    }
    if (snapshot_.selectedId != state.selectedId || snapshot_.selectedWorkspaceId != state.selectedWorkspaceId ||
        state.archived != archived_ || (readGrant_ && !state.readArtifacts.contains(readGrant_->reference.key.runId)))
        revokeReadGrant();
    archived_ = state.archived;
    reviewRecord_ = std::move(state.review);
    readArtifacts_ = std::move(state.readArtifacts);
    retryRecords_ = std::move(state.retryRecords);
    if (state.selectedId != summaries_.sessionId || state.active != summaries_.activeText || state.busy)
        invalidatePreview();
    summaries_.sessionId = state.selectedId;
    summaries_.activeText = state.active;
    state.revision = snapshot_.revision;
    state.presets = snapshot_.presets;
    for (auto& turn : state.turns) {
        if (turn.running) {
            const auto run = runs_.value(turn.runId);
            if (!run) continue;
            turn.answer = run->draft;
            if (!run->stop.token().isCancellationRequested() && !run->finishing) {
                turn.pendingActionId = run->pendingAction;
                turn.pendingActionSummary = run->pendingSummary;
            }
        }
    }
    goal_ = state.goal;
    materialReferences_ = std::move(state.materialReferences);
    fileReviews_ = std::move(state.fileReviews);
    snapshot_ = std::move(state);
    refreshRetries();
    publish();
    publishSummary();
    if (!retiring()) {
        refreshTemplates(state.workflows);
        std::optional<TeamTextIdentity> selected;
        if (const auto& team = state.liveTeam) {
            const auto run = runs_.value(team->identity.owner.runId);
            if (run && run->team && sameTeamTextIdentity(*run->team, team->identity)) {
                selected = team->identity;
                // Only the parent transaction can seal and expose role bodies.
                for (auto role : {TeamTextRole::Reviewer, TeamTextRole::Summarizer})
                    state.details.reports.append({selected->owner.runId, teamTextChildId(*selected, role),
                        teamTextRoleId(role), team->prompt, {}, team->model, "board-unavailable", {}});
            }
        }
        teamProgress_.select(std::move(selected));
        teamProgress_.project(state.details);
        details_.publish(std::move(state.details));
        questionHistory_.publish(std::move(state.questionHistory));
        workflowView_.publish(std::move(state.workflows));
        publishGoal();
    }
}

Task SessionService::command(SessionCommand command)
{
    if (retiring() || switching_) return invalid(tr("会话服务不可用。"));
    if (admission_ && command.action != SessionAction::Search) return invalid(tr("正在准备本轮上下文。"));
    if (command.action == SessionAction::OpenHistory) return openDirectory(command.value, false);
    if (command.action == SessionAction::Select || command.action == SessionAction::Archive ||
        command.action == SessionAction::Restore || command.action == SessionAction::Move ||
        command.action == SessionAction::Branch || command.action == SessionAction::CreateWorkspace ||
        command.action == SessionAction::RemoveWorkspace || command.action == SessionAction::SetWorkspaceRoot)
        cancelMaterialPreviews();
    if (command.action == SessionAction::Select || command.action == SessionAction::Archive ||
        command.action == SessionAction::Move || command.action == SessionAction::Branch ||
        command.action == SessionAction::SetWorkspaceRoot || command.action == SessionAction::RemoveWorkspace)
        revokeReadGrant();
    for (const auto& run : runs_) {
        if (run->goal && ((command.sessionId == run->admission.conversationId &&
            (command.action == SessionAction::Archive || command.action == SessionAction::Move)) ||
            (command.action == SessionAction::RemoveWorkspace &&
             command.sessionId == run->goal->admitted.controlScope.workspaceId))) run->stop.requestCancel();
        const bool root = command.action == SessionAction::SetWorkspaceRoot || command.action == SessionAction::RemoveWorkspace;
        const bool conversation = command.action == SessionAction::Move || command.action == SessionAction::Archive;
        if (run->fileReview && ((root && command.sessionId == run->fileReview->workspace) ||
            (conversation && command.sessionId == run->admission.conversationId))) run->fileReview->cancel();
        if (!run->agent || !run->agent->search) continue;
        if ((root && command.sessionId == run->agent->directory.workspaceId) ||
            (conversation && command.sessionId == run->admission.conversationId))
            run->stop.requestCancel();
    }
    if (command.action == SessionAction::SetWorkspaceRoot) return changeRoot(std::move(command));
    pr::Promise<void> done;
    onDisk([this, done, command = std::move(command)](HistoryLane::Storage& db) {
        if (!db) throw std::runtime_error("History is not open");
        catalog_.apply(*db, command);
        return [this, done, state = catalog_.read(*db)] {
            replace(state);
            done.resolve();
        };
    }, [done](const QString& reason) {
        done.reject(pr::makeError(pr::ErrorCode::InvalidArgument, reason.toStdString()));
    });
    return done.task();
}

void SessionService::stream(const std::shared_ptr<Run>& run, const QString& delta)
{
    if (retiring() || run->finishing || run->stop.token().isCancellationRequested()) return;
    run->draft += delta;
    if (snapshot_.selectedId != run->admission.conversationId) return;
    for (auto& turn : snapshot_.turns) {
        if (turn.runId != run->admission.runId) continue;
        turn.answer = run->draft;
        publish();
        break;
    }
}

void SessionService::dispatch(const std::shared_ptr<Run>& run, GatewayRequest request)
{
    if (run->team) return startTeam(run, std::move(request));
    if (retiring() || run->stop.token().isCancellationRequested()) {
        settle(run, HistoryOutcome::Cancelled, {});
        return;
    }
    if (run->agent) return startAgent(run, std::move(request));
    auto reply = std::make_shared<std::optional<pr::Result<GatewayReply>>>();
    auto called = gateway_.invoke([this, request = std::move(request), run, reply](GatewayPort& gateway) mutable {
        if (retiring() || request.cancel.isCancellationRequested() ||
            (run->retainPermission && (run->retainPermission->isCancellationRequested() || !readAvailable())))
            return pr::failedTask(pr::makeError(pr::ErrorCode::OperationCancelled, "Cancelled before dispatch"));
        if (!sameRoute(gateway.current(), request.route)) return invalid(tr("模型设置已变更。"));
        auto task = gateway.generate(std::move(request), [this, run](QString delta) {
            stream(run, delta);
        });
        // Keep the committed gateway lease until the typed reply is consumed.
        return task.thenOn(scheduler_, [reply](const pr::Result<GatewayReply>& result) { reply->emplace(result); });
    });
    called.thenOn(scheduler_, [this, run, reply](const pr::Result<void>& call) {
        if (retiring() || run->stop.token().isCancellationRequested()
            || (*reply && (*reply)->hasValue() && (*reply)->value().cancelled)) {
            settle(run, HistoryOutcome::Cancelled, run->draft);
        } else if (!call.hasValue() || !*reply || !(*reply)->hasValue()) {
            const auto reason = !call.hasValue() ? QString::fromStdString(call.error().message)
                : !*reply ? tr("模型没有返回结果。") : QString::fromStdString((*reply)->error().message);
            settle(run, HistoryOutcome::Failed, reason);
        } else {
            const auto& value = (*reply)->value();
            ModelUsage usage;
            usage.completedCalls = 1;
            if (value.inputTokens >= 0 && value.outputTokens >= 0 &&
                value.inputTokens <= std::numeric_limits<qint64>::max() - value.outputTokens) {
                usage.inputTokens = value.inputTokens;
                usage.outputTokens = value.outputTokens;
                usage.totalTokens = value.inputTokens + value.outputTokens;
                usage.reportedCalls = usage.totalTokens > 0;
            }
            settle(run, HistoryOutcome::Completed, value.text, usage);
        }
    });
}

Task SessionService::cancel(QString runId)
{
    if (!reviewDecision_.isEmpty() && runId == reviewDecision_ && admission_) {
        admission_->requestCancel();
        return pr::completedTask();
    }
    auto run = runs_.value(runId);
    if (!run && !retiring()) {
        for (const auto& turn : std::as_const(snapshot_.turns))
            if (turn.runId == runId && turn.question) return cancelQuestion(*turn.question);
    }
    // Once an answer exists, cancellation affects only the optional local I/O.
    if (run && run->fileReview && run->fileReview->comparing) {
        run->fileReview->cancel();
        return pr::completedTask();
    }
    if (!run || run->finishing || retiring()) return invalid(tr("此运行已经结束。"));
    if (run->fileReview) run->fileReview->cancel();
    if (run->workflow) return cancel(run->workflow->request.identity);
    if (run->goal) {
        run->stop.requestCancel();
        return pr::completedTask();
    }
    run->userCancelled = true;
    if (!run->stop.requestCancel()) return pr::completedTask();
    pr::Promise<void> done;
    onDisk([done, runId, team = run->team](HistoryLane::Storage& db) {
        if (!(team ? db->requestTeamTextStop(*team, HistoryTeamStop::Cancelled) : db->requestCancel(runId)))
            throw std::runtime_error("Run is no longer cancellable");
        return [done] { done.resolve(); };
    }, [done](const QString& reason) {
        done.reject(pr::makeError(pr::ErrorCode::ConfigIo, reason.toStdString()));
    });
    return done.task();
}

void SessionService::settle(const std::shared_ptr<Run>& run, HistoryOutcome outcome, QString text, ModelUsage usage)
{
    run->finishing = true;
    if (run->agent && run->agent->platform) run->agent->platform->close();
    if (run->fileReview && outcome == HistoryOutcome::Completed) {
        run->fileReview->comparing = true;
        return endReview(run->fileReview, [this, run, outcome, text = std::move(text), usage]() mutable {
            run->fileReview->comparing = false;
            saveResult(run, outcome, std::move(text), usage);
        });
    }
    if (run->fileReview) run->fileReview->cancel();
    saveResult(run, outcome, std::move(text), usage);
}

void SessionService::saveResult(const std::shared_ptr<Run>& run, HistoryOutcome outcome, QString text, ModelUsage usage)
{
    const auto& preparation = run->preparation;
    if (preparation.totalTokens <= std::numeric_limits<qint64>::max() - usage.totalTokens) {
        usage.inputTokens += preparation.inputTokens;
        usage.outputTokens += preparation.outputTokens;
        usage.totalTokens += preparation.totalTokens;
        usage.reportedCalls += preparation.reportedCalls;
        usage.completedCalls += preparation.completedCalls;
    }
    const auto admission = run->admission;
    const auto references = outcome == HistoryOutcome::Completed ? run->references : QStringList{};
    const auto directory = run->agent ? run->agent->directory : WorkspaceSearchScope{};
    const auto retained = run->retainPermission && run->agent && run->agent->search && readAvailable()
        ? run->agent->search->retainedRead() : std::nullopt;
    const auto& review = run->fileReview;
    // Give the storage lane only the validated envelope and the original scope.
    onDisk([this, admission, outcome, text = std::move(text), usage, references, directory, question = run->question,
            reviewMetadata = review ? review->metadata : QString{},
            reviewRoot = review ? review->root : WorkspaceRoot{},
            reviewWorkspace = review ? review->workspace : QString{},
            reviewToken = review ? review->stop.token() : pr::CancellationToken{},
            metadata = run->searchMetadata, artifact = run->artifact, route = run->titleRoute,
            retained, retention = run->retainPermission, searchSkill = run->agent && run->agent->searchSkill,
            permission = run->titlePermission](HistoryLane::Storage& db) {
        QString search;
        if (outcome == HistoryOutcome::Completed && !metadata.isEmpty()) {
            const auto conversation = db->conversation(admission.conversationId);
            if (conversation && !conversation->archived && conversation->workspaceId == directory.workspaceId &&
                db->workspaceRootMatches(directory.workspaceId, directory.root.path, directory.root.identity))
                search = metadata;
        }
        std::optional<HistoryWorkspaceReadReference> original;
        if (!search.isEmpty() && retained && retention && !retention->isCancellationRequested()) {
            original = HistoryWorkspaceReadReference{db->reminderScope(), directory.workspaceId, retained->selection.relativeFile,
                                                      workspaceSearchScopeDigest(directory), retained->key};
        }
        QString observed;
        if (!reviewMetadata.isEmpty() && !reviewToken.isCancellationRequested()) {
            const auto row = db->conversation(admission.conversationId);
            if (row && !row->archived && row->workspaceId == reviewWorkspace &&
                db->workspaceRootMatches(reviewWorkspace, reviewRoot.path, reviewRoot.identity) &&
                !reviewToken.isCancellationRequested()) observed = reviewMetadata;
        }
        const bool saved = question ? db->finishUserQuestion(question->scope, outcome, text, usage)
            : db->finish(admission.runId, admission.attemptId, outcome, text, references, usage, observed, search,
                         search.isEmpty() ? std::nullopt : artifact, original);
        if (!saved && searchSkill) {
            // A root change or move may have atomically cancelled this run
            // before the agent observed cancellation. Never revive its result.
            bool cancelled = false;
            for (const auto& turn : db->turns(admission.conversationId))
                if (turn.runId == admission.runId && turn.status == "cancelled") cancelled = true;
            if (!cancelled && !db->finish(admission.runId, admission.attemptId, HistoryOutcome::Failed,
                                           tr("检索作用范围或已批准的结果已失效。")))
                throw std::runtime_error("The workspace search skill is no longer active");
        } else if (!saved)
            throw std::runtime_error("The active attempt changed before completion");
        std::optional<QString> prompt;
        if (route && outcome == HistoryOutcome::Completed && !permission.isCancellationRequested())
            prompt = db->firstTurnTitlePrompt(admission, route->model, route->endpoint);
        return [this, admission, state = catalog_.read(*db), prompt, route, permission, cache = !observed.isEmpty()] {
            if (cache) rememberReview(admission.runId);
            runs_.remove(admission.runId);
            replace(state);
            if (prompt) requestTitle(admission, *route, *prompt, permission);
        };
    }, [this, admission](const QString& reason) {
        runs_.remove(admission.runId);
        snapshot_.error = reason;
        publish();
    });
}
}
