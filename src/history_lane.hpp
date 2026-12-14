#pragma once

#include "history_store.hpp"
#include <plugin_runtime/task.hpp>
#include <QObject>
#include <QThread>
#include <functional>

namespace loom_ai {

// One queue owns the SQLite connection and executes disk work in submission order.
class HistoryLane final : public QObject {
public:
    using Storage = std::unique_ptr<HistoryStore>;
    using Delivered = std::function<void()>;
    using Work = std::function<Delivered(Storage&)>;
    using Error = std::function<void(const QString&)>;

    HistoryLane();
    ~HistoryLane() override;
    void post(Work work, Error error);
    plugin_runtime::Task<void> close();

private:
    QThread thread_;
    QObject* worker_;
    Storage store_;
    bool closing_ = false;
    plugin_runtime::Promise<void> closed_;
};
}
