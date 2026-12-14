#include "session_service.hpp"
#include "user_question_model_wire.hpp"
#include <stdexcept>

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;
namespace {
Task denied(const QString& message)
{
    return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, message.toStdString()));
}

std::optional<QJsonArray> continuation(const HistoryUserQuestion& record)
{
    QJsonArray result;
    for (const auto& exchange : record.exchanges) {
        if (!exchange.submission) return {};
        const auto reply = userQuestionToolReply(exchange.batch, *exchange.submission);
        if (reply.isEmpty()) return {};
        result.append(QJsonObject{{"role", "assistant"}, {"content", exchange.wire.assistantText},
                                  {"tool_calls", QJsonArray{exchange.wire.toolCall}}});
        result.append(QJsonObject{{"role", "tool"}, {"tool_call_id", exchange.batch.modelCallId},
                                  {"content", QString::fromUtf8(QJsonDocument(reply).toJson(QJsonDocument::Compact))}});
    }
    QSet<QString> calls;
    if (!question_wire::validContinuation(record.scope, result, calls)) return {};
    return result;
}
}

void SessionService::questions(Binding<UserQuestionPort> provider)
{
    questions_ = std::move(provider);
    refreshRetries(true);
    if (!questions_) {
        for (const auto& run : runs_) if (run->question) run->stop.requestCancel();
    }
    publish();
}

Task SessionService::generate(UserQuestionScope scope, ModelStep step, Delta, std::shared_ptr<ModelReply> output)
{
    const auto run = runs_.value(scope.runId);
    if (!output || !activeAgent(run) || !run->question || run->agent->textConsumed || !questions_ ||
        !sameUserQuestionScope(scope, run->question->scope) || step.runId != scope.runId ||
        step.continuation != run->question->continuation || !step.referencedMaterials.isEmpty())
        return denied(tr("提问历史或授权已变化。"));
    const int sequence = step.continuation.size() / 2 + 1;
    const auto& expected = question_wire::offer();
    if (sequence < question_wire::maxModelCalls) {
        if (step.tools.size() != 1 || step.tools.first().name != expected.name ||
            step.tools.first().generation != expected.generation || step.tools.first().function != expected.function)
            return denied(tr("当前运行仅允许提问。"));
    } else if (!step.tools.isEmpty()) return denied(tr("本轮提问次数已达上限。"));
    auto request = run->agent->baseline;
    request.tools = step.tools;
    request.continuation = step.continuation;
    request.cancel = step.cancel;
    run->agent->textConsumed = true;
    return featureCall(run, std::move(request), {}, [scope, run, sequence, output](const GatewayReply& reply) {
        if (!reply.toolCalls.isEmpty()) {
            if (sequence >= question_wire::maxModelCalls || reply.toolCalls.size() != 1) return false;
            const auto call = reply.toolCalls.first().toObject();
            const auto questions = question_wire::batch(scope, sequence, call);
            if (!questions || userQuestionDigest(*questions).isEmpty()) return false;
            run->question->offered = *questions;
            run->question->wire = {reply.text, call};
        } else {
            if (reply.text.trimmed().isEmpty()) return false;
            run->agent->featureFinal = reply.text;
        }
        *output = {reply.text, reply.toolCalls};
        return true;
    });
}

void SessionService::ask(const std::shared_ptr<Run>& run, std::optional<UserQuestionBatch> batch,
                         std::optional<UserQuestionSubmission> submission)
{
    if (!questions_ || !activeAgent(run)) return settle(run, HistoryOutcome::Cancelled, {});
    const auto& scope = *run->agent;
    const UserQuestionInput input{run->question->scope, scope.baseline.messages.last().text};
    auto output = std::make_shared<UserQuestionResult>();
    const auto pending = questions_->invoke([input, batch, submission, output, token = run->stop.token()](UserQuestionPort& agent) {
        return batch ? agent.resume(*batch, *submission, token, output) : agent.start(input, token, output);
    });
    pending.thenOn(scheduler_, [this, run, output](const pr::Result<void>& status) {
        const auto usage = run->agent->usage;
        if (!activeAgent(run) || (!status.hasValue() && status.error().code == pr::ErrorCode::OperationCancelled))
            return settle(run, HistoryOutcome::Cancelled, {}, usage);
        if (!status.hasValue())
            return settle(run, HistoryOutcome::Failed, QString::fromStdString(status.error().message), usage);
        if (const auto* text = std::get_if<QString>(output.get())) {
            if (run->agent->featureFinal && *text == *run->agent->featureFinal)
                return settle(run, HistoryOutcome::Completed, *text, usage);
        } else if (run->question->offered && userQuestionDigest(std::get<UserQuestionBatch>(*output)) ==
                   userQuestionDigest(*run->question->offered)) {
            run->finishing = true;
            onDisk([this, run, usage](HistoryLane::Storage& db) {
                const auto& question = *run->question;
                if (!db->saveUserQuestionBatch(question.scope, *question.offered, question.wire, usage))
                    throw std::runtime_error("Unable to persist question checkpoint");
                return [this, run, state = catalog_.read(*db)] {
                    runs_.remove(run->admission.runId);
                    replace(state);
                };
            }, [this, run, usage](const QString& message) { settle(run, HistoryOutcome::Failed, message, usage); });
            return;
        }
        settle(run, HistoryOutcome::Failed, tr("提问结果与本轮模型回复不符。"), usage);
    });
}

