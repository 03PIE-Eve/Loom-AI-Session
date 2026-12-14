#include "session_service.hpp"
#include <QDir>
#include <QUuid>
#include <algorithm>
#include <stdexcept>

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;
using Task = pr::Task<void>;
namespace {
Task denied(const QString& message)
{
    return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, message.toStdString()));
}
}

void SessionService::files(std::optional<pr::ServiceRef<WorkspaceFilesPort>> ref)
{
    if (reading_ && admission_) admission_->requestCancel();
    if (rootChange_) rootChange_->requestCancel();
    files_ = std::move(ref);
    searchChanged();
}

Task SessionService::changeRoot(SessionCommand command)
{
    const auto row = std::find_if(snapshot_.workspaces.cbegin(), snapshot_.workspaces.cend(),
                                  [&](const auto& workspace) { return workspace.id == command.sessionId; });
    if (row == snapshot_.workspaces.cend() || rootChange_) return denied(tr("工作区不存在或正在变更目录。"));
    if (!command.value.isEmpty() && (!files_ || !QDir::isAbsolutePath(command.value)))
        return denied(tr("需要启用 Files 并选择绝对路径。"));
    const HistoryWorkspace expected{row->id, row->name, row->rootPath, row->rootIdentity};
    rootChange_ = std::make_shared<pr::CancellationSource>();
    const auto token = rootChange_->token();
    const auto root = std::make_shared<WorkspaceRoot>();
    const auto clear = command.value.isEmpty();
    const auto task = clear ? pr::completedTask() :
        files_->invoke([path = command.value, token, root](WorkspaceFilesPort& service) {
            return service.identify(path, token, root);
        });
    pr::Promise<void> done;
    auto fail = [this, done](const QString& message) {
        rootChange_.reset();
        done.reject(pr::makeError(pr::ErrorCode::InvalidArgument, message.toStdString()));
        closeWhenIdle();
    };
    task.thenOn(scheduler_, [this, root, clear, expected, done, fail, token](const pr::Result<void>& result) {
        if (!result.hasValue()) return fail(QString::fromStdString(result.error().message));
        if (retiring() || token.isCancellationRequested() ||
            (!clear && (!QDir::isAbsolutePath(root->path) || root->identity.isEmpty())))
            return fail(tr("工作区目录验证已失效。"));
        onDisk([this, expected, token, root = *root, done](HistoryLane::Storage& db) {
            if (token.isCancellationRequested()) throw std::runtime_error("Root verification expired");
            db->changeWorkspaceRoot(expected, root.path, root.identity);
            return [this, done, state = catalog_.read(*db)] {
                rootChange_.reset();
                replace(state);
                done.resolve();
            };
        }, fail);
    });
    return done.task();
}

void SessionService::strategy(std::optional<pr::ServiceRef<CompactionPort>> ref)
{
    if (admittingAutomatic_ && admission_) admission_->requestCancel();
    invalidatePreview();
    strategy_ = std::move(ref);
    summaries_.available = strategy_.has_value();
    publishSummary();
}

void SessionService::measuredStrategy(Binding<MeasuredCompactionPort> ref)
{
    if (admittingAutomatic_ && admission_) admission_->requestCancel();
    measured_ = std::move(ref);
    publishSummary();
}

std::unique_ptr<SessionSubscription> SessionService::watch(SummaryObserver observer)
{
    if (!observer || retiring()) return {};
    struct Subscription final : SessionSubscription { std::shared_ptr<SummaryObserver> observer; };
    auto result = std::make_unique<Subscription>();
    result->observer = std::make_shared<SummaryObserver>(std::move(observer));
    summaryObservers_.erase(std::remove_if(summaryObservers_.begin(), summaryObservers_.end(),
        [](const auto& weak) { return weak.expired(); }), summaryObservers_.end());
    summaryObservers_.append(result->observer);
    const auto initial = summaries_;
    (*result->observer)(initial);
    return result;
}

void SessionService::publishSummary()
{
    if (retiring()) return;
    const auto revision = ++summaryRevision_;
    const auto state = summaries_;
    const auto listeners = summaryObservers_;
    for (const auto& weak : listeners) {
        if (retiring() || summaryRevision_ != revision) break;
        if (auto callback = weak.lock()) {
            try { (*callback)(state); }
            catch (...) { qWarning("Loom AI Session: summary observer failed"); }
        }
    }
}

void SessionService::invalidatePreview()
{
    if (manual_) manual_->requestCancel();
    candidate_.reset();
    summaries_.previewId.clear();
    summaries_.previewText.clear();
    summaries_.error.clear();
}

Task SessionService::cancelPreview(QString sessionId)
{
    if (sessionId.isEmpty() || sessionId != summaries_.sessionId) return denied(tr("会话已变更。"));
    if (preparingSummary_ && admission_) admission_->requestCancel();
    invalidatePreview();
    publishSummary();
    return pr::completedTask();
}

