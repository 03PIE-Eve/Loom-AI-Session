#include "service_fixtures.hpp"
#include <loom_ai/schedule_session.hpp>
#include <QDateTime>

namespace {
using namespace fixtures;

class Journal final : public ActionReceiptPort {
public:
    ActionReceipt receipt;
    ActionReceipt lookup(const QString&, const QString&) const override { return receipt; }
};

template<class Port, class Definition, class Entry>
class Clock final : public Port {
public:
    QHash<QString, Entry> rows;
    int acks = 0;
    pr::Result<void> create(Definition definition) override
    {
        rows.insert(definition.id, Entry{definition});
        return pr::Result<void>::success();
    }
    pr::Result<QVector<Entry>> list(const QString& scope) override
    {
        QVector<Entry> values;
        for (const auto& item : rows) if (item.definition.scope == scope) values.append(item);
        return pr::Result<QVector<Entry>>::success(values);
    }
    pr::Result<void> cancel(const QString& scope, const QString& id) override
    {
        require(scope == rows[id].definition.scope, "Wrong timing scope");
        rows[id].cancelled = true;
        return pr::Result<void>::success();
    }
    pr::Result<void> acknowledge(const QString& scope, const QString& id, qint64 time) override
    {
        auto& item = rows[id];
        require(scope == item.definition.scope && item.pendingAtUtcMs == time, "Wrong timing receipt");
        ++acks;
        item.lastAcknowledgedAtUtcMs = time;
        item.pendingAtUtcMs = 0;
        return pr::Result<void>::success();
    }
};

class Templates final : public WorkflowTemplatePort {
public:
    int starts = 0;
    QVector<WorkflowTemplateDefinition> templates() const override
    {
        return {{"requirements-coverage/v1", "Coverage", {{"requirements", "Requirements"}, {"proposal", "Proposal"}}}};
    }
    Task start(WorkflowRunRequest request, pr::CancellationToken, WorkflowChanged, std::shared_ptr<WorkflowRunSnapshot> out) override
    {
        ++starts;
        require(request.fields.size() == 2 && request.fields.first().text == "Request", "Template inputs changed");
        *out = {request.identity, WorkflowStatus::Completed, {{"verify", "Verify", WorkflowStatus::Completed}}, "Report"};
        return pr::completedTask();
    }
    Task resume(WorkflowRunRequest, pr::CancellationToken, WorkflowChanged, std::shared_ptr<WorkflowRunSnapshot>) override
    { return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, "Unexpected resume")); }
    Task inspect(WorkflowRunIdentity, std::shared_ptr<WorkflowRunSnapshot>) override { return pr::completedTask(); }
    Task cancel(WorkflowRunIdentity, std::shared_ptr<WorkflowRunSnapshot>) override { return pr::completedTask(); }
};

