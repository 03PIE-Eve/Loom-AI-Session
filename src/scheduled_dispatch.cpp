#include "schedules.hpp"
#include <algorithm>
#include <stdexcept>

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;
namespace {
using State = HistoryScheduledWorkflowState;
using Calendar = HistoryRecurringWorkflowState;
using Template = HistoryTemplateScheduleState;

bool sameTiming(const ScheduledWorkflowDefinition& left, const ScheduledWorkflowDefinition& right)
{
    return left.scope == right.scope && left.id == right.id && left.conversationId == right.conversationId &&
           left.dueAtUtcMs == right.dueAtUtcMs;
}
bool sameTiming(const RecurringWorkflowDefinition& left, const RecurringWorkflowDefinition& right)
{
    const auto& a = left.rule;
    const auto& b = right.rule;
    return left.scope == right.scope && left.id == right.id && left.conversationId == right.conversationId &&
           a.kind == b.kind && a.timeZone == b.timeZone && a.hour == b.hour && a.minute == b.minute &&
           a.weekdays == b.weekdays && a.expression == b.expression;
}

template<class T, class Port, class Action>
pr::Result<T> access(const pr::ServiceRef<Port>& service, Action action)
{
    std::optional<pr::Result<T>> result;
    auto status = service.withService([&](Port& port) { result.emplace(action(port)); });
    if (!status.hasValue()) return pr::Result<T>::failure(status.error());
    return std::move(*result);
}

HistoryScheduledRoute binding(const ModelRoute& route)
{
    return {"vllm", route.model, route.endpoint};
}
}

struct Schedules::Sync {
    struct Ack {
        TemplateScheduleOccurrence key;
        bool recurring = false, workflow = false, verified = false;
        std::optional<HistoryScheduledWorkflowAdmission> text;
        qint64 expires = 0;
    };
    QString history;
    ModelRoute route;
    QVector<std::function<void(HistoryStore&, Sync&)>> writes;
    QVector<Ack> acks;
    QVector<WorkflowRunIdentity> expired;
    bool templates = false;
};

void Schedules::failure(const QString& message)
{
    polling_ = false;
    error_ = message;
}

void Schedules::poll()
{
    const auto history = owner_->details_.value.historyId;
    if (polling_ || !current(history) || owner_->admission_) return;
    ModelRoute route;
    if (!owner_->gateway_.withService([&](GatewayPort& gateway) { route = gateway.current(); }).hasValue()) return;
    for (const auto& run : owner_->runs_) {
        if (!run->scheduleId.isEmpty() && !run->finishing && !owner_->activeAgent(run)) run->stop.requestCancel();
    }
    polling_ = true;
    owner_->onDisk([self = shared_from_this(), route, history](HistoryLane::Storage& db) {
        if (!db || db->reminderScope() != history) throw std::runtime_error("Schedule history changed");
        const auto now = QDateTime::currentMSecsSinceEpoch();
        db->expireScheduledWorkflows(now);
        db->expireRecurringWorkflows(now);
        auto expired = db->expireTemplateSchedules(now);
        expired += db->invalidateTemplateScheduleRoutes(binding(route));
        std::optional<SessionService::ViewState> refresh;
        if (!expired.isEmpty()) refresh = self->owner_->catalog_.read(*db);
        return [self, expired, refresh, grants = Grants::read(*db), route] {
            for (const auto& identity : expired) {
                auto run = self->owner_->runs_.value(identity.owner.runId);
                if (run && run->workflow) run->stop.requestCancel();
            }
            if (refresh && self->current(grants.history)) self->owner_->replace(*refresh);
            self->reconcile(grants, route);
        };
    }, [self = shared_from_this()](const QString& error) { self->failure(error); });
}

