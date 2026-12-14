#include "schedules.hpp"
#include <QUuid>
#include <stdexcept>

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;

namespace {
Task deny()
{
    return pr::failedTask(pr::makeError(pr::ErrorCode::ConfigConflict, "Schedule owner, timing or authorization changed"));
}

using Once = HistoryScheduledWorkflowState;
using Calendar = HistoryRecurringWorkflowState;
using Template = HistoryTemplateScheduleState;

QString status(Once value)
{
    switch (value) {
    case Once::Arming: return QObject::tr("正在登记");
    case Once::Armed: return QObject::tr("已安排");
    case Once::Due: return QObject::tr("等待执行");
    case Once::Admitted: return QObject::tr("已创建任务");
    case Once::Cancelled: return QObject::tr("已取消");
    case Once::Missed: return QObject::tr("已错过");
    case Once::Expired: return QObject::tr("已过期");
    case Once::RouteChanged: return QObject::tr("模型已变更");
    }
    return {};
}

QString status(Calendar value)
{
    switch (value) {
    case Calendar::Arming: return QObject::tr("正在登记");
    case Calendar::Armed: return QObject::tr("已安排");
    case Calendar::Cancelled: return QObject::tr("已取消");
    case Calendar::Expired: return QObject::tr("已过期");
    case Calendar::RouteChanged: return QObject::tr("模型已变更");
    case Calendar::Exhausted: return QObject::tr("已达到次数上限");
    case Calendar::InvalidRule: return QObject::tr("时间规则无效");
    }
    return {};
}

QString status(Template value)
{
    switch (value) {
    case Template::Arming: return QObject::tr("正在登记");
    case Template::Armed: return QObject::tr("已安排");
    case Template::Cancelled: return QObject::tr("已取消");
    case Template::Expired: return QObject::tr("已过期");
    case Template::RouteChanged: return QObject::tr("模型已变更");
    case Template::ScopeChanged: return QObject::tr("工作区已变更");
    case Template::Exhausted: return QObject::tr("已达到次数上限");
    case Template::InvalidRule: return QObject::tr("时间规则无效");
    case Template::Missed: return QObject::tr("已错过");
    }
    return {};
}
}

Schedules::Schedules(std::shared_ptr<SessionService> owner, pr::ServiceRef<ScheduledWorkflowPort> once,
                     pr::ServiceRef<ScheduledWorkflowCalendarPort> recurring)
    : owner_(std::move(owner)), once_(std::move(once)), recurring_(std::move(recurring))
{
    QObject::connect(&timer_, &QTimer::timeout, &timer_, [this] { poll(); });
}

void Schedules::open(pr::CancellationToken lifetime)
{
    lifetime_ = lifetime;
    timer_.start(850);
    poll();
}

void Schedules::close()
{
    timer_.stop();
    for (const auto& run : owner_->runs_) if (!run->scheduleId.isEmpty()) run->stop.requestCancel();
}

bool Schedules::current(const QString& history) const
{
    return !owner_->retiring() && !owner_->switching_ && !lifetime_.isCancellationRequested() &&
           !history.isEmpty() && history == owner_->details_.value.historyId;
}

bool Schedules::materialAvailable() const
{
    return owner_->receipts_ && owner_->offers("material-workflow") && !owner_->materialTools().isEmpty();
}

bool Schedules::templateAvailable() const
{
    return owner_->workflows_ && !owner_->workflowView_.value.templates.isEmpty() && owner_->agent_ && owner_->harness_;
}

Schedules::Grants Schedules::Grants::read(HistoryStore& db)
{
    return {db.reminderScope(), db.scheduledWorkflows(), db.recurringWorkflows(), db.templateSchedules(),
            db.pendingTemplateScheduleDispatches()};
}

