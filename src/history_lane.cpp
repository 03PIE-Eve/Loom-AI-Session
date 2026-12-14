#include "history_lane.hpp"
#include <exception>

namespace loom_ai {
HistoryLane::HistoryLane() : worker_(new QObject)
{
    worker_->moveToThread(&thread_);
    connect(&thread_, &QThread::finished, worker_, &QObject::deleteLater);
    connect(&thread_, &QThread::finished, this, [this] { closed_.resolve(); });
    thread_.start();
}

HistoryLane::~HistoryLane()
{
    close();
    thread_.wait();
}

void HistoryLane::post(Work work, Error error)
{
    if (closing_) {
        error(QStringLiteral("History has closed."));
        return;
    }
    QMetaObject::invokeMethod(worker_, [this, work = std::move(work), error = std::move(error)] {
        try {
            auto result = work(store_);
            if (result) QMetaObject::invokeMethod(this, std::move(result), Qt::QueuedConnection);
        } catch (const std::exception& e) {
            auto message = QString::fromUtf8(e.what());
            QMetaObject::invokeMethod(this, [error, message] { error(message); }, Qt::QueuedConnection);
        }
    }, Qt::QueuedConnection);
}

plugin_runtime::Task<void> HistoryLane::close()
{
    if (!closing_) {
        closing_ = true;
        QMetaObject::invokeMethod(worker_, [this] {
            store_.reset();
            thread_.quit();
        }, Qt::QueuedConnection);
    }
    return closed_.task();
}
}
