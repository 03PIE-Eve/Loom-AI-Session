#include "session_service.hpp"
#include <plugin_runtime/kernel.hpp>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QTemporaryDir>
#include <iostream>
#include <stdexcept>

namespace {
namespace pr = plugin_runtime;
using namespace loom_ai;
using namespace loom_ai::ports;

void require(bool check, const char* reason)
{
    if (!check) throw std::runtime_error(reason);
}

template<typename F> void until(F ready, const char* reason)
{
    QElapsedTimer time;
    time.start();
    while (!ready() && time.elapsed() < 6000) QCoreApplication::processEvents();
    require(ready(), reason);
}

template<typename T> auto wait(const pr::Task<T>& task, bool expectSuccess = true)
{
    until([&] { return task.isReady(); }, "Task timed out");
    auto result = task.tryResult();
    if (!result->hasValue() && expectSuccess) throw std::runtime_error(result->error().message);
    require(result->hasValue() == expectSuccess, "Unexpected success");
    return result;
}

class Gateway final : public GatewayPort {
public:
    ModelRoute route{QStringLiteral("fixture"), QStringLiteral("http://127.0.0.1:8000/v1/chat/completions"), false, false, 1};
    QVector<GatewayRequest> requests;
    std::function<void(QString)> stream;
    pr::Promise<GatewayReply> reply;

    ModelRoute current() const override { return route; }
    pr::Task<GatewayReply> generate(GatewayRequest request, std::function<void(QString)> delta) override
    {
        requests.append(std::move(request));
        stream = std::move(delta);
        reply = pr::Promise<GatewayReply>();
        return reply.task();
    }
    pr::Task<TokenBudget> measure(GatewayRequest) override
    {
        pr::Promise<TokenBudget> done;
        done.resolve(TokenBudget{20, 8192});
        return done.task();
    }
    void respond(QString text)
    {
        stream = {};
        reply.resolve(GatewayReply{std::move(text), 11, 6});
    }
};

class Files final : public WorkspaceFilesPort {
public:
    QString path;
    QByteArray data = "File contents", digest = QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex();
    int reads = 0;
    pr::Task<void> identify(QString directory, pr::CancellationToken, std::shared_ptr<WorkspaceRoot> output) override
    {
        path = directory;
        *output = {path, "verified-identity"};
        return pr::completedTask();
    }
    pr::Task<void> list(WorkspaceRoot, QString, pr::CancellationToken, std::shared_ptr<WorkspaceListing>) override
    {
        return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, "Unexpected directory listing"));
    }
    pr::Task<void> readText(WorkspaceRoot root, QString file, QByteArray expected, pr::CancellationToken,
                            std::shared_ptr<WorkspaceText> output) override
    {
        require(root.path == path && root.identity == "verified-identity" && file == "nested/file.txt" &&
                expected == digest, "Wrong file authorization");
        ++reads;
        *output = {data, digest};
        return pr::completedTask();
    }
};

class Strategy final : public CompactionPort {
public:
    bool hold = false;
    QVector<CompactionInput> requests;
    pr::Promise<void> done;
    pr::Task<void> prepare(CompactionInput input, std::shared_ptr<CompactionResult> output) override
    {
        requests.append(input);
        *output = {input.automatic ? "automatic" : "manual", input.turns.size() - (input.automatic ? 1 : 0), 20, 3, 1, 1};
        if (!hold) return pr::completedTask();
        done = pr::Promise<void>();
        return done.task();
    }
};