Task SessionService::respond(UserQuestionBatch batch, UserQuestionSubmission submission, ModelRoute route)
{
    const auto& scope = batch.scope;
    if (retiring() || switching_ || admission_ || !questions_ || !agent_ || !harness_ ||
        snapshot_.selectedId != scope.conversationId || snapshot_.selectedWorkspaceId != scope.workspaceId ||
        runs_.contains(scope.runId) || userQuestionSubmissionDigest(batch, submission).isEmpty() || !authorized(route))
        return denied(tr("当前问题、答复或模型设置已变更。"));
    auto run = std::make_shared<Run>();
    run->agent = std::make_shared<AgentScope>();
    run->agent->preset = "user-question";
    run->question = std::make_shared<Question>();
    run->question->scope = scope;
    pr::Promise<void> done;
    admission_ = std::make_shared<pr::CancellationSource>();
    admittingAgent_ = true;
    onDisk([this, run, batch, submission, route, done, token = admission_->token()](HistoryLane::Storage& db) {
        const auto& scope = batch.scope;
        const auto record = db->userQuestion(scope.conversationId, false, scope.workspaceId);
        if (!record || record->exchanges.isEmpty() || catalog_.selection != scope.conversationId ||
            record->model != route.model || record->endpoint != route.endpoint || token.isCancellationRequested() ||
            !sameUserQuestionScope(record->scope, scope) || userQuestionDigest(record->exchanges.last().batch) != userQuestionDigest(batch))
            throw std::runtime_error("Question or destination changed");
        auto answered = db->answerUserQuestion(scope, submission);
        if (!answered) throw std::runtime_error("Submission already handled or invalid");
        const auto messages = continuation(*answered);
        if (!messages || token.isCancellationRequested() || !db->claimUserQuestion(scope, submission.batchSha256))
            throw std::runtime_error("Unable to claim this question");
        run->admission = record->admission;
        run->question->continuation = *messages;
        auto& request = run->agent->baseline;
        request.route = route;
        request.cancel = run->stop.token();
        for (const auto& item : record->baseline) {
            const auto message = item.toObject();
            request.messages.append({message.value("role").toString(), message.value("content").toString()});
        }
        return [this, run, batch, submission, done, state = catalog_.read(*db)] {
            admittingAgent_ = false;
            admission_.reset();
            runs_.insert(run->admission.runId, run);
            replace(state);
            done.resolve();
            ask(run, batch, submission);
        };
    }, [this, done](const QString& reason) {
        admittingAgent_ = false;
        admission_.reset();
        done.reject(pr::makeError(pr::ErrorCode::InvalidArgument, reason.toStdString()));
    });
    return done.task();
}

Task SessionService::cancelQuestion(UserQuestionBatch batch)
{
    if (switching_ || admission_ || userQuestionDigest(batch).isEmpty()) return denied(tr("问题已失效。"));
    pr::Promise<void> done;
    onDisk([this, batch, done](HistoryLane::Storage& db) {
        if (!db->cancelUserQuestion(batch.scope, userQuestionDigest(batch))) throw std::runtime_error("Question no longer pending");
        return [this, batch, done, state = catalog_.read(*db)] {
            replace(state);
            if (!questions_ || retiring()) {
                done.resolve();
                return;
            }
            auto retired = questions_->invoke([batch, token = lifetime_](UserQuestionPort& service) {
                return service.cancel(batch, token);
            });
            ++pending_;
            retired.thenOn(scheduler_, [this, done](const pr::Result<void>& result) {
                if (result.hasValue()) done.resolve();
                else done.reject(result.error());
                --pending_;
                closeWhenIdle();
            });
        };
    }, [done](const QString& reason) { done.reject(pr::makeError(pr::ErrorCode::InvalidArgument, reason.toStdString())); });
    return done.task();
}
}
