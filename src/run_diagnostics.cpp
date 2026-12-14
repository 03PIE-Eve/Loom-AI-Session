#include "run_diagnostics.hpp"

namespace loom_ai {
namespace {
const char* status(RunDiagnostic::State state)
{
    using State = RunDiagnostic::State;
    switch (state) {
    case State::Started: return "started";
    case State::Completed: return "completed";
    case State::Cancelled: return "cancelled";
    case State::Failed: return "failed";
    case State::Interrupted: return "interrupted";
    }
    return nullptr;
}
}

void RunDiagnostics::bind(Writer writer)
{
    writer_ = writer ? std::make_shared<Writer>(std::move(writer)) : nullptr;
}

HistoryLane::Work RunDiagnostics::observe(HistoryLane& lane, HistoryLane::Work work) const
{
    if (!writer_) return work;
    return [&lane, sink = std::weak_ptr<Writer>(writer_), work = std::move(work)](HistoryLane::Storage& db) {
        // The worker exclusively owns this connection. A narrow sequence
        // range captures only commits made by this job, including cancellation
        // races and goal rounds. Opening another store must never replay history.
        auto* const previous = db.get();
        std::optional<qint64> first;
        if (previous && !sink.expired()) {
            try { first = previous->diagnosticCursor(); }
            catch (...) { /* Diagnostics must never prevent a submission. */ }
        }
        const auto publish = [&] {
            if (!first || previous != db.get() || sink.expired()) return;
            try {
                auto events = db->runDiagnosticsAfter(*first);
                if (events.isEmpty()) return;
                QMetaObject::invokeMethod(&lane, [sink, events = std::move(events)] {
                    for (const auto& event : events) {
                        const auto writer = sink.lock();
                        if (!writer) return;
                        if (const auto* state = status(event.state)) {
                            try { (*writer)("AI run " + event.code.toStdString() + " " + state); }
                            catch (...) { /* Output is optional. Never log the error payload. */ }
                        }
                    }
                }, Qt::QueuedConnection);
            } catch (...) { /* A diagnostic query cannot change the work result. */ }
        };
        try {
            auto delivered = work(db);
            publish();
            return delivered;
        } catch (...) {
            // The database may already have committed before a refresh failed.
            publish();
            throw;
        }
    };
}
} // namespace loom_ai
