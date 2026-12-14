#include "session_service.hpp"
#include "workflow_wire.hpp"
#include <QDateTime>
#include <algorithm>
#include <stdexcept>

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;

namespace {
Task rejectWorkflow(const QString& reason)
{
    return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, reason.toStdString()));
}

bool terminal(WorkflowStatus status)
{
    return status == WorkflowStatus::Completed || status == WorkflowStatus::Failed || status == WorkflowStatus::Cancelled;
}

bool resumable(const WorkflowRunIdentity& identity, const WorkflowSessionSnapshot& snapshot)
{
    return std::any_of(snapshot.workflows.cbegin(), snapshot.workflows.cend(), [&](const auto& saved) {
        return sameWorkflowIdentity(identity, saved.identity) && saved.status == WorkflowStatus::Interrupted;
    });
}

pr::ErrorInfo stageExpired()
{
    return pr::makeError(pr::ErrorCode::OperationCancelled, "Workflow stage expired");
}
}

void SessionService::workflow(Binding<WorkflowTemplatePort> provider)
{
    workflows_ = std::move(provider);
    if (!workflows_) for (const auto& run : runs_) if (run->workflow) run->stop.requestCancel();
    if (!retiring()) {
        auto snapshot = workflowView_.value;
        refreshTemplates(snapshot);
        workflowView_.publish(std::move(snapshot));
    }
}

void SessionService::refreshTemplates(WorkflowSessionSnapshot& snapshot) const
{
    snapshot.templates.clear();
    if (retiring() || !workflows_ || !agent_ || !harness_) return;
    const auto status = workflows_->withService([&](WorkflowTemplatePort& port) {
        for (const auto& item : port.templates()) {
            if (item.id == "requirements-coverage/v1" && item.fields.size() == 2 &&
                item.fields[0].id == "requirements" && item.fields[1].id == "proposal") {
                snapshot.templates.append(item);
                break;
            }
        }
    });
    if (!status.hasValue()) snapshot.templates.clear();
}

Task SessionService::start(SubmitIntent intent, QString templateId, QVector<WorkflowTextField> fields)
{
    const auto& offered = workflowView_.value.templates;
    if (retiring() || switching_ || admission_ || manual_ || snapshot_.busy || !workflows_ || offered.isEmpty() ||
        templateId != offered.first().id || fields.size() != 2 || fields[0].id != "requirements" || fields[1].id != "proposal" ||
        !authorized(intent.route) || intent.sessionId != snapshot_.selectedId || intent.workspaceId != snapshot_.selectedWorkspaceId ||
        !intent.agent || intent.file || intent.image || intent.search || intent.document || !intent.presetId.isEmpty())
        return rejectWorkflow(tr("模板、模型或会话范围已经变化。"));
    const HistorySubmission input{intent.sessionId, intent.submissionId, offered.first().label, "vllm", intent.route.model,
                                  intent.route.endpoint, {}, "agent", "workflow-template", intent.workspaceId};
    admission_ = std::make_shared<pr::CancellationSource>();
    admittingAgent_ = true;
    pr::Promise<void> done;
    onDisk([this, input, templateId, fields, route = intent.route, done, stop = admission_](HistoryLane::Storage& db) {
        if (stop->token().isCancellationRequested() || catalog_.selection != input.conversationId ||
            (input.conversationId.isEmpty() && catalog_.pendingWorkspace != input.workspaceId))
            throw std::runtime_error("Workflow selection changed");
        const auto record = db->startWorkflow(input, templateId, fields);
        if (!record) throw std::runtime_error("Invalid workflow inputs");
        catalog_.selection = record->admission.conversationId;
        catalog_.filter.clear();
        return [this, record, route, state = catalog_.read(*db), done] {
            admitWorkflow(*record, route, false, state, done);
        };
    }, [this, done](const QString& reason) {
        admission_.reset();
        admittingAgent_ = false;
        done.reject(pr::makeError(pr::ErrorCode::ConfigConflict, reason.toStdString()));
    });
    return done.task();
}

