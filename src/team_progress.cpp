#include "team_progress.hpp"

namespace loom_ai {
using namespace ports;
namespace {
QString statusText(WorkflowStatus status)
{
    switch (status) {
    case WorkflowStatus::Pending: return "board-pending";
    case WorkflowStatus::Running: return "board-running";
    case WorkflowStatus::Completed: return "board-completed";
    case WorkflowStatus::Failed: return "board-failed";
    case WorkflowStatus::Cancelled: return "board-cancelled";
    case WorkflowStatus::Interrupted: return "board-interrupted";
    }
    return "board-unavailable";
}
}

TeamProgress::~TeamProgress() { reset(); }

void TeamProgress::reset()
{
    // Do not reuse the output or admit another inspect until the previous
    // provider has actually finished. A late reply can never restore progress.
    if (flight_) flight_->cancel.requestCancel();
    next_ = {};
    progress_.reset();
}

void TeamProgress::bind(Binding service)
{
    reset();
    service_ = std::move(service);
}

void TeamProgress::select(std::optional<TeamTextIdentity> identity)
{
    if (!identity && !identity_) return;
    if (identity && identity_ && sameTeamTextIdentity(*identity, *identity_)) return;
    reset();
    identity_ = std::move(identity);
}

bool TeamProgress::poll(bool observed)
{
    const auto now = Clock::now();
    const bool available = identity_ && observed && service_ &&
        service_->withService([](TeamTextBoardPort&) {}).hasValue();
    bool refresh = false;
    if (!available) {
        refresh = bool(progress_);
        reset();
    }
    if (flight_) {
        const auto result = flight_->task.tryResult();
        if (!result) {
            if (now >= flight_->deadline && !flight_->cancel.token().isCancellationRequested()) {
                flight_->cancel.requestCancel();
                refresh = bool(progress_);
                progress_.reset();
            }
            return refresh;
        }
        const auto finished = std::move(*flight_);
        flight_.reset();
        if (available && !finished.cancel.token().isCancellationRequested()) {
            const auto& output = *finished.output;
            const bool valid = result->hasValue() && now < finished.deadline && output &&
                validTeamTextBoard(*identity_, *output);
            progress_ = valid ? output : Snapshot{};
            refresh = true;
        }
    }
    if (!available || now < next_ || (progress_ && progress_->source == TeamTextBoardSource::Receipt))
        return refresh;
    auto output = std::make_shared<Snapshot>();
    plugin_runtime::CancellationSource cancel;
    next_ = now + std::chrono::milliseconds(250);
    auto task = service_->invoke([identity = *identity_, token = cancel.token(), output](TeamTextBoardPort& service) {
        return service.inspect(identity, token, output);
    });
    flight_.emplace(Flight{std::move(task), std::move(output), std::move(cancel), now + std::chrono::seconds(2)});
    return refresh;
}

bool TeamProgress::project(SessionDetailsSnapshot& details) const
{
    if (!identity_ || details.historyId != identity_->owner.historyId ||
        details.sessionId != identity_->owner.conversationId) return false;
    bool changed = false;
    for (auto& report : details.reports) {
        if (report.runId != identity_->owner.runId || !report.status.startsWith("board-")) continue;
        QString next = "board-unavailable";
        if (progress_) {
            for (const auto& role : progress_->roles)
                if (report.childId == role.child.childId && report.role == teamTextRoleId(role.child.role))
                    next = statusText(role.member.status);
        }
        if (report.status != next) {
            report.status = next;
            changed = true;
        }
    }
    return changed;
}
} // namespace loom_ai
