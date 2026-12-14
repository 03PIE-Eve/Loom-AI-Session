#include "session_service.hpp"
#include <algorithm>
#include <stdexcept>

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;

namespace {
QString detail(const QString& key)
{
    if (key == "interrupted") return QObject::tr("上次执行已中断，可以恢复。");
    if (key == "round_limit") return QObject::tr("已达到工作轮数上限。");
    if (key == "model_blocked") return QObject::tr("模型报告目标受阻。");
    if (key == "model_failed") return QObject::tr("上一轮执行失败，可以恢复。");
    if (key == "model_paused") return QObject::tr("模型提议暂停，已保存本轮报告。");
    if (key == "scope_changed") return QObject::tr("工作区已变更，请重新确认后继续。");
    if (key == "completed") return QObject::tr("目标已完成。");
    if (key == "running") return QObject::tr("正在执行目标。");
    return QObject::tr("目标已暂停。");
}

Task invalidGoal()
{
    return pr::failedTask(pr::makeError(pr::ErrorCode::ConfigConflict, "Goal or authorization changed"));
}
}

std::unique_ptr<SessionSubscription> SessionService::watch(std::function<void(const GoalSessionSnapshot&)> callback)
{
    return retiring() ? nullptr : goalView_.subscribe(std::move(callback));
}

QString SessionService::goalSearchGeneration() const
{
    const auto& literal = searchService<WorkspaceSearchToolPort>();
    if (!literal || !files_ || !goalService<GoalWorkspaceSearchRoundPort>()) return {};
    QString generation;
    const auto live = literal->withService([&](WorkspaceSearchToolPort& port) {
        const auto tool = port.describe();
        if (tool.name == workspaceSearchToolName) generation = tool.generation;
    });
    return live.hasValue() ? generation : QString{};
}

void SessionService::goalsChanged()
{
    if (retiring()) return;
    for (const auto& run : runs_) if (run->goal && !goalActive(run)) run->stop.requestCancel();
    publishGoal();
}

bool SessionService::goalActive(const std::shared_ptr<Run>& run) const
{
    if (!activeAgent(run) || !run->goal) return false;
    const auto& goal = *run->goal;
    if (goal.directory) {
        return run->agent->search && run->agent->search->current() &&
               goal.directory->generation == goalSearchGeneration();
    }
    return goal.control ? bool(goalService<GoalControlRoundPort>()) : bool(goalService<GoalRoundPort>());
}

void SessionService::publishGoal()
{
    if (retiring()) return;
    GoalSessionSnapshot state;
    state.sessionId = snapshot_.selectedId;
    state.workspaceId = snapshot_.selectedWorkspaceId;
    const auto& catalog = details_.value.catalog;
    const bool editable = state.sessionId.isEmpty() || std::any_of(catalog.cbegin(), catalog.cend(), [&](const auto& row) {
        return row.id == state.sessionId && !row.archived;
    });
    const bool ready = editable && agent_ && harness_ && !snapshot_.busy && !switching_;
    state.maySave = ready && goalService<GoalRoundPort>();
    state.modelControl = agent_ && harness_ && goalService<GoalControlRoundPort>();
    if (ready && !state.workspaceId.isEmpty()) state.workspaceSearchGeneration = goalSearchGeneration();
    if (goal_) {
        state.goalId = goal_->id;
        state.revision = goal_->revision;
        state.objective = goal_->objective;
        state.roundLimit = goal_->roundLimit;
        state.admittedRounds = goal_->admittedRounds;
        state.status = detail(goal_->statusDetail);
        state.mayResume = state.maySave && state.admittedRounds < state.roundLimit &&
            goal_->status != HistoryGoalStatus::Completed && goal_->status != HistoryGoalStatus::Running;
        state.mayClear = editable && goal_->status != HistoryGoalStatus::Running;
        const auto run = runs_.value(goal_->activeRunId);
        state.mayPause = run && run->goal && !run->stop.token().isCancellationRequested();
    }
    goalView_.publish(std::move(state));
}

