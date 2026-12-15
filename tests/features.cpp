#include "service_fixtures.hpp"
#include "skill_route.hpp"
#include "user_question_model_wire.hpp"

namespace {
using namespace fixtures;

class Questions final : public UserQuestionPort {
public:
    std::shared_ptr<UserQuestionResult> result;
    UserQuestionScope scope;
    pr::Promise<void> done;
    int starts = 0, resumes = 0, cancels = 0;

    Task start(UserQuestionInput input, pr::CancellationToken, std::shared_ptr<UserQuestionResult> output) override
    {
        ++starts;
        scope = input.scope;
        result = output;
        done = pr::Promise<void>();
        return done.task();
    }
    Task resume(UserQuestionBatch batch, UserQuestionSubmission, pr::CancellationToken, std::shared_ptr<UserQuestionResult> output) override
    {
        ++resumes;
        scope = batch.scope;
        result = output;
        done = pr::Promise<void>();
        return done.task();
    }
    Task cancel(UserQuestionBatch, pr::CancellationToken) override { ++cancels; return pr::completedTask(); }
};

void verify()
{
    QTemporaryDir temp;
    require(temp.isValid(), "No profile");
    const auto profile = temp.filePath("profile");
    pr::Kernel kernel(std::make_shared<pr::qt::QtScheduler>());
    auto agent = std::make_shared<Agent>();
    auto gateway = std::make_shared<Gateway>();
    auto questions = std::make_shared<Questions>();
    const auto instructions = QStringLiteral("Summarize in one line.");
    const auto skill = skillPresetId("summarize", "1", QString(64, 'a'), instructions);
    agent->catalog = {{"plan", "Plan"}, {"skill-routing", "Choose"}, {skill, "Summary"}};
    auto model = kernel.services().stage<GatewayPort>({gatewayKey}, gateway).value();
    auto enhanced = kernel.services().stage<AgentPort>({agentKey}, agent).value();
    auto harness = kernel.services().stage<HarnessPort>({harnessKey}, std::make_shared<Harness>()).value();
    auto menu = kernel.services().stage<AgentPresetPort>({agentPresetsKey}, agent).value();
    auto ask = kernel.services().stage<UserQuestionPort>({userQuestionKey}, questions).value();
    require(model.publish().hasValue() && enhanced.publish().hasValue() && harness.publish().hasValue() &&
            menu.publish().hasValue() && ask.publish().hasValue(), "Unable to publish optional providers");
    auto runtime = kernel.registerPlugin("session", [profile](pr::Context context) {
        return activateSession(std::move(context), defaultHistoryLocation(profile, {"app"}), profile);
    }).value();
    auto instance = kernel.mount(runtime).value();
    wait(instance.whenActiveAfter());
    auto session = [&] { return kernel.services().find<SessionPort>({sessionKey}); };
    SessionSnapshot view;
    std::unique_ptr<SessionSubscription> observer;
    auto subscribe = [&] {
        until([&] { return session().hasValue(); }, "Session missing");
        require(session().value().withService([&](SessionPort& port) {
            observer = port.subscribe([&](const SessionSnapshot& snapshot) { view = snapshot; });
        }).hasValue(), "Subscription unavailable");
        until([&] { return view.presets.size() == 3 && view.questionAvailable; }, "Preset catalog missing");
    };
    subscribe();
    const auto route = gateway->route;
    auto submit = [&](SubmitIntent input, bool success = true) {
        wait(session().value().invoke([&](SessionPort& port) { return port.submit(input); }), success);
    };
    SubmitIntent document{{}, "document", "Review", route};
    document.document = SessionDocument{"file.txt", "Approved", route.model, "changed"};
    submit(document, false);
    document.document->approvedEndpoint = route.endpoint;
    document.document->name = "../file.txt";
    submit(document, false);
    document.document->name = "file.txt";
    submit(document);
    until([&] { return gateway->requests.size() == 1; }, "Approved document not sent");
    require(gateway->requests.first().materials.front().text == "Approved", "Document changed");
    gateway->respond("Done");
    until([&] { return !view.busy; }, "Document did not settle");
    const auto id = view.selectedId;
    SubmitIntent input{id, "plan-1", "Create a plan", route};
    input.agent = true;
    input.presetId = "plan";
    submit(input);
    until([&] { return agent->input.runId == view.turns.last().runId; }, "Plan not started");
    auto planner = kernel.services().find<PlanningPort>({planningKey}).value();
    auto plan = std::make_shared<PlanReply>();
    auto planTask = planner.invoke([&](PlanningPort& port) { return port.plan(agent->input.runId, {}, plan); });
    until([&] { return gateway->requests.size() == 2; }, "Plan gateway not called");
    require(gateway->requests.last().output == GatewayOutput::Plan, "Unrestricted plan response");
    gateway->respond(R"({"steps":[{"text":"Inspect"},{"text":"Check"}]})");
    wait(planTask);
    require(plan->steps.size() == 2, "Plan decode failed");
    agent->update({"plan.step.1", "plan_step", "Inspect"});
    agent->update({"plan.step.2", "plan_step", "Check"});
    agent->finish({"- [ ] Inspect\n- [ ] Check", {}});
    until([&] { return !view.busy; }, "Plan not persisted");
    wait(session().value().invoke([&](SessionPort& port) { return port.checkStep(view.turns.last().runId, "plan.step.2", true); }));
    require(view.turns.last().events.last().checked, "Plan check missing");
    input.presetId = skill;
    input.submissionId = "skill";
    submit(input);
    until([&] { return agent->input.runId == view.turns.last().runId; }, "Skill not started");
    auto skillPort = kernel.services().find<SkillModelPort>({skillModelKey}).value();
    auto skillOutput = std::make_shared<AgentReply>();
    auto applySkill = [&](QString code) {
        return skillPort.invoke([&, code](SkillModelPort& port) {
            return port.generateWithSkill(agent->input.runId, skill, code, {}, {}, skillOutput);
        });
    };
    wait(applySkill("Changed"), false);
    auto activated = applySkill(instructions);
    until([&] { return gateway->requests.size() == 3; }, "Selected skill not dispatched");
    require(gateway->requests.last().messages.size() == 2 && gateway->requests.last().tools.isEmpty(),
            "Text skill included prior context or tools");
    gateway->respond("Summary");
    wait(activated);
    agent->finish(*skillOutput);
    until([&] { return !view.busy; }, "Skill stalled");
    input.presetId = "skill-routing";
    input.submissionId = "routing";
    submit(input);
    until([&] { return agent->input.runId == view.turns.last().runId; }, "Routing not started");
    auto routing = kernel.services().find<SkillRoutingPort>({skillRoutingKey}).value();
    auto output = std::make_shared<ModelReply>();
    auto choose = routing.invoke([&](SkillRoutingPort& port) {
        return port.choose(agent->input.runId, routeDirectory(agent->catalog), {}, {}, output);
    });
    until([&] { return gateway->requests.size() == 4; }, "Skill directory not dispatched");
    QJsonObject fn{{"name", "skill"}, {"arguments", R"({"name":"summarize@1"})"}};
    QJsonObject call{{"id", "select"}, {"type", "function"}, {"function", fn}};
    gateway->reply.resolve(GatewayReply{"", 2, 3, false, {call}});
    wait(choose);
    auto apply = routing.invoke([&](SkillRoutingPort& port) {
        return port.apply(agent->input.runId, skill, instructions, {}, {}, output);
    });
    until([&] { return gateway->requests.size() == 5; }, "Selected routing token not activated");
    gateway->respond("Selected skill");
    wait(apply);
    agent->finish({output->text, {}});
    until([&] { return !view.busy; }, "Routing stalled");
    require(view.turns.last().answer == "Selected skill", "Routing result incorrect");

    input.presetId = "user-question";
    auto pose = [&](int sequence) {
        input.submissionId = QStringLiteral("question-%1").arg(sequence);
        auto expected = gateway->requests.size() + 1;
        submit(input);
        until([&] { return questions->starts == sequence; }, "Question not admitted");
        auto owner = kernel.services().find<UserQuestionModelPort>({userQuestionModelKey}).value();
        ModelStep query{questions->scope.runId, {}, {question_wire::offer()}};
        auto pending = owner.invoke([&](UserQuestionModelPort& port) {
            return port.generate(questions->scope, query, {}, output);
        });
        until([&] { return gateway->requests.size() == expected; }, "Question model not called");
        const QJsonObject function{{"name", userQuestionToolName},
            {"arguments", R"({"questions":[{"id":"color","question":"Which color?"}]})"}};
        const QJsonObject wire{{"id", "color-id"}, {"type", "function"}, {"function", function}};
        gateway->reply.resolve(GatewayReply{"", 11, 3, false, {wire}});
        wait(pending);
        const auto batch = question_wire::batch(questions->scope, 1, wire);
        require(batch.has_value(), "Invalid question wire format");
        *questions->result = *batch;
        questions->done.resolve();
        until([&] { return view.turns.last().question.has_value(); }, "Pending question not persisted");
        require(view.busy && !view.turns.last().running, "Waiting state mistaken for active generation");
        return *batch;
    };
    auto batch = pose(1);
    observer.reset();
    wait(instance.stop());
    instance = kernel.mount(runtime).value();
    wait(instance.whenActiveAfter());
    subscribe();
    wait(session().value().invoke([&](SessionPort& port) { return port.command({SessionAction::Select, id}); }));
    require(view.turns.last().question && userQuestionDigest(*view.turns.last().question) == userQuestionDigest(batch) &&
            !questions->resumes, "Cold start lost or replayed pending question");
    QuestionHistorySnapshot history;
    std::unique_ptr<SessionSubscription> historyWatch;
    auto past = kernel.services().find<QuestionHistorySessionPort>({questionHistorySessionKey}).value();
    require(past.withService([&](QuestionHistorySessionPort& port) {
        historyWatch = port.watch([&](const QuestionHistorySnapshot& next) { history = next; });
    }).hasValue() && historyWatch && history.sessionId == id && history.historyId == batch.scope.historyId &&
            history.items.isEmpty(), "Pending question appeared in read-only history");
    UserQuestionSubmission reply{userQuestionDigest(batch), {{"color", {}, "blue", false}}};
    auto respond = [&] {
        return session().value().invoke([&](SessionPort& port) { return port.respond(batch, reply, route); });
    };
    wait(respond());
    until([&] { return questions->resumes == 1; }, "Resume missing");
    wait(respond(), false);
    auto owner = kernel.services().find<UserQuestionModelPort>({userQuestionModelKey}).value();
    ModelStep query{batch.scope.runId, {}, {question_wire::offer()}};
    const auto tool = userQuestionToolReply(batch, reply);
    query.continuation.append(QJsonObject{{"role", "assistant"}, {"content", ""}, {"tool_calls", output->toolCalls}});
    query.continuation.append(QJsonObject{{"role", "tool"}, {"tool_call_id", batch.modelCallId},
        {"content", QString::fromUtf8(QJsonDocument(tool).toJson(QJsonDocument::Compact))}});
    auto resumed = owner.invoke([&](UserQuestionModelPort& port) {
        return port.generate(batch.scope, query, {}, output);
    });
    until([&] { return gateway->requests.size() == 7 || resumed.isReady(); }, "Resume gateway stalled");
    require(gateway->requests.size() == 7, "Resume rejected");
    gateway->respond("Blue");
    wait(resumed);
    *questions->result = QStringLiteral("Blue");
    questions->done.resolve();
    until([&] { return !view.busy; }, "Answer not persisted");
    require(view.turns.last().answer == "Blue" && view.turns.last().inputTokens == 22, "Continuation usage omitted");
    require(history.items.size() == 1 && history.items.first().status == QuestionHistoryStatus::Answered &&
            history.items.first().submission && userQuestionSubmissionDigest(history.items.first().batch, *history.items.first().submission)
                == userQuestionSubmissionDigest(batch, reply), "Submitted question not projected");
    batch = pose(2);
    wait(session().value().invoke([&](SessionPort& port) { return port.cancel(batch.scope.runId); }));
    require(questions->cancels == 1 && !view.busy && view.turns.last().cancelled, "Question cancellation missing");
    require(history.items.size() == 2 && history.items.first().status == QuestionHistoryStatus::Cancelled &&
            !history.items.first().submission && history.items.last().status == QuestionHistoryStatus::Answered,
            "Earlier answer lost or cancellation synthesized a submission");
    wait(session().value().invoke([](SessionPort& port) { return port.command({SessionAction::Select, {}}); }));
    require(history.sessionId.isEmpty() && history.items.isEmpty(), "Questions crossed conversation boundaries");
    historyWatch.reset();
    wait(session().value().invoke([&](SessionPort& port) { return port.command({SessionAction::Select, id}); }));
    require(history.items.isEmpty() && questions->resumes == 1, "Disposed observer notified or history replayed");

    observer.reset();
    wait(instance.stop());
    require(model.retire().hasValue() && enhanced.retire().hasValue() && harness.retire().hasValue() &&
            menu.retire().hasValue() && ask.retire().hasValue(), "Failed to release feature providers");
    require(wait(kernel.close())->value().quiescent, "Kernel not drained");
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { verify(); return 0; }
    catch (const std::exception& ex) { std::cerr << ex.what() << '\n'; return 1; }
}
