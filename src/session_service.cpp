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

QVector<ChatMessage> previousMessages(HistoryStore& db, const HistorySubmission& input)
{
    QVector<ChatMessage> messages;
    if (input.conversationId.isEmpty()) return messages;
    const auto conversation = db.conversation(input.conversationId);
    if (!conversation || conversation->archived)
        throw std::runtime_error("Select an active conversation before sending");
    for (const auto& turn : db.turns(input.conversationId, HistoryTurnScope::OrdinaryContext)) {
        if (turn.status != "completed") continue;
        if (turn.endpoint != input.endpoint || turn.provider != input.provider)
            throw std::runtime_error("模型端点已更改，请新建会话，原历史不会发送到新端点。");
        messages.append({QStringLiteral("user"), turn.prompt});
        messages.append({QStringLiteral("assistant"), turn.text});
    }
    return messages;
}
}

struct SessionService::Run {
    HistoryAdmission admission;
    pr::CancellationSource stop;
    QString draft;
    bool finishing = false;
};

SessionService::SessionService(pr::ServiceRef<GatewayPort> gateway, HistoryLocation location, QString profile)
    : location_(std::move(location)), profile_(std::move(profile)), gateway_(std::move(gateway)),
      scheduler_(std::make_shared<pr::qt::QtScheduler>(this))
{
    // The runtime can revoke a lease before our cleanup runs. Signal the worker
    // at revocation, even when retirement is waiting for that very invocation.
    connect(&retirementCheck_, &QTimer::timeout, this, [this] {
        if (retiring()) stop();
    });
}

Task SessionService::open(pr::CancellationToken lifetime)
{
    lifetime_ = lifetime;
    retirementCheck_.start(25);
    return openDirectory(location_.directory, true);
}

bool SessionService::retiring() const { return stopping_ || lifetime_.isCancellationRequested(); }

bool SessionService::authorized(const ModelRoute& expected) const
{
    bool matches = false;
    auto result = gateway_.withService([&](GatewayPort& gateway) { matches = sameRoute(gateway.current(), expected); });
    return result.hasValue() && matches;
}

Task SessionService::stop()
{
    if (!stopping_) {
        stopping_ = true;
        retirementCheck_.stop();
        observers_.clear();
        summaryObservers_.clear();
        invalidatePreview();
        if (rootChange_) rootChange_->requestCancel();
        for (const auto& run : runs_) run->stop.requestCancel();
        closeWhenIdle();
    }
    return closed_.task();
}

void SessionService::closeWhenIdle()
{
    if (!stopping_ || closing_ || pending_ || admissions_ || manual_ || rootChange_ || !runs_.isEmpty()) return;
    closing_ = true;
    lane_.close().thenOn(scheduler_, [closed = closed_](const pr::Result<void>& result) {
        if (result.hasValue()) closed.resolve();
        else closed.reject(result.error());
    });
}

void SessionService::onDisk(HistoryLane::Work work, HistoryLane::Error error)
{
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
    if (switching_ || admissions_ || manual_ || rootChange_ || !runs_.isEmpty()) return invalid(tr("请等当前操作结束后再切换历史库。"));
    if (!initial && location_.choiceFile.isEmpty()) return invalid(tr("当前实例已指定历史目录。"));
    pr::Promise<void> done;
    switching_ = true;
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
    if (state.selectedId != summaries_.sessionId || state.active != summaries_.activeText || state.busy)
        invalidatePreview();
    summaries_.sessionId = state.selectedId;
    summaries_.activeText = state.active;
    state.revision = snapshot_.revision;
    for (auto& turn : state.turns) {
        if (turn.running) {
            const auto run = runs_.value(turn.runId);
            if (run) turn.answer = run->draft;
        }
    }
    snapshot_ = std::move(state);
    publish();
    publishSummary();
}

