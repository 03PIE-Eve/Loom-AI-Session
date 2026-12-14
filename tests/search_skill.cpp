#include "service_fixtures.hpp"
#include "skill_route.hpp"

namespace {
using namespace fixtures;

void verify()
{
    QTemporaryDir temp;
    require(temp.isValid(), "Missing test directory");
    const auto profile = temp.filePath("app");
    pr::Kernel kernel(std::make_shared<pr::qt::QtScheduler>());
    auto gateway = std::make_shared<Gateway>();
    auto agent = std::make_shared<Agent>();
    auto files = std::make_shared<Files>();
    auto literal = std::make_shared<Literal>();
    const QString instructions = "Review only the lines returned by literal search.";
    const auto skill = skillPresetId(workspaceSearchSkillId, "1.0", QString(64, 'a'), instructions);
    require(isWorkspaceSearchSkillPreset(skill), "Invalid test preset");
    agent->catalog = {{skill, "Review search results"}};
    auto model = kernel.services().stage<GatewayPort>({gatewayKey}, gateway).value();
    auto engine = kernel.services().stage<AgentPort>({agentKey}, agent).value();
    auto menu = kernel.services().stage<AgentPresetPort>({agentPresetsKey}, agent).value();
    auto harness = kernel.services().stage<HarnessPort>({harnessKey}, std::make_shared<Harness>()).value();
    auto file = kernel.services().stage<WorkspaceFilesPort>({workspaceFilesKey}, files).value();
    auto tool = kernel.services().stage<WorkspaceSearchToolPort>({workspaceSearchToolKey}, literal).value();
    auto read = kernel.services().stage<WorkspaceReadToolPort>({workspaceReadToolKey}, std::make_shared<Read>()).value();
    require(model.publish().hasValue() && engine.publish().hasValue() && menu.publish().hasValue() &&
            harness.publish().hasValue() && file.publish().hasValue() && read.publish().hasValue(), "Providers missing");
    auto runtime = kernel.registerPlugin("session", [profile](pr::Context root) {
        return activateSession(std::move(root), defaultHistoryLocation(profile, {"app"}), profile);
    }).value();
    auto instance = kernel.mount(runtime).value();
    wait(instance.whenActiveAfter());
    until([&] { return kernel.services().find<WorkspaceSearchSkillSessionPort>({workspaceSearchSkillSessionKey}).hasValue(); },
          "Session missing");
    auto session = kernel.services().find<SessionPort>({sessionKey}).value();
    auto entrance = kernel.services().find<WorkspaceSearchSkillSessionPort>({workspaceSearchSkillSessionKey}).value();
    auto activation = kernel.services().find<WorkspaceSearchSkillModelPort>({workspaceSearchSkillModelKey}).value();
    auto modelPort = kernel.services().find<ModelPort>({modelKey}).value();
    auto auth = kernel.services().find<WorkspaceSearchAuthorizationPort>({workspaceSearchAuthorizationKey}).value();
    auto context = kernel.services().find<AgentContextPort>({agentContextKey}).value();
    auto generation = [&] {
        QString result;
        require(entrance.withService([&](auto& port) { result = port.generation(); }).hasValue(), "Skill service unavailable");
        return result;
    };
    SessionSnapshot view;
    std::unique_ptr<SessionSubscription> watcher;
    session.withService([&](auto& port) { watcher = port.subscribe([&](const auto& input) { view = input; }); });
    auto command = [&](SessionCommand input) {
        wait(session.invoke([&](auto& port) { return port.command(input); }));
    };
    require(generation().isEmpty() && view.presets.isEmpty(), "Skill advertised without literal tool");
    require(tool.publish().hasValue(), "Tool unavailable");
    until([&] { return view.searchAvailable && view.presets.size() == 1 && generation() == "literal"; }, "Skill missing");
    require(routeDirectory(view.presets).isEmpty(), "Automatic routing included the search skill");
    command({SessionAction::CreateWorkspace, {}, "Scope"});
    const auto workspace = view.selectedWorkspaceId;
    command({SessionAction::SetWorkspaceRoot, workspace, temp.path()});
    SubmitIntent input{{}, "task1", "Where is the term?", gateway->route, workspace};
    input.agent = true;
    input.currentOnly = true;
    input.presetId = skill;
    input.search = SessionSearch{workspace, "verified-identity", "nested"};
    auto submit = [&](SubmitIntent request, QString generation = "literal", bool ok = false) {
        wait(entrance.invoke([&](auto& port) { return port.submitSkill(request, generation); }), ok);
    };
    wait(session.invoke([&](auto& port) { return port.submit(input); }), false);
    submit(input, "stale");
    auto bad = input;
    bad.presetId = skillPresetId(workspaceSearchSkillId, "2.0", QString(64, 'a'), instructions);
    submit(bad);
    bad = input;
    bad.search->relativeDirectory = "../outside";
    submit(bad);
    bad = input;
    bad.search->rootIdentity = "stale";
    submit(bad);
    bad = input;
    bad.currentOnly = false;
    submit(bad);
    bad = input;
    bad.document = SessionDocument{"test.txt", "test", input.route.model, input.route.endpoint};
    submit(bad);
    bad = input;
    bad.route.endpoint = "https://example.org/v1/chat/completions";
    gateway->route = bad.route;
    submit(bad);
    gateway->route = input.route;
    require(view.turns.isEmpty() && gateway->requests.isEmpty(), "Denied request created a task");
    submit(input, "literal", true);
    until([&] { return agent->input.runId == view.turns.last().runId; }, "Agent not dispatched");
    const auto sessionId = view.selectedId;
    const auto run = agent->input.runId;
    auto output = std::make_shared<ModelReply>();
    auto ask = [&](ModelStep request) {
        return modelPort.invoke([&](auto& port) { return port.generate(request, {}, output); });
    };
    ModelStep step{run, {}, {literal->describe()}, {}, agent->input.cancel};
    wait(ask(step), false);
    auto activate = [&](WorkspaceSearchSkillActivation input, bool ok = false) {
        wait(activation.invoke([&](auto& port) { return port.activate(input, agent->input.cancel); }), ok);
    };
    activate({run, skill, "changed", "literal"});
    activate({run, skill, instructions, "expired"});
    activate({run, skill, instructions, "literal"}, true);
    activate({run, skill, instructions, "literal"});
    auto textSkill = kernel.services().find<SkillModelPort>({skillModelKey}).value();
    wait(textSkill.invoke([&](auto& port) {
        return port.generateWithSkill(run, skill, instructions, {}, {}, std::make_shared<AgentReply>());
    }), false);
    for (const auto& tool : {workspaceQueryToolDescription(WorkspaceQueryKind::Glob, "glob"),
                             workspaceQueryToolDescription(WorkspaceQueryKind::Regex, "regex"),
                             workspaceReadToolDescription("read")}) {
        auto extra = step;
        extra.tools = {tool};
        wait(ask(extra), false);
    }
    auto measured = std::make_shared<AgentContextMeasurement>();
    wait(context.invoke([&](auto& port) { return port.measure(step, 0, measured); }));
    require(!measured->preparedCall.isEmpty(), "No measured request");
    auto pending = context.invoke([&](auto& port) { return port.generateMeasured(run, measured->preparedCall, {}, {}, output); });
    until([&] { return gateway->requests.size() == 1; }, "Search prompt not dispatched");
    const auto& wire = gateway->requests.last();
    require(wire.messages.size() == 2 && wire.messages.front().text.endsWith(instructions) &&
            wire.messages.last().text == input.text && sameTools(wire.tools, step.tools) &&
            wire.materials.isEmpty() && !wire.image, "Unexpected search prompt");
    const QJsonObject function{{"name", workspaceSearchToolName}, {"arguments", R"({"query":"term"})"}};
    const QJsonObject call{{"id","wire"}, {"type","function"}, {"function",function}};
    gateway->reply.resolve(GatewayReply{"", 8, 2, false, {call}});
    wait(pending);
    WorkspaceSearchAction action{run, "action", "wire", "literal", "term"};
    WorkspaceSearchTicket ticket;
    require(auth.withService([&](auto& port) {
        auto wrong = action;
        wrong.generation = "other";
        require(!port.prepare(wrong).hasValue(), "Tool generation changed");
        auto prepared = port.prepare(action);
        require(prepared.hasValue(), "Literal action rejected");
        ticket = prepared.value();
        require(!port.checkout(action, ticket.id).hasValue(), "Early execution");
    }).hasValue(), "Ticket preparation failed");
    agent->update({"action", "approval_requested", "untrusted"});
    until([&] { return !view.turns.last().pendingActionId.isEmpty(); }, "No approval");
    const auto label = view.turns.last().pendingActionSummary;
    require(label.contains("term") && label.contains("nested") && label.contains("1.0") && !label.contains("untrusted"),
            "Consent scope incorrect");
    wait(session.invoke([&](auto& port) { return port.answer(run, "action", true); }));
    WorkspaceMatches hits;
    hits.truncated = true;
    for (int i = 1; i <= 20; ++i) hits.matches.append({"nested/file.txt", i, "private excerpt", files->digest});
    const auto body = workspaceSearchToolBody(hits);
    WorkspaceSearchReceipt receipt{action, ticket.scopeSha256, workspaceSearchArtifactDigest(body)};
    require(auth.withService([&](auto& port) {
        auto allowed = port.checkout(action, ticket.id);
        require(allowed.hasValue() && allowed.value().relativeDirectory == "nested", "Incorrect directory");
        auto overflow = hits;
        overflow.matches.append(hits.matches.first());
        auto tooMany = receipt;
        tooMany.resultSha256 = workspaceSearchArtifactDigest(workspaceSearchToolBody(overflow));
        require(!port.complete(tooMany, ticket.id, overflow).hasValue(), "Too many hits accepted");
        require(port.complete(receipt, ticket.id, hits).hasValue(), "Search receipt rejected");
    }).hasValue(), "Could not complete authorized search");
    auto retention = kernel.services().find<WorkspaceSearchRetentionPort>({workspaceSearchRetentionKey}).value();
    WorkspaceSearchArtifactKey skillKey{{}, run, action.actionId, ticket.scopeSha256, receipt.resultSha256};
    skillKey.id = workspaceSearchArtifactId(ticket.id, skillKey);
    require(retention.withService([&](auto& port) {
        require(!port.allowExtendedMatches(skillKey), "Skill authorized a local extended hit list");
    }).hasValue(), "Skill retention policy not available");
    step.tools.clear();
    step.continuation = {QJsonObject{{"role", "assistant"}, {"tool_calls", output->toolCalls}, {"content", output->text}},
                         QJsonObject{{"role", "tool"}, {"tool_call_id", "wire"}, {"content", QString::fromUtf8(body)}}};
    auto withRead = step;
    withRead.tools = {workspaceReadToolDescription("read")};
    wait(ask(withRead), false);
    wait(context.invoke([&](auto& port) { return port.measure(withRead, 0, measured); }), false);
    wait(context.invoke([&](auto& port) { return port.measure(step, 0, measured); }));
    auto final = context.invoke([&](auto& port) { return port.generateMeasured(run, measured->preparedCall, {}, {}, output); });
    until([&] { return gateway->requests.size() == 2; }, "Verified results not dispatched");
    require(gateway->requests.last().tools.isEmpty(), "Final step offered another tool");
    gateway->respond("nested/file.txt line 2");
    wait(final);
    agent->finish({output->text, {}});
    until([&] { return !view.busy; }, "Search did not settle");
    command({SessionAction::Select, {}});
    command({SessionAction::Select, sessionId});
    const auto turn = view.turns.last();
    const auto metadata = QJsonDocument::fromJson(turn.searchMetadata.toUtf8()).object();
    require(turn.presetId == skill && turn.answer == "nested/file.txt line 2" && !turn.hasSearchArtifact &&
            metadata.value("hits").toArray().size() == 20 && !turn.searchMetadata.contains("private excerpt") &&
            !view.historyApproval.isEmpty(), "Invalid or overexposed result");
    input.sessionId = sessionId;
    auto start = [&](const QString& key) {
        input.submissionId = key;
        submit(input, "literal", true);
        until([&] { return agent->input.runId == view.turns.last().runId; }, "Second task not dispatched");
        const auto next = agent->input.runId;
        activate({next, skill, instructions, "literal"}, true);
        step = ModelStep{next, {}, {literal->describe()}, {}, agent->input.cancel};
        action.runId = next;
    };
    auto reject = [&] {
        agent->stream = {};
        agent->update = {};
        agent->done.reject(pr::makeError(pr::ErrorCode::InvalidArgument, "Search not admitted"));
        until([&] { return !view.busy; }, "Rejected search did not settle");
        require(view.turns.last().searchMetadata.isEmpty(), "Rejected search persisted a result");
    };
    start("retired-tool");
    literal->generation = "replacement";
    wait(ask(step), false);
    literal->generation = "literal";
    agent->catalog.clear();
    wait(ask(step), false);
    agent->catalog = {{skill, "Review search results"}};
    reject();
    const auto repeats = kernel.services().find<RetrySessionPort>({retrySessionKey}).value();
    require(repeats.withService([](auto& port) {
        require(port.retries().isEmpty(), "A search skill was offered for retry");
    }).hasValue(), "Retry service missing");
    start("no-query");
    auto ungrounded = ask(step);
    gateway->respond("I searched the workspace.");
    wait(ungrounded, false);
    reject();
    start("wrong-query");
    auto forged = ask(step);
    const QJsonObject ambiguous{{"name", workspaceSearchToolName}, {"arguments", R"({"query":"a","query":"term"})"}};
    gateway->reply.resolve(GatewayReply{"", 2, 2, false, {QJsonObject{
        {"id","wire"}, {"type","function"}, {"function",ambiguous}}}});
    wait(forged, false);
    reject();
    auto prepare = [&] {
        auto job = ask(step);
        require(gateway->requests.last().messages.size() == 2, "Prior search history escaped into skill");
        gateway->reply.resolve(GatewayReply{"", 2, 2, false, {call}});
        wait(job);
        require(auth.withService([&](auto& port) {
            ticket = port.prepare(action).value();
        }).hasValue(), "Literal tool not available");
        agent->update({"action", "approval_requested", "untrusted"});
        until([&] { return view.turns.last().pendingActionId == "action"; }, "No approval");
    };
    start("reject");
    prepare();
    wait(session.invoke([&](auto& port) { return port.answer(action.runId, "action", false); }));
    require(auth.withService([&](auto& port) {
        require(!port.checkout(action, ticket.id).hasValue(), "Denied query ran");
    }).hasValue(), "Missing review service");
    reject();
    start("stale-approval");
    prepare();
    literal->generation = "replacement";
    wait(session.invoke([&](auto& port) { return port.answer(action.runId, "action", true); }), false);
    require(agent->input.cancel.isCancellationRequested(), "Changed approval did not revoke run");
    literal->generation = "literal";
    reject();
    start("changed-root");
    prepare();
    command({SessionAction::SetWorkspaceRoot, workspace, {}});
    require(agent->input.cancel.isCancellationRequested(), "Unbound root kept its permission");
    wait(session.invoke([&](auto& port) { return port.answer(action.runId, "action", true); }), false);
    reject();
    require(view.turns.first().searchMetadata.isEmpty() && view.turns.last().cancelled,
            "Unbound root left old locations active");
    require(tool.retire().hasValue(), "Literal tool did not retire");
    until([&] { return !view.searchAvailable && view.presets.isEmpty() && generation().isEmpty(); },
          "Skill remained after literal tool retirement");
    watcher.reset();
    wait(instance.stop());
    require(read.retire().hasValue() && file.retire().hasValue() &&
            menu.retire().hasValue() && harness.retire().hasValue() && engine.retire().hasValue() &&
            model.retire().hasValue(), "Provider retirement failed");
    require(wait(kernel.close())->value().quiescent, "Kernel did not drain");
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { verify(); return 0; }
    catch (const std::exception& ex) { std::cerr << ex.what() << '\n'; return 1; }
}
