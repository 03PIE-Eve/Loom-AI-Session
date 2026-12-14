#include "service_fixtures.hpp"

namespace {
using namespace fixtures;

class Folders final : public WorkspaceFilesPort {
public:
    WorkspaceRoot expected;
    QStringList listed;
    int reads = 0;
    bool hold = false;
    pr::CancellationToken cancel;
    pr::Promise<void> pending;
    QByteArray bytes = "approved text";
    QByteArray digest = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();

    Task identify(QString path, pr::CancellationToken, std::shared_ptr<WorkspaceRoot> output) override
    {
        expected = {path, "root"};
        *output = expected;
        return pr::completedTask();
    }
    Task list(WorkspaceRoot root, QString path, pr::CancellationToken token, std::shared_ptr<WorkspaceListing> output) override
    {
        require(root.path == expected.path && root.identity == expected.identity, "Unexpected root");
        listed.append(path);
        cancel = token;
        output->entries.append({"private-name.txt", false});
        if (path == "missing")
            return pr::failedTask(pr::makeError(pr::ErrorCode::ConfigIo, "private root was unavailable"));
        if (!hold) return pr::completedTask();
        pending = pr::Promise<void>();
        return pending.task();
    }
    Task readText(WorkspaceRoot root, QString path, QByteArray hash, pr::CancellationToken,
                  std::shared_ptr<WorkspaceText> output) override
    {
        ++reads;
        require(root.path == expected.path && root.identity == expected.identity &&
                path == "nested/approved.txt" && hash == digest, "Read without separate authorization");
        *output = {bytes, digest};
        return pr::completedTask();
    }
};

void previewScope()
{
    QTemporaryDir temp;
    require(temp.isValid(), "Missing preview history");
    HistoryStore db(temp.path());
    const auto id = db.createConversation("Independent attachments");
    const auto history = db.reminderScope();
    auto seed = [&](QString key, QByteArray bytes, bool allow = true) {
        HistorySubmission input{id, key, "question", "vllm", "model", "http://127.0.0.1/v1/chat/completions"};
        input.materials.append({"note.txt", bytes, allow, input.endpoint, "same-name"});
        const auto entry = db.submit(input);
        require(db.finish(entry.runId, entry.attemptId, HistoryOutcome::Completed, "answer"), "Preview fixture failed");
        return MaterialReference{history, id, entry.runId, "same-name", "note.txt",
            QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex(), false};
    };
    auto valid = seed("a", "owned");
    const auto other = seed("b", "other");
    require(db.materialForPreview(valid, false, {}) == QByteArray("owned"), "Unnamed workspace failed");
    require(!db.materialForPreview(valid, true, {}) && !db.materialForPreview(valid, false, "another"),
            "Workspace or archive filter ignored");
    valid.runId = other.runId;
    require(!db.materialForPreview(valid, false, {}), "A different run used a matching material ID");
    const auto empty = db.materialForPreview(seed("zero", ""), false, {});
    require(empty && empty->isEmpty(), "An empty UTF-8 file was rejected");
    require(!db.materialForPreview(seed("nul", QByteArray("a\0b", 3)), false, {}), "Embedded NUL allowed");
    require(!db.materialForPreview(seed("binary", QByteArray::fromHex("ff80")), false, {}), "Invalid UTF-8 allowed");
    require(!db.materialForPreview(seed("large", QByteArray(4 * 1024 * 1024 + 1, 'x')), false, {}),
            "Oversized snapshot allowed");
    require(!db.materialForPreview(seed("private", "private", false), false, {}), "Unapproved snapshot exposed");
}

void verify()
{
    QTemporaryDir temp;
    require(temp.isValid(), "Missing temporary profile");
    const auto profile = temp.filePath("app");
    pr::Kernel kernel(std::make_shared<pr::qt::QtScheduler>());
    auto gateway = std::make_shared<Gateway>();
    auto folders = std::make_shared<Folders>();
    auto model = kernel.services().stage<GatewayPort>({gatewayKey}, gateway).value();
    auto files = kernel.services().stage<WorkspaceFilesPort>({workspaceFilesKey}, folders).value();
    require(model.publish().hasValue(), "Gateway unavailable");
    auto runtime = kernel.registerPlugin("session", [profile](pr::Context root) {
        return activateSession(std::move(root), defaultHistoryLocation(profile, {"app"}), profile);
    }).value();
    auto instance = kernel.mount(runtime).value();
    auto session = [&] { return kernel.services().find<SessionPort>({sessionKey}).value(); };
    auto directories = [&] { return kernel.services().find<DirectoryReferenceSessionPort>({directoryReferenceSessionKey}).value(); };
    auto previews = [&] { return kernel.services().find<MaterialPreviewSessionPort>({materialPreviewSessionKey}).value(); };
    SessionSnapshot view;
    std::unique_ptr<SessionSubscription> watcher;
    pr::CancellationSource firstDraft;
    auto open = [&] {
        wait(instance.whenActiveAfter());
        until([&] { return kernel.services().find<DirectoryReferenceSessionPort>({directoryReferenceSessionKey}).hasValue(); },
              "Directory reference service missing");
        session().withService([&](auto& port) {
            watcher = port.subscribe([&](const auto& input) {
                view = input;
                // The UI drops its old draft when the first saved ID is published.
                if (!view.selectedId.isEmpty()) firstDraft.requestCancel();
            });
        });
    };
    auto command = [&](SessionCommand input, bool ok = true) {
        wait(session().invoke([&](auto& port) { return port.command(input); }), ok);
    };
    auto submit = [&](SubmitIntent input, QVector<DirectoryReference> references, pr::CancellationToken token = {}) {
        return directories().invoke([&](auto& port) { return port.submitWithDirectories(input, references, token); });
    };
    auto reply = [&] {
        require(view.busy, "No run admitted");
        gateway->respond("Done");
        until([&] { return !view.busy && view.turns.last().answer == "Done"; }, "Run did not settle");
    };
    open();
    command({SessionAction::CreateWorkspace, {}, "Group"});
    const auto workspace = view.selectedWorkspaceId;
    const auto route = gateway->route;
    SubmitIntent first{{}, "first", "Read @nested/ and @\"nested/with space/\" @nested/", route, workspace};
    const DirectoryReference nested{workspace, "root", "nested"};
    const DirectoryReference child{workspace, "root", "nested/with space"};
    wait(submit(first, {nested}), false);
    const auto beforeFiles = view.revision;
    require(files.publish().hasValue(), "Files unavailable");
    until([&] { return view.revision > beforeFiles; }, "Files did not bind");
    command({SessionAction::SetWorkspaceRoot, workspace, temp.path()});
    require(!view.agentAvailable && !view.searchAvailable, "Unexpected enhanced provider");
    wait(submit(first, {}), false);
    wait(submit(first, {{"other", "root", "nested"}}), false);
    wait(submit(first, {{workspace, "old", "nested"}}), false);
    wait(submit(first, {{workspace, "root", "not-mentioned"}}), false);
    auto exclusive = first;
    exclusive.search = SessionSearch{workspace, "root", "nested"};
    wait(submit(exclusive, {nested}), false);
    for (const auto& value : {"..", "/outside", "C:/bad", "nested//space", "a*b", "a\\b", "a/b:bad", ""}) {
        auto invalid = first;
        invalid.text = "@" + QString(value) + "/";
        wait(submit(invalid, {{workspace, "root", value}}), false);
    }
    require(folders->listed.isEmpty(), "Invalid relative reference reached Files");
    auto missing = first;
    missing.text = "@missing/";
    auto failure = wait(submit(missing, {{workspace, "root", "missing"}}), false);
    require(failure->error().message.find("private") == std::string::npos, "Private provider error exposed");
    folders->listed.clear();
    folders->hold = true;
    pr::CancellationSource revoked;
    auto cancelled = submit(first, {nested, child}, revoked.token());
    until([&] { return folders->listed.size() == 1; }, "Directory not verified");
    wait(submit(first, {child}), false);
    command({SessionAction::Select, {}}, false);
    revoked.requestCancel();
    until([&] { return folders->cancel.isCancellationRequested(); }, "Caller cancellation not forwarded");
    folders->pending.resolve();
    wait(cancelled, false);
    require(view.turns.isEmpty() && gateway->requests.isEmpty() && folders->listed.size() == 1,
            "A cancelled reference continued admission");
    auto staleRoute = submit(first, {nested});
    until([&] { return folders->listed.size() == 2; }, "No held listing");
    ++gateway->route.revision;
    folders->pending.resolve();
    wait(staleRoute, false);
    gateway->route = route;
    folders->listed.clear();
    folders->hold = false;
    wait(submit(first, {nested, child, nested}, firstDraft.token()));
    const auto sessionId = view.selectedId;
    const auto& request = gateway->requests.first();
    require(!sessionId.isEmpty() && firstDraft.token().isCancellationRequested() && !request.cancel.isCancellationRequested(),
            "Automatic selection cancelled the first admitted turn");
    require(folders->listed == QStringList{"nested", "nested/with space"} && folders->reads == 0 &&
            request.messages.size() == 1 && request.messages.first().text == first.text && request.tools.isEmpty() &&
            request.materials.isEmpty() && request.materialIds.isEmpty() && !request.image && request.continuation.isEmpty(),
            "A directory disclosed its root, listing, or file contents");
    reply();
    auto materials = [&](QString id) {
        QVector<MaterialReference> result;
        require(previews().withService([&](auto& port) { result = port.materials(id); }).hasValue(), "Metadata unavailable");
        return result;
    };
    require(materials(sessionId).isEmpty(), "Directory became an attachment");
    auto output = std::make_shared<QByteArray>();
    auto preview = [&](MaterialReference ref) {
        return previews().invoke([&](auto& port) { return port.preview(ref, output); });
    };
    SubmitIntent withFile{sessionId, "file", "Compare @nested/ against the approved file", route};
    withFile.file = SessionFile{workspace, "root", "nested/approved.txt", folders->digest, route.endpoint, route.model};
    wait(submit(withFile, {nested}));
    require(folders->reads == 1 && gateway->requests.last().materials.size() == 1, "Missing separate file");
    auto pending = materials(sessionId);
    require(pending.size() == 1 && !pending.first().cited, "Question attachment missing or prematurely cited");
    wait(preview(pending.first()));
    require(*output == folders->bytes, "Preview differs from accepted input");
    reply();
    wait(preview(pending.first()), false);
    const auto refs = materials(sessionId);
    require(refs.size() == 1 && refs.first().cited && refs.first().name == "approved.txt" &&
            refs.first().sha256 == folders->digest && refs.first().runId == view.turns.last().runId &&
            view.turns.last().references.contains(refs.first().materialId), "Cited attachment metadata incorrect");
    const auto ref = refs.first();
    for (const auto field : {&MaterialReference::historyId, &MaterialReference::sessionId,
                             &MaterialReference::runId, &MaterialReference::materialId, &MaterialReference::name}) {
        auto forged = ref;
        forged.*field += "-other";
        wait(preview(forged), false);
    }
    auto forged = ref;
    forged.sha256 = QByteArray(64, 'f');
    wait(preview(forged), false);
    folders->bytes = "changed on disk";
    wait(preview(ref));
    require(*output == "approved text" && folders->reads == 1, "Preview reopened original file");
    folders->hold = true;
    auto detached = first;
    detached.sessionId = sessionId;
    detached.submissionId = "retired";
    const auto listed = folders->listed.size();
    auto retiring = submit(detached, {nested});
    until([&] { return folders->listed.size() == listed + 1; }, "Listing did not start");
    require(files.retire().hasValue(), "Could not disable Files");
    folders->pending.resolve();
    wait(retiring, false);
    require(view.turns.size() == 2 && gateway->requests.size() == 2, "Retired provider admitted a turn");
    auto stale = preview(ref);
    command({SessionAction::Select, {}});
    wait(stale, false);
    wait(preview(ref), false);
    require(materials(sessionId).isEmpty(), "Another conversation exposed metadata");
    command({SessionAction::Archive, sessionId});
    command({SessionAction::Select, sessionId});
    wait(preview(ref));
    wait(submit(withFile, {nested}), false);
    watcher.reset();
    wait(instance.stop());
    instance = kernel.mount(runtime).value();
    open();
    command({SessionAction::Select, sessionId});
    wait(preview(ref));
    require(*output == "approved text" && gateway->requests.size() == 2,
            "Offline archived preview called a provider");
    command({SessionAction::OpenHistory, {}, temp.filePath("different")});
    wait(preview(ref), false);
    watcher.reset();
    wait(instance.stop());
    require(model.retire().hasValue() && wait(kernel.close())->value().quiescent, "Kernel did not drain");
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { previewScope(); verify(); return 0; }
    catch (const std::exception& ex) { std::cerr << ex.what() << '\n'; return 1; }
}