void verify()
{
    QTemporaryDir temp;
    require(temp.isValid(), "No temporary directory");
    const auto profile = temp.filePath("app");
    pr::Kernel kernel(std::make_shared<pr::qt::QtScheduler>());
    auto gateway = std::make_shared<Gateway>();
    auto runtime = kernel.registerPlugin("session", [profile](pr::Context root) {
        return activateSession(std::move(root), defaultHistoryLocation(profile, {"loom"}), profile);
    }).value();
    auto instance = kernel.mount(runtime).value();
    wait(instance.whenActiveAfter());
    auto lookup = [&] { return kernel.services().find<SessionPort>({sessionKey}); };
    require(!lookup().hasValue(), "Session published before gateway");
    auto provider = kernel.services().stage<GatewayPort>({gatewayKey}, gateway).value();
    require(provider.publish().hasValue(), "Gateway failed to publish");
    until([&] { return lookup().hasValue(); }, "Session did not activate");

    SessionSnapshot view;
    std::unique_ptr<SessionSubscription> observer;
    auto subscribe = [&] {
        const auto access = lookup().value().withService([&](SessionPort& session) {
            observer = session.subscribe([&](const SessionSnapshot& snapshot) { view = snapshot; });
        });
        require(access.hasValue() && observer, "Subscription failed");
    };
    auto command = [&](SessionCommand input, bool ok = true) {
        wait(lookup().value().invoke([&](SessionPort& session) { return session.command(input); }), ok);
    };
    auto submit = [&](SubmitIntent intent, bool ok = true) {
        wait(lookup().value().invoke([&](SessionPort& session) { return session.submit(intent); }), ok);
    };

    subscribe();
    require(view.sessions.isEmpty() && view.revision, "A new history must be empty after initialization");
    SubmitIntent first{{}, "id1", "你好", gateway->current()};
    ++gateway->route.revision;
    submit(first, false);
    require(view.sessions.isEmpty() && gateway->requests.isEmpty(), "Stale consent admitted");
    first.route = gateway->route;
    submit(first);
    until([&] { return gateway->requests.size() == 1; }, "Missing first send");
    require(view.sessions.size() == 1 && view.busy && view.turns.size() == 1 &&
            gateway->requests[0].messages.size() == 1, "First message or history duplicated");
    const auto id = view.selectedId;
    const auto run = view.turns.first().runId;
    submit(first);
    submit({{}, "id1", "changed", gateway->route}, false);
    require(gateway->requests.size() == 1, "Duplicate request started a second generation");
    gateway->stream("你");
    require(view.turns.first().answer == "你", "First delta not visible");
    observer.reset();
    gateway->stream("好");
    require(view.turns.first().answer == "你", "Retired observer received text");
    subscribe();
    require(view.turns.first().answer == "你好", "Reopened view lost active text");
    command({SessionAction::OpenHistory, {}, temp.filePath("other")}, false);
    gateway->respond("你好世界");
    until([&] { return !view.busy; }, "First turn did not settle");
    require(view.turns.first().answer == "你好世界", "Response not committed");
    submit(first);
    require(!view.busy && gateway->requests.size() == 1, "Replayed admission started inference");

    command({SessionAction::Rename, id, "one"});
    command({SessionAction::Pin, id});
    require(view.sessions.first().title == "one" && view.sessions.first().pinned, "Rename/pin missing");
    command({SessionAction::Search, {}, "missing"});
    require(view.sessions.isEmpty(), "Search retained non-match");
    command({SessionAction::Search, {}, "世界"});
    require(view.sessions.size() == 1, "Search missed answer");
    command({SessionAction::Search, {}, {}});
    command({SessionAction::CreateWorkspace, {}, "workspace"});
    require(view.workspaces.size() == 1, "Missing workspace");
    const auto workspace = view.workspaces.first().id;
    command({SessionAction::RenameWorkspace, workspace, "renamed"});
    command({SessionAction::Move, id, workspace});
    require(view.sessions.first().workspaceId == workspace && view.workspaces.first().name == "renamed", "Move failed");
    command({SessionAction::Branch, "wrong", run}, false);
    command({SessionAction::Branch, id, run});
    const auto branch = view.selectedId;
    require(id != branch && view.sessions.size() == 2 && view.turns.size() == 1, "Branch did not copy the turn");
    command({SessionAction::Archive, branch});
    submit({branch, "archived", "question", gateway->route}, false);
    command({SessionAction::Restore, branch});
    command({SessionAction::RemoveWorkspace, workspace});
    command({SessionAction::Select, id});
    const auto route = gateway->route;
    gateway->route.endpoint = "http://127.0.0.1:9000/v1/chat/completions";
    submit({id, "changed", "question", gateway->route}, false);
    require(gateway->requests.size() == 1, "Forwarded history to changed endpoint");
    gateway->route = route;
    submit({id, "id2", "more", route});
    until([&] { return gateway->requests.size() == 2; }, "Missing follow-up");
    const auto& messages = gateway->requests.last().messages;
    require(messages.size() == 3 && messages[0].text == "你好" && messages[1].text == "你好世界" &&
            messages[2].text == "more", "Incorrect conversation context");
    gateway->stream("partial");
    command({SessionAction::Select, branch});
    gateway->stream(" text");
    require(view.turns.size() == 1 && !view.busy, "Another conversation received active text");
    command({SessionAction::Select, id});
    const auto second = view.turns.last().runId;
    require(view.turns.last().answer == "partial text", "Lost stream after navigation");
    wait(lookup().value().invoke([&](SessionPort& session) { return session.cancel(second); }));
    require(gateway->requests.last().cancel.isCancellationRequested(), "Gateway did not receive stop");
    gateway->stream("late");
    gateway->respond("late");
    until([&] { return !view.busy; }, "Cancelled run did not settle");
    require(view.turns.last().cancelled && view.turns.last().answer == "partial text", "Late answer won");
    command({SessionAction::OpenHistory, {}, "relative"}, false);
    command({SessionAction::OpenHistory, {}, temp.filePath("other")});
    require(view.sessions.isEmpty() && view.selectedId.isEmpty(), "History switch exposed old data");
    submit({{}, "new", "another query", route});
    until([&] { return gateway->requests.size() == 3; }, "Missing alternate history request");
    observer.reset();
    auto stopping = instance.stop();
    until([&] { return gateway->requests.last().cancel.isCancellationRequested(); }, "Stop did not reach gateway");
    gateway->respond("after stop");
    wait(stopping);
    instance = kernel.mount(runtime).value();
    wait(instance.whenActiveAfter());
    until([&] { return lookup().hasValue(); }, "History not reopened");
    subscribe();
    require(view.sessions.size() == 1, "Cold start lost chosen history");
    command({SessionAction::Select, view.sessions.first().id});
    require(view.turns.size() == 1 && view.turns.first().cancelled &&
            gateway->requests.size() == 3, "Cold start triggered inference or lost cancellation");

    auto summaries = kernel.services().find<SessionSummaryPort>({sessionSummaryKey}).value();
    SummarySnapshot summary;
    std::unique_ptr<SessionSubscription> watch;
    require(summaries.withService([&](SessionSummaryPort& port) {
        watch = port.watch([&](const SummarySnapshot& state) { summary = state; });
    }).hasValue() && watch && !summary.available, "Missing summary observer without strategy");
    command({SessionAction::CreateWorkspace, {}, "Scoped workspace"});
    const auto scoped = view.selectedWorkspaceId;
    require(!scoped.isEmpty() && view.selectedId.isEmpty(), "CreateWorkspace must select a new pending conversation");
    command({SessionAction::Select, {}, "missing"}, false);
    command({SessionAction::Select, {}, scoped});
    command({SessionAction::SetWorkspaceRoot, scoped, temp.path()}, false);
    auto strategy = std::make_shared<Strategy>();
    auto files = std::make_shared<Files>();
    auto fileService = kernel.services().stage<WorkspaceFilesPort>({workspaceFilesKey}, files).value();
    auto compact = kernel.services().stage<CompactionPort>({compactionKey}, strategy).value();
    require(fileService.publish().hasValue() && compact.publish().hasValue(), "Optional services not published");
    until([&] { return summary.available; }, "Summary service did not hot-bind");
    command({SessionAction::SetWorkspaceRoot, scoped, temp.path()});
    require(view.workspaces.front().rootPath == temp.path() && view.workspaces.front().rootIdentity == "verified-identity",
            "Root scope not recorded");
    auto send = [&](const SubmitIntent& input) {
        auto count = gateway->requests.size();
        submit(input);
        until([&] { return gateway->requests.size() == count + 1; }, "Expected a direct generation");
        gateway->respond("Public answer");
        until([&] { return !view.busy; }, "Direct answer not committed");
    };
    send({{}, "s1", "First prompt", route});
    const auto sessionId = view.selectedId;
    const auto end = view.turns.last().runId;
    require(view.selectedWorkspaceId == scoped && summary.sessionId == sessionId, "Pending workspace not retained");
    auto preview = [&] {
        return summaries.invoke([&](SessionSummaryPort& port) { return port.preview(sessionId, end, route); });
    };
    wait(preview());
    require(summary.previewText == "manual" && summary.activeText.isEmpty() && !summary.previewId.isEmpty(),
            "Preview immediately active or missing");
    wait(summaries.invoke([&](SessionSummaryPort& port) { return port.apply(sessionId, "wrong"); }), false);
    wait(summaries.invoke([&](SessionSummaryPort& port) { return port.apply(sessionId, summary.previewId); }));
    require(summary.activeText == "manual" && summary.previewId.isEmpty(), "Preview did not commit");
    send({sessionId, "s2", "Second prompt", route});
    require(gateway->requests.last().messages.size() == 2 && gateway->requests.last().messages.first().text.contains("manual"),
            "Applied summary ignored");
    wait(summaries.invoke([&](SessionSummaryPort& port) { return port.restore(sessionId); }));
    require(summary.activeText.isEmpty(), "Active summary did not clear");
    SubmitIntent third{sessionId, "s3", "Third prompt", route};
    send(third);
    require(strategy->requests.size() == 2 && strategy->requests.last().automatic &&
            strategy->requests.last().turns.size() == 2 && strategy->requests.last().question == third.text &&
            gateway->requests.last().messages.size() == 4 && gateway->requests.last().messages[1].text == "Second prompt" &&
            summary.activeText == "automatic", "Automatic replacement or latest exchange lost");
    const auto count = gateway->requests.size();
    submit(third);
    require(strategy->requests.size() == 2 && gateway->requests.size() == count, "Replay repeated model work");
    strategy->hold = true;
    auto pending = lookup().value().invoke([&](SessionPort& port) {
        return port.submit({sessionId, "s4", "Fourth prompt", route});
    });
    until([&] { return strategy->requests.size() == 3; }, "No automatic preparation");
    wait(summaries.invoke([&](SessionSummaryPort& port) { return port.cancelPreview(sessionId); }));
    require(strategy->requests.last().cancel.isCancellationRequested(), "Preparation cancellation not forwarded");
    strategy->done.resolve();
    wait(pending, false);
    require(!summary.busy && view.turns.size() == 3 && summary.activeText == "automatic" &&
            gateway->requests.size() == count, "Cancelled preparation wrote a turn");
    require(compact.retire().hasValue(), "Strategy retirement failed");
    until([&] { return !summary.available; }, "Strategy retirement not observed");
    wait(preview(), false);
    wait(summaries.invoke([&](SessionSummaryPort& port) { return port.restore(sessionId); }));
    send({sessionId, "s4", "Fourth prompt", route});
    require(gateway->requests.last().messages.size() == 7, "Restored history unavailable after strategy removal");

    SubmitIntent file{sessionId, "file", "Review file", route};
    file.file = SessionFile{scoped, "wrong", "nested/file.txt", files->digest, route.endpoint, route.model};
    submit(file, false);
    file.file->rootIdentity = "verified-identity";
    file.file->relativeFile = "../file.txt";
    submit(file, false);
    require(!files->reads, "Unverified file read");
    file.file->relativeFile = "nested/file.txt";
    files->data = "changed";
    submit(file, false);
    files->data = "File contents";
    send(file);
    const auto& material = gateway->requests.last().materials;
    require(material.size() == 1 && material.front().text == files->data && material.front().name == "file.txt",
            "Verified material missing");
    gateway->route.imageInputEnabled = true;
    ++gateway->route.revision;
    SubmitIntent image{sessionId, "image", "Explain image", gateway->route};
    image.image = SessionImage{"sample.jpg", QByteArray::fromHex("ffd8ff01ffd9"), "image/jpeg", "changed", route.endpoint};
    submit(image, false);
    image.image->approvedModel = route.model;
    send(image);
    require(gateway->requests.last().image && gateway->requests.last().image->bytes == image.image->bytes &&
            gateway->requests.last().materials.isEmpty(), "Image missing or prior material resent");
    send({sessionId, "last", "Follow-up", gateway->route});
    require(!gateway->requests.last().image && gateway->requests.last().materials.isEmpty(), "Prior attachment resent");
    command({SessionAction::SetWorkspaceRoot, scoped, {}});
    require(view.workspaces.first().rootIdentity.isEmpty(), "Workspace root was not cleared");
    require(fileService.retire().hasValue(), "Files retirement failed");
    watch.reset();
    observer.reset();
    wait(instance.stop());
    require(provider.retire().hasValue(), "Cannot retire gateway");
    require(wait(kernel.close())->value().quiescent, "Kernel not drained");
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { verify(); return 0; }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
