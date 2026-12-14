#include "history_store.hpp"
#include "schema_fixture.hpp"

#include <QFile>
#include <QTemporaryDir>
#include <sqlite3.h>
#include <cstdio>
#include <stdexcept>

namespace {
using namespace loom_ai;

void check(bool value, const char* message)
{
    if (!value) throw std::runtime_error(message);
}

template<class F> void rejected(F&& run)
{
    try { run(); }
    catch (const std::runtime_error&) { return; }
    throw std::runtime_error("Unexpectedly accepted reminder delivery");
}

void exercise()
{
    QTemporaryDir temp;
    QTemporaryDir another;
    QTemporaryDir copy;
    check(temp.isValid() && another.isValid() && copy.isValid(), "cannot create isolated history");
    QString conversation, otherConversation;
    {
        HistoryStore current(temp.path());
        conversation = current.createConversation("meeting");
        otherConversation = current.createConversation("separate");
    }
    sqlite3* db = nullptr;
    const auto path = temp.filePath("history.sqlite3").toUtf8();
    check(sqlite3_open_v2(path.constData(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK, "cannot open v8 fixture");
    const auto rc = sqlite3_exec(db, "BEGIN;" LOOM_TEST_REMOVE_REMINDERS_SQL "PRAGMA user_version=8; COMMIT;",
                                nullptr, nullptr, nullptr);
    sqlite3_close(db);
    check(rc == SQLITE_OK, "cannot reconstruct v8 fixture");
    const HistoryReminder occurrence{"schedule-1", conversation, QStringLiteral("审阅会议纪要"), "local note", 1796798400000LL};
    QString scope;
    {
        HistoryStore upgraded(temp.path());
        scope = upgraded.reminderScope();
        check(scope.size() == 64 && upgraded.conversation(conversation).has_value(), "upgrade lost history");
        check(upgraded.recordReminder(scope, occurrence), "first occurrence was not recorded");
        auto conflict = occurrence;
        conflict.prompt = "changed note";
        rejected([&] { upgraded.recordReminder(scope, conflict); });
        conflict.id = "outside";
        conflict.conversationId = "unknown";
        rejected([&] { upgraded.recordReminder(scope, conflict); });
        rejected([&] { upgraded.recordReminder(QString(64, '0'), occurrence); });
        check(upgraded.reminderInbox(otherConversation).isEmpty() && upgraded.turns(conversation).isEmpty(),
              "reminder entered an unrelated conversation or the model runs");
    }
    {
        HistoryStore reopened(temp.path());
        check(reopened.reminderScope() == scope && !reopened.recordReminder(scope, occurrence),
              "persisted occurrence was duplicated after reopen");
        auto next = occurrence;
        next.dueAtUtcMs += 60000;
        check(reopened.recordReminder(scope, next), "new interval was incorrectly deduplicated");
        auto items = reopened.reminderInbox(conversation);
        check(items.size() == 2 && items.front().dueAtUtcMs == next.dueAtUtcMs &&
              items.back().prompt == occurrence.prompt && items.back().title == occurrence.title,
              "committed reminders were changed or sorted incorrectly");
    }
    HistoryStore independent(another.path());
    check(independent.reminderScope() != scope && independent.reminderInbox().isEmpty(), "unrelated history inherited the reminder scope");
    check(QFile::copy(temp.filePath("history.sqlite3"), copy.filePath("history.sqlite3")), "cannot copy the closed history");
    HistoryStore copied(copy.path());
    check(copied.reminderScope() != scope && copied.reminderInbox(conversation).size() == 2,
          "copy did not preserve past deliveries with an independent scope");
    rejected([&] { copied.recordReminder(scope, occurrence); });
}

void exerciseScheduledWorkflow()
{
    QTemporaryDir original;
    QTemporaryDir copy;
    constexpr qint64 first = 1796798400000LL;
    const HistoryScheduledRoute route{"vllm", "qwen35-4b", "http://127.0.0.1:8000/v1/chat/completions"};
    const HistoryScheduledRoute changedRoute{"vllm", "other", route.endpoint};
    const QByteArray bytes = QByteArrayLiteral("A fixed snapshot\n");
    const QString approval = QStringLiteral("digest and material scope");
    HistoryScheduledWorkflowGrant grant, interrupted, pending;
    HistoryAdmission admitted, interruptedRun;
    {
        HistoryStore store(original.path());
        const auto scope = store.scheduledWorkflowScope();
        check(scope.size() == 64 && scope != store.reminderScope(), "workflow reused reminder identity");
        const auto owner = store.createConversation("Scheduled summary");
        const auto neighbor = store.createConversation("Outside");
        grant = {{ "schedule", scope, owner, first }, "Summary", "Summarize the approved text", route,
                 "notes.md", bytes, first + 1000};
        const auto create = [&](const QString& id) {
            auto next = grant;
            next.definition.id = id;
            check(store.saveScheduledWorkflow(next, first - 10).state == HistoryScheduledWorkflowState::Arming,
                  "new grant was not persisted");
            return next;
        };
        grant = create("schedule");
        const auto firstGrant = store.saveScheduledWorkflow(grant, first - 1);
        check(firstGrant.materialSha256.size() == 64 && firstGrant.runId.isEmpty(), "grant did not fix a snapshot");
        auto conflicting = grant;
        conflicting.materialBytes.append(" replacement");
        rejected([&] { store.saveScheduledWorkflow(conflicting, first - 1); });
        conflicting.definition.id = "invalid-utf8";
        conflicting.materialBytes = QByteArray(1, char(0xc3));
        rejected([&] { store.saveScheduledWorkflow(conflicting, first - 1); });
        conflicting.definition.id = "nonlocal";
        conflicting.materialBytes = bytes;
        conflicting.route.endpoint = "https://example.com/v1/chat/completions";
        rejected([&] { store.saveScheduledWorkflow(conflicting, first - 1); });

        check(store.markScheduledWorkflowArmed(grant.definition), "could not acknowledge appointment creation");
        const ports::ScheduledWorkflowEntry due{grant.definition, first};
        auto unproven = due;
        unproven.pendingAtUtcMs = 0;
        check(!store.markScheduledWorkflowDue(unproven, first) && !store.admitScheduledWorkflow(unproven, route, first),
              "local clock supplied a missing Harness receipt");
        unproven = due;
        unproven.definition.conversationId = neighbor;
        check(!store.markScheduledWorkflowDue(unproven, first) && !store.admitScheduledWorkflow(unproven, route, first),
              "another conversation was accepted");
        unproven = due;
        unproven.definition.scope = store.reminderScope();
        check(!store.markScheduledWorkflowDue(unproven, first), "reminder scope admitted workflow");
        unproven = due;
        unproven.lastAcknowledgedAtUtcMs = first;
        check(!store.markScheduledWorkflowDue(unproven, first) && !store.markScheduledWorkflowDue(due, first - 1),
              "consumed or future timing was accepted");
        check(!store.admitScheduledWorkflow(due, route, first), "appointment skipped durable receipt");
        check(store.markScheduledWorkflowDue(due, first) && store.markScheduledWorkflowDue(due, first),
              "due receipt was not idempotent");

        store.setPreferredPreset(owner, "analysis");
        const auto manual = store.submit({owner, "busy", "Manual request", "replay", "replay", "local:replay"});
        check(!store.admitScheduledWorkflow(due, route, first), "scheduled grant displaced an active Run");
        check(store.finish(manual.runId, manual.attemptId, HistoryOutcome::Completed, "Manual result"),
              "could not clear busy conversation");
        const auto newer = store.submit({neighbor, "newer prompt", "Outside question", "replay", "replay", "local:replay"});
        check(store.finish(newer.runId, newer.attemptId, HistoryOutcome::Completed, "Outside result"),
              "could not settle neighbor question");
        check(!store.admitScheduledWorkflow(due, changedRoute, first), "changed model consumed grant");
        const auto accepted = store.admitScheduledWorkflow(due, route, first);
        check(accepted && !accepted->admission.replayed && accepted->input.materials.size() == 1 &&
              accepted->input.materials.front().content == bytes && accepted->input.prompt == grant.prompt &&
              accepted->input.endpoint == route.endpoint && accepted->input.presetId == "material-workflow",
              "accepted Run did not carry the fixed submission");
        admitted = accepted->admission;
        check(store.conversations().front().id == neighbor, "Scheduled launch displaced the latest user question");
        check(store.conversation(owner)->preferredPreset == "analysis", "scheduled launch altered the composer default");
        check(store.markScheduledWorkflowDue(due, first), "committed occurrence could not be acknowledged again");
        const auto replay = store.admitScheduledWorkflow(due, route, first);
        check(replay && replay->admission.replayed && replay->admission.runId == admitted.runId &&
              replay->input.materials.isEmpty() && !store.canDispatchScheduledWorkflow(replay->admission, route, first),
              "duplicate timing delivered a second executable admission");

        auto wrongAttempt = admitted;
        wrongAttempt.attemptId = "wrong";
        check(store.canDispatchScheduledWorkflow(admitted, route, first) &&
              !store.canDispatchScheduledWorkflow(admitted, changedRoute, first) &&
              !store.canDispatchScheduledWorkflow(wrongAttempt, route, first) &&
              !store.canDispatchScheduledWorkflow(admitted, route, grant.expiresAtUtcMs),
              "post-ACK guard missed a scope, route, attempt or expiry mismatch");
        const auto material = accepted->input.materials.front();
        check(!store.recordScheduledWorkflowRead(admitted, route, material.materialId, material.sha256, approval, first),
              "standing approval bypassed the actual action request");
        check(store.appendPublicEvent(admitted.runId, "workflow-read", "approval_requested", approval),
              "could not record the workflow action");
        check(!store.recordScheduledWorkflowRead(admitted, route, "wrong", material.sha256, approval, first) &&
              !store.recordScheduledWorkflowRead(admitted, route, material.materialId, QByteArray(64, 'a'), approval, first) &&
              !store.recordScheduledWorkflowRead(admitted, changedRoute, material.materialId, material.sha256, approval, first) &&
              !store.recordScheduledWorkflowRead(admitted, route, material.materialId, material.sha256, "wrong", first) &&
              !store.recordScheduledWorkflowRead(admitted, route, material.materialId, material.sha256, approval, grant.expiresAtUtcMs),
              "read authorization did not bind action, route, material and lease");
        check(store.recordScheduledWorkflowRead(admitted, route, material.materialId, material.sha256, approval, first) &&
              !store.recordScheduledWorkflowRead(admitted, route, material.materialId, material.sha256, approval, first),
              "read approval was not single-use");
        check(store.finish(admitted.runId, admitted.attemptId, HistoryOutcome::Completed, "Scheduled result", {material.materialId}),
              "scheduled Run did not settle");
        check(!store.cancelScheduledWorkflow(owner, grant.definition.id), "cancel changed a completed Run");
        const auto fork = store.branchFrom(admitted.runId);
        const auto forked = store.turns(fork);
        check(forked.size() == 2 && forked.last().text == "Scheduled result" && forked.last().materials.isEmpty() &&
              store.scheduledWorkflows(fork).isEmpty(), "fork inherited scheduled input, grant or lost the public result");
        for (const auto& event : store.eventsAfter(fork, 0))
            check(event.updateId != "llm.decision/workflow-read", "fork inherited the scheduled read grant");

        const auto expired = create("expired");
        const ports::ScheduledWorkflowEntry expiry{expired.definition, first};
        check(!store.markScheduledWorkflowDue(expiry, expired.expiresAtUtcMs), "expired schedule accepted its occurrence");
        store.expireScheduledWorkflows(expired.expiresAtUtcMs);
        check(!store.admitScheduledWorkflow(expiry, route, expired.expiresAtUtcMs), "expired schedule admitted a Run");
        // Subsequent fixtures have a later expiry than the sweep.
        grant.expiresAtUtcMs += 1000;
        const auto missed = create("missed");
        check(!store.markScheduledWorkflowMissed(missed.definition, first - 1) &&
              store.markScheduledWorkflowMissed(missed.definition, first) &&
              !store.markScheduledWorkflowDue({missed.definition, first}, first), "unarmed appointment did not terminate as missed");
        const auto routeChanged = create("route-change");
        check(store.markScheduledWorkflowDue({routeChanged.definition, first}, first) &&
              !store.markScheduledWorkflowRouteChanged(routeChanged.definition, route) &&
              store.markScheduledWorkflowRouteChanged(routeChanged.definition, changedRoute) &&
              !store.admitScheduledWorkflow({routeChanged.definition, first}, route, first),
              "route terminal did not persist against a subsequent configuration restore");

        const auto cancelled = create("cancelled");
        const ports::ScheduledWorkflowEntry cancelling{cancelled.definition, first};
        check(store.markScheduledWorkflowDue(cancelling, first), "could not queue cancel fixture");
        const auto active = store.admitScheduledWorkflow(cancelling, route, first);
        check(active.has_value() && !store.cancelScheduledWorkflow(neighbor, cancelled.definition.id) &&
              store.cancelScheduledWorkflow(owner, cancelled.definition.id) &&
              !store.canDispatchScheduledWorkflow(active->admission, route, first),
              "wrong owner could cancel or correct owner could not revoke active grant");
        check(store.turns(owner).last().status == "cancelling" &&
              store.finish(active->admission.runId, active->admission.attemptId, HistoryOutcome::Cancelled, "cancelled"),
              "cancellation did not reach the matching active Run");

        interrupted = create("interrupted");
        const ports::ScheduledWorkflowEntry interruptedDue{interrupted.definition, first};
        check(store.markScheduledWorkflowDue(interruptedDue, first), "Harness proof did not reconcile local arming");
        const auto admittedBeforeReopen = store.admitScheduledWorkflow(interruptedDue, route, first);
        check(admittedBeforeReopen.has_value(), "interrupted Run fixture was not admitted");
        interruptedRun = admittedBeforeReopen->admission;
        pending = create("pending");
        check(store.markScheduledWorkflowDue({pending.definition, first}, first), "pre-admission delivery was not durable");
    }

    check(QFile::copy(original.filePath("history.sqlite3"), copy.filePath("history.sqlite3")), "could not copy closed history");
    {
        HistoryStore cloned(copy.path());
        check(cloned.scheduledWorkflowScope() != pending.definition.scope && cloned.scheduledWorkflows().isEmpty() &&
              !cloned.markScheduledWorkflowDue({pending.definition, first}, first) &&
              !cloned.admitScheduledWorkflow({pending.definition, first}, route, first),
              "copied history consumed an originating schedule");
    }
    {
        HistoryStore reopened(original.path());
        check(reopened.scheduledWorkflowScope() == pending.definition.scope, "reopen changed workflow ownership");
        const auto replay = reopened.admitScheduledWorkflow({interrupted.definition, first}, route, first);
        check(replay && replay->admission.replayed && replay->admission.runId == interruptedRun.runId &&
              !reopened.canDispatchScheduledWorkflow(interruptedRun, route, first) &&
              reopened.turns(interrupted.definition.conversationId).last().status == "interrupted",
              "reopening a post-CAS Run authorized another send");
        const auto waiting = reopened.admitScheduledWorkflow({pending.definition, first}, route, first);
        check(waiting && !waiting->admission.replayed && waiting->admission.runId != interruptedRun.runId &&
              waiting->input.materials.front().content == bytes, "pre-admission queue did not survive reopen");
    }

    sqlite3* raw = nullptr;
    const auto databaseFile = original.filePath("history.sqlite3").toUtf8();
    check(sqlite3_open_v2(databaseFile.constData(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK,
          "cannot read released history version");
    sqlite3_stmt* version = nullptr;
    const bool unchanged = sqlite3_prepare_v2(raw, "PRAGMA user_version", -1, &version, nullptr) == SQLITE_OK &&
        sqlite3_step(version) == SQLITE_ROW && sqlite3_column_int(version, 0) == 10;
    sqlite3_finalize(version);
    sqlite3_close(raw);
    check(unchanged, "optional scheduled history made ordinary v10 data incompatible");
}

void exerciseRecurringWorkflow()
{
    using State = HistoryRecurringWorkflowState;
    using Decision = RecurringResolution::Decision;
    QTemporaryDir original;
    QTemporaryDir copy;
    constexpr qint64 first = 1796798400000LL;
    constexpr qint64 minute = 60000;
    const HistoryScheduledRoute route{"vllm", "qwen35-4b", "http://127.0.0.1:8000/v1/chat/completions"};
    const HistoryScheduledRoute wrongRoute{"vllm", "other", route.endpoint};
    const ports::ReminderCalendarRule rule{ports::ReminderCalendarKind::Cron, "UTC", 0, 0, 0, "* * * * *"};
    const QByteArray bytes("Recurring snapshot\n");
    QString owner, scope;
    HistoryAdmission firstRun, finalRun, interruptedRun;
    ports::RecurringWorkflowEntry interrupted, waiting;
    {
        HistoryStore store(original.path());
        scope = store.recurringWorkflowScope();
        check(scope.size() == 64 && scope != store.scheduledWorkflowScope() && scope != store.reminderScope(),
              "recurring permission reused a product scope");
        owner = store.createConversation("Recurring owner");
        const auto neighbor = store.createConversation("Other owner");
        const HistoryRecurringWorkflowGrant templateGrant{{{}, scope, owner, rule}, "Recurring", "Read the approved snapshot",
            route, "notes.md", bytes, first + 30 * minute, 2};
        const auto create = [&](const QString& id, int cap = 2) {
            auto grant = templateGrant;
            grant.definition.id = id;
            grant.approvedRuns = cap;
            check(store.saveRecurringWorkflow(grant, first - 1).state == State::Arming, "recurring permission was not stored");
            return grant;
        };
        const auto grant = create("primary");
        auto modified = grant;
        modified.approvedRuns = 3;
        rejected([&] { store.saveRecurringWorkflow(modified, first - 1); });
        const auto entry = [&](const ports::RecurringWorkflowDefinition& definition, int ordinal, bool newerDue = false) {
            const auto pending = first + ordinal * minute;
            return ports::RecurringWorkflowEntry{definition, first, newerDue ? pending + minute : pending + 2 * minute,
                                                 pending, ordinal ? pending - minute : 0};
        };
        auto wrongRule = grant.definition;
        wrongRule.rule.expression = "0 * * * *";
        check(!store.markRecurringWorkflowArmed(wrongRule) && store.markRecurringWorkflowArmed(grant.definition),
              "arming did not bind the originally approved rule");
        auto wrongOwner = grant.definition;
        wrongOwner.conversationId = neighbor;
        check(store.resolveRecurringWorkflow(entry(wrongOwner, 0), route, true, first).decision == Decision::Wait &&
              store.resolveRecurringWorkflow(entry(wrongRule, 0), route, true, first).decision == Decision::Wait,
              "unrelated timing definition was eligible");
        const auto firstSlot = entry(grant.definition, 0, true);
        check(store.resolveRecurringWorkflow(firstSlot, route, false, first + minute).decision == Decision::AckSkipped &&
              store.resolveRecurringWorkflow(firstSlot, route, true, first + minute).decision == Decision::AckExisting &&
              !store.recurringWorkflows(owner).front().admittedRuns && store.turns(owner).isEmpty(),
              "obsolete pending slot consumed Run budget");

        const auto following = entry(grant.definition, 1);
        const auto ordinary = store.submit({owner, "prior", "Manual", "replay", "replay", "local:replay"});
        check(store.resolveRecurringWorkflow(following, route, true, first + minute).decision == Decision::Wait &&
              store.resolveRecurringWorkflow(following, route, false, first + minute).decision == Decision::Wait,
              "recurring admission bypassed owner readiness");
        check(store.finish(ordinary.runId, ordinary.attemptId, HistoryOutcome::Completed, "Prior"), "could not release owner");
        const auto newer = store.submit({neighbor, "newer prompt", "Outside question", "replay", "replay", "local:replay"});
        check(store.finish(newer.runId, newer.attemptId, HistoryOutcome::Completed, "Outside result"),
              "could not settle neighbor question");
        const auto launched = store.resolveRecurringWorkflow(following, route, true, first + minute);
        check(launched.decision == Decision::AckThenDispatch && launched.launch &&
              launched.launch->input.materials.front().content == bytes, "next valid timing did not admit immutable material");
        firstRun = launched.launch->admission;
        check(store.conversations().front().id == neighbor, "Recurring launch displaced the latest user question");
        check(store.resolveRecurringWorkflow(following, route, true, first + minute).decision == Decision::AckExisting &&
              store.canDispatchScheduledWorkflow(firstRun, route, first + minute), "recurring receipt was not exact-once");
        const auto material = launched.launch->input.materials.front();
        check(store.appendPublicEvent(firstRun.runId, "workflow-read", "approval_requested", "Approved") &&
              !store.recordScheduledWorkflowRead(firstRun, wrongRoute, material.materialId, material.sha256,
                                                 "Approved", first + minute) &&
              store.recordScheduledWorkflowRead(firstRun, route, material.materialId, material.sha256,
                                                "Approved", first + minute),
              "shared read approval did not validate the recurring owner and digest");
        check(store.finish(firstRun.runId, firstRun.attemptId, HistoryOutcome::Completed, "Recurring result", {material.materialId}),
              "first recurring result did not settle");
        const auto branch = store.branchFrom(firstRun.runId);
        check(store.turns(branch).last().text == "Recurring result" && store.turns(branch).last().materials.isEmpty() &&
              store.recurringWorkflows(branch).isEmpty(), "branch did not isolate the recurring grant");
        for (const auto& event : store.eventsAfter(branch, 0))
            check(event.updateId != "llm.decision/workflow-read", "branch retained standing recurring decision");

        const auto last = store.resolveRecurringWorkflow(entry(grant.definition, 2), route, true, first + 2 * minute);
        check(last.decision == Decision::AckThenDispatch && last.launch &&
              last.launch->admission.taskId != firstRun.taskId, "later occurrence reused the prior Task");
        finalRun = last.launch->admission;
        const auto exhausted = store.recurringWorkflows(owner).front();
        check(exhausted.state == State::Exhausted && exhausted.admittedRuns == 2 && exhausted.runId == finalRun.runId &&
              store.canDispatchScheduledWorkflow(finalRun, route, first + 2 * minute),
              "exhaustion blocked the claimed final Run");
        check(store.resolveRecurringWorkflow(entry(grant.definition, 3), route, true, first + 3 * minute).decision == Decision::AckSkipped &&
              !store.cancelRecurringWorkflow(neighbor, grant.definition.id) &&
              store.cancelRecurringWorkflow(owner, grant.definition.id).value_or(QString{}) == finalRun.runId &&
              !store.canDispatchScheduledWorkflow(finalRun, route, first + 3 * minute),
              "exhausted or revoked scope admitted extra work");
        check(store.finish(finalRun.runId, finalRun.attemptId, HistoryOutcome::Cancelled, "Stopped"),
              "cancellation did not settle the exact active Run");

        const auto invalid = create("invalid");
        check(store.markRecurringWorkflowInvalidRule(invalid.definition) && !store.markRecurringWorkflowArmed(invalid.definition),
              "provider rule rejection did not terminate the grant");
        const auto expired = create("expired");
        store.expireRecurringWorkflows(expired.expiresAtUtcMs);
        check(store.resolveRecurringWorkflow(entry(expired.definition, 0), route, true, expired.expiresAtUtcMs).decision == Decision::AckSkipped,
              "expiry failed to consume timing without Run");
        const auto changed = create("changed");
        check(store.resolveRecurringWorkflow(entry(changed.definition, 0), wrongRoute, true, first).decision == Decision::AckSkipped &&
              store.resolveRecurringWorkflow(entry(changed.definition, 1), route, true, first + minute).decision == Decision::AckSkipped,
              "route restoration resurrected permission");
        const auto pendingCancel = create("cancel-unused");
        const auto cancelled = store.cancelRecurringWorkflow(owner, pendingCancel.definition.id);
        check(cancelled && cancelled->isEmpty(), "unstarted grant made cancellation look like a Run");
        interrupted = entry(create("interrupted").definition, 0);
        waiting = entry(create("waiting", 1).definition, 0);
        const auto active = store.resolveRecurringWorkflow(interrupted, route, true, first);
        check(active.launch.has_value(), "could not create restart Run");
        interruptedRun = active.launch->admission;
        check(store.resolveRecurringWorkflow(waiting, route, true, first).decision == Decision::Wait &&
              store.scheduledWorkflows().isEmpty(), "recurring shadow appeared to the one-time scheduler");
    }
    check(QFile::copy(original.filePath("history.sqlite3"), copy.filePath("history.sqlite3")), "could not copy recurring history");
    {
        HistoryStore cloned(copy.path());
        check(cloned.recurringWorkflowScope() != scope && cloned.recurringWorkflows().isEmpty() &&
              cloned.resolveRecurringWorkflow(waiting, route, true, first).decision == Decision::Wait &&
              !cloned.canDispatchScheduledWorkflow(interruptedRun, route, first), "copied history acquired recurring permission");
    }
    {
        HistoryStore reopened(original.path());
        check(reopened.resolveRecurringWorkflow(interrupted, route, true, first).decision == Decision::AckExisting &&
              !reopened.canDispatchScheduledWorkflow(interruptedRun, route, first) &&
              reopened.resolveRecurringWorkflow(waiting, route, true, first).decision == Decision::AckThenDispatch,
              "restart replay reissued a claim or lost eligible pending work");
    }
    sqlite3* raw = nullptr;
    const auto file = original.filePath("history.sqlite3").toUtf8();
    check(sqlite3_open_v2(file.constData(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK, "cannot inspect recurring shadows");
    sqlite3_stmt* query = nullptr;
    check(sqlite3_prepare_v2(raw, "SELECT count(*),count(DISTINCT run) FROM scheduled_workflow_grants_v1 "
                                 "WHERE origin_scope=? AND state='cancelled' AND length(material_bytes)=0 AND prompt='' AND endpoint=''",
                                 -1, &query, nullptr) == SQLITE_OK,
          "legacy filter index cannot be read");
    const auto encodedScope = scope.toUtf8();
    sqlite3_bind_text(query, 1, encodedScope.constData(), encodedScope.size(), SQLITE_TRANSIENT);
    check(sqlite3_step(query) == SQLITE_ROW && sqlite3_column_int(query, 0) == 4 && sqlite3_column_int(query, 1) == 4,
          "legacy filter rows were executable, missing, or duplicated");
    sqlite3_finalize(query);
    query = nullptr;
    check(sqlite3_prepare_v2(raw, "SELECT count(*) FROM materials m WHERE m.task=? AND NOT EXISTS("
                                 "SELECT 1 FROM scheduled_workflow_grants_v1 s JOIN runs r ON r.id=s.run WHERE r.task=m.task)",
                             -1, &query, nullptr) == SQLITE_OK, "old branch filter could not run against the history");
    const auto task = firstRun.taskId.toUtf8();
    sqlite3_bind_text(query, 1, task.constData(), task.size(), SQLITE_TRANSIENT);
    check(sqlite3_step(query) == SQLITE_ROW && sqlite3_column_int(query, 0) == 0,
          "an older reader could copy a recurring material snapshot into a branch");
    sqlite3_finalize(query);
    query = nullptr;
    check(sqlite3_prepare_v2(raw, "PRAGMA user_version", -1, &query, nullptr) == SQLITE_OK &&
          sqlite3_step(query) == SQLITE_ROW && sqlite3_column_int(query, 0) == 10, "recurring feature rewrote core schema version");
    sqlite3_finalize(query);
    sqlite3_close(raw);
}
}

int main()
{
    try { exercise(); exerciseScheduledWorkflow(); exerciseRecurringWorkflow(); }
    catch (const std::exception& e) { std::fprintf(stderr, "%s\n", e.what()); return 1; }
}
