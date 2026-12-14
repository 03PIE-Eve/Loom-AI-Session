#include "service_fixtures.hpp"

namespace {
using namespace fixtures;

class Tokenizer final : public GatewayPort {
public:
    Gateway gateway;
    QVector<GatewayRequest> measurements;
    int limit = 256;
    ModelRoute current() const override { return gateway.current(); }
    pr::Task<GatewayReply> generate(GatewayRequest request, std::function<void(QString)> delta) override
    { return gateway.generate(std::move(request), std::move(delta)); }
    pr::Task<TokenBudget> measure(GatewayRequest request) override
    {
        measurements.append(request);
        pr::Promise<TokenBudget> done;
        done.resolve(TokenBudget{request.messages.size() * 40, limit});
        return done.task();
    }
};

void verify()
{
    QTemporaryDir temp;
    const auto profile = temp.filePath("profile");
    pr::Kernel kernel(std::make_shared<pr::qt::QtScheduler>());
    auto service = std::make_shared<Tokenizer>();
    auto& gateway = service->gateway;
    auto agent = std::make_shared<Agent>();
    auto provider = kernel.services().stage<GatewayPort>({gatewayKey}, service).value();
    auto engine = kernel.services().stage<AgentPort>({agentKey}, agent).value();
    auto harness = kernel.services().stage<HarnessPort>({harnessKey}, std::make_shared<Harness>()).value();
    require(provider.publish().hasValue() && engine.publish().hasValue() && harness.publish().hasValue(), "Publish failed");
    auto runtime = kernel.registerPlugin("session", [profile](pr::Context context) {
        return activateSession(std::move(context), defaultHistoryLocation(profile, {"app"}), profile);
    }).value();
    auto instance = kernel.mount(runtime).value();
    wait(instance.whenActiveAfter());
    until([&] { return kernel.services().find<SessionPort>({sessionKey}).hasValue(); }, "Session unavailable");
    auto session = kernel.services().find<SessionPort>({sessionKey}).value();
    auto model = kernel.services().find<ModelPort>({modelKey}).value();
    auto meter = kernel.services().find<AgentContextPort>({agentContextKey}).value();
    std::unique_ptr<SessionSubscription> observer;
    SessionSnapshot view;
    session.withService([&](auto& port) { observer = port.subscribe([&](const auto& next) { view = next; }); });
    until([&] { return view.agentAvailable; }, "Agent unavailable");
    auto submit = [&](QString text, bool enhanced) {
        SubmitIntent input{view.selectedId, text, text, gateway.route};
        input.agent = enhanced;
        input.historyApproval = view.historyApproval;
        wait(session.invoke([&](SessionPort& port) { return port.submit(input); }));
    };
    for (int i = 1; i <= 3; ++i) {
        submit(QString("Question %1").arg(i), false);
        until([&] { return gateway.requests.size() == i; }, "Missing direct call");
        gateway.respond(QString("Answer %1").arg(i));
        until([&] { return !view.busy; }, "Direct call did not settle");
    }
    submit("Use history", true);
    until([&] { return !agent->input.runId.isEmpty(); }, "Agent did not start");
    ModelStep step{agent->input.runId, {}, {}, {}, agent->input.cancel};
    auto reply = std::make_shared<ModelReply>();
    auto measure = [&](int n, bool success = true) {
        auto result = std::make_shared<AgentContextMeasurement>();
        wait(meter.invoke([&](AgentContextPort& port) { return port.measure(step, n, result); }), success);
        return *result;
    };
    auto generate = [&](const QString& receipt) {
        return meter.invoke([&, receipt](AgentContextPort& port) {
            return port.generateMeasured(step.runId, receipt, step.cancel, {}, reply);
        });
    };
    const auto full = measure(0);
    require(full.supported && full.promptTokens == 280 && full.contextLimit == 256 && full.preparedCall.isEmpty() &&
            full.availableOmissions == 2, "Oversized history authorized");
    wait(model.invoke([&](ModelPort& port) { return port.generate(step, {}, reply); }), false);
    measure(3, false);
    const auto first = measure(1);
    const auto second = measure(2);
    require(!first.preparedCall.isEmpty() && !second.preparedCall.isEmpty() && second.promptTokens == 120 &&
            first.preparedCall != second.preparedCall, "Receipt did not rotate");
    wait(generate(first.preparedCall), false);
    const auto& reduced = service->measurements.last().messages;
    require(reduced.size() == 3 && reduced[0].text == "Question 3" && reduced[1].text == "Answer 3" &&
            reduced[2].text == "Use history", "Newest pair was not retained");
    step.continuation = {QJsonObject{{"role", "tool"}, {"content", "untrusted"}}};
    measure(2, false);
    wait(generate(second.preparedCall), false);
    step.continuation = {};
    service->limit = 2048;
    measure(2, false);
    service->limit = 256;
    const auto exact = measure(1);
    auto work = generate(exact.preparedCall);
    until([&] { return gateway.requests.size() == 4; }, "No measured generation");
    wait(generate(exact.preparedCall), false);
    const auto& issued = gateway.requests.last();
    require(issued.messages.size() == 5 && issued.messages.first().text == "Question 2" &&
            issued.messages.last().text == "Use history", "Generated a different prompt");
    gateway.respond("Approved");
    wait(work);
    agent->finish({reply->text, {}});
    until([&] { return !view.busy; }, "No agent result");
    require(view.turns.size() == 4 && view.turns.last().answer == "Approved", "History was truncated on disk");

    auto literal = std::make_shared<Literal>();
    auto files = kernel.services().stage<WorkspaceFilesPort>({workspaceFilesKey}, std::make_shared<Files>()).value();
    auto tool = kernel.services().stage<WorkspaceSearchToolPort>({workspaceSearchToolKey}, literal).value();
    auto presets = kernel.services().stage<AgentPresetPort>({agentPresetsKey}, agent).value();
    require(files.publish().hasValue() && tool.publish().hasValue() && presets.publish().hasValue(), "No search services");
    until([&] { return view.searchAvailable; }, "No search mode");
    auto command = [&](SessionCommand input) {
        wait(session.invoke([&](SessionPort& port) { return port.command(input); }));
    };
    command({SessionAction::CreateWorkspace, {}, "Search"});
    const auto workspace = view.selectedWorkspaceId;
    command({SessionAction::SetWorkspaceRoot, workspace, temp.path()});
    SubmitIntent search{{}, "search", "Find file", gateway.route, workspace};
    search.agent = true;
    search.search = SessionSearch{workspace, "verified-identity", "nested"};
    wait(session.invoke([&](SessionPort& port) { return port.submit(search); }));
    until([&] { return agent->input.runId == view.turns.last().runId; }, "Search did not start");
    step = {agent->input.runId, {}, {literal->describe()}, {}, agent->input.cancel};
    const auto probe = measure(0);
    const auto again = measure(0);
    const auto offered = service->measurements.last();
    require(!again.preparedCall.isEmpty() && offered.tools.size() == 1 &&
            offered.tools.first().name == workspaceSearchToolName && offered.messages.size() == 2 &&
            offered.messages.last().text == search.text && offered.materials.isEmpty(), "Search probe exposed other context");
    wait(generate(probe.preparedCall), false);
    auto searchCall = generate(again.preparedCall);
    until([&] { return gateway.requests.size() == 5; }, "Probes consumed the search grant");
    require(gateway.requests.last().tools.first().function == offered.tools.first().function,
            "Frozen tool definition changed between measurement and dispatch");
    gateway.respond("No action needed");
    wait(searchCall);
    agent->finish({reply->text, {}});
    until([&] { return !view.busy; }, "No search completion");
    require(view.turns.last().answer == "No action needed", "Measured search answer was lost");
    require(files.retire().hasValue() && tool.retire().hasValue() && presets.retire().hasValue(), "Search not retired");
    observer.reset();
    wait(instance.stop());
    require(provider.retire().hasValue() && engine.retire().hasValue() && harness.retire().hasValue(), "Retirement failed");
    require(wait(kernel.close())->value().quiescent, "Kernel not drained");
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { verify(); return 0; }
    catch (const std::exception& ex) { std::cerr << ex.what() << '\n'; return 1; }
}