void Schedules::reconcile(Grants grants, ModelRoute route)
{
    if (!current(grants.history) || owner_->admission_ || !owner_->authorized(route)) return failure({});
    grants_ = grants;
    auto sync = std::make_shared<Sync>();
    sync->history = grants.history;
    sync->route = route;
    sync->templates = templateAvailable();
    const bool allowMaterials = materialAvailable();
    QHash<QString, QHash<QString, TemplateScheduleEntry>> timing;
    QSet<QString> failed;
    const auto now = QDateTime::currentMSecsSinceEpoch();

    // Each of the four scopes is read at most once. A listing failure must
    // never be confused with an empty journal and authorise a new schedule.
    auto prepare = [&](const auto& definition, bool live, bool newlySaved, auto persist) -> std::optional<TemplateScheduleEntry> {
        using Definition = std::decay_t<decltype(definition)>;
        constexpr bool recurring = std::is_same_v<Definition, RecurringWorkflowDefinition>;
        using Type = std::conditional_t<recurring, RecurringWorkflowEntry, ScheduledWorkflowEntry>;
        const auto& service = [&]() -> const auto& {
            if constexpr (recurring) return recurring_;
            else return once_;
        }();
        const auto& scope = definition.scope;
        if (failed.contains(scope)) return {};
        if (!timing.contains(scope)) {
            auto listed = access<QVector<Type>>(service, [&](auto& port) { return port.list(scope); });
            if (!listed.hasValue()) { failed.insert(scope); return {}; }
            auto& index = timing[scope];
            for (const auto& row : listed.value()) {
                if (row.definition.scope != scope) continue;
                index.insert(row.definition.id, row);
                if constexpr (recurring) next_[row.definition.id] = row.pendingAtUtcMs ? row.pendingAtUtcMs : row.nextAtUtcMs;
            }
        }
        const auto& index = timing[scope];
        const auto existing = index.constFind(definition.id);
        if (existing == index.cend()) {
            if (!live) return {};
            if constexpr (!recurring) {
                if (definition.dueAtUtcMs <= now) { persist(false); return {}; }
            }
            const auto created = access<void>(service, [&](auto& port) { return port.create(definition); });
            if (created.hasValue()) persist(true);
            else if (recurring && created.error().code == pr::ErrorCode::InvalidArgument) persist(false);
            return {};
        }
        const auto* row = std::get_if<Type>(&*existing);
        if (!row || !sameTiming(definition, row->definition) || row->cancelled) return {};
        if (!live) {
            if (recurring || !row->lastAcknowledgedAtUtcMs)
                access<void>(service, [&](auto& port) { return port.cancel(scope, definition.id); });
            return {};
        }
        if (newlySaved) persist(true);
        return *existing;
    };

    for (const auto& row : grants.once) {
        const auto def = row.definition;
        const bool active = row.state == State::Arming || row.state == State::Armed || row.state == State::Due;
        const auto timing = prepare(def, active || row.state == State::Admitted, row.state == State::Arming, [&](bool created) {
            if (!active) return;
            sync->writes.append([def, created, now](HistoryStore& db, Sync&) {
                if (created) db.markScheduledWorkflowArmed(def);
                else db.markScheduledWorkflowMissed(def, now);
            });
        });
        if (!timing) continue;
        const auto entry = std::get<ScheduledWorkflowEntry>(*timing);
        if (entry.pendingAtUtcMs != def.dueAtUtcMs) continue;
        sync->writes.append([entry, row, def, allowMaterials](HistoryStore& db, Sync& work) {
            const auto now = QDateTime::currentMSecsSinceEpoch();
            if (!db.markScheduledWorkflowDue(entry, now)) return;
            const auto route = binding(work.route);
            if (row.route.model != route.model || row.route.endpoint != route.endpoint) {
                db.markScheduledWorkflowRouteChanged(def, route);
                return;
            }
            if (!allowMaterials && row.state != State::Admitted) return;
            auto admitted = db.admitScheduledWorkflow(entry, route, now);
            if (admitted) work.acks.append({{def.scope, def.id, def.dueAtUtcMs}, false, false, false, admitted, row.expiresAtUtcMs});
        });
    }
    for (const auto& row : grants.recurring) {
        const auto def = row.definition;
        const bool live = row.state == Calendar::Arming || row.state == Calendar::Armed;
        const auto timing = prepare(def, live, row.state == Calendar::Arming, [&](bool created) {
            sync->writes.append([def, created](HistoryStore& db, Sync&) {
                if (created) db.markRecurringWorkflowArmed(def);
                else db.markRecurringWorkflowInvalidRule(def);
            });
        });
        if (!timing) continue;
        const auto entry = std::get<RecurringWorkflowEntry>(*timing);
        if (!entry.pendingAtUtcMs) continue;
        sync->writes.append([entry, row, def, allowMaterials](HistoryStore& db, Sync& work) {
            const auto resolved = db.resolveRecurringWorkflow(entry, binding(work.route), allowMaterials, QDateTime::currentMSecsSinceEpoch());
            if (resolved.decision != RecurringResolution::Decision::Wait)
                work.acks.append({{def.scope, def.id, entry.pendingAtUtcMs}, true, false, false, resolved.launch, row.expiresAtUtcMs});
        });
    }
    for (const auto& row : grants.templates) {
        std::visit([&](const auto& def) {
            using Definition = std::decay_t<decltype(def)>;
            constexpr bool recurring = std::is_same_v<Definition, RecurringWorkflowDefinition>;
            const auto pending = std::find_if(grants.pending.cbegin(), grants.pending.cend(), [&](const auto& item) {
                return item.occurrence.scope == def.scope && item.occurrence.scheduleId == def.id;
            });
            const bool hasPending = pending != grants.pending.cend();
            const bool live = row.state == Template::Arming || row.state == Template::Armed || hasPending;
            const auto timing = prepare(def, live, row.state == Template::Arming, [&](bool created) {
                if (hasPending) return;
                sync->writes.append([def, created, recurring](HistoryStore& db, Sync&) {
                    if (created) db.markTemplateScheduleArmed(def);
                    else db.markTemplateScheduleUnavailable(def, recurring ? Template::InvalidRule : Template::Missed);
                });
            });
            if (!timing) return;
            const auto [due, ack] = std::visit([](const auto& entry) {
                return std::make_pair(entry.pendingAtUtcMs, entry.lastAcknowledgedAtUtcMs);
            }, *timing);
            if (hasPending && (pending->acknowledged || ack == pending->occurrence.dueAtUtcMs)) {
                sync->acks.append({pending->occurrence, recurring, true, true, {}, row.expiresAtUtcMs});
            } else if (due) {
                sync->writes.append([entry = *timing, row, recurring](HistoryStore& db, Sync& work) {
                    const auto result = db.resolveTemplateSchedule(entry, binding(work.route), work.templates,
                                                                   QDateTime::currentMSecsSinceEpoch());
                    if (result.decision != TemplateScheduleResolution::Decision::Wait)
                        work.acks.append({result.occurrence, recurring, true, false, {}, row.expiresAtUtcMs});
                });
            }
        }, row.definition);
    }
    if (sync->writes.isEmpty() && sync->acks.isEmpty()) {
        failure(failed.isEmpty() ? QString{} : QObject::tr("无法读取计时服务。"));
        return;
    }
    ++owner_->scheduleClaims_;
    owner_->onDisk([self = shared_from_this(), sync](HistoryLane::Storage& db) {
        if (db->reminderScope() != sync->history) throw std::runtime_error("Schedule scope changed");
        for (auto& apply : sync->writes) apply(*db, *sync);
        return [self, sync] { self->acknowledge(sync); };
    }, [self = shared_from_this()](const QString& reason) { --self->owner_->scheduleClaims_; self->failure(reason); });
}