ScheduleSnapshot Schedules::schedules() const
{
    const auto& view = owner_->details_.value;
    const auto& selected = owner_->snapshot_;
    ScheduleSnapshot state{selected.selectedId, view.historyId, selected.selectedWorkspaceId};
    if (!current(state.historyId) || state.sessionId.isEmpty()) return state;
    const auto active = std::any_of(view.catalog.cbegin(), view.catalog.cend(), [&](const auto& row) {
        return row.id == state.sessionId && !row.archived;
    });
    state.available = state.recurring = active && materialAvailable();
    state.templateOnce = state.templateRecurring = active && templateAvailable();
    state.error = error_;
    if (grants_.history != state.historyId) return state;
    for (const auto& item : grants_.once) {
        if (item.definition.conversationId != state.sessionId) continue;
        const bool canCancel = item.state == Once::Arming || item.state == Once::Armed || item.state == Once::Due ||
            (item.state == Once::Admitted && owner_->runs_.contains(item.runId));
        state.rows.append({item.definition.id, item.materialName, item.route.model, status(item.state),
                           item.definition.dueAtUtcMs, canCancel, {}, 1, item.runId.isEmpty() ? 0 : 1});
    }
    for (const auto& item : grants_.recurring) {
        if (item.definition.conversationId != state.sessionId) continue;
        const bool canCancel = item.state == Calendar::Arming || item.state == Calendar::Armed || owner_->runs_.contains(item.runId);
        state.rows.append({item.definition.id, item.materialName, item.route.model, status(item.state),
                           next_.value(item.definition.id), canCancel, item.definition.rule, item.approvedRuns, item.admittedRuns});
    }
    for (const auto& item : grants_.templates) {
        std::visit([&](const auto& definition) {
            if (definition.conversationId != state.sessionId) return;
            const bool canCancel = item.state == Template::Arming || item.state == Template::Armed || item.unsettledRun;
            ScheduledWorkflowRow row{definition.id, item.title, item.route.model, status(item.state),
                                     next_.value(definition.id), canCancel, {}, item.maxAdmitted, item.admittedCount, item.templateId};
            if constexpr (std::is_same_v<std::decay_t<decltype(definition)>, ScheduledWorkflowDefinition>)
                row.dueAtUtcMs = definition.dueAtUtcMs;
            else row.rule = definition.rule;
            state.rows.append(row);
        }, item.definition);
    }
    return state;
}

Task Schedules::schedule(SubmitIntent intent, QString history, qint64 due, qint64 expires,
                         std::optional<ReminderCalendarRule> rule, int count, QString templateId,
                         QVector<WorkflowTextField> fields)
{
    const auto state = schedules();
    const bool workflow = !templateId.isEmpty();
    const auto now = QDateTime::currentMSecsSinceEpoch();
    if (!current(history) || state.sessionId != intent.sessionId || state.workspaceId != intent.workspaceId ||
        !owner_->authorized(intent.route) || intent.image || intent.file || intent.search ||
        count < 1 || expires <= now || (!rule && (due <= now || expires <= due || count != 1))) return deny();
    if (workflow) {
        if (!state.templateOnce || intent.document || templateId != "requirements-coverage/v1" ||
            fields.size() != 2 || fields[0].id != "requirements" || fields[1].id != "proposal") return deny();
    } else {
        if (!state.available || !fields.isEmpty() || !intent.document || intent.text.trimmed().isEmpty() ||
            intent.document->approvedModel != intent.route.model || intent.document->approvedEndpoint != intent.route.endpoint)
            return deny();
    }
    const auto id = intent.submissionId.isEmpty() ? QUuid::createUuid().toString(QUuid::WithoutBraces) : intent.submissionId;
    if (!validWorkflowId(id)) return deny();
    const auto title = workflow ? owner_->workflowView_.value.templates.first().label :
        rule ? QObject::tr("周期资料摘要") : QObject::tr("定时资料摘要");
    pr::Promise<void> done;
    owner_->onDisk([self = shared_from_this(), intent, history, id, title, workflow, templateId, fields, due, expires, rule,
                    count, done](HistoryLane::Storage& db) {
        const auto conversation = db->conversation(intent.sessionId);
        if (!conversation || conversation->archived || conversation->workspaceId != intent.workspaceId ||
            db->reminderScope() != history || self->owner_->catalog_.selection != intent.sessionId ||
            self->lifetime_.isCancellationRequested()) throw std::runtime_error("Schedule scope changed");
        const auto time = QDateTime::currentMSecsSinceEpoch();
        const HistoryScheduledRoute route{"vllm", intent.route.model, intent.route.endpoint};
        if (workflow) {
            const auto scope = db->templateScheduleScope(rule.has_value());
            TemplateScheduleDefinition def;
            if (rule) def = RecurringWorkflowDefinition{id, scope, intent.sessionId, *rule};
            else def = ScheduledWorkflowDefinition{id, scope, intent.sessionId, due};
            if (!db->saveTemplateSchedule({def, intent.workspaceId, title, templateId, fields, route, expires, count}, time))
                throw std::runtime_error("Invalid template schedule");
        } else if (rule) {
            db->saveRecurringWorkflow({{id, db->recurringWorkflowScope(), intent.sessionId, *rule}, title, intent.text.trimmed(),
                                       route, intent.document->name, intent.document->utf8, expires, count}, time);
        } else {
            db->saveScheduledWorkflow({{id, db->scheduledWorkflowScope(), intent.sessionId, due}, title, intent.text.trimmed(),
                                       route, intent.document->name, intent.document->utf8, expires}, time);
        }
        return [self, grants = Grants::read(*db), done] {
            self->grants_ = grants;
            self->poll();
            done.resolve();
        };
    }, [done](const QString& reason) { done.reject(pr::makeError(pr::ErrorCode::ConfigConflict, reason.toStdString())); });
    return done.task();
}