Task SessionService::command(SessionCommand command)
{
    if (retiring() || switching_) return invalid(tr("会话服务不可用。"));
    if (command.action == SessionAction::OpenHistory) return openDirectory(command.value, false);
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

Task SessionService::submit(SubmitIntent intent)
{
    if (retiring() || switching_) return invalid(tr("会话服务不可用。"));
    if (intent.text.trimmed().isEmpty() || intent.submissionId.isEmpty())
        return invalid(tr("消息和提交标识不能为空。"));
    ModelRoute route;
    const auto access = gateway_.withService([&](GatewayPort& gateway) { route = gateway.current(); });
    if (!access.hasValue()) return pr::failedTask(access.error());
    if (route.model.trimmed().isEmpty() || route.endpoint.trimmed().isEmpty() || !sameRoute(route, intent.route))
        return invalid(tr("请确认当前模型和端点后重试。"));

    pr::Promise<void> done;
    ++admissions_;
    onDisk([this, intent = std::move(intent), done](HistoryLane::Storage& db) {
        if (!db) throw std::runtime_error("History is not open");
        HistorySubmission input{intent.sessionId, intent.submissionId, intent.text, QStringLiteral("vllm"),
                                intent.route.model, intent.route.endpoint};
        if (input.conversationId.isEmpty())
            input.workspaceId = intent.workspaceId.isEmpty() ? catalog_.pendingWorkspace : intent.workspaceId;
        auto previous = previousMessages(*db, input);
        previous.append({QStringLiteral("user"), input.prompt});
        auto run = std::make_shared<Run>();
        run->admission = db->submit(input, {}, [this] { return lifetime_.isCancellationRequested(); });
        catalog_.selection = run->admission.conversationId;
        catalog_.filter.clear();
        GatewayRequest request{intent.route, std::move(previous), run->stop.token()};
        return [this, done, run, request = std::move(request), state = catalog_.read(*db)]() mutable {
            --admissions_;
            if (!run->admission.replayed) runs_.insert(run->admission.runId, run);
            replace(std::move(state));
            done.resolve();
            if (!run->admission.replayed) dispatch(run, std::move(request));
        };
    }, [this, done](const QString& reason) {
        --admissions_;
        done.reject(pr::makeError(pr::ErrorCode::InvalidArgument, reason.toStdString()));
    });
    return done.task();
}

void SessionService::dispatch(const std::shared_ptr<Run>& run, GatewayRequest request)
{
    if (retiring() || run->stop.token().isCancellationRequested()) {
        settle(run, HistoryOutcome::Cancelled, {});
        return;
    }
    auto reply = std::make_shared<std::optional<pr::Result<GatewayReply>>>();
    auto called = gateway_.invoke([this, request = std::move(request), run, reply](GatewayPort& gateway) mutable {
        if (retiring() || request.cancel.isCancellationRequested())
            return pr::failedTask(pr::makeError(pr::ErrorCode::OperationCancelled, "Cancelled before dispatch"));
        if (!sameRoute(gateway.current(), request.route)) return invalid(tr("模型设置已变更。"));
        auto task = gateway.generate(std::move(request), [this, run](QString delta) {
            if (retiring() || run->finishing || run->stop.token().isCancellationRequested()) return;
            run->draft += delta;
            if (snapshot_.selectedId != run->admission.conversationId) return;
            for (auto& turn : snapshot_.turns) {
                if (turn.runId != run->admission.runId) continue;
                turn.answer = run->draft;
                publish();
                break;
            }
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
    auto run = runs_.value(runId);
    if (!run || run->finishing || retiring()) return invalid(tr("此运行已经结束。"));
    if (!run->stop.requestCancel()) return pr::completedTask();
    pr::Promise<void> done;
    onDisk([done, runId](HistoryLane::Storage& db) {
        if (!db->requestCancel(runId)) throw std::runtime_error("Run is no longer cancellable");
        return [done] { done.resolve(); };
    }, [done](const QString& reason) {
        done.reject(pr::makeError(pr::ErrorCode::ConfigIo, reason.toStdString()));
    });
    return done.task();
}

void SessionService::settle(const std::shared_ptr<Run>& run, HistoryOutcome outcome, QString text, ModelUsage usage)
{
    run->finishing = true;
    const auto admission = run->admission;
    onDisk([this, admission, outcome, text = std::move(text), usage](HistoryLane::Storage& db) {
        if (!db->finish(admission.runId, admission.attemptId, outcome, text, {}, usage))
            throw std::runtime_error("The active attempt changed before completion");
        return [this, admission, state = catalog_.read(*db)] {
            runs_.remove(admission.runId);
            replace(state);
        };
    }, [this, admission](const QString& reason) {
        runs_.remove(admission.runId);
        snapshot_.error = reason;
        publish();
    });
}
}