void SessionService::admitWorkflow(HistoryWorkflow record, ModelRoute route, bool resume, ViewState state,
                                   pr::Promise<void> done)
{
    const bool cancelled = admission_->token().isCancellationRequested();
    admission_.reset();
    admittingAgent_ = false;
    if (!resume && record.admission.replayed) {
        replace(std::move(state));
        done.resolve();
        return;
    }
    auto run = std::make_shared<Run>();
    run->admission = record.admission;
    run->workflow = std::move(record);
    run->agent = std::make_shared<AgentScope>();
    run->agent->baseline.route = std::move(route);
    run->agent->preset = "workflow-template";
    if (cancelled) run->stop.requestCancel();
    runs_.insert(run->admission.runId, run);
    replace(std::move(state));
    done.resolve();
    runWorkflow(run, resume);
}

Task SessionService::resume(WorkflowRunIdentity identity, ModelRoute route)
{
    if (retiring() || switching_ || admission_ || manual_ || snapshot_.busy || !agent_ || !harness_ || !workflows_ ||
        !authorized(route) || snapshot_.selectedId != identity.owner.conversationId ||
        snapshot_.selectedWorkspaceId != identity.owner.workspaceId || !resumable(identity, workflowView_.value))
        return rejectWorkflow(tr("此工作流不可恢复。"));
    pr::Promise<void> done;
    const auto fail = [this, done](const QString& reason) {
        admission_.reset();
        admittingAgent_ = false;
        done.reject(pr::makeError(pr::ErrorCode::ConfigConflict, reason.toStdString()));
        closeWhenIdle();
    };
    admission_ = std::make_shared<pr::CancellationSource>();
    admittingAgent_ = true;
    auto inspected = std::make_shared<WorkflowRunSnapshot>();
    workflows_->invoke([identity, inspected](WorkflowTemplatePort& port) { return port.inspect(identity, inspected); })
        .thenOn(scheduler_, [this, identity, inspected, route, done, fail](const pr::Result<void>& status) {
            const bool missing = !status.hasValue() && status.error().code == pr::ErrorCode::RecoveryFailed;
            if ((!missing && (!status.hasValue() || !sameWorkflowIdentity(inspected->identity, identity))) ||
                retiring() || !workflows_ || !authorized(route)) {
                fail(tr("无法验证原工作流检查点。"));
                return;
            }
            onDisk([this, identity, inspected, route, done, missing, stop = admission_](HistoryLane::Storage& db) {
                if (stop->token().isCancellationRequested() || catalog_.selection != identity.owner.conversationId)
                    throw std::runtime_error("Workflow cancelled");
                const auto saved = db->workflows(identity.owner.conversationId, false, identity.owner.workspaceId);
                const auto current = std::find_if(saved.cbegin(), saved.cend(), [&](const auto& row) {
                    return !row.revoked && !row.schedule && sameWorkflowIdentity(row.request.identity, identity) &&
                        row.snapshot.status == WorkflowStatus::Interrupted && row.model == route.model &&
                        row.endpoint == route.endpoint && row.provider == "vllm";
                });
                if (current == saved.cend()) throw std::runtime_error("Original workflow or model changed");
                std::optional<HistoryWorkflow> record;
                if (missing || !terminal(inspected->status)) {
                    if (missing && db->workflowHasAttempts(identity))
                        throw std::runtime_error("Cannot verify an existing model attempt");
                    record = db->claimWorkflow(identity);
                    if (!record) throw std::runtime_error("Cannot claim workflow");
                } else if (!db->saveWorkflowSnapshot(*inspected, true)) {
                    throw std::runtime_error("Cannot reconcile workflow checkpoint");
                }
                return [this, record, missing, route, state = catalog_.read(*db), done] {
                    if (record) admitWorkflow(*record, route, !missing, state, done);
                    else {
                        admission_.reset();
                        admittingAgent_ = false;
                        replace(state);
                        done.resolve();
                    }
                };
            }, fail);
        });
    return done.task();
}

