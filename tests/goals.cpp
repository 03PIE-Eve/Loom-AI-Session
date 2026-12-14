#include "service_fixtures.hpp"

namespace {
using namespace fixtures;

class Goals final : public GoalRoundPort, public GoalControlRoundPort, public GoalWorkspaceSearchRoundPort {
public:
    GoalRoundId id;
    GoalControlScope scope;
    GoalWorkspaceSearchRequest search;
    std::shared_ptr<GoalRoundReply> basic;
    std::shared_ptr<GoalControlRoundResult> control;
    std::shared_ptr<GoalWorkspaceSearchRoundResult> scoped;
    pr::Promise<void> done;
    pr::CancellationToken token;
    int starts = 0;

    Task run(GoalRoundId current, pr::CancellationToken stop, std::shared_ptr<GoalRoundReply> output) override
    {
        ++starts;
        id = current;
        basic = output;
        token = stop;
        done = pr::Promise<void>();
        return done.task();
    }
    Task run(GoalControlScope current, pr::CancellationToken stop, std::shared_ptr<GoalControlRoundResult> output) override
    {
        scope = current;
        control = output;
        return run(current.round, stop, std::shared_ptr<GoalRoundReply>(output, &output->reply));
    }
    Task run(GoalWorkspaceSearchRequest current, pr::CancellationToken stop, std::shared_ptr<GoalWorkspaceSearchRoundResult> output) override
    {
        search = current;
        scoped = output;
        return run(current.scope, stop, std::shared_ptr<GoalControlRoundResult>(output, &output->goal));
    }
};

class Search final : public WorkspaceSearchToolPort {
public:
    WorkspaceSearchAction action;
    Update update;
    std::shared_ptr<ToolReply> result;
    pr::Promise<void> done;
    bool approved = false;
    ToolDescription describe() const override { return {workspaceSearchToolName, "literal", {{"name", workspaceSearchToolName}}}; }
    Task execute(WorkspaceSearchAction in, pr::CancellationToken, Update sink, std::shared_ptr<ToolReply> output) override
    {
        action = in;
        update = sink;
        result = output;
        return done.task();
    }
    bool answer(const QString& run, const QString& local, bool allow) override
    {
        return approved = (run == action.runId && local == action.actionId && allow);
    }
};

void verify()
{
    QTemporaryDir temp;
    const auto profile = temp.filePath("profile");
    pr::Kernel kernel(std::make_shared<pr::qt::QtScheduler>());
    auto gateway = std::make_shared<Gateway>();
    auto goals = std::make_shared<Goals>();
    auto search = std::make_shared<Search>();
    auto files = std::make_shared<Files>();
    auto model = kernel.services().stage<GatewayPort>({gatewayKey}, gateway).value();
    auto agent = kernel.services().stage<AgentPort>({agentKey}, std::make_shared<Agent>()).value();
    auto harness = kernel.services().stage<HarnessPort>({harnessKey}, std::make_shared<Harness>()).value();
    auto rounds = kernel.services().stage<GoalRoundPort>({goalRoundKey}, goals).value();
    auto controls = kernel.services().stage<GoalControlRoundPort>({goalControlRoundKey}, goals).value();
    auto scoped = kernel.services().stage<GoalWorkspaceSearchRoundPort>({goalWorkspaceSearchRoundKey}, goals).value();
    auto literal = kernel.services().stage<WorkspaceSearchToolPort>({workspaceSearchToolKey}, search).value();
    auto source = kernel.services().stage<WorkspaceFilesPort>({workspaceFilesKey}, files).value();
    require(model.publish().hasValue() && agent.publish().hasValue() && harness.publish().hasValue() &&
            rounds.publish().hasValue() && controls.publish().hasValue() && scoped.publish().hasValue() &&
            literal.publish().hasValue() && source.publish().hasValue(), "Provider activation failed");
    auto runtime = kernel.registerPlugin("session", [profile](pr::Context context) {
        return activateSession(std::move(context), defaultHistoryLocation(profile, {"app"}), profile);
    }).value();
    auto instance = kernel.mount(runtime).value();
    wait(instance.whenActiveAfter());
    until([&] { return kernel.services().find<SessionPort>({sessionKey}).hasValue(); }, "No Session");
    auto session = kernel.services().find<SessionPort>({sessionKey}).value();
    auto service = kernel.services().find<GoalSessionPort>({goalSessionKey}).value();
    auto simple = kernel.services().find<GoalModelPort>({goalModelKey}).value();
    auto mode = kernel.services().find<GoalControlModelPort>({goalControlModelKey}).value();
    SessionSnapshot view;
    GoalSessionSnapshot state;
    std::unique_ptr<SessionSubscription> a, b;
    session.withService([&](SessionPort& port) { a = port.subscribe([&](const auto& in) { view = in; }); });
    service.withService([&](GoalSessionPort& port) { b = port.watch([&](const auto& in) { state = in; }); });
    until([&] { return state.maySave && state.modelControl; }, "No goal modes");
    auto action = [&](GoalAction type, bool controlled = false) {
        return GoalCommand{state.sessionId, state.workspaceId, state.goalId, state.revision,
                           type, "Draft notes", 2, gateway->route, controlled};
    };
    auto send = [&](GoalCommand cmd, bool ok = true) {
        wait(service.invoke([&](GoalSessionPort& p) { return p.command(cmd); }), ok);
    };
    auto stale = action(GoalAction::SaveAndRun);
    ++stale.route.revision;
    send(stale, false);
    send(action(GoalAction::SaveAndRun));
    until([&] { return goals->starts == 1 && state.mayPause; }, "No first round");
    const auto id = state.goalId;
    require(!state.sessionId.isEmpty() && !id.isEmpty() && state.admittedRounds == 1, "Goal identity");
    auto evaluate = [&] { return simple.invoke([&](GoalModelPort& p) { return p.evaluate(goals->id, goals->token, goals->basic); }); };
    auto first = evaluate();
    until([&] { return gateway->requests.size() == 1; }, "Goal not sent");
    require(gateway->requests.first().output == GatewayOutput::GoalRound, "Wrong goal route");
    gateway->respond(R"({"report":"Draft made","disposition":"continue"})");
    wait(first);
    wait(evaluate(), false);
    goals->done.resolve();
    until([&] { return goals->starts == 2; }, "No continuation");
    auto second = evaluate();
    until([&] { return gateway->requests.size() == 2; }, "Second round missing");
    require(gateway->requests.last().messages.last().text.contains("Draft made"), "No verified context");
    gateway->respond(R"({"report":"Needs another round","disposition":"continue"})");
    wait(second);
    goals->done.resolve();
    until([&] { return !view.busy; }, "No settlement");
    require(state.admittedRounds == 2 && !state.mayResume && state.mayClear, "Round budget ignored");
    send(action(GoalAction::Resume), false);
    send(action(GoalAction::SaveAndRun, true));
    until([&] { return goals->starts == 3; }, "Control not admitted");
    auto candidate = std::make_shared<GoalControlStepReply>();
    auto generate = [&](GoalControlStep step) {
        return mode.invoke([&, step](GoalControlModelPort& p) { return p.generate(step, goals->token, candidate); });
    };
    auto control = generate({goals->scope, 1});
    until([&] { return gateway->requests.size() == 3; }, "Missing control step");
    require(gateway->requests.last().tools.size() == 2, "Incorrect control tools");
    const auto issue = [&](QString name, QString args) {
        QJsonObject fn{{"name", name}, {"arguments", args}};
        QJsonObject wire{{"id", "tool-id"}, {"type", "function"}, {"function", fn}};
        gateway->reply.resolve(GatewayReply{"", 1, 2, false, {wire}});
    };
    issue(proposeGoalPauseToolName, "{}");
    wait(control);
    auto pause = std::get<GoalControlCall>(*candidate);
    auto receipt = std::make_shared<GoalControlReceipt>();
    auto invoke = [&] { return mode.invoke([&](GoalControlModelPort& p) { return p.invokeTool(pause, {}, receipt); }); };
    wait(invoke());
    wait(invoke(), false);
    auto invalid = *receipt;
    invalid.call.modelCallId = "forged";
    wait(generate({goals->scope, 2, invalid}), false);
    auto final = generate({goals->scope, 2, *receipt});
    until([&] { return gateway->requests.size() == 4; }, "No control followup");
    require(gateway->requests.last().tools.isEmpty() && gateway->requests.last().continuation.size() == 2, "Invalid continuation");
    gateway->respond(R"({"report":"Request pause","disposition":"continue"})");
    wait(final);
    *goals->control = {std::get<GoalRoundReply>(*candidate), pause};
    goals->done.resolve();
    until([&] { return state.mayResume; }, "Model pause not committed");
    send(action(GoalAction::Resume));
    until([&] { return goals->starts == 4; }, "No resume");
    send(action(GoalAction::Pause));
    require(goals->token.isCancellationRequested(), "Pause did not cancel");
    goals->done.resolve();
    until([&] { return !view.busy; }, "No pause settlement");
    send(action(GoalAction::Clear));
    require(state.goalId.isEmpty(), "Goal not cleared");
    auto change = [&](SessionCommand cmd) { wait(session.invoke([&](SessionPort& p) { return p.command(cmd); })); };
    change({SessionAction::CreateWorkspace, {}, "Workspace"});
    const auto workspace = view.selectedWorkspaceId;
    change({SessionAction::SetWorkspaceRoot, workspace, temp.path()});
    auto scopedGoal = action(GoalAction::SaveAndRun);
    scopedGoal.search = SessionSearch{workspace, view.workspaces.first().rootIdentity, "nested"};
    scopedGoal.workspaceSearchGeneration = state.workspaceSearchGeneration;
    send(scopedGoal);
    until([&] { return goals->starts == 5; }, "No scoped goal");
    auto broker = kernel.services().find<GoalWorkspaceSearchModelPort>({goalWorkspaceSearchModelKey}).value();
    auto projected = std::make_shared<GoalWorkspaceSearchStepReply>();
    auto ask = [&](GoalWorkspaceSearchStep step) {
        return broker.invoke([&, step](GoalWorkspaceSearchModelPort& p) { return p.generate(step, goals->token, projected); });
    };
    auto lookup = ask({goals->scope, 1});
    until([&] { return gateway->requests.size() == 5; }, "Search model not dispatched");
    require(gateway->requests.last().tools.size() == 1, "Control tools offered without consent");
    issue(workspaceSearchToolName, R"({"query":"contents"})");
    wait(lookup);
    const GoalWorkspaceSearchInvocation query{std::get<GoalWorkspaceSearchCall>(*projected), "local"};
    auto matched = std::make_shared<GoalWorkspaceSearchReceipt>();
    auto find = broker.invoke([&](GoalWorkspaceSearchModelPort& p) { return p.search(query, goals->token, matched); });
    until([&] { return search->result != nullptr; }, "Search tool not called");
    auto scope = kernel.services().find<WorkspaceSearchAuthorizationPort>({workspaceSearchAuthorizationKey}).value();
    WorkspaceSearchTicket ticket;
    require(scope.withService([&](WorkspaceSearchAuthorizationPort& p) {
        ticket = p.prepare(search->action).value();
        require(!p.checkout(search->action, ticket.id).hasValue(), "Unchecked directory access");
    }).hasValue(), "Search not admitted");
    search->update({"local", "approval_requested", "untrusted"});
    until([&] { return view.turns.last().pendingActionId == "local"; }, "No goal approval");
    wait(session.invoke([&](SessionPort& p) { return p.answer(goals->id.runId, "local", true); }));
    require(search->approved, "No approval");
    WorkspaceMatches hits{{{"nested/file.txt", 1, "File contents", files->digest}}, 0, true};
    const auto body = workspaceSearchToolBody(hits);
    require(scope.withService([&](WorkspaceSearchAuthorizationPort& p) {
        require(p.checkout(search->action, ticket.id).hasValue(), "Checkout rejected");
        const WorkspaceSearchReceipt proof{search->action, ticket.scopeSha256, workspaceSearchArtifactDigest(body)};
        require(p.complete(proof, ticket.id, hits).hasValue(), "Invalid search receipt");
    }).hasValue(), "No search scope");
    auto retention = kernel.services().find<WorkspaceSearchRetentionPort>({workspaceSearchRetentionKey}).value();
    WorkspaceSearchArtifactKey key{{}, search->action.runId, search->action.actionId, ticket.scopeSha256,
                                   workspaceSearchArtifactDigest(body)};
    key.id = workspaceSearchArtifactId(ticket.id, key);
    require(retention.withService([&](auto& port) {
        require(!port.allowExtendedMatches(key), "Goal authorized a local extended hit list");
    }).hasValue(), "Goal retention policy not available");
    search->result->text = QString::fromUtf8(body);
    search->done.resolve();
    wait(find);
    auto close = ask({goals->scope, 2, *matched});
    until([&] { return gateway->requests.size() == 6; }, "No search followup");
    gateway->respond(R"({"report":"Evidence","disposition":"complete"})");
    wait(close);
    *goals->scoped = {{std::get<GoalRoundReply>(*projected), {}}, *matched};
    goals->done.resolve();
    until([&] { return !view.busy; }, "Goal did not settle");
    require(view.turns.last().answer == "Evidence", "No goal evidence");
    a.reset(); b.reset();
    wait(instance.stop());
    require(model.retire().hasValue() && agent.retire().hasValue() && harness.retire().hasValue() &&
            rounds.retire().hasValue() && controls.retire().hasValue() && scoped.retire().hasValue() &&
            literal.retire().hasValue() && source.retire().hasValue(), "Retirement failed");
    require(wait(kernel.close())->value().quiescent, "Kernel not drained");
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { verify(); return 0; }
    catch (const std::exception& ex) { std::cerr << ex.what() << '\n'; return 1; }
}
