#pragma once
#include "history_lane.hpp"
#include <plugin_runtime/instance.hpp>

namespace loom_ai {

// Owner-thread binding. Work queued under a previous output service cannot
// retain it or deliver to its replacement. Storage never sees the writer.
class RunDiagnostics final {
public:
    using Writer = std::function<void(std::string)>;
    void bind(Writer);
    HistoryLane::Work observe(HistoryLane&, HistoryLane::Work) const;

private:
    std::shared_ptr<Writer> writer_;
};

// Compiled only into the module when the SDK supplies OutputService.
std::shared_ptr<RunDiagnostics> attachDiagnosticOutput(const plugin_runtime::Context&);
} // namespace loom_ai
