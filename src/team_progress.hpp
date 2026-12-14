#pragma once

#include <loom_ai/team_text_board.hpp>
#include <loom_ai/workflow_session.hpp>
#include <plugin_runtime/service.hpp>
#include <chrono>

namespace loom_ai {

// Tracks one visible team. Its service and cancellation are independent of the
// execution port. No model output, member-provided text or tools cross this view.
class TeamProgress final {
public:
    using Binding = std::optional<plugin_runtime::ServiceRef<ports::TeamTextBoardPort>>;
    ~TeamProgress();
    void bind(Binding);
    void select(std::optional<ports::TeamTextIdentity>);
    bool poll(bool observed);
    bool project(ports::SessionDetailsSnapshot&) const;
    bool active() const { return identity_.has_value() || flight_.has_value(); }

private:
    using Clock = std::chrono::steady_clock;
    using Snapshot = std::optional<ports::TeamTextBoardSnapshot>;
    struct Flight {
        ports::Task task;
        std::shared_ptr<Snapshot> output;
        plugin_runtime::CancellationSource cancel;
        Clock::time_point deadline;
    };
    void reset();
    Binding service_;
    std::optional<ports::TeamTextIdentity> identity_;
    std::optional<Flight> flight_;
    Clock::time_point next_{};
    Snapshot progress_;
};

} // namespace loom_ai
