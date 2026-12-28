/** @file retries.cpp
 * @brief 验证重试资格、确认范围和派发结果。
 */
#include "team_fixture.hpp"
#include <loom_ai/skills.hpp>
#include <algorithm>

namespace {
using namespace fixtures;

void eligibility()
{
    HistoryTurn turn;
    turn.taskId = "task";
    turn.runId = "run";
    turn.mode = "agent";
    turn.status = "failed";
    turn.provider = "vllm";
    turn.model = "fixture";
    turn.endpoint = "http://127.0.0.1:8000/v1/chat/completions";
    turn.prompt = "question";
    auto eligible = [&] { return !retryRecordsFor("history", "id", "ws", {turn}).isEmpty(); };
    for (const auto id : {"", "analysis", "plan", "plan-review", "user-question", "skill-routing", "delegated-review"}) {
        turn.presetId = id;
        require(eligible(), "Missing retryable preset");
    }
    for (const auto id : {"material-workflow", "team-text", "workflow-template", "workspace-search", "skill:bad", "unknown"}) {
        turn.presetId = id;
        require(!eligible(), "Fresh authority required for this mode");
    }
    turn.presetId.clear();
    turn.mode = "goal";
    require(!eligible(), "Goal retried as chat");
    turn.mode = "direct";
    for (const auto status : {"running", "awaiting_input", "completed", "cancelling"}) {
        turn.status = status;
        require(!eligible(), "An active or completed task exposed a retry");
    }
    auto older = turn;
    older.status = "failed";
    require(retryRecordsFor("history", "id", "ws", {older, turn}).isEmpty(), "Older failure was revived");
    turn.status = "failed";
    turn.materials.append({"selection.txt", "selected", true, turn.endpoint, "file", QByteArray(64, 'a')});
    require(eligible(), "An approved excerpt was not offered");
    turn.mode = "agent";
    turn.presetId = "material-workflow";
    require(!eligible(), "Scheduled or copied work exposed a manual retry");
    turn.workflowDecision = HistoryTurn::ReadDecision::Blocked;
    require(!eligible(), "Denied workflow exposed a retry");
    turn.workflowDecision = HistoryTurn::ReadDecision::Allowed;
    require(eligible(), "Approved manual workflow cannot be retried");
    turn.mode = "direct";
    turn.presetId.clear();
    turn.materials.first().allowModelSend = false;
    require(!eligible(), "A revoked file remained eligible");
    turn.materials.first().allowModelSend = true;
    turn.materials.first().approvedEndpoint = "other";
    require(!eligible(), "A changed file destination remained eligible");
}

/** @brief 在真实服务目录中检查原任务快照、服务换代和模式变化。 */
void verify()
{
    QTemporaryDir temp;
    require(temp.isValid(), "Missing temporary history");
    const auto profile = temp.filePath("app");
    const auto location = defaultHistoryLocation(profile, {"app"});
    pr::Kernel kernel(std::make_shared<pr::qt::QtScheduler>());
    auto gateway = std::make_shared<Gateway>();
    auto agent = std::make_shared<Agent>();
    const auto route = gateway->route;
    const auto skill = skillPresetId("scan", "1", QString(64, 'a'), "Read the text.");
    agent->catalog = {{"plan", "Plan"}, {"skill-routing", "Choose a skill"}, {skill, "Scan"}};
    const QByteArray png = QByteArray::fromHex("89504e470d0a1a0a0000000049454e44ae426082");
    QString owner, workspace, first, attachment, picture, defaultAgent, plan, routing, specific, withMaterial, interrupted;
    {
        HistoryStore store(location.directory);
        workspace = store.createWorkspace("group");
        owner = store.createConversation("original", workspace);
        auto seed = [&](QString key, QString mode = "direct", QString preset = {}, HistoryOutcome status = HistoryOutcome::Failed) {
            HistorySubmission input{owner, key, "prompt-" + key, "vllm", route.model, route.endpoint, {}, mode, preset};
            if (key == "file" || key == "agent-file") input.materials.append({"snapshot.md", "original bytes", true, route.endpoint});
            if (key == "image") input.image = HistoryImage{"saved.png", png, "image/png"};
            const auto entry = store.submit(input);
            if (key != "crash") require(store.finish(entry.runId, entry.attemptId, status, "result"), "Seed failure");
            return entry.runId;
        };
        seed("not sent", "direct", {}, HistoryOutcome::Completed);
        first = seed("text");
        attachment = seed("file", "direct", {}, HistoryOutcome::Cancelled);
        picture = seed("image");
        defaultAgent = seed("agent", "agent");
        plan = seed("plan", "agent", "plan");
        routing = seed("routing", "agent", "skill-routing");
        specific = seed("skill", "agent", skill);
        withMaterial = seed("agent-file", "agent");
        interrupted = seed("crash");
    }
    auto model = kernel.services().stage<GatewayPort>({gatewayKey}, gateway).value();
    require(model.publish().hasValue(), "Gateway unavailable");
    auto runtime = kernel.registerPlugin("session", [=](pr::Context context) {
        return activateSession(std::move(context), location, profile);
    }).value();
    auto instance = kernel.mount(runtime).value();
    auto service = [&] { return kernel.services().find<SessionPort>({sessionKey}).value(); };
    auto retry = [&] { return kernel.services().find<RetrySessionPort>({retrySessionKey}).value(); };
    SessionSnapshot view;
    std::unique_ptr<SessionSubscription> watch;
    auto command = [&](SessionCommand input) { wait(service().invoke([&](auto& session) { return session.command(input); })); };
    auto open = [&] {
        wait(instance.whenActiveAfter());
        until([&] { return kernel.services().find<RetrySessionPort>({retrySessionKey}).hasValue(); }, "Missing retry service");
        service().withService([&](auto& session) { watch = session.subscribe([&](const auto& state) { view = state; }); });
        command({SessionAction::Select, owner});
    };
    auto options = [&] {
        QVector<RetryOffer> offers;
        require(retry().withService([&](auto& service) { offers = service.retries(); }).hasValue(), "Cannot get offers");
        return offers;
    };
    auto offer = [&](const QString& run) {
        for (const auto& item : options()) if (item.runId == run) return item;
        return RetryOffer{};
    };
    auto submit = [&](const RetryOffer& item, const QString& key, ModelRoute selected) {
        return retry().invoke([&](auto& service) { return service.retry(item.token, key, selected); });
    };
    auto respond = [&] {
        gateway->respond("approved");
        until([&] { return !view.busy && view.turns.last().answer == "approved"; }, "Retry did not settle");
    };
    open();
    const auto reads = gateway->routeReads;
    require(options().size() == 4 && offer(first).model == route.model && !offer(interrupted).token.isEmpty(),
            "Wrong standalone options");
    const auto stale = offer(first);
    require(gateway->routeReads == reads, "Listing offers read gateway settings");
    command({SessionAction::Select, {}});
    command({SessionAction::Select, owner});
    wait(submit(stale, "stale-session", route), false);
    const auto moved = offer(first);
    command({SessionAction::Move, owner, {}});
    wait(submit(moved, "stale-workspace", route), false);
    command({SessionAction::Archive, owner});
    command({SessionAction::Select, owner});
    require(options().isEmpty(), "Archived session exposed a retry");
    command({SessionAction::Restore, owner});
    command({SessionAction::Select, owner});
    const auto text = offer(first);
    ++gateway->route.revision;
    wait(submit(text, "stale-revision", route), false);
    gateway->route.model = "other";
    wait(submit(text, "changed", gateway->route), false);
    gateway->route = route;
    gateway->route.endpoint = "http://127.0.0.1:8800/v1/chat/completions";
    wait(submit(text, "changed-endpoint", gateway->route), false);
    gateway->route = route;
    wait(submit(offer(picture), "image-disabled", route), false);
    require(gateway->requests.isEmpty(), "Invalid authority dispatched a model request");
    auto task = submit(text, "retry-1", route);
    wait(submit(text, "retry-1", route), false);
    wait(task);
    until([&] { return gateway->requests.size() == 1; }, "No retry request");
    require(gateway->requests.last().messages.size() == 1 && gateway->requests.last().messages.first().text == "prompt-text" &&
            !gateway->requests.last().summary && options().isEmpty(), "Retry leaked context or duplicated admission");
    // A provider may return a failure without details. The transcript must
    // still distinguish it from a completed turn for the retry action.
    gateway->reply.reject(pr::makeError(pr::ErrorCode::ConfigIo, ""));
    until([&] { return !view.busy && !view.turns.last().error.isEmpty(); }, "Retry failure not settled");
    const auto last = view.turns.last().runId;
    require(last != first && offer(first).token.isEmpty() && !offer(last).token.isEmpty(), "Not the latest attempt");
    wait(submit(text, "reused-ticket", route), false);
    wait(submit(offer(last), "retry-1", route), false);
    require(gateway->requests.size() == 1, "Duplicate confirmation issued another call");
    wait(submit(offer(last), "retry-2", route));
    respond();
    require(offer(last).token.isEmpty(), "Completed task still retryable");
    const auto file = offer(attachment);
    require(file.attachmentNames == QStringList{"snapshot.md"} && !file.image, "File grant metadata missing");
    wait(submit(file, "retry-file", route));
    require(gateway->requests.last().materials.size() == 1 && gateway->requests.last().materials.first().text == "original bytes" &&
            gateway->requests.last().messages.size() == 1, "Did not use exact saved document");
    respond();
    gateway->route.imageInputEnabled = true;
    const auto image = offer(picture);
    require(image.image && image.attachmentNames == QStringList{"saved.png"}, "Image metadata missing");
    wait(submit(image, "retry-image", gateway->route));
    require(gateway->requests.last().image && gateway->requests.last().image->bytes == png &&
            gateway->requests.last().messages.size() == 1 && gateway->requests.last().materials.isEmpty(), "Wrong image retry");
    respond();
    gateway->route = route;
    const auto crash = offer(interrupted);
    watch.reset();
    wait(instance.stop());
    instance = kernel.mount(runtime).value();
    open();
    wait(submit(crash, "stale-restart", route), false);
    wait(submit(offer(interrupted), "retry-crash", route));
    respond();
    require(options().isEmpty(), "A completed retry survived reopen");
    auto enhanced = kernel.services().stage<AgentPort>({agentKey}, agent).value();
    auto harness = kernel.services().stage<HarnessPort>({harnessKey}, std::make_shared<Harness>()).value();
    auto menu = kernel.services().stage<AgentPresetPort>({agentPresetsKey}, agent).value();
    require(enhanced.publish().hasValue() && harness.publish().hasValue() && menu.publish().hasValue(),
            "Unable to publish Agent services");
    until([&] { return options().size() == 5 && view.presets.size() == 3; }, "Agent retries missing");
    const auto originalDirectory = offer(routing);
    require(originalDirectory.skillChoices == QStringList{"scan@1 · Scan"} && offer(specific).presetId == skill,
            "Routing choices or specific skill ID missing");
    agent->catalog.last().label = "Changed";
    wait(submit(originalDirectory, "changed-directory", route), false);
    until([&] { return offer(routing).skillChoices == QStringList{"scan@1 · Changed"}; }, "Old routing directory remained");
    wait(submit(originalDirectory, "expired-directory", route), false);
    const auto oldSkill = offer(specific);
    agent->catalog.removeLast();
    wait(submit(oldSkill, "removed-skill", route), false);
    until([&] { return options().size() == 3 && offer(routing).token.isEmpty() && offer(specific).token.isEmpty(); },
          "Removed skills remained retryable");
    const auto previous = offer(defaultAgent);
    require(harness.retire().hasValue(), "Harness retirement failed");
    until([&] { return !view.agentAvailable && options().isEmpty(); }, "Offers survived provider retirement");
    wait(harness.whenUnused());
    require(harness.release().hasValue(), "Harness lease not released");
    auto updated = std::make_shared<Harness>();
    auto replacement = kernel.services().stage<HarnessPort>({harnessKey}, updated).value();
    require(replacement.publish().hasValue(), "Harness replacement failed");
    until([&] { return view.agentAvailable && options().size() == 3; }, "Provider restoration failed");
    wait(submit(previous, "stale-harness", route), false);
    const auto oldTool = offer(withMaterial);
    updated->materialGeneration.clear();
    wait(submit(oldTool, "stale-materials", route), false);
    until([&] { return offer(withMaterial).token.isEmpty(); }, "Disabled material tool still offered");
    updated->materialGeneration = "new-generation";
    until([&] { return !offer(withMaterial).token.isEmpty(); }, "Enabled material tool missing");
    wait(submit(oldTool, "stale-material-generation", route), false);
    require(agent->input.runId.isEmpty(), "A stale confirmation reached Agent");
    // 模拟重开后团队模式迟到。资料确认在菜单更新前取得，派发时仍须检查资料工具。
    const auto confirmed = offer(withMaterial);
    auto group = kernel.services().stage<TeamTextPort>({teamTextKey}, std::make_shared<Team>()).value();
    const auto teamVisible = [&] {
        return std::any_of(view.presets.cbegin(), view.presets.cend(),
                           [](const AgentPreset& preset) { return preset.id == teamTextPreset; });
    };
    require(group.publish().hasValue(), "Team mode unavailable");
    until(teamVisible, "Team mode missing after registration");
    require(!confirmed.token.isEmpty() && offer(withMaterial).token == confirmed.token,
            "Team registration invalidated the material retry");
    require(group.retire().hasValue(), "Team mode retirement failed");
    until([&] { return !teamVisible(); }, "Retired team mode remained");
    require(offer(withMaterial).token == confirmed.token, "Team retirement invalidated the material retry");
    wait(submit(confirmed, "retry-material", route));
    until([&] { return agent->input.runId == view.turns.last().runId; }, "Agent was not dispatched");
    const auto& snapshots = agent->input.snapshots;
    require(agent->input.prompt == "prompt-agent-file" && snapshots.size() == 1 && snapshots.first().bytes.isEmpty() &&
            snapshots.first().sha256 == QCryptographicHash::hash("original bytes", QCryptographicHash::Sha256).toHex() &&
            !agent->decision && options().isEmpty(), "Material leaked before new approval");
    agent->stream = {};
    agent->update = {};
    agent->done.reject(pr::makeError(pr::ErrorCode::ConfigIo, "Agent failure"));
    until([&] { return !view.busy; }, "Agent retry did not settle");
    require(!offer(view.turns.last().runId).token.isEmpty() && offer(withMaterial).token.isEmpty(),
            "Agent retry offered an old attempt");
    wait(submit(offer(plan), "retry-plan", route));
    until([&] { return agent->input.runId == view.turns.last().runId; }, "Plan not dispatched");
    require(agent->input.prompt == "prompt-plan" && agent->input.snapshots.isEmpty(), "Wrong plan task");
    auto planner = kernel.services().find<PlanningPort>({planningKey}).value();
    auto out = std::make_shared<PlanReply>();
    const auto calls = gateway->requests.size();
    auto job = planner.invoke([&](PlanningPort& port) { return port.plan(agent->input.runId, {}, out); });
    until([&] { return gateway->requests.size() == calls + 1; }, "Plan was not generated");
    gateway->respond(R"({"steps":[{"text":"Check"}]})");
    wait(job);
    agent->update({"plan.step.1", "plan_step", "Check"});
    agent->finish({"- [ ] Check", {}});
    until([&] { return !view.busy; }, "Plan did not settle");
    require(view.turns.last().answer == "- [ ] Check" && offer(plan).token.isEmpty(), "Plan result missing");
    watch.reset();
    wait(instance.stop());
    require(replacement.retire().hasValue() && menu.retire().hasValue() && enhanced.retire().hasValue(), "Agents not released");
    require(model.retire().hasValue(), "Gateway retirement failed");
    require(wait(kernel.close())->value().quiescent, "Kernel did not drain");
    HistoryStore store(location.directory);
    auto turns = store.turns(owner);
    auto taskFor = [&](const QString& run) {
        for (const auto& item : turns) if (item.runId == run) return item.taskId;
        return QString();
    };
    int attempts = 0;
    for (const auto& item : turns) if (item.taskId == taskFor(first)) ++attempts;
    require(attempts == 3 && taskFor(first) == taskFor(last), "Retry created a different task or extra run");
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { eligibility(); verify(); return 0; }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
