#include "service_fixtures.hpp"
#include <QFile>
#include <QLockFile>
#include <QJsonDocument>

namespace {
using namespace fixtures;

struct Measured final : MeasuredCompactionPort {
    int calls = 0;
    CompactionInput input;
    MeasureQuestion measure;
    std::shared_ptr<CompactionResult> output;
    pr::Promise<void> done;
    Task prepareMeasured(CompactionInput request, MeasureQuestion question,
                         std::shared_ptr<CompactionResult> result) override
    {
        ++calls;
        input = std::move(request);
        measure = std::move(question);
        output = std::move(result);
        done = pr::Promise<void>();
        return done.task();
    }
    Task probe(int prefix = 0, QString summary = {}, bool minimum = false) const
    {
        return measure(prefix, summary, minimum, input.cancel, std::make_shared<TokenBudget>());
    }
};

void verify()
{
    QTemporaryDir temp;
    require(temp.isValid(), "Missing test directory");
    const auto profile = temp.filePath("app");
    pr::Kernel kernel(std::make_shared<pr::qt::QtScheduler>());
    auto gateway = std::make_shared<Gateway>();
    auto model = kernel.services().stage<GatewayPort>({gatewayKey}, gateway).value();
    require(model.publish().hasValue(), "Gateway unavailable");
    auto runtime = kernel.registerPlugin("session", [profile](pr::Context root) {
        return activateSession(std::move(root), defaultHistoryLocation(profile, {"app"}), profile);
    }).value();
    auto instance = kernel.mount(runtime).value();
    auto policy = [&] { return kernel.services().find<AutoCompactionSessionPort>({autoCompactionSessionKey}).value(); };
    auto service = [&] { return kernel.services().find<SessionPort>({sessionKey}).value(); };
    auto summary = [&] { return kernel.services().find<SessionSummaryPort>({sessionSummaryKey}).value(); };
    auto title = [&] { return kernel.services().find<TitleSessionPort>({titleSessionKey}).value(); };
    auto state = [&](ModelRoute route) {
        AutoCompactionState scope;
        require(policy().withService([&](auto& port) { scope = port.autoCompaction(route); }).hasValue(), "Policy unavailable");
        return scope;
    };
    auto set = [&](QString history, ModelRoute route, bool enabled, bool ok = true) {
        wait(policy().invoke([&](auto& port) { return port.setAutoCompaction(history, route, enabled); }), ok);
    };
    SessionSnapshot view;
    SummarySnapshot summaries;
    std::unique_ptr<SessionSubscription> watcher, changes;
    auto open = [&] {
        wait(instance.whenActiveAfter());
        until([&] { return kernel.services().find<AutoCompactionSessionPort>({autoCompactionSessionKey}).hasValue(); },
              "Policy missing");
        service().withService([&](auto& port) { watcher = port.subscribe([&](const auto& input) { view = input; }); });
        summary().withService([&](auto& port) { changes = port.watch([&](const auto& input) { summaries = input; }); });
    };
    auto close = [&] {
        watcher.reset();
        changes.reset();
        wait(instance.stop());
    };
    auto command = [&](SessionCommand input) {
        wait(service().invoke([&](auto& port) { return port.command(input); }));
    };
    auto submit = [&](SubmitIntent input) {
        return service().invoke([&](auto& port) { return port.submit(input); });
    };
    auto answer = [&] {
        require(view.busy, "Missing run");
        gateway->respond("answer " + view.turns.last().prompt);
        until([&] { return !view.busy; }, "Run not settled");
    };
    open();
    gateway->route.imageInputEnabled = true;
    const auto route = gateway->route;
    const auto history = state(route).historyId;
    require(!history.isEmpty() && !state(route).supported && !state(route).enabled, "Strategy missing");
    set(history, route, true, false);
    auto legacy = std::make_shared<Strategy>();
    auto provider = kernel.services().stage<CompactionPort>({compactionKey}, legacy).value();
    require(provider.publish().hasValue(), "Legacy strategy unavailable");
    until([&] { return summaries.available && state(route).supported; }, "Legacy strategy did not bind");
    require(!state(route).enabled, "Opt-in was bypassed");
    for (int i = 0; i < 3; ++i) {
        const auto key = QString("legacy-%1").arg(i);
        wait(submit({view.selectedId, key, key, route}));
        answer();
    }
    require(legacy->requests.isEmpty(), "Legacy strategy ran without consent");
    set(history, route, true);
    wait(submit({view.selectedId, "legacy-opt-in", "summarize", route}));
    answer();
    require(legacy->requests.size() == 1 && summaries.activeText == "automatic", "Legacy opt-in failed");
    wait(summary().invoke([&](auto& port) { return port.restore(view.selectedId); }));
    SubmitIntent document{view.selectedId, "legacy-file", "question", route};
    document.document = SessionDocument{"prior.md", "old attachment", route.model, route.endpoint};
    wait(submit(document));
    answer();
    require(legacy->requests.size() == 1, "Legacy policy received a document");
    const auto firstDirectory = defaultHistoryLocation(profile, {"app"}).directory;
    wait(title().invoke([](auto& port) { return port.setAutoTitle(true); }));
    auto titles = [&] {
        bool result = false;
        title().withService([&](auto& port) { result = port.autoTitle(); });
        return result;
    };
    command({SessionAction::OpenHistory, {}, temp.filePath("alternate")});
    const auto alternate = state(route).historyId;
    require(alternate != history && !state(route).enabled, "Permission leaked across histories");
    set(history, route, true, false);
    set(alternate, route, true);
    command({SessionAction::OpenHistory, {}, firstDirectory});
    require(state(route).enabled && state(route).historyId == history && titles(), "Another history lost its setting");
    close();
    instance = kernel.mount(runtime).value();
    open();
    until([&] { return state(route).supported; }, "Strategy not restored");
    require(titles() && state(route).enabled, "Title and compaction settings did not survive restart together");
    const auto profileFile = profile + "/loom-ai-session.json";
    {
        QFile file(profileFile);
        require(file.open(QIODevice::ReadOnly), "Missing policy file");
        const auto data = QJsonDocument::fromJson(file.readAll()).object().value("autoCompaction").toObject();
        require(data.size() == 2 && data.value(history).toObject() ==
                QJsonObject{{"model", route.model}, {"endpoint", route.endpoint}}, "Incorrect stored scope");
    }
    wait(title().invoke([](auto& port) { return port.setAutoTitle(false); }));
    auto stale = route;
    stale.hasCredential = true;
    require(state(stale).historyId.isEmpty(), "Stale credentials accepted for status");
    set(history, stale, false, false);
    require(state(route).enabled, "A stale revoke changed policy");
    gateway->route.model = "other";
    require(!state(gateway->route).enabled, "Grant switched to another model");
    gateway->route = route;
    require(!state(route).enabled, "A -> B -> A revived compaction");
    set(history, route, true);
    {
        QLockFile lock(profileFile + ".lock");
        require(lock.tryLock(), "Missing policy write lock");
        set(history, route, false, false);
        require(!state(route).enabled, "A failed write kept the grant active");
    }
    close();
    instance = kernel.mount(runtime).value();
    open();
    until([&] { return state(route).supported; }, "Strategy not restored after contention");
    require(!state(route).enabled, "Pending revocation did not persist on shutdown");
    set(history, route, true);
    ++gateway->route.revision;
    require(!state(gateway->route).enabled, "Changed route revision retained permission");
    set(history, route, true, false);
    for (const auto url : {"http://127.0.0.1:8000/chat/completions", "https://example.org/v1/chat/completions",
                           "http://localhost/v1/chat/completions?q=x"}) {
        gateway->route.endpoint = url;
        require(!state(gateway->route).supported, "Allowed a non-standard route");
        set(history, gateway->route, true, false);
    }
    gateway->route = route;
    set(history, route, true);
    require(provider.retire().hasValue(), "Unable to disable strategy");
    until([&] { return !summaries.available; }, "Retired strategy remained available");
    require(state(route).enabled && !state(route).supported, "Stored permission must remain revocable");
    set(history, route, false);
    auto measured = std::make_shared<Measured>();
    auto metered = kernel.services().stage<MeasuredCompactionPort>({measuredCompactionKey}, measured).value();
    require(metered.publish().hasValue(), "Measured strategy unavailable");
    until([&] { return state(route).supported; }, "Measured strategy did not bind");
    require(!state(route).enabled, "Retired strategy revived permission");
    {
        QLockFile lock(profileFile + ".lock");
        require(lock.tryLock(), "Unable to test policy contention");
        set(history, route, true, false);
        require(!state(route).enabled, "Permission granted when write failed");
    }
    set(history, route, true);
    auto start = [&](SubmitIntent input) {
        const auto before = measured->calls;
        auto job = submit(input);
        until([&] { return measured->calls == before + 1 || job.isReady(); }, "Measured strategy not invoked");
        require(measured->calls == before + 1 && measured->input.automatic &&
                measured->input.question == input.text && summaries.busy, "Preparation lost the approved current question");
        return job;
    };
    auto complete = [&](Task job, bool ok = true) {
        measured->done.resolve();
        wait(job, ok);
        require(!summaries.busy, "Preparation remained active");
    };
    auto sameRequest = [&] {
        const auto& sent = gateway->requests.last();
        const auto& probe = gateway->measurements.last();
        require(probe.route.revision == sent.route.revision && sent.route.endpoint == probe.route.endpoint &&
                sent.route.model == probe.route.model && probe.messages.size() == sent.messages.size() &&
                sent.materials.size() == probe.materials.size() && bool(sent.image) == bool(probe.image),
                "Measurement and send have different scopes");
        for (int i = 0; i < sent.messages.size(); ++i)
            require(sent.messages[i].role == probe.messages[i].role && sent.messages[i].text == probe.messages[i].text,
                    "Measurement and send differ");
        if (sent.image) require(sent.image->bytes == probe.image->bytes, "Image drift");
        if (!sent.materials.isEmpty()) require(sent.materials.first().text == probe.materials.first().text, "Document drift");
    };
    SubmitIntent first{{}, "new", "first question", route};
    const auto png = QByteArray::fromHex("89504e470d0a1a0a0000000049454e44ae426082");
    first.image = SessionImage{"test.png", png, "image/png", route.model, route.endpoint};
    auto firstJob = start(first);
    require(measured->input.turns.isEmpty(), "First turn has history");
    wait(measured->probe());
    require(gateway->measurements.last().image && gateway->measurements.last().image->bytes == png,
            "Initial image missing from measurement");
    complete(firstJob);
    sameRequest();
    answer();
    wait(measured->probe(), false);
    wait(submit(first));
    require(measured->calls == 1 && gateway->measurements.size() == 1, "First request was measured twice");
    const auto conversation = view.selectedId;
    SubmitIntent second{conversation, "two", "second question", route};
    second.historyApproval = view.historyApproval;
    auto secondJob = start(second);
    require(measured->input.turns.size() == 1 && !second.historyApproval.isEmpty(), "One turn was not measured");
    wait(measured->probe());
    require(!gateway->measurements.last().image && gateway->measurements.last().messages.size() == 3,
            "Prior image bytes escaped");
    complete(secondJob);
    sameRequest();
    answer();
    SubmitIntent third{conversation, "three", "third question", route};
    third.document = SessionDocument{"current.txt", "current bytes", route.model, route.endpoint};
    third.historyApproval = view.historyApproval;
    auto thirdJob = start(third);
    require(measured->input.turns.size() == 2 && measured->input.turns.last().answer == "answer second question",
            "Approved attached history text missing");
    wait(measured->probe());
    require(gateway->measurements.last().materials.first().text == "current bytes", "Document not measured");
    wait(measured->probe(1, "invalid", true), false);
    wait(measured->probe(2, "invalid"), false);
    wait(measured->probe(0, {}, true));
    const auto& minimum = gateway->measurements.last();
    require(minimum.messages.size() == 3 && minimum.messages.first().text == second.text &&
            minimum.messages.last().text == third.text && minimum.materials.first().text == "current bytes",
            "Minimum probe dropped the latest turn or added history");
    wait(measured->probe(1, "new summary"));
    *measured->output = {"new summary", 1, 40, 20, 1, 1};
    complete(thirdJob);
    sameRequest();
    answer();
    require(summaries.activeText == "new summary" && gateway->requests.last().messages.size() == 4,
            "Approved history summary did not commit");
    SubmitIntent only{conversation, "only", "standalone", route};
    only.currentOnly = true;
    auto single = start(only);
    require(measured->input.turns.isEmpty() && measured->input.activeText.isEmpty(), "Only-current consent ignored");
    wait(measured->probe());
    complete(single);
    sameRequest();
    require(gateway->requests.last().messages.size() == 1 && gateway->requests.last().materials.isEmpty(),
            "Prior attachments added to current-only message");
    answer();
    SubmitIntent next{conversation, "next", "continuation", route};
    next.historyApproval = third.historyApproval;
    wait(submit(next), false);
    next.historyApproval = view.historyApproval;
    const int committed = view.turns.size();
    const auto calls = gateway->requests.size();
    auto mismatch = start(next);
    require(measured->input.covered == 1 && measured->input.activeText == "new summary", "Lost prior prefix");
    wait(measured->probe(1, "new summary"));
    wait(measured->probe(2, "candidate"));
    *measured->output = {"not measured", 2, 40, 20, 1, 1};
    complete(mismatch, false);
    auto cancelled = start(next);
    gateway->holdMeasure = true;
    auto inFlight = measured->probe(1, "new summary");
    until([&] { return !gateway->measured.task().isReady(); }, "Probe not started");
    set(history, route, false);
    require(measured->input.cancel.isCancellationRequested() && gateway->measurements.last().cancel.isCancellationRequested(),
            "Policy revocation did not cancel preparation");
    set(history, route, true);
    gateway->holdMeasure = false;
    gateway->measured.resolve(TokenBudget{20, 8192});
    wait(inFlight, false);
    wait(measured->probe(1, "new summary"), false);
    complete(cancelled, false);
    auto revoked = start(next);
    wait(measured->probe(1, "new summary"));
    wait(measured->probe(2, "candidate"));
    *measured->output = {"candidate", 2, 40, 20, 1, 1};
    measured->done.resolve();
    set(history, route, false);
    wait(revoked, false);
    require(summaries.activeText == "new summary" && view.turns.size() == committed &&
            gateway->requests.size() == calls, "Revoked preparation committed a summary or a run");
    set(history, route, true);
    auto expired = start(next);
    wait(measured->probe(1, "new summary"));
    gateway->route.model = "changed";
    complete(expired, false);
    gateway->route = route;
    require(!state(route).enabled && view.turns.size() == committed, "Route change revived old authorization");
    set(history, route, true);
    // A failed direct turn creates a retry offer. Retrying the same task
    // must not ask the compaction strategy to measure new history.
    auto failed = start(next);
    wait(measured->probe(1, "new summary"));
    complete(failed);
    gateway->reply.reject(pr::makeError(pr::ErrorCode::ConfigIo, "failed"));
    until([&] { return !view.busy; }, "Failed request did not settle");
    const auto beforeRetry = measured->calls;
    auto retries = kernel.services().find<RetrySessionPort>({retrySessionKey}).value();
    wait(retries.invoke([&](auto& port) {
        require(port.retries().size() == 1, "Original task missing");
        return port.retry(port.retries().first().token, "retry", route);
    }));
    require(measured->calls == beforeRetry && gateway->requests.last().messages.size() == 1,
            "Retry included new context or performed an extra measurement");
    answer();
    auto agent = std::make_shared<Agent>();
    auto engine = kernel.services().stage<AgentPort>({agentKey}, agent).value();
    auto harness = kernel.services().stage<HarnessPort>({harnessKey}, std::make_shared<Harness>()).value();
    require(engine.publish().hasValue() && harness.publish().hasValue(), "Missing agent providers");
    until([&] { return view.agentAvailable; }, "Agent not bound");
    SubmitIntent enhanced{{}, "agent", "analysis", route};
    enhanced.agent = true;
    wait(submit(enhanced));
    until([&] { return !agent->input.runId.isEmpty(); }, "Agent did not receive request");
    require(measured->calls == beforeRetry, "Agent triggered automatic compaction");
    agent->done.reject(pr::makeError(pr::ErrorCode::ConfigIo, "failed"));
    until([&] { return !view.busy; }, "Agent did not settle");
    command({SessionAction::Select, conversation});
    next.submissionId = "unload";
    next.historyApproval = view.historyApproval;
    auto unloading = start(next);
    wait(measured->probe(1, "new summary"));
    require(metered.retire().hasValue(), "Strategy retirement failed");
    complete(unloading, false);
    until([&] { return !state(route).supported; }, "Retired strategy remained available");
    require(summaries.activeText == "new summary" && state(route).enabled, "Strategy retirement changed settings");
    set(history, route, false);
    close();
    require(engine.retire().hasValue() && harness.retire().hasValue() && model.retire().hasValue(),
            "Bindings not released");
    require(wait(kernel.close())->value().quiescent, "Kernel did not drain");
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { verify(); return 0; }
    catch (const std::exception& ex) { std::cerr << ex.what() << '\n'; return 1; }
}