Task SessionService::command(GoalCommand action)
{
    const auto state = goalView_.value;
    if (retiring() || switching_ || action.goalId != state.goalId || action.revision != state.revision ||
        action.sessionId != state.sessionId || action.workspaceId != state.workspaceId ||
        snapshot_.selectedId != state.sessionId || snapshot_.selectedWorkspaceId != state.workspaceId)
        return invalidGoal();
    if (action.action == GoalAction::Pause) {
        auto run = goal_ ? runs_.value(goal_->activeRunId) : nullptr;
        if (!state.mayPause || !run || !run->goal) return invalidGoal();
        run->stop.requestCancel();
        publishGoal();
        return pr::completedTask();
    }
    if (admission_ || summaries_.busy || rootChange_) return invalidGoal();
    const bool clear = action.action == GoalAction::Clear;
    const bool resume = action.action == GoalAction::Resume;
    if (clear ? !state.mayClear : resume ? !state.mayResume : action.action != GoalAction::SaveAndRun || !state.maySave)
        return invalidGoal();
    auto goal = std::make_shared<GoalState>();
    goal->route = action.route;
    goal->control = action.modelControl;
    if (!clear) {
        if (snapshot_.busy || !authorized(action.route) || !agent_ || !harness_ ||
            (action.modelControl && !state.modelControl)) return invalidGoal();
        if (action.search) {
            const auto& wanted = *action.search;
            if (wanted.workspaceId != state.workspaceId || action.workspaceSearchGeneration.isEmpty() ||
                action.workspaceSearchGeneration != goalSearchGeneration()) return invalidGoal();
            for (const auto& row : snapshot_.workspaces) {
                if (row.id == wanted.workspaceId && row.rootIdentity == wanted.rootIdentity)
                    goal->directory = HistoryGoalSearchSelection{
                        {row.id, {row.rootPath, row.rootIdentity}, wanted.relativeDirectory}, action.workspaceSearchGeneration};
            }
            if (!goal->directory || !WorkspaceSearchAdmission::validScope(goal->directory->scope)) return invalidGoal();
        }
    }
    admission_ = std::make_shared<pr::CancellationSource>();
    admittingAgent_ = !clear;
    admittingSearch_ = bool(goal->directory);
    pr::Promise<void> done;
    const auto release = [this] {
        admission_.reset();
        admittingAgent_ = admittingSearch_ = false;
    };
    onDisk([this, action, clear, resume, goal, done, release, stop = admission_](HistoryLane::Storage& db) {
        const auto& id = action.sessionId;
        if (stop->token().isCancellationRequested() || catalog_.selection != id ||
            (id.isEmpty() && catalog_.pendingWorkspace != action.workspaceId))
            throw std::runtime_error("Goal cancelled or selection changed");
        const auto owner = id.isEmpty() ? std::nullopt : db->conversation(id);
        if (!id.isEmpty() && (!owner || owner->archived || owner->workspaceId != action.workspaceId))
            throw std::runtime_error("Goal workspace changed");
        const auto current = id.isEmpty() ? std::nullopt : db->goal(id);
        if (current ? current->id != action.goalId || current->revision != action.revision :
                      !action.goalId.isEmpty() || clear || resume)
            throw std::runtime_error("Goal revision changed");
        if (clear) {
            if (current->status == HistoryGoalStatus::Running || !db->clearGoal(*current))
                throw std::runtime_error("This goal is running");
        } else {
            goal->goal = resume ? *current : current ? db->editGoal(*current, action.objective, action.roundLimit) :
                db->createGoal(id, action.objective, action.roundLimit, action.workspaceId);
            goal->admitted = db->submitGoalRound(goal->goal, "vllm", action.route.model, action.route.endpoint,
                                                 goal->goal.status != HistoryGoalStatus::Ready, goal->directory);
            catalog_.selection = goal->goal.conversationId;
            catalog_.filter.clear();
        }
        return [this, state = catalog_.read(*db), clear, goal, done, release, stop] {
            release();
            if (clear) replace(state);
            else {
                goal->cancelled = stop->token().isCancellationRequested();
                beginGoal(goal, state);
            }
            done.resolve();
        };
    }, [done, release](const QString& reason) {
        release();
        done.reject(pr::makeError(pr::ErrorCode::ConfigConflict, reason.toStdString()));
    });
    return done.task();
}

