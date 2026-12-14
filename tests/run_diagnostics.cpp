#include "service_fixtures.hpp"
#include <QUuid>

namespace {
using namespace fixtures;

void verify()
{
    QTemporaryDir temp;
    require(temp.isValid(), "Missing test directory");
    auto output = std::make_shared<RunDiagnostics>();
    QStringList rows;
    const auto capture = [&](std::string text) { rows.append(QString::fromStdString(text)); };
    output->bind(capture);
    const auto profile = temp.filePath("PRIVATE-PROFILE");
    pr::Kernel kernel(std::make_shared<pr::qt::QtScheduler>());
    auto gateway = std::make_shared<Gateway>();
    gateway->route.model = "PRIVATE-MODEL";
    auto model = kernel.services().stage<GatewayPort>({gatewayKey}, gateway).value();
    require(model.publish().hasValue(), "Gateway did not publish");
    auto runtime = kernel.registerPlugin("session", [profile, output](pr::Context root) {
        return activateSession(std::move(root), defaultHistoryLocation(profile, {"loom"}), profile, output);
    }).value();
    auto instance = kernel.mount(runtime).value();
    auto lookup = [&] { return kernel.services().find<SessionPort>({sessionKey}); };
    SessionSnapshot view;
    std::unique_ptr<SessionSubscription> observer;
    auto subscribe = [&] {
        wait(instance.whenActiveAfter());
        until([&] { return lookup().hasValue(); }, "No session");
        lookup().value().withService([&](SessionPort& port) {
            observer = port.subscribe([&](const auto& state) { view = state; });
        });
    };
    auto command = [&](SessionCommand value) {
        wait(lookup().value().invoke([&](SessionPort& port) { return port.command(value); }));
    };
    auto submit = [&](SubmitIntent input) {
        wait(lookup().value().invoke([&](SessionPort& port) { return port.submit(input); }));
    };
    auto read = [&] {
        const auto details = kernel.services().find<SessionDetailsPort>({sessionDetailsKey}).value();
        auto diagnostic = std::make_shared<SessionDiagnostic>();
        wait(details.invoke([&](SessionDetailsPort& port) { return port.diagnostics(view.selectedId, diagnostic); }));
        const auto bytes = diagnostic->document.toJson();
        require(!bytes.contains("PRIVATE") && !bytes.contains("127.0.0.1"), "Private data in JSON");
        for (const auto& code : diagnostic->codes)
            require(code.isEmpty() || !bytes.contains(code.toUtf8()), "Correlation code in JSON");
        return diagnostic->codes;
    };
    subscribe();
    const SubmitIntent first{{}, "PRIVATE-KEY", "PRIVATE-QUESTION", gateway->route};
    submit(first);
    until([&] { return gateway->requests.size() == 1; }, "Initial run not dispatched");
    const auto id = view.selectedId;
    const auto run = view.turns.first().runId;
    const auto firstCodes = read();
    require(firstCodes.size() == 1 && QUuid(firstCodes.first()).version() == QUuid::Random &&
            rows == QStringList{"AI run " + firstCodes.first() + " started"}, "Missing or unsafe running code");
    submit(first);
    gateway->stream("PRIVATE-PARTIAL");
    gateway->respond("PRIVATE-ANSWER");
    until([&] { return !view.busy; }, "Initial run did not settle");
    submit(first);
    command({SessionAction::Branch, id, run});
    const auto inherited = read();
    require(inherited.size() == 1 && inherited.first().isEmpty() && rows.size() == 2,
            "Replay or inherited history produced a code");
    command({SessionAction::Select, id});
    submit({id, "PRIVATE-FAILED", "PRIVATE-QUESTION-2", gateway->route});
    until([&] { return gateway->requests.size() == 2; }, "Failed run not dispatched");
    gateway->reply.reject(pr::makeError(pr::ErrorCode::ConfigIo, "PRIVATE-TOOL D:/PRIVATE-ERROR"));
    until([&] { return !view.busy; }, "Failure not committed");
    submit({id, "PRIVATE-CANCELLED", "PRIVATE-QUESTION-3", gateway->route});
    until([&] { return gateway->requests.size() == 3; }, "Cancelled run not dispatched");
    wait(lookup().value().invoke([&](SessionPort& port) { return port.cancel(view.turns.last().runId); }));
    gateway->respond("PRIVATE-LATE");
    until([&] { return !view.busy; }, "Cancel not committed");
    const auto codes = read();
    require(codes.size() == 3 && codes.last() == firstCodes.first(), "Terminal code changed");
    const QStringList states{"completed", "failed", "cancelled"};
    QStringList expected;
    for (int i = 0; i < 3; ++i) {
        const auto line = "AI run " + codes.at(2 - i) + ' ';
        expected << line + "started" << line + states[i];
    }
    require(rows == expected, "Missing, duplicate or unsafe output");
    command({SessionAction::Archive, id});
    observer.reset();
    wait(instance.stop());
    instance = kernel.mount(runtime).value();
    subscribe();
    command({SessionAction::Select, id});
    require(read() == codes && rows == expected, "Cold archive replayed events or changed codes");
    command({SessionAction::Select, {}});
    output->bind({});
    submit({{}, "no-output", "without output", gateway->route});
    until([&] { return gateway->requests.size() == 4; }, "Missing output blocked the call");
    gateway->respond("works");
    until([&] { return !view.busy; }, "Missing output prevented settlement");
    output->bind([](std::string) { throw std::runtime_error("PRIVATE-OUTPUT-ERROR"); });
    submit({view.selectedId, "throws", "writer error", gateway->route});
    until([&] { return gateway->requests.size() == 5; }, "Throwing output blocked the call");
    gateway->respond("works too");
    until([&] { return !view.busy; }, "Throwing output prevented settlement");
    require(rows == expected && view.turns.last().answer == "works too", "Log failure affected conversation");
    observer.reset();
    wait(instance.stop());
    require(model.retire().hasValue() && wait(kernel.close())->value().quiescent, "Runtime did not drain");
}

void staleOutput()
{
    QTemporaryDir temp;
    require(temp.isValid(), "Missing history fixture");
    HistoryLane lane;
    auto db = std::make_unique<HistoryStore>(temp.path());
    RunDiagnostics log;
    QStringList rows;
    const auto collect = [&](std::string line) { rows.append(QString::fromStdString(line)); };
    log.bind(collect);
    const auto issue = [&](const QString& key) {
        auto work = log.observe(lane, [key](HistoryLane::Storage& store) -> HistoryLane::Delivered {
            const auto entry = store->submit({{}, key, "PRIVATE-QUESTION", "vllm", "PRIVATE-MODEL", "PRIVATE-ENDPOINT"});
            require(store->appendPublicEvent(entry.runId, "PRIVATE-ID", "tool_failed", "PRIVATE-TOOL"), "Tool event");
            require(store->finish(entry.runId, entry.attemptId, HistoryOutcome::Completed, "PRIVATE-BODY"), "Finish");
            return {};
        });
        work(db);
    };
    issue("first");
    log.bind(collect);
    QCoreApplication::processEvents();
    require(rows.isEmpty(), "A replacement writer received stale notifications");
    issue("second");
    QCoreApplication::processEvents();
    require(rows.size() == 2 && !rows.join(' ').contains("PRIVATE"), "Tool contents leaked or old events replayed");
    wait(lane.close());
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { verify(); staleOutput(); return 0; }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