void verify(bool recover)
{
    QTemporaryDir temp;
    const auto profile = temp.filePath("profile");
    pr::Kernel kernel(std::make_shared<pr::qt::QtScheduler>());
    auto gateway = std::make_shared<Gateway>();
    auto agent = std::make_shared<Agent>();
    auto journal = std::make_shared<Journal>();
    auto once = std::make_shared<Clock<ScheduledWorkflowPort, ScheduledWorkflowDefinition, ScheduledWorkflowEntry>>();
    auto calendar = std::make_shared<Clock<ScheduledWorkflowCalendarPort, RecurringWorkflowDefinition, RecurringWorkflowEntry>>();
    auto workflow = std::make_shared<Templates>();
    agent->catalog = {{"material-workflow", "Read document"}};
    auto model = kernel.services().stage<GatewayPort>({gatewayKey}, gateway).value();
    auto enhanced = kernel.services().stage<AgentPort>({agentKey}, agent).value();
    auto harness = kernel.services().stage<HarnessPort>({harnessKey}, std::make_shared<Harness>()).value();
    auto presets = kernel.services().stage<AgentPresetPort>({agentPresetsKey}, agent).value();
    auto receipts = kernel.services().stage<ActionReceiptPort>({actionReceiptsKey}, journal).value();
    auto timing = kernel.services().stage<ScheduledWorkflowPort>({scheduledWorkflowKey}, once).value();
    auto recurring = kernel.services().stage<ScheduledWorkflowCalendarPort>({scheduledWorkflowCalendarKey}, calendar).value();
    auto templates = kernel.services().stage<WorkflowTemplatePort>({workflowTemplateKey}, workflow).value();
    require(model.publish().hasValue() && enhanced.publish().hasValue() && harness.publish().hasValue() &&
            presets.publish().hasValue() && receipts.publish().hasValue() && timing.publish().hasValue() &&
            recurring.publish().hasValue() && templates.publish().hasValue(), "Missing registrations");
    auto runtime = kernel.registerPlugin("session", [profile](pr::Context context) {
        return activateSession(std::move(context), defaultHistoryLocation(profile, {"app"}), profile);
    }).value();
    auto instance = kernel.mount(runtime).value();
    const auto session = [&] { return kernel.services().find<SessionPort>({sessionKey}).value(); };
    const auto schedules = [&] { return kernel.services().find<ScheduleSessionPort>({scheduleSessionKey}); };
    const auto state = [&] {
        ScheduleSnapshot result;
        if (schedules().hasValue()) schedules().value().withService([&](auto& port) { result = port.schedules(); });
        return result;
    };
    SessionSnapshot view;
    std::unique_ptr<SessionSubscription> observer;
    const auto open = [&] {
        wait(instance.whenActiveAfter());
        until([&] { return schedules().hasValue() && kernel.services().find<SessionPort>({sessionKey}).hasValue(); },
              "No schedule port");
        session().withService([&](auto& port) { observer = port.subscribe([&](const auto& next) { view = next; }); });
        until([&] { return view.presets.size() == 1; }, "No material workflow");
    };
    open();
    const auto route = gateway->route;
    SubmitIntent input{{}, "manual", "Summarize", route};
    input.agent = true;
    input.presetId = "material-workflow";
    wait(session().invoke([&](SessionPort& p) { return p.submit(input); }), false);
    input.document = SessionDocument{"note.txt", "Approved text", route.model, route.endpoint};
    wait(session().invoke([&](SessionPort& p) { return p.submit(input); }));
    const auto id = view.selectedId;
    auto summarize = [&](bool delegated) {
        until([&] { return view.busy && agent->input.runId == view.turns.last().runId; }, "Workflow not started");
        const auto run = agent->input.runId;
        const auto action = QStringLiteral("workflow-read");
        auto reader = kernel.services().find<WorkflowMaterialPort>({workflowMaterialKey}).value();
        auto material = kernel.services().find<MaterialSourcePort>({materialSourceKey}).value();
        Material chosen;
        reader.withService([&](WorkflowMaterialPort& p) {
            auto result = p.scope(run);
            require(result.hasValue() && result.value().material.bytes.isEmpty(), "Workflow exposed bytes");
            chosen = result.value().material;
            require(p.proposeRead(run, action).hasValue() && !p.proposeRead(run, action).hasValue(), "Read replay");
        });
        QString ticket;
        material.withService([&](MaterialSourcePort& p) {
            ticket = p.prepare(run, action, chosen).value();
            require(!p.checkout(run, action, ticket).hasValue(), "Early checkout");
        });
        agent->update({action, "approval_requested", "Untrusted"});
        if (!delegated) {
            until([&] { return view.turns.last().pendingActionId == action; }, "Manual approval missing");
            require(!agent->decision, "Manual grant assumed");
            wait(session().invoke([&](SessionPort& p) { return p.answer(run, action, true); }));
        }
        until([&] { return agent->decision.value_or(false); }, "Grant not accepted");
        material.withService([&](MaterialSourcePort& p) {
            const auto actual = p.checkout(run, action, ticket);
            require(actual.hasValue() && actual.value().bytes == "Approved text", "Different bytes");
        });
        auto output = std::make_shared<AgentReply>();
        auto complete = [&] { return reader.invoke([&](WorkflowMaterialPort& p) { return p.summarize(run, run, action, {}, output); }); };
        wait(complete(), false);
        journal->receipt = {ActionReceiptStatus::Completed, run, action, "read_material", "generation", chosen.id,
                            chosen.sha256, chosen.sha256, {chosen.id}, true, true};
        const auto n = gateway->requests.size();
        auto work = [&] {
            if (delegated || !recover) return complete();
            // The read succeeded before the summarizer was interrupted. Only
            // the same Task's owner decision and Harness receipt can be reused.
            agent->done.reject(pr::makeError(pr::ErrorCode::ConfigIo, "interrupted after checkout"));
            until([&] { return !view.busy; }, "Failed workflow did not settle");
            auto retry = kernel.services().find<RetrySessionPort>({retrySessionKey}).value();
            const auto restart = [&](const QString& failed, const QString& key) {
                QByteArray consent;
                retry.withService([&](RetrySessionPort& service) {
                    for (const auto& item : service.retries()) if (item.runId == failed) consent = item.token;
                });
                require(!consent.isEmpty(), "Manual material workflow cannot be retried");
                wait(retry.invoke([&](RetrySessionPort& service) { return service.retry(consent, key, route); }));
                until([&] { return view.busy && agent->input.runId != failed; }, "No fresh workflow attempt");
                const auto next = agent->input.runId;
                reader.withService([&](WorkflowMaterialPort& service) {
                    require(!service.proposeRead(next, action).hasValue(), "Repeated an earlier checkout");
                });
                return next;
            };
            const auto second = restart(run, "second-attempt");
            const auto resume = [&](const QString& current, const QString& previous) {
                return reader.invoke([&, current, previous](WorkflowMaterialPort& p) {
                    return p.summarize(current, previous, action, {}, output);
                });
            };
            wait(resume(second, "another-task"), false);
            journal->receipt.resultSha256 = QByteArray(64, 'b');
            wait(resume(second, run), false);
            require(gateway->requests.size() == n, "An unverified receipt caused a model call");
            agent->done.reject(pr::makeError(pr::ErrorCode::ConfigIo, "bad receipt"));
            until([&] { return !view.busy; }, "Recovery failure not settled");
            const auto third = restart(second, "third-attempt");
            journal->receipt.resultSha256 = chosen.sha256;
            journal->receipt.generation = "original-retired-tool";
            wait(resume(third, second), false);
            return resume(third, run);
        }();
        until([&] { return gateway->requests.size() == n + 1; }, "Summary not generated");
        const auto& wire = gateway->requests.last();
        require(wire.messages.size() == 2 && wire.materials.size() == 1 && wire.materialIds.isEmpty() &&
                wire.materials.first().text == "Approved text", "Wrong context");
        gateway->respond("Summary");
        wait(work);
        agent->finish(*output);
        until([&] { return !view.busy; }, "No settlement");
        require(view.turns.last().answer == "Summary" && view.turns.last().references == QStringList{chosen.id},
                "Summary references missing");
    };
    summarize(false);
    until([&] { return state().available && state().templateRecurring; }, "No schedule permissions");
    input.sessionId = id;
    input.submissionId = "once";
    const auto history = state().historyId;
    const auto due = QDateTime::currentMSecsSinceEpoch() + 1750;
    auto schedule = [&](SubmitIntent intent, QString owner) {
        return schedules().value().invoke([&, owner, intent](ScheduleSessionPort& p) {
            return p.schedule(intent, owner, due, due + 60000, {}, 1);
        });
    };
    wait(schedule(input, "wrong"), false);
    wait(schedule(input, history));
    wait(schedule(input, history));
    until([&] { return once->rows.contains("once"); }, "Timing not armed");
    require(state().rows.size() == 1, "Schedule replay duplicated grant");
    observer.reset();
    wait(instance.stop());
    instance = kernel.mount(runtime).value();
    open();
    wait(session().invoke([&](SessionPort& p) { return p.command({SessionAction::Select, id, {}}); }));
    until([&] { return QDateTime::currentMSecsSinceEpoch() >= due; }, "No timer event");
    once->rows["once"].pendingAtUtcMs = due;
    summarize(true);
    require(once->acks == 1 && gateway->requests.size() == 2, "Incorrect occurrence settlement");

    input.document.reset();
    input.presetId.clear();
    input.submissionId = "template";
    const ReminderCalendarRule rule{ReminderCalendarKind::Daily, "UTC", 10, 10};
    wait(schedules().value().invoke([&](ScheduleSessionPort& p) {
        return p.schedule(input, history, 0, due + 60000, rule, 2, "requirements-coverage/v1",
                          {{"requirements", "Request"}, {"proposal", "Design"}});
    }));
    until([&] { return calendar->rows.contains("template"); }, "No recurring timing");
    auto& slot = calendar->rows["template"];
    // A recurring occurrence must be strictly later than the committed grant.
    // On fast machines both writes can fall in the same wall-clock tick.
    const auto armedAt = QDateTime::currentMSecsSinceEpoch();
    until([&] { return QDateTime::currentMSecsSinceEpoch() > armedAt; }, "Calendar clock stalled");
    const auto occurrence = QDateTime::currentMSecsSinceEpoch();
    slot.firstAtUtcMs = slot.pendingAtUtcMs = occurrence;
    slot.nextAtUtcMs = occurrence + 86400000;
    until([&] { return workflow->starts == 1 && !view.busy; }, "Template did not settle");
    require(view.turns.last().answer == "Report" && calendar->acks == 1, "Template result missing");
    wait(schedules().value().invoke([&](ScheduleSessionPort& p) { return p.cancel(history, id, "template"); }));
    until([&] { return slot.cancelled; }, "Calendar remained live");
    observer.reset();
    wait(instance.stop());
    require(model.retire().hasValue() && enhanced.retire().hasValue() && harness.retire().hasValue() &&
            presets.retire().hasValue() && receipts.retire().hasValue() && timing.retire().hasValue() &&
            recurring.retire().hasValue() && templates.retire().hasValue(), "Service retirement failed");
    require(wait(kernel.close())->value().quiescent, "Kernel not drained");
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { verify(false); verify(true); return 0; }
    catch (const std::exception& ex) { std::cerr << ex.what() << '\n'; return 1; }
}
