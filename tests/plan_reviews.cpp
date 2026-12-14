#include "service_fixtures.hpp"

namespace {
using namespace fixtures;

class Reviews final : public PlanReviewPort {
public:
    std::function<Task(QString, pr::CancellationToken, std::shared_ptr<PlanReply>)> plan;
    std::shared_ptr<pr::qt::QtScheduler> scheduler;
    bool fail = false, hold = false, forge = false;
    int preparations = 0, decisions = 0;
    pr::CancellationToken token;
    pr::Promise<void> done;

    Task prepare(PlanReviewScope scope, pr::CancellationToken cancel, std::shared_ptr<PlanReviewDraft> draft) override
    {
        ++preparations;
        draft->scope = scope;
        auto job = plan(scope.runId, cancel, std::shared_ptr<PlanReply>(draft, &draft->plan));
        if (!forge) return job;
        return job.thenOn(scheduler, [draft](const pr::Result<void>&) { draft->plan.steps = {{"Injected"}}; });
    }
    Task decide(PlanReviewDraft draft, PlanReviewDecision value, pr::CancellationToken cancel) override
    {
        require(matchesPlanReviewDecision(draft, value), "Unverified decision reached the agent");
        ++decisions;
        if (fail) return pr::failedTask(pr::makeError(pr::ErrorCode::ServiceRetiring, "Temporary failure"));
        if (!hold) return pr::completedTask();
        token = cancel;
        done = pr::Promise<void>();
        return done.task();
    }
};

void verify()
{
    QTemporaryDir temp;
    const auto profile = temp.filePath("app");
    auto scheduler = std::make_shared<pr::qt::QtScheduler>();
    pr::Kernel kernel(scheduler);
    auto gateway = std::make_shared<Gateway>();
    auto reviews = std::make_shared<Reviews>();
    reviews->scheduler = scheduler;
    reviews->plan = [&](QString id, pr::CancellationToken cancel, std::shared_ptr<PlanReply> out) {
        auto planning = kernel.services().find<PlanningPort>({planningKey}).value();
        return planning.invoke([=](auto& port) { return port.plan(id, cancel, out); });
    };
    auto model = kernel.services().stage<GatewayPort>({gatewayKey}, gateway).value();
    auto engine = kernel.services().stage<AgentPort>({agentKey}, std::make_shared<Agent>()).value();
    auto harness = kernel.services().stage<HarnessPort>({harnessKey}, std::make_shared<Harness>()).value();
    auto review = kernel.services().stage<PlanReviewPort>({planReviewKey}, reviews).value();
    require(model.publish().hasValue() && engine.publish().hasValue() && harness.publish().hasValue() &&
            review.publish().hasValue(), "Review services unavailable");
    auto runtime = kernel.registerPlugin("session", [profile](pr::Context root) {
        return activateSession(std::move(root), defaultHistoryLocation(profile, {"app"}), profile);
    }).value();
    auto instance = kernel.mount(runtime).value();
    SessionSnapshot view;
    std::unique_ptr<SessionSubscription> watch;
    auto session = [&] { return kernel.services().find<SessionPort>({sessionKey}).value(); };
    auto port = [&] { return kernel.services().find<PlanReviewSessionPort>({planReviewSessionKey}).value(); };
    auto state = [&] {
        PlanReviewSnapshot value;
        require(port().withService([&](auto& reviews) { value = reviews.planReview(); }).hasValue(), "No review UI service");
        return value;
    };
    auto subscribe = [&] {
        wait(instance.whenActiveAfter());
        until([&] { return kernel.services().find<PlanReviewSessionPort>({planReviewSessionKey}).hasValue(); }, "No Session");
        session().withService([&](auto& service) { watch = service.subscribe([&](const auto& snap) { view = snap; }); });
        until([&] { return state().available && view.presets.size() == 1; }, "No plan-review preset");
    };
    subscribe();
    auto command = [&](SessionCommand input) { wait(session().invoke([&](auto& service) { return service.command(input); })); };
    command({SessionAction::CreateWorkspace, {}, "Plans"});
    const auto workspace = view.selectedWorkspaceId;
    auto submit = [&](QString key, bool valid = true) {
        SubmitIntent input{view.selectedId, key, "Propose steps", gateway->route, workspace};
        input.agent = true;
        input.presetId = "plan-review";
        if (!valid) input.document = SessionDocument{"file.txt", "private", input.route.model, input.route.endpoint};
        wait(session().invoke([&](auto& service) { return service.submit(input); }), valid);
    };
    auto generate = [&](QString key) {
        const auto n = gateway->requests.size();
        submit(key);
        until([&] { return gateway->requests.size() == n + 1; }, "No planning request");
        const auto& request = gateway->requests.last();
        require(request.output == GatewayOutput::Plan && request.materials.isEmpty() && request.tools.isEmpty() &&
                request.messages.last().text == "Propose steps", "Unexpected plan input");
        for (const auto& item : request.messages)
            require(!item.text.isEmpty(), "Unreviewed draft entered history");
        gateway->respond(R"({"steps":[{"text":"First"},{"text":"Second"}]})");
        until([&] { return !view.busy; }, "Plan did not settle");
        require(view.turns.last().answer.isEmpty() && view.turns.last().events.isEmpty(), "Plan published before approval");
        return state();
    };
    auto decide = [&](PlanReviewScope scope, QByteArray digest, PlanReviewChoice choice = PlanReviewChoice::Approve) {
        return port().invoke([=](auto& service) { return service.decidePlan(scope, {digest, choice}); });
    };
    submit("file", false);
    const auto first = generate("first");
    require(first.mayDecide && first.state == PlanReviewState::Pending && first.draft &&
            first.digest == planReviewDigest(*first.draft) && first.draft->scope.workspaceId == workspace &&
            view.turns.last().inputTokens == 11 && view.turns.last().outputTokens == 6, "Draft or usage missing");
    const auto scope = first.draft->scope;
    const auto owner = view.selectedId;
    auto wrong = scope;
    wrong.workspaceId = "changed";
    wait(decide(wrong, first.digest), false);
    wait(decide(scope, "wrong"), false);
    require(reviews->decisions == 0, "Forged decision accepted");
    reviews->fail = true;
    wait(decide(scope, first.digest), false);
    require(state().state == PlanReviewState::Decided && state().choice == PlanReviewChoice::Approve &&
            view.turns.last().answer.isEmpty(), "Failed verification lost the durable choice");
    watch.reset();
    wait(instance.stop());
    instance = kernel.mount(runtime).value();
    subscribe();
    command({SessionAction::Select, owner});
    require(state().mayDecide && state().state == PlanReviewState::Decided && state().digest == first.digest &&
            reviews->decisions == 1 && reviews->preparations == 1, "Restart lost or replayed review");
    reviews->fail = false;
    wait(decide(scope, first.digest, PlanReviewChoice::Reject), false);
    wait(decide(scope, first.digest));
    require(state().state == PlanReviewState::Approved && !state().mayDecide &&
            view.turns.last().answer == "- [ ] First\n- [ ] Second" && view.turns.last().events.size() == 2 &&
            view.turns.last().events.first().kind == "plan_step" && gateway->requests.size() == 1,
            "Approval did not produce a checklist or made an extra model call");
    wait(decide(scope, first.digest), false);
    wait(session().invoke([&](auto& service) { return service.checkStep(scope.runId, "plan.step.1", true); }));
    require(view.turns.last().events.first().checked, "Step progress not persisted");
    const auto second = generate("second");
    reviews->hold = true;
    auto pending = decide(second.draft->scope, second.digest, PlanReviewChoice::Reject);
    until([&] { return reviews->decisions == 3 && state().busy; }, "Decision was not tracked");
    wait(decide(second.draft->scope, second.digest), false);
    wait(session().invoke([&](auto& service) { return service.cancel(second.draft->scope.runId); }));
    require(reviews->token.isCancellationRequested(), "Gate did not receive cancellation");
    reviews->done.resolve();
    wait(pending, false);
    reviews->hold = false;
    wait(decide(second.draft->scope, second.digest, PlanReviewChoice::Reject));
    require(state().state == PlanReviewState::Rejected && view.turns.last().answer.isEmpty() &&
            view.turns.last().events.isEmpty(), "Rejected draft leaked into the transcript");
    reviews->forge = true;
    generate("forged");
    require(!view.turns.last().error.isEmpty() && state().state == PlanReviewState::Rejected, "Substituted draft persisted");
    reviews->forge = false;
    const auto last = generate("last");
    command({SessionAction::Archive, owner});
    command({SessionAction::Restore, owner});
    command({SessionAction::Select, owner});
    require(!state().mayDecide && state().state == PlanReviewState::Expired, "Restoring revived an expired draft");
    wait(decide(last.draft->scope, last.digest), false);
    require(review.retire().hasValue(), "Cannot retire review service");
    until([&] { return view.presets.isEmpty() && !state().available; }, "Plan review remained available");
    watch.reset();
    wait(instance.stop());
    require(wait(kernel.close())->value().quiescent, "Kernel not drained");
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { verify(); return 0; }
    catch (const std::exception& ex) { std::cerr << ex.what() << '\n'; return 1; }
}
