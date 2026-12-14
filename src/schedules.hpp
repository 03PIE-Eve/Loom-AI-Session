#pragma once
#include "session_service.hpp"
#include <loom_ai/schedule_session.hpp>
#include <QDateTime>

namespace loom_ai {
class Schedules final : public ports::ScheduleSessionPort, public std::enable_shared_from_this<Schedules> {
public:
    Schedules(std::shared_ptr<SessionService>, plugin_runtime::ServiceRef<ports::ScheduledWorkflowPort>,
              plugin_runtime::ServiceRef<ports::ScheduledWorkflowCalendarPort>);
    void open(plugin_runtime::CancellationToken);
    void close();
    ports::ScheduleSnapshot schedules() const override;
    ports::Task schedule(ports::SubmitIntent, QString, qint64, qint64, std::optional<ports::ReminderCalendarRule>,
                         int, QString, QVector<ports::WorkflowTextField>) override;
    ports::Task cancel(QString, QString, QString) override;

private:
    struct Grants {
        QString history;
        QVector<HistoryScheduledWorkflow> once;
        QVector<HistoryRecurringWorkflow> recurring;
        QVector<HistoryTemplateSchedule> templates;
        QVector<PendingTemplateScheduleDispatch> pending;
        static Grants read(HistoryStore&);
    };
    struct Delivery {
        QString id;
        qint64 expires = 0;
        std::optional<HistoryScheduledWorkflowAdmission> text;
        std::optional<HistoryWorkflow> workflow;
    };
    struct Sync;
    bool current(const QString&) const;
    bool materialAvailable() const;
    bool templateAvailable() const;
    void poll();
    void reconcile(Grants, ports::ModelRoute);
    void acknowledge(std::shared_ptr<Sync>);
    void launch(QVector<Delivery>, ports::ModelRoute, SessionService::ViewState);
    void failure(const QString&);
    void revoke(const QString& id);
    std::shared_ptr<SessionService> owner_;
    plugin_runtime::ServiceRef<ports::ScheduledWorkflowPort> once_;
    plugin_runtime::ServiceRef<ports::ScheduledWorkflowCalendarPort> recurring_;
    plugin_runtime::CancellationToken lifetime_;
    QTimer timer_;
    bool polling_ = false;
    Grants grants_;
    QHash<QString, qint64> next_;
    QSet<QString> revoked_;
    QString error_;
};

plugin_runtime::Result<void> attachSchedules(plugin_runtime::Context, std::shared_ptr<SessionService>);
}