void Schedules::revoke(const QString& id)
{
    revoked_.insert(id);
    for (const auto& run : owner_->runs_) if (run->scheduleId == id) run->stop.requestCancel();
}

Task Schedules::cancel(QString history, QString session, QString id)
{
    const auto state = schedules();
    if (!current(history) || state.sessionId != session || id.isEmpty() ||
        std::none_of(state.rows.cbegin(), state.rows.cend(), [&](const auto& row) { return row.id == id && row.canCancel; }))
        return deny();
    revoke(id);
    pr::Promise<void> done;
    owner_->onDisk([self = shared_from_this(), history, session, id, workspace = state.workspaceId, done](HistoryLane::Storage& db) {
        if (db->reminderScope() != history || self->owner_->catalog_.selection != session ||
            (!db->cancelScheduledWorkflow(session, id) && !db->cancelRecurringWorkflow(session, id).has_value() &&
             !db->revokeTemplateSchedule(session, workspace, id).has_value()))
            throw std::runtime_error("Schedule unavailable");
        return [self, grants = Grants::read(*db), state = self->owner_->catalog_.read(*db), done] {
            self->grants_ = grants;
            self->owner_->replace(state);
            self->poll();
            done.resolve();
        };
    }, [done](const QString& reason) { done.reject(pr::makeError(pr::ErrorCode::ConfigConflict, reason.toStdString())); });
    return done.task();
}

pr::Result<void> attachSchedules(pr::Context owner, std::shared_ptr<SessionService> session)
{
    pr::Runtime publisher([session](pr::Context context) {
        auto once = context.consume<ScheduledWorkflowPort>({scheduledWorkflowKey});
        auto recurring = context.consume<ScheduledWorkflowCalendarPort>({scheduledWorkflowCalendarKey});
        if (!once.hasValue()) return pr::failedTask(once.error());
        if (!recurring.hasValue()) return pr::failedTask(recurring.error());
        auto service = std::make_shared<Schedules>(session, once.value(), recurring.value());
        auto effect = context.effect([service](pr::EffectSetupContext setup) {
            service->open(setup.cancellation());
            auto cleanup = setup.addCleanup([service] { service->close(); return pr::completedTask(); });
            return cleanup.hasValue() ? pr::completedTask() : pr::failedTask(cleanup.error());
        }, "loom.ai.session.schedule-delivery");
        if (!effect.hasValue()) return pr::failedTask(effect.error());
        auto api = context.provide<ScheduleSessionPort>({scheduleSessionKey}, service);
        return api.hasValue() ? effect.value().ready() : pr::failedTask(api.error());
    }, {pr::ServiceRequirement::of<ScheduledWorkflowPort>({scheduledWorkflowKey}),
        pr::ServiceRequirement::of<ScheduledWorkflowCalendarPort>({scheduledWorkflowCalendarKey})},
       {pr::ServiceOutput::of<ScheduleSessionPort>({scheduleSessionKey})});
    auto result = owner.inject(publisher);
    return result.hasValue() ? pr::Result<void>::success() : pr::Result<void>::failure(result.error());
}
}
