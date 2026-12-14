#include "service_fixtures.hpp"
#include <loom_ai/reminder_session.hpp>
#include <QDateTime>

namespace {
using namespace fixtures;
using Status = pr::Result<void>;

class Clock final : public ReminderPort, public ReminderCalendarPort, public ReminderManagementPort {
public:
    QVector<ReminderCalendarEntry> rows;
    int acks = 0;
    bool offline = false;
    Status create(ReminderDefinition item) override
    {
        rows.append(ReminderCalendarEntry{ReminderEntry{item, item.firstAtUtcMs}, {}});
        return Status::success();
    }
    pr::Result<QVector<ReminderEntry>> list(const QString&) override
    {
        if (offline) return pr::Result<QVector<ReminderEntry>>::failure(
            pr::makeError(pr::ErrorCode::ConfigIo, "clock offline"));
        QVector<ReminderEntry> values;
        for (const auto& row : rows) values.append(row.entry);
        return pr::Result<QVector<ReminderEntry>>::success(values);
    }
    Status cancel(const QString&, const QString&) override { throw std::runtime_error("Unversioned cancel"); }
    Status acknowledge(const QString& scope, const QString& id, qint64 due) override
    {
        auto& entry = rows.front().entry;
        require(entry.definition.id == id && entry.definition.scope == scope && due == entry.pendingAtUtcMs, "Wrong delivery");
        if (++acks == 1) return Status::failure(pr::makeError(pr::ErrorCode::ConfigIo, "simulated lost receipt"));
        entry.pendingAtUtcMs = 0;
        entry.lastAcknowledgedAtUtcMs = due;
        return Status::success();
    }
    Status createCalendar(ReminderDefinition item, ReminderCalendarRule rule) override
    {
        rows.append(ReminderCalendarEntry{ReminderEntry{item}, rule});
        return Status::success();
    }
    pr::Result<QVector<ReminderCalendarEntry>> listCalendar(const QString&) override
    { return pr::Result<QVector<ReminderCalendarEntry>>::success(rows); }
    Status update(const ReminderCalendarEntry& expected, ReminderEdit edit) override
    {
        auto& entry = rows.front().entry;
        if (entry.definition.title != expected.entry.definition.title)
            return Status::failure(pr::makeError(pr::ErrorCode::ConfigConflict, "changed"));
        entry.definition.title = edit.title;
        return Status::success();
    }
    Status cancel(const ReminderCalendarEntry&) override { rows.front().entry.cancelled = true; return Status::success(); }
};

class Proposal final : public ReminderProposalPort {
public:
    explicit Proposal(pr::Kernel& kernel) : kernel_(kernel) {}
    Task propose(QString id, pr::CancellationToken token, std::shared_ptr<ReminderProposal> result) override
    {
        return kernel_.services().find<ReminderProposalModelPort>({reminderProposalModelKey}).value().invoke(
            [=](auto& model) { return model.evaluate(id, token, result); });
    }
    pr::Kernel& kernel_;
};

void verify()
{
    QTemporaryDir dir;
    require(dir.isValid(), "temporary profile");
    pr::Kernel kernel(std::make_shared<pr::qt::QtScheduler>());
    auto gateway = std::make_shared<Gateway>();
    auto model = kernel.services().stage<GatewayPort>({gatewayKey}, gateway).value();
    require(model.publish().hasValue(), "publish model");
    const auto profile = dir.path();
    auto runtime = kernel.registerPlugin("session", [profile](pr::Context context) {
        return activateSession(std::move(context), defaultHistoryLocation(profile, {"app"}), profile);
    }).value();
    auto instance = kernel.mount(runtime).value();
    wait(instance.whenActiveAfter());
    auto session = [&] { return kernel.services().find<SessionPort>({sessionKey}); };
    auto api = [&] { return kernel.services().find<ReminderSessionPort>({reminderSessionKey}); };
    until([&] { return session().hasValue(); }, "session without timing providers");
    require(!api().hasValue(), "reminders published before scheduler");
    auto clock = std::make_shared<Clock>();
    auto timers = kernel.services().stage<ReminderPort>({reminderKey}, clock).value();
    auto calendar = kernel.services().stage<ReminderCalendarPort>({reminderCalendarKey}, clock).value();
    auto manage = kernel.services().stage<ReminderManagementPort>({reminderManagementKey}, clock).value();
    auto agent = kernel.services().stage<ReminderProposalPort>({reminderProposalKey}, std::make_shared<Proposal>(kernel)).value();
    require(timers.publish().hasValue() && calendar.publish().hasValue() && manage.publish().hasValue() &&
            agent.publish().hasValue(), "publish reminders");
    until([&] { return api().hasValue(); }, "reminder service missing");
    auto read = [&] {
        ReminderSnapshot view;
        require(api().value().withService([&](auto& port) { view = port.reminders(); }).hasValue(), "list reminders");
        return view;
    };
    require(!read().available, "new session has no identity");
    wait(session().value().invoke([&](auto& port) { return port.submit({{}, "q", "First", gateway->route}); }));
    until([&] { return !gateway->requests.isEmpty(); }, "generation");
    gateway->respond("First answer");
    until([&] { return read().proposalAvailable; }, "proposal not available");
    const auto first = read();
    const auto due = QDateTime::currentMSecsSinceEpoch() + 10000;
    auto change = [&](ReminderCommand cmd, bool ok = true) {
        wait(api().value().invoke([cmd](auto& port) { return port.changeReminder(cmd); }), ok);
    };
    change({ReminderAction::Create, first.historyId, "foreign", "id", {"Alpha", "private", ReminderTiming{due}}}, false);
    change({ReminderAction::Create, first.historyId, first.sessionId, "id", {"Alpha", "private", ReminderTiming{due}}});
    auto view = read();
    require(view.rows.size() == 1, "wrong scope accepted");
    auto suggestion = std::make_shared<ReminderSuggestion>();
    auto proposal = api().value().invoke([&](auto& port) {
        return port.suggestReminder(view, "cancel R1", {}, gateway->route, {}, suggestion);
    });
    until([&] { return gateway->requests.size() == 2; }, "model not requested");
    auto request = gateway->requests.last();
    require(request.output == GatewayOutput::ReminderProposal && !request.messages.back().text.contains("private"),
            "private message leaked");
    gateway->respond(R"({"operation":"cancel","target":"R1"})");
    wait(proposal);
    require(suggestion->expected && !read().rows.front().entry.cancelled, "proposal applied without user input");
    ReminderCommand update{ReminderAction::Edit, first.historyId, first.sessionId, "id", {"Beta", "private"}, view.rows.front()};
    change(update);
    change(update, false);
    auto& entry = clock->rows.front().entry;
    entry.pendingAtUtcMs = due;
    entry.nextAtUtcMs = 0;
    until([&] { return clock->acks >= 2; }, "missing retry after lost receipt");
    require(read().inbox.size() == 1 && read().inbox.front().title == "Beta" && gateway->requests.size() == 2,
            "inbox duplicated or submitted");
    clock->offline = true;
    until([&] { return read().error == "clock offline"; }, "clock error missing");
    clock->offline = false;
    until([&] { return read().error.isEmpty(); }, "stale error after recovery with no deliveries");
    change({ReminderAction::Cancel, first.historyId, first.sessionId, "id", {}, read().rows.front()});
    require(read().rows.front().entry.cancelled, "explicit cancellation lost");
    require(manage.retire().hasValue(), "cannot retire management");
    until([&] { return !api().hasValue(); }, "stale reminder service");
    require(session().hasValue(), "retirement affected chat");
    wait(instance.stop());
    require(agent.retire().hasValue() && timers.retire().hasValue() && calendar.retire().hasValue() &&
            model.retire().hasValue(), "provider cleanup");
    require(wait(kernel.close())->value().quiescent, "shutdown");
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { verify(); return 0; }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