Task SessionService::preview(QString id, QString end, ModelRoute route)
{
    if (retiring() || switching_ || admission_ || !strategy_ || !authorized(route) || snapshot_.busy ||
        summaries_.busy || id.isEmpty() || id != snapshot_.selectedId || end.isEmpty())
        return denied(tr("当前会话、模型或压缩服务不可用。"));
    invalidatePreview();
    manual_ = std::make_shared<pr::CancellationSource>();
    const auto token = manual_->token();
    pr::Promise<void> done;
    const auto fail = [this, done, token](const QString& message) {
        manual_.reset();
        summaries_.busy = false;
        if (!token.isCancellationRequested()) summaries_.error = message;
        publishSummary();
        done.reject(pr::makeError(token.isCancellationRequested() ? pr::ErrorCode::OperationCancelled :
                                   pr::ErrorCode::InvalidArgument, message.toStdString()));
        closeWhenIdle();
    };
    summaries_.busy = true;
    publishSummary();
    onDisk([this, id, end, route, token, done, fail](HistoryLane::Storage& db) {
        const auto owner = db->conversation(id);
        if (!owner || owner->archived) throw std::runtime_error("Select an active conversation");
        const HistorySubmission context{id, {}, {}, "vllm", route.model, route.endpoint};
        const auto history = contextTextTurns(db->turns(id), context);
        if (!history) throw std::runtime_error("Cannot summarize mixed routes or attachments");
        QVector<ContextSummaryTurn> prefix;
        CompactionInput input;
        input.route = route;
        input.cancel = token;
        for (const auto& turn : *history) {
            prefix.append(turn);
            input.turns.append({turn.runId, turn.prompt, turn.answer});
            if (turn.runId == end) break;
        }
        if (prefix.isEmpty() || prefix.last().runId != end) throw std::runtime_error("Unknown prefix");
        HistorySummary record{id, end, {}, route.endpoint, route.model, contextSummaryDigest(id, prefix)};
        return [this, input = std::move(input), record, token, done, fail, route]() mutable {
            if (retiring() || !strategy_ || token.isCancellationRequested() || !authorized(route))
                return fail(tr("摘要预览已取消。"));
            auto output = std::make_shared<CompactionResult>();
            const auto size = input.turns.size();
            auto task = strategy_->invoke([input = std::move(input), output](CompactionPort& strategy) mutable {
                return strategy.prepare(std::move(input), output);
            });
            task.thenOn(scheduler_, [this, output, record, size, token, done, fail, route](const pr::Result<void>& result) mutable {
                if (!result.hasValue()) return fail(QString::fromStdString(result.error().message));
                if (retiring() || token.isCancellationRequested() || !authorized(route) || output->covered != size ||
                    output->text.trimmed().isEmpty() || output->text.size() > 8192 || !output->text.isValidUtf16())
                    return fail(tr("摘要预览已失效。"));
                manual_.reset();
                summaries_.busy = false;
                candidate_ = record;
                candidate_->text = output->text;
                candidateRoute_ = route;
                summaries_.previewId = QUuid::createUuid().toString(QUuid::WithoutBraces);
                summaries_.previewText = output->text;
                publishSummary();
                done.resolve();
            });
        };
    }, fail);
    return done.task();
}

Task SessionService::apply(QString id, QString previewId)
{
    if (!strategy_ || !candidate_ || candidate_->conversationId != id ||
        summaries_.previewId != previewId || !authorized(candidateRoute_)) return denied(tr("预览已失效，请重新生成。"));
    return writeSummary(candidate_);
}

Task SessionService::restore(QString id)
{
    if (id.isEmpty() || id != summaries_.sessionId) return denied(tr("会话已变更。"));
    return writeSummary(std::nullopt);
}

Task SessionService::writeSummary(std::optional<HistorySummary> candidate)
{
    if (retiring() || switching_ || admission_ || snapshot_.busy || summaries_.busy) return denied(tr("会话正忙。"));
    const auto id = snapshot_.selectedId;
    invalidatePreview();
    summaries_.busy = true;
    publishSummary();
    pr::Promise<void> done;
    onDisk([this, done, id, candidate](HistoryLane::Storage& db) {
        if (catalog_.selection != id || lifetime_.isCancellationRequested()) throw std::runtime_error("Selection changed");
        if (candidate) db->applySummary(*candidate);
        else db->restoreFullHistory(id);
        return [this, state = catalog_.read(*db), done] {
            summaries_.busy = false;
            replace(state);
            done.resolve();
        };
    }, [this, done](const QString& message) {
        summaries_.busy = false;
        summaries_.error = message;
        publishSummary();
        done.reject(pr::makeError(pr::ErrorCode::InvalidArgument, message.toStdString()));
    });
    return done.task();
}
}
