#include "service_fixtures.hpp"

#include <QFile>
#include <QDir>

namespace {
using namespace fixtures;

const QByteArray secret = "private-source-ONLY";

class ReviewFiles final : public WorkspaceReviewPort, public WorkspaceFilesPort {
public:
    enum Mode { Good, UnsafePath, UnknownPath, BadLine, BadRoot, BadDigest, ExcessBytes,
                ExcessFiles, ExcessPreview, Failure, Partial, Dense };
    Mode mode = Good;
    int captures = 0, compares = 0, listings = 0, holdAt = 0;
    bool holdCompare = false;
    QString root;
    pr::Promise<void> gate;
    pr::CancellationToken token;
    Task identify(QString path, pr::CancellationToken, std::shared_ptr<WorkspaceRoot> out) override
    {
        *out = {root = path, "chosen"};
        return pr::completedTask();
    }
    Task list(WorkspaceRoot scope, QString path, pr::CancellationToken, std::shared_ptr<WorkspaceListing> out) override
    {
        ++listings;
        require(scope.path == root && scope.identity == "chosen" && path == "nested", "Foreign directory");
        out->entries.append({"private-name", false});
        return pr::completedTask();
    }
    Task readText(WorkspaceRoot, QString, QByteArray, pr::CancellationToken, std::shared_ptr<WorkspaceText>) override
    {
        throw std::runtime_error("Unexpected file read");
    }
    Task capture(WorkspaceRoot scope, QString dir, pr::CancellationToken stop,
                 std::shared_ptr<WorkspaceReviewSnapshot> out) override
    {
        require(scope.path == root && scope.identity == "chosen" && dir.isEmpty(), "Capture scope mismatch");
        ++captures;
        token = stop;
        out->root = scope;
        out->incomplete = mode == Partial;
        if (mode == BadRoot) out->root.identity = "other";
        if (mode == Failure) return pr::failedTask(pr::makeError(pr::ErrorCode::ConfigIo, secret.toStdString()));
        const auto content = mode == ExcessBytes ? QByteArray(256 * 1024, 'a') : secret + QByteArray::number(captures);
        const auto digest = QCryptographicHash::hash(content, QCryptographicHash::Sha256).toHex();
        out->files.append({"notes.txt", content, mode == BadDigest ? QByteArray(64, 'a') : digest});
        if (mode == ExcessFiles || mode == ExcessBytes)
            for (int i = 0; i < (mode == ExcessBytes ? 32 : 512); ++i)
                out->files.append({QString::number(i), content, digest});
        if (holdAt != captures) return pr::completedTask();
        gate = pr::Promise<void>();
        return gate.task();
    }
    Task compare(WorkspaceReviewSnapshot before, WorkspaceReviewSnapshot after, pr::CancellationToken stop,
                 std::shared_ptr<WorkspaceReviewReport> out) override
    {
        ++compares;
        token = stop;
        require(before.root.identity == after.root.identity && before.files.size() == 1 && after.files.size() == 1,
                "Expected the original pair");
        WorkspaceReviewChange change{"notes.txt", WorkspaceReviewKind::Modified, 1, 1,
            {{QString::fromUtf8(before.files.first().utf8), 1, 0},
             {QString::fromUtf8(after.files.first().utf8), 0, 1}}};
        if (mode == UnsafePath) change.relativeFile = "../escape";
        if (mode == UnknownPath) change.relativeFile = "not-captured.txt";
        if (mode == BadLine) change.lines.first().before = -1;
        if (mode == ExcessPreview) change.lines.first().text = QString(4 * 1024 * 1024, 'a');
        if (mode == Dense) change.lines.first().text = QString(2300 * 1024, 'a');
        out->changes.append(change);
        if (!holdCompare) return pr::completedTask();
        gate = pr::Promise<void>();
        return gate.task();
    }
};

void verify()
{
    QTemporaryDir tmp;
    require(tmp.isValid(), "No temporary directory");
    const auto profile = tmp.filePath("profile");
    const auto location = defaultHistoryLocation(profile, {"app"});
    pr::Kernel kernel(std::make_shared<pr::qt::QtScheduler>());
    auto gateway = std::make_shared<Gateway>();
    auto files = std::make_shared<ReviewFiles>();
    auto model = kernel.services().stage<GatewayPort>({gatewayKey}, gateway).value();
    auto folders = kernel.services().stage<WorkspaceFilesPort>({workspaceFilesKey}, files).value();
    auto reviews = kernel.services().stage<WorkspaceReviewPort>({workspaceReviewKey}, files).value();
    require(model.publish().hasValue() && folders.publish().hasValue(), "Missing base providers");
    auto runtime = kernel.registerPlugin("session", [profile, location](pr::Context root) {
        return activateSession(std::move(root), location, profile);
    }).value();
    auto instance = kernel.mount(runtime).value();
    auto service = [&] { return kernel.services().find<SessionPort>({sessionKey}).value(); };
    auto review = [&] { return kernel.services().find<WorkspaceReviewSessionPort>({workspaceReviewSessionKey}).value(); };
    SessionSnapshot view;
    std::unique_ptr<SessionSubscription> watcher;
    auto open = [&] {
        wait(instance.whenActiveAfter());
        until([&] { return kernel.services().find<WorkspaceReviewSessionPort>({workspaceReviewSessionKey}).hasValue(); },
              "Review session unavailable");
        service().withService([&](auto& port) { watcher = port.subscribe([&](const auto& value) { view = value; }); });
    };
    auto generation = [&] {
        QString value;
        require(review().withService([&](auto& port) { value = port.reviewGeneration(); }).hasValue(), "Missing review port");
        return value;
    };
    auto entries = [&] {
        QVector<WorkspaceReviewInfo> result;
        review().withService([&](auto& port) { result = port.reviews(view.selectedId); });
        return result;
    };
    auto command = [&](SessionCommand c) { wait(service().invoke([&](auto& port) { return port.command(c); })); };
    auto preview = [&](WorkspaceReviewInfo info, bool ok = true) {
        auto output = std::make_shared<WorkspaceReviewReport>();
        wait(review().invoke([&](auto& port) { return port.previewReview(info, output); }), ok);
        return *output;
    };
    open();
    require(generation().isEmpty(), "Permission without Files");
    command({SessionAction::CreateWorkspace, {}, "chosen group"});
    const auto workspace = view.selectedWorkspaceId;
    command({SessionAction::SetWorkspaceRoot, workspace, tmp.path()});
    require(reviews.publish().hasValue(), "Failed to publish review");
    until([&] { return !generation().isEmpty(); }, "Review not bound");
    const auto firstGeneration = generation();
    WorkspaceReviewGrant grant{workspace, "chosen", firstGeneration};
    int serial = 0;
    auto question = [&] { return SubmitIntent{view.selectedId, QString::number(++serial), "Question", gateway->route, workspace}; };
    auto start = [&](SubmitIntent input, bool ok = true, QVector<DirectoryReference> references = {},
                     pr::CancellationToken token = {}) {
        wait(review().invoke([&](auto& port) { return port.submitWithReview(input, grant, references, token); }), ok);
    };
    auto sent = [&] {
        until([&] { return bool(gateway->stream); }, "Missing model request");
        const auto& req = gateway->requests.last();
        require(req.materials.isEmpty() && req.materialIds.isEmpty() && !req.image, "Capture became attachment");
        for (const auto& message : req.messages)
            require(!message.text.contains(secret) && !message.text.contains(tmp.path()) && !message.text.contains("notes.txt"),
                    "Capture entered messages");
    };
    auto idle = [&] { until([&] { return !view.busy; }, "Turn failed to settle"); };
    auto answer = [&] { sent(); gateway->respond("answer"); idle(); };
    auto cancel = [&] { wait(service().invoke([&](auto& port) { return port.cancel(view.turns.last().runId); })); };
    auto unavailable = [&] {
        const auto item = entries().last();
        require(item.runId == view.turns.last().runId && !item.previewAvailable &&
                item.metadata == R"({"files":[],"state":"unavailable"})", "Unverified review survived");
        preview(item, false);
    };

    grant.rootIdentity = "old";
    start(question(), false);
    grant.rootIdentity = "chosen";
    auto special = question();
    special.agent = true;
    special.presetId = "plan";
    start(special, false);
    special.presetId.clear();
    special.search = SessionSearch{workspace, "chosen", {}};
    start(special, false);
    pr::CancellationSource cancelled;
    cancelled.requestCancel();
    start(question(), false, {}, cancelled.token());
    require(!files->captures && gateway->requests.isEmpty(), "Failed admission had side effects");

    files->mode = ReviewFiles::Partial;
    auto initial = question();
    initial.text = "Question @nested/";
    files->holdAt = 1;
    start(initial, true, {{workspace, "chosen", "nested"}});
    const auto conversation = view.selectedId;
    until([&] { return files->captures == 1; }, "No baseline");
    require(files->listings == 1 && !conversation.isEmpty() && gateway->requests.isEmpty() && entries().isEmpty(),
            "Baseline, directory, or publication order incorrect");
    files->gate.resolve();
    answer();
    require(files->captures == 2 && files->compares == 1 && entries().size() == 1, "Missing review");
    auto first = entries().first();
    require(first.previewAvailable && first.metadata.contains("partial") && first.metadata.contains("startedAtUtcMs") &&
            first.metadata.contains("notes.txt") && !first.metadata.contains(secret), "Metadata projection invalid");
    require(preview(first).changes.first().lines.first().text.contains(secret), "Missing local preview");
    for (auto member : {&WorkspaceReviewInfo::historyId, &WorkspaceReviewInfo::sessionId,
                        &WorkspaceReviewInfo::runId, &WorkspaceReviewInfo::metadata}) {
        auto forged = first;
        forged.*member += "other";
        preview(forged, false);
    }
    command({SessionAction::Select, {}});
    preview(first, false);
    command({SessionAction::Select, conversation});
    preview(first);
    files->mode = ReviewFiles::Good;
    wait(service().invoke([&](auto& port) { return port.submit(question()); }));
    answer();
    require(files->captures == 2 && entries().size() == 1, "Permission reused on ordinary turn");

    auto strategy = std::make_shared<Strategy>();
    auto compression = kernel.services().stage<CompactionPort>({compactionKey}, strategy).value();
    require(compression.publish().hasValue(), "Failed to install compaction");
    auto policy = kernel.services().find<AutoCompactionSessionPort>({autoCompactionSessionKey}).value();
    AutoCompactionState state;
    until([&] {
        policy.withService([&](auto& port) { state = port.autoCompaction(gateway->route); });
        return state.supported;
    }, "Compression not ready");
    wait(policy.invoke([&](auto& port) { return port.setAutoCompaction(state.historyId, gateway->route, true); }));
    start(question());
    answer();
    require(strategy->requests.isEmpty() && entries().last().previewAvailable &&
            entries().last().metadata.contains("complete"), "Review invoked automatic compression");
    wait(policy.invoke([&](auto& port) { return port.setAutoCompaction(state.historyId, gateway->route, false); }));

    for (auto mode : {ReviewFiles::BadRoot, ReviewFiles::BadDigest, ReviewFiles::ExcessBytes, ReviewFiles::ExcessFiles,
                      ReviewFiles::Failure, ReviewFiles::UnsafePath, ReviewFiles::UnknownPath,
                      ReviewFiles::BadLine, ReviewFiles::ExcessPreview}) {
        files->mode = mode;
        start(question());
        answer();
        require(view.turns.last().answer == "answer", "Review failure discarded model result");
        unavailable();
    }
    files->mode = ReviewFiles::Good;
    const auto sends = gateway->requests.size();
    files->holdAt = files->captures + 1;
    start(question());
    until([&] { return files->captures == files->holdAt; }, "No held baseline");
    cancel();
    require(files->token.isCancellationRequested(), "Baseline provider not stopped");
    files->gate.resolve();
    idle();
    require(view.turns.last().cancelled && gateway->requests.size() == sends, "Stopped turn reached model");
    unavailable();

    auto retry = kernel.services().find<RetrySessionPort>({retrySessionKey}).value();
    QVector<RetryOffer> offers;
    retry.withService([&](auto& port) { offers = port.retries(); });
    require(offers.size() == 1, "Missing ordinary retry");
    const auto count = files->captures;
    wait(retry.invoke([&](auto& port) { return port.retry(offers.first().token, "retry", gateway->route); }));
    answer();
    require(files->captures == count && entries().last().runId != view.turns.last().runId, "Retry reused review");

    files->holdCompare = true;
    const auto comparisons = files->compares;
    start(question());
    sent();
    gateway->respond("keep this");
    until([&] { return files->compares == comparisons + 1; }, "Compare was not held");
    cancel();
    require(files->token.isCancellationRequested(), "Compare not cancelled");
    files->gate.resolve();
    idle();
    require(view.turns.last().answer == "keep this" && !view.turns.last().cancelled, "Finished answer lost");
    unavailable();
    files->holdCompare = false;

    files->holdAt = files->captures + 2;
    start(question());
    sent();
    gateway->respond("withdrawn");
    until([&] { return files->captures == files->holdAt; }, "Missing final capture");
    command({SessionAction::SetWorkspaceRoot, workspace, {}});
    require(files->token.isCancellationRequested(), "Root withdrawal not observed");
    files->gate.resolve();
    idle();
    require(view.turns.last().answer == "withdrawn", "Root withdrawal discarded completed answer");
    unavailable();
    start(question(), false);
    command({SessionAction::SetWorkspaceRoot, workspace, tmp.path()});

    files->holdAt = files->captures + 1;
    start(question());
    until([&] { return files->captures == files->holdAt; }, "No retiring baseline");
    require(reviews.retire().hasValue(), "Retirement failed");
    until([&] { return files->token.isCancellationRequested(); }, "Provider cancellation did not drain");
    files->gate.resolve();
    answer();
    unavailable();
    wait(reviews.whenUnused());
    require(reviews.release().hasValue(), "Provider not released");
    auto next = kernel.services().stage<WorkspaceReviewPort>({workspaceReviewKey}, files).value();
    require(next.publish().hasValue(), "No new review provider");
    until([&] { return !generation().isEmpty() && generation() != firstGeneration; }, "Generation reused");
    start(question(), false);
    grant.generation = generation();

    auto agent = std::make_shared<Agent>();
    auto engine = kernel.services().stage<AgentPort>({agentKey}, agent).value();
    auto harness = kernel.services().stage<HarnessPort>({harnessKey}, std::make_shared<Harness>()).value();
    require(engine.publish().hasValue() && harness.publish().hasValue(), "Agent unavailable");
    until([&] { return view.agentAvailable; }, "Agent not bound");
    auto enhanced = question();
    enhanced.agent = true;
    start(enhanced);
    until([&] { return !agent->input.runId.isEmpty(); }, "Agent not dispatched");
    require(agent->input.snapshots.isEmpty() && agent->input.materialIds.isEmpty() &&
            !agent->input.prompt.contains(secret), "Review snapshot sent to Agent");
    agent->update({"fake", "workspace_review", "forged"});
    agent->update({"fake2", "workspace_review_requested", "forged"});
    auto bridge = kernel.services().find<ModelPort>({modelKey}).value();
    auto output = std::make_shared<ModelReply>();
    auto pending = bridge.invoke([&](auto& port) {
        return port.generate({agent->input.runId, {}, {}, {}, agent->input.cancel}, agent->stream, output);
    });
    sent();
    gateway->respond("verified");
    wait(pending);
    agent->finish({output->text, {}});
    idle();
    require(view.turns.last().answer == "verified" && entries().last().previewAvailable, "Agent review failed");
    for (const auto& event : view.turns.last().events)
        require(event.text != "forged" && !event.kind.startsWith("workspace_review"), "Agent forged a review");

    files->mode = ReviewFiles::Dense;
    start(question());
    answer();
    auto previous = entries().last();
    require(previous.previewAvailable, "Large preview not cached");
    start(question());
    answer();
    preview(previous, false);
    require(entries().last().previewAvailable, "Cache admitted no replacement");
    const auto saved = entries();
    watcher.reset();
    wait(instance.stop());
    {
        HistoryStore history(location.directory);
        int requested = 0, completed = 0;
        for (const auto& event : history.eventsAfter(conversation, 0)) {
            requested += event.kind == "workspace_review_requested";
            completed += event.kind == "workspace_review";
            require(!event.text.contains(secret) && !event.text.contains("forged") &&
                    !event.text.contains(tmp.path()), "Capture reached history");
        }
        require(requested == saved.size() && completed == requested, "Event pair mismatch");
    }
    for (const auto& name : QDir(location.directory).entryList(QDir::Files)) {
        QFile file(QDir(location.directory).filePath(name));
        require(file.open(QIODevice::ReadOnly) && !file.readAll().contains(secret), "Capture persisted");
    }
    const auto captures = files->captures;
    instance = kernel.mount(runtime).value();
    open();
    command({SessionAction::Select, conversation});
    require(entries().size() == saved.size() && entries().first().metadata == first.metadata &&
            !entries().last().previewAvailable && files->captures == captures, "Cold read recaptured files");
    preview(saved.last(), false);
    watcher.reset();
    wait(instance.stop());
    require(wait(kernel.close())->value().quiescent, "Retirement stalled");
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { verify(); return 0; }
    catch (const std::exception& ex) { std::cerr << ex.what() << '\n'; return 1; }
}
