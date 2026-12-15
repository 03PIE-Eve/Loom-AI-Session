#include "session_service.hpp"
#include <algorithm>
#include <stdexcept>

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;

template<class State>
std::unique_ptr<SessionSubscription> SessionService::Channel<State>::subscribe(Callback callback)
{
    struct Subscription final : SessionSubscription { std::shared_ptr<Callback> callback; };
    if (!callback) return {};
    auto listener = std::make_unique<Subscription>();
    listener->callback = std::make_shared<Callback>(std::move(callback));
    observers.erase(std::remove_if(observers.begin(), observers.end(), [](const auto& weak) { return weak.expired(); }),
                    observers.end());
    observers.append(listener->callback);
    const auto initial = value;
    (*listener->callback)(initial);
    return listener;
}

template<class State>
void SessionService::Channel<State>::publish(State next)
{
    value = std::move(next);
    const auto version = ++revision;
    const auto current = value;
    const auto subscribers = observers;
    for (const auto& weak : subscribers) {
        if (version != revision) break;
        if (auto listener = weak.lock()) {
            try { (*listener)(current); }
            catch (...) { qWarning("Session detail observer failed"); }
        }
    }
}

template struct SessionService::Channel<SessionDetailsSnapshot>;
template struct SessionService::Channel<WorkflowSessionSnapshot>;
template struct SessionService::Channel<QuestionHistorySnapshot>;
template struct SessionService::Channel<GoalSessionSnapshot>;

std::unique_ptr<SessionSubscription> SessionService::watch(std::function<void(const SessionDetailsSnapshot&)> callback)
{
    return retiring() ? nullptr : details_.subscribe(std::move(callback));
}

std::unique_ptr<SessionSubscription> SessionService::watch(std::function<void(const WorkflowSessionSnapshot&)> callback)
{
    return retiring() ? nullptr : workflowView_.subscribe(std::move(callback));
}

std::unique_ptr<SessionSubscription> SessionService::watch(std::function<void(const QuestionHistorySnapshot&)> callback)
{
    return retiring() ? nullptr : questionHistory_.subscribe(std::move(callback));
}

Task SessionService::diagnostics(QString id, std::shared_ptr<SessionDiagnostic> output)
{
    if (retiring() || switching_ || !output || id.isEmpty() || snapshot_.selectedId != id)
        return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, "Select a conversation"));
    pr::Promise<void> done;
    onDisk([this, id, output, done](HistoryLane::Storage& db) {
        const auto owner = db->conversation(id);
        if (!owner || catalog_.selection != id) throw std::runtime_error("Conversation changed");
        const auto report = db->diagnostics(id, owner->archived, owner->workspaceId);
        if (!report) throw std::runtime_error("Diagnostics unavailable");
        return [this, id, output, done, value = SessionDiagnostic{report->toJson(), report->correlationCodes()}] {
            if (retiring() || switching_ || snapshot_.selectedId != id) {
                done.reject(pr::makeError(pr::ErrorCode::OperationCancelled, "Selection changed"));
                return;
            }
            *output = value;
            done.resolve();
        };
    }, [done](const QString& reason) { done.reject(pr::makeError(pr::ErrorCode::InvalidArgument, reason.toStdString())); });
    return done.task();
}

Task SessionService::historyImage(QString id, QString runId, std::shared_ptr<SessionImage> output)
{
    if (retiring() || switching_ || !output || id.isEmpty() || snapshot_.selectedId != id ||
        !details_.value.imageNames.contains(runId))
        return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, "Select an image from this conversation"));
    pr::Promise<void> done;
    onDisk([this, id, runId, output, done](HistoryLane::Storage& db) {
        const auto owner = db->conversation(id);
        if (!owner || catalog_.selection != id) throw std::runtime_error("Conversation changed");
        const auto photo = db->imageForPreview(id, runId, owner->archived, owner->workspaceId);
        if (!photo) throw std::runtime_error("Image missing or changed");
        return [this, id, photo, output, done, workspace = owner->workspaceId] {
            if (retiring() || switching_ || snapshot_.selectedId != id || snapshot_.selectedWorkspaceId != workspace) {
                done.reject(pr::makeError(pr::ErrorCode::OperationCancelled, "Selection changed"));
                return;
            }
            *output = {photo->name, photo->content, photo->mimeType, {}, {}};
            done.resolve();
        };
    }, [done](const QString& reason) { done.reject(pr::makeError(pr::ErrorCode::InvalidArgument, reason.toStdString())); });
    return done.task();
}
}