void Schedules::acknowledge(std::shared_ptr<Sync> sync)
{
    const bool live = current(sync->history) && owner_->authorized(sync->route);
    for (auto& item : sync->acks) {
        const auto& key = item.key;
        if (!live || revoked_.contains(key.scheduleId)) { item.verified = false; continue; }
        if (item.verified) continue;
        const auto ack = [&](auto& timing) { return timing.acknowledge(key.scope, key.scheduleId, key.dueAtUtcMs); };
        item.verified = item.recurring ? access<void>(recurring_, ack).hasValue() : access<void>(once_, ack).hasValue();
    }
    owner_->onDisk([self = shared_from_this(), sync](HistoryLane::Storage& db) {
        if (db->reminderScope() != sync->history) throw std::runtime_error("Schedule history changed");
        const auto route = binding(sync->route);
        const auto now = QDateTime::currentMSecsSinceEpoch();
        QVector<Delivery> deliveries;
        for (const auto& item : sync->acks) {
            if (item.workflow) {
                if (!item.verified || !db->confirmTemplateScheduleAck(item.key) || !sync->templates) continue;
                const auto record = db->claimTemplateScheduleDispatch(item.key, route, now);
                if (record) deliveries.append({item.key.scheduleId, item.expires, {}, record});
            } else if (item.text && !item.text->admission.replayed) {
                const auto& admission = item.text->admission;
                if (item.verified && db->canDispatchScheduledWorkflow(admission, route, now))
                    deliveries.append({item.key.scheduleId, item.expires, item.text, {}});
                else db->finish(admission.runId, admission.attemptId, HistoryOutcome::Cancelled, {});
            }
        }
        auto grants = Grants::read(*db);
        std::optional<SessionService::ViewState> view;
        if (!sync->acks.isEmpty()) view = self->owner_->catalog_.read(*db);
        return [self, sync, grants, deliveries, view] {
            --self->owner_->scheduleClaims_;
            self->grants_ = grants;
            self->failure({});
            if (view) self->launch(deliveries, sync->route, *view);
        };
    }, [self = shared_from_this()](const QString& reason) { --self->owner_->scheduleClaims_; self->failure(reason); });
}

void Schedules::launch(QVector<Delivery> deliveries, ModelRoute route, SessionService::ViewState view)
{
    QVector<std::shared_ptr<SessionService::Run>> admitted;
    for (const auto& item : deliveries) {
        auto run = std::make_shared<SessionService::Run>();
        run->scheduleId = item.id;
        run->scheduleValid = [weak = weak_from_this(), history = grants_.history, id = item.id, expires = item.expires] {
            const auto self = weak.lock();
            return self && self->current(history) && !self->revoked_.contains(id) && QDateTime::currentMSecsSinceEpoch() < expires;
        };
        run->agent = std::make_shared<AgentScope>();
        run->agent->baseline.route = route;
        if (item.workflow) {
            run->workflow = item.workflow;
            run->admission = item.workflow->admission;
            run->agent->preset = "workflow-template";
        } else {
            run->admission = item.text->admission;
            run->agent->preset = "material-workflow";
            const auto& input = item.text->input;
            const auto& material = input.materials.first();
            run->agent->materials.append({material.materialId, material.name, material.content, material.sha256});
            run->agent->baseline.materialIds.append(material.materialId);
            run->agent->baseline.messages.append({"user", input.prompt});
            run->agent->baseline.cancel = run->stop.token();
        }
        owner_->runs_.insert(run->admission.runId, run);
        admitted.append(run);
    }
    owner_->replace(std::move(view));
    for (const auto& run : admitted) {
        if (run->workflow) owner_->runWorkflow(run, false);
        else owner_->dispatch(run, run->agent->baseline);
    }
}
}
