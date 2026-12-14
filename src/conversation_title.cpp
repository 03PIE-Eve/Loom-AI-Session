#include "session_service.hpp"

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;

void SessionService::requestTitle(HistoryAdmission admission, ModelRoute route, QString prompt,
                                  pr::CancellationToken permission)
{
    if (retiring() || switching_ || !autoTitle_ || permission.isCancellationRequested() || !authorized(route)) return;
    GatewayRequest request{route, {{"user", prompt}}, permission};
    request.output = GatewayOutput::ConversationTitle;
    auto title = std::make_shared<QString>();
    ++pending_; // The public answer is already committed. Drain the auxiliary call on retirement.
    auto task = gateway_.invoke([this, request = std::move(request), title](GatewayPort& gateway) mutable {
        if (retiring() || request.cancel.isCancellationRequested())
            return pr::failedTask(pr::makeError(pr::ErrorCode::OperationCancelled, "Title permission revoked"));
        auto response = gateway.generate(std::move(request), {});
        return response.thenOn(scheduler_, [title](const pr::Result<GatewayReply>& result) {
            if (result.hasValue() && !result.value().cancelled && result.value().toolCalls.isEmpty())
                *title = result.value().text;
        });
    });
    task.thenOn(scheduler_, [this, admission, route, permission, title](const pr::Result<void>& status) {
        if (!retiring() && !switching_ && !permission.isCancellationRequested()) {
            const auto verified = status.hasValue() && autoTitle_ && authorized(route) ? *title : QString{};
            onDisk([this, admission, route, permission, verified](HistoryLane::Storage& db) -> HistoryLane::Delivered {
                if (!db->applyFirstTurnTitle(admission, route.model, route.endpoint, verified,
                                              [&] { return permission.isCancellationRequested(); })) return {};
                return [this, state = catalog_.read(*db)] { replace(state); };
            }, [](const QString&) { qWarning("Session title was not applied"); });
        }
        --pending_;
        closeWhenIdle();
    });
}
}