void SessionService::beginGoal(std::shared_ptr<GoalState> goal, ViewState state)
{
    const auto run = std::make_shared<Run>();
    run->admission = goal->admitted.admission;
    run->goal = goal;
    if (goal->cancelled) run->stop.requestCancel();
    run->agent = std::make_shared<AgentScope>();
    run->agent->preset = "goal";
    run->agent->baseline.route = goal->route;
    if (goal->directory) {
        run->agent->directory = goal->directory->scope;
        auto literal = searchService<WorkspaceSearchToolPort>();
        run->agent->search = std::make_shared<WorkspaceSearchAdmission>(goal->directory->scope,
            [literal, files = files_, token = run->stop.token()] {
                return !token.isCancellationRequested() && files && literal &&
                    files->withService([](WorkspaceFilesPort&) {}).hasValue() &&
                    literal->withService([](WorkspaceSearchToolPort&) {}).hasValue();
            });
    }
    runs_.insert(run->admission.runId, run);
    replace(std::move(state));
    if (!goalActive(run)) return finishGoal(run, HistoryOutcome::Cancelled);
    auto result = std::make_shared<GoalWorkspaceSearchRoundResult>();
    auto task = [&, token = run->stop.token()] {
        if (goal->admitted.searchRequest)
            return goalService<GoalWorkspaceSearchRoundPort>()->invoke([goal, token, result](auto& port) {
                return port.run(*goal->admitted.searchRequest, token, result);
            });
        if (goal->control)
            return goalService<GoalControlRoundPort>()->invoke([goal, token, result](auto& port) {
                return port.run(goal->admitted.controlScope, token, std::shared_ptr<GoalControlRoundResult>(result, &result->goal));
            });
        return goalService<GoalRoundPort>()->invoke([goal, token, result](auto& port) {
            return port.run(goal->admitted.round, token, std::shared_ptr<GoalRoundReply>(result, &result->goal.reply));
        });
    }();
    task.thenOn(scheduler_, [this, run, result](const pr::Result<void>& status) {
        const bool cancelled = !goalActive(run) || (!status.hasValue() && status.error().code == pr::ErrorCode::OperationCancelled);
        const bool verified = status.hasValue() && !run->agent->calling && run->goal->matches(*result);
        finishGoal(run, cancelled ? HistoryOutcome::Cancelled : verified ? HistoryOutcome::Completed : HistoryOutcome::Failed);
    });
}

void SessionService::finishGoal(const std::shared_ptr<Run>& run, HistoryOutcome outcome)
{
    run->finishing = true;
    const auto goal = run->goal;
    const auto id = run->admission.runId;
    onDisk([this, run, goal, id, outcome, usage = run->agent->usage](HistoryLane::Storage& db) {
        const bool cancelled = run->stop.token().isCancellationRequested();
        const bool complete = !cancelled && outcome == HistoryOutcome::Completed;
        const auto disposition = complete ? goal->report->disposition : GoalDisposition::Blocked;
        const auto report = complete ? goal->report->report : outcome == HistoryOutcome::Failed ? tr("目标执行失败。") : QString{};
        if (!db->finishGoalControlRound(goal->admitted.controlScope, cancelled ? HistoryOutcome::Cancelled : outcome,
                                        report, disposition, usage, complete ? goal->pause : std::nullopt,
                                        complete ? goal->search : std::nullopt))
            throw std::runtime_error("Goal authorization expired at settlement");
        std::shared_ptr<GoalState> next;
        auto current = db->goal(goal->goal.conversationId);
        if (complete && current && current->status == HistoryGoalStatus::Ready &&
            current->revision == goal->goal.revision && current->id == goal->goal.id) {
            if (!run->stop.token().isCancellationRequested() && !lifetime_.isCancellationRequested()) {
                auto start = std::make_shared<GoalState>();
                start->goal = *current;
                start->route = goal->route;
                start->control = goal->control;
                start->directory = goal->directory;
                try {
                    start->admitted = db->submitGoalRound(*current, "vllm", goal->route.model, goal->route.endpoint,
                                                         false, goal->directory);
                    next = std::move(start);
                } catch (const std::runtime_error&) { db->pauseGoal(*current); }
            } else db->pauseGoal(*current);
        }
        return [this, id, run, next, state = catalog_.read(*db)] {
            runs_.remove(id);
            if (next) {
                next->cancelled = run->stop.token().isCancellationRequested();
                beginGoal(next, state);
            } else replace(state);
        };
    }, [this, id](const QString& reason) {
        runs_.remove(id);
        snapshot_.error = reason;
        publish();
    });
}
}