void SessionService::runWorkflow(const std::shared_ptr<Run>& run, bool resume)
{
    if (!activeAgent(run) || !workflows_) return workflowFailure(run, {});
    auto output = std::make_shared<WorkflowRunSnapshot>();
    auto changed = [this, run](const WorkflowRunSnapshot& snapshot) {
        if (snapshot.status == WorkflowStatus::Running && activeAgent(run)) workflowUpdate(run, snapshot, false);
    };
    workflows_->invoke([request = run->workflow->request, token = run->stop.token(), changed, output, resume]
                        (WorkflowTemplatePort& port) {
        return resume ? port.resume(request, token, changed, output) : port.start(request, token, changed, output);
    }).thenOn(scheduler_, [this, run, output](const pr::Result<void>& result) {
        if (!result.hasValue() || !activeAgent(run) ||
            (!terminal(output->status) && output->status != WorkflowStatus::Interrupted) ||
            !sameWorkflowIdentity(output->identity, run->workflow->request.identity)) {
            workflowFailure(run, activeAgent(run) ? tr("工作流执行中断。") : QString{});
            return;
        }
        workflowUpdate(run, *output, true);
    });
}

void SessionService::workflowUpdate(const std::shared_ptr<Run>& run, WorkflowRunSnapshot snapshot, bool final)
{
    if (run->finishing || !sameWorkflowIdentity(snapshot.identity, run->workflow->request.identity)) return;
    if (final) run->finishing = true;
    onDisk([this, run, snapshot, final](HistoryLane::Storage& db) {
        if (run->workflow->schedule && snapshot.status != WorkflowStatus::Cancelled &&
            snapshot.status != WorkflowStatus::Interrupted) {
            const auto& record = *run->workflow;
            if (!db->canExecuteWorkflow(snapshot.identity, {{record.provider, record.model, record.endpoint},
                                        QDateTime::currentMSecsSinceEpoch()})) throw std::runtime_error("Template grant revoked");
        }
        if (!db->saveWorkflowSnapshot(snapshot))
            throw std::runtime_error("Workflow checkpoint rejected");
        return [this, run, state = catalog_.read(*db), final] {
            if (final) runs_.remove(run->admission.runId);
            replace(state);
        };
    }, [this, run, final](const QString& reason) {
        run->stop.requestCancel();
        if (final) workflowFailure(run, reason);
    });
}

void SessionService::workflowFailure(const std::shared_ptr<Run>& run, QString reason)
{
    run->finishing = true;
    const auto identity = run->workflow->request.identity;
    onDisk([this, identity, reason, cancelled = run->userCancelled](HistoryLane::Storage& db) {
        if (cancelled) db->cancelWorkflow(identity);
        else db->saveWorkflowSnapshot({identity, WorkflowStatus::Interrupted, {}, {}});
        auto state = catalog_.read(*db);
        state.error = reason;
        return [this, identity, state] {
            runs_.remove(identity.owner.runId);
            replace(state);
        };
    }, [this, identity](const QString& reason) {
        runs_.remove(identity.owner.runId);
        snapshot_.error = reason;
        publish();
    });
}

Task SessionService::cancel(WorkflowRunIdentity identity)
{
    const auto run = runs_.value(identity.owner.runId);
    const bool active = run && run->workflow && !run->finishing && sameWorkflowIdentity(run->workflow->request.identity, identity);
    if (retiring() || switching_ || !validWorkflowIdentity(identity) ||
        (!active && (admission_ || snapshot_.selectedId != identity.owner.conversationId ||
                     !resumable(identity, workflowView_.value))))
        return rejectWorkflow(tr("工作流已关闭或选择已更改。"));
    if (active) {
        run->userCancelled = true;
        run->stop.requestCancel();
    }
    pr::Promise<void> done;
    ++pending_;
    // The local grant is revoked even if the Agent is no longer present.
    auto task = workflows_ ? workflows_->invoke([identity](WorkflowTemplatePort& port) {
        return port.cancel(identity, std::make_shared<WorkflowRunSnapshot>());
    }) : pr::completedTask();
    task.thenOn(scheduler_, [this, identity, done](const pr::Result<void>&) {
        onDisk([this, identity, done](HistoryLane::Storage& db) {
            if (!db->cancelWorkflow(identity)) {
                const auto saved = db->workflows(identity.owner.conversationId, false, identity.owner.workspaceId);
                const bool cancelled = std::any_of(saved.cbegin(), saved.cend(), [&](const auto& row) {
                    return sameWorkflowIdentity(row.request.identity, identity) && row.snapshot.status == WorkflowStatus::Cancelled;
                });
                if (!cancelled) throw std::runtime_error("Workflow already closed");
            }
            return [this, state = catalog_.read(*db), done] {
                replace(state);
                done.resolve();
            };
        }, [done](const QString& reason) { done.reject(pr::makeError(pr::ErrorCode::ConfigConflict, reason.toStdString())); });
        --pending_;
    });
    return done.task();
}

Task SessionService::generate(WorkflowStagePrompt prompt, pr::CancellationToken caller, std::shared_ptr<QJsonObject> output)
{
    const auto run = runs_.value(prompt.identity.owner.runId);
    if (!output || !workflows_ || !activeAgent(run) || !run->workflow || caller.isCancellationRequested() ||
        !sameWorkflowIdentity(prompt.identity, run->workflow->request.identity) || prompt.attempt < 1 ||
        (prompt.stageId != "extract-requirements" && prompt.stageId != "review-coverage") ||
        run->requestedStages.contains(prompt.stageId))
        return pr::failedTask(stageExpired());
    pr::Promise<void> done;
    const auto fail = [done](const QString& reason) { done.reject(pr::makeError(pr::ErrorCode::ConfigConflict, reason.toStdString())); };
    run->requestedStages.insert(prompt.stageId);
    onDisk([this, run, prompt, caller, output, done, fail, route = run->agent->baseline.route](HistoryLane::Storage& db) {
        const auto extracted = prompt.stageId == "review-coverage" ? db->workflowExtraction(prompt.identity) : std::nullopt;
        auto wire = workflowStageRequest(route, run->workflow->request, prompt, extracted);
        if (!wire || caller.isCancellationRequested() || run->stop.token().isCancellationRequested())
            throw std::runtime_error("Invalid workflow prompt");
        const auto digest = workflowStageDigest(*wire);
        const auto ticket = db->reserveWorkflowStage(prompt.identity, prompt.stageId, prompt.attempt, digest,
            HistoryWorkflowExecution{{"vllm", route.model, route.endpoint}, QDateTime::currentMSecsSinceEpoch()});
        if (!ticket) throw std::runtime_error("Cannot reserve workflow stage");
        wire->cancel = caller;
        return [this, run, prompt, caller, output, wire = *wire, ticket, digest, done, fail] {
            if (!activeAgent(run) || caller.isCancellationRequested() || run->agent->calling) {
                done.reject(stageExpired());
                return;
            }
            if (ticket->cached) {
                *output = *ticket->cached;
                done.resolve();
                return;
            }
            auto verified = std::make_shared<QJsonObject>();
            run->agent->usage = {};
            auto call = featureCall(run, wire, {}, [verified, wire](const GatewayReply& reply) {
                const auto parsed = decodeWorkflowStageReply(wire, reply);
                if (!parsed) return false;
                *verified = *parsed;
                return true;
            });
            call.thenOn(scheduler_, [this, run, prompt, caller, output, verified, digest, done, fail](const pr::Result<void>& result) {
                if (!result.hasValue()) { done.reject(result.error()); return; }
                if (!activeAgent(run) || caller.isCancellationRequested()) { done.reject(stageExpired()); return; }
                onDisk([this, run, prompt, caller, output, verified, digest, done, usage = run->agent->usage](HistoryLane::Storage& db) {
                    if (run->stop.token().isCancellationRequested() || caller.isCancellationRequested() ||
                        !db->finishWorkflowStage(prompt.identity, prompt.stageId, prompt.attempt, digest, *verified, usage,
                            HistoryWorkflowExecution{{run->workflow->provider, run->workflow->model, run->workflow->endpoint},
                                                     QDateTime::currentMSecsSinceEpoch()}))
                        throw std::runtime_error("Cannot commit workflow stage");
                    return [this, run, caller, verified, output, done] {
                        if (!activeAgent(run) || caller.isCancellationRequested()) done.reject(stageExpired());
                        else { *output = *verified; done.resolve(); }
                    };
                }, fail);
            });
        };
    }, fail);
    return done.task();
}
}
