#include "service_fixtures.hpp"

namespace {
using namespace fixtures;

QByteArray digest(const QByteArray& bytes)
{
    return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
}

class Store final : public WorkspaceReadArtifactPort {
public:
    std::function<bool(const WorkspaceReadArtifactKey&)> authorize;
    WorkspaceReadArtifactKey key;
    QByteArray bytes;
    bool skip = false;
    pr::Result<WorkspaceReadArtifact> open(const WorkspaceReadArtifactKey& input) override
    {
        using Result = pr::Result<WorkspaceReadArtifact>;
        if (!sameWorkspaceReadArtifact(input, key) || (!skip && !authorize(input)))
            return Result::failure(pr::makeError(pr::ErrorCode::InvalidArgument, "Wrong artifact or permission"));
        if (!skip) require(!authorize(input), "A local open permit was consumed twice");
        return Result::success({bytes});
    }
};

void verify()
{
    QTemporaryDir temp;
    const auto profile = temp.filePath("app");
    pr::Kernel kernel(std::make_shared<pr::qt::QtScheduler>());
    auto gateway = std::make_shared<Gateway>();
    auto agent = std::make_shared<Agent>();
    auto literal = std::make_shared<Literal>();
    auto read = std::make_shared<Read>();
    auto store = std::make_shared<Store>();
    store->bytes = QStringLiteral("File\r\n选择😀\n").toUtf8() + QByteArray(5000, 'X') + "PRIVATE";
    const auto sha = digest(store->bytes);
    auto provider = kernel.services().stage<GatewayPort>({gatewayKey}, gateway).value();
    auto engine = kernel.services().stage<AgentPort>({agentKey}, agent).value();
    auto presets = kernel.services().stage<AgentPresetPort>({agentPresetsKey}, agent).value();
    auto harness = kernel.services().stage<HarnessPort>({harnessKey}, std::make_shared<Harness>()).value();
    auto files = kernel.services().stage<WorkspaceFilesPort>({workspaceFilesKey}, std::make_shared<Files>()).value();
    auto tool = kernel.services().stage<WorkspaceSearchToolPort>({workspaceSearchToolKey}, literal).value();
    auto reader = kernel.services().stage<WorkspaceReadToolPort>({workspaceReadToolKey}, read).value();
    auto originals = kernel.services().stage<WorkspaceReadArtifactPort>({workspaceReadArtifactKey}, store).value();
    require(provider.publish().hasValue() && engine.publish().hasValue() && presets.publish().hasValue() &&
            harness.publish().hasValue() && files.publish().hasValue() && tool.publish().hasValue() &&
            reader.publish().hasValue() && originals.publish().hasValue(), "Service publication failed");
    auto runtime = kernel.registerPlugin("session", [profile](pr::Context root) {
        return activateSession(std::move(root), defaultHistoryLocation(profile, {"app"}), profile);
    }).value();
    auto instance = kernel.mount(runtime).value();
    SessionSnapshot view;
    std::unique_ptr<SessionSubscription> observer;
    auto session = [&] { return kernel.services().find<SessionPort>({sessionKey}).value(); };
    auto access = [&] { return kernel.services().find<ReadArtifactSessionPort>({readArtifactSessionKey}).value(); };
    auto permission = [&] {
        return kernel.services().find<WorkspaceReadArtifactAuthorizationPort>({workspaceReadArtifactAuthorizationKey}).value();
    };
    auto state = [&] {
        ReadArtifactSnapshot result;
        require(access().withService([&](auto& port) { result = port.readArtifacts(); }).hasValue(), "No snapshot");
        return result;
    };
    auto subscribe = [&] {
        wait(instance.whenActiveAfter());
        until([&] { return kernel.services().find<ReadArtifactSessionPort>({readArtifactSessionKey}).hasValue(); },
              "Read service unavailable");
        session().withService([&](auto& port) { observer = port.subscribe([&](const auto& value) { view = value; }); });
        until([&] { return state().available && view.searchAvailable; }, "Search unavailable");
    };
    auto command = [&](SessionCommand input) { wait(session().invoke([&](auto& port) { return port.command(input); })); };
    store->authorize = [&](const WorkspaceReadArtifactKey& key) {
        bool ok = false;
        return permission().withService([&](auto& port) { ok = port.authorizeOpen(key).hasValue(); }).hasValue() && ok;
    };
    subscribe();
    command({SessionAction::CreateWorkspace, {}, "Search"});
    const auto workspace = view.selectedWorkspaceId;
    command({SessionAction::SetWorkspaceRoot, workspace, temp.path()});
    auto run = [&](bool keep) {
        SubmitIntent input{view.selectedId, keep ? "keep" : "read-only", "Find", gateway->route, workspace};
        input.agent = true;
        input.search = SessionSearch{workspace, "verified-identity", "nested"};
        wait(session().invoke([&](auto& port) { return port.submit(input); }));
        until([&] { return !view.turns.isEmpty() && agent->input.runId == view.turns.last().runId; }, "No run");
        const auto id = agent->input.runId;
        ModelStep step{id, {}, {literal->describe()}, {}, agent->input.cancel};
        auto output = std::make_shared<ModelReply>();
        auto issue = [&](QString wire, QString arguments) {
            const auto count = gateway->requests.size();
            auto call = kernel.services().find<ModelPort>({modelKey}).value().invoke([&](auto& port) {
                return port.generate(step, {}, output);
            });
            until([&] { return gateway->requests.size() > count; }, "Missing workspace inference");
            for (const auto& item : gateway->requests.last().continuation)
                require(!item.toObject().value("content").toString().contains("PRIVATE"), "Full text leaked");
            if (wire.isEmpty()) gateway->respond("Report");
            else {
                QJsonObject fn{{"name", step.tools.first().name}, {"arguments", arguments}};
                QJsonObject action{{"id", wire}, {"type", "function"}, {"function", fn}};
                gateway->reply.resolve(GatewayReply{{}, 1, 1, false, {action}});
            }
            wait(call);
            if (!wire.isEmpty()) step.continuation.append(QJsonObject{{"role", "assistant"}, {"tool_calls", output->toolCalls},
                                                                      {"content", output->text}});
        };
        auto approve = [&](QString action, bool canRetain) {
            agent->decision.reset();
            agent->update({action, "approval_requested", "untrusted"});
            until([&] { return view.turns.last().pendingActionId == action; }, "No pending action");
            require(state().pendingReads.contains(id) == canRetain, "Retention offered for wrong action");
            if (!canRetain || keep)
                wait(access().invoke([&](auto& port) { return port.approveAndRetain(id, action); }), canRetain);
            if (!canRetain || !keep)
                wait(session().invoke([&](auto& port) { return port.answer(id, action, true); }));
            require(agent->decision.value_or(false), "No approval");
        };
        issue("find", R"({"query":"File"})");
        const WorkspaceSearchAction action{id, "action", "find", "literal", "File"};
        auto searches = kernel.services().find<WorkspaceSearchAuthorizationPort>({workspaceSearchAuthorizationKey}).value();
        WorkspaceSearchTicket searchTicket;
        searches.withService([&](auto& port) { searchTicket = port.prepare(action).value(); });
        approve("action", false);
        const WorkspaceMatches hits{{{"nested/file.txt", 1, "File", sha}}, 0, false};
        const auto body = workspaceSearchToolBody(hits);
        require(searches.withService([&](auto& port) {
            require(port.checkout(action, searchTicket.id).hasValue(), "Search rejected");
            const WorkspaceSearchReceipt receipt{action, searchTicket.scopeSha256, digest(body)};
            require(port.complete(receipt, searchTicket.id, hits).hasValue(), "Receipt rejected");
        }).hasValue(), "Search service failure");
        step.continuation.append(QJsonObject{{"role", "tool"}, {"tool_call_id", "find"}, {"content", QString::fromUtf8(body)}});
        step.tools = {read->describe()};
        issue("open", R"({"file":"nested/file.txt"})");
        const WorkspaceReadAction readAction{id, "read", "open", "read", "nested/file.txt"};
        auto reads = kernel.services().find<WorkspaceReadAuthorizationPort>({workspaceReadAuthorizationKey}).value();
        WorkspaceReadTicket ticket;
        reads.withService([&](auto& port) { ticket = port.prepare(readAction).value(); });
        approve("read", true);
        WorkspaceReadSelection selection;
        reads.withService([&](auto& port) { selection = port.checkout(readAction, ticket.id).value(); });
        require(permission().withService([&](auto& port) {
            const auto result = port.retain(readAction, ticket, selection);
            require(result.hasValue() && result.value() == keep, "Read and retention approvals were conflated");
        }).hasValue(), "Retention lookup failed");
        const WorkspaceText content{store->bytes, sha};
        const auto excerpt = workspaceReadToolBody(selection, content).value();
        WorkspaceReadReceipt receipt{readAction, ticket.selectionSha256, sha, digest(excerpt)};
        require(reads.withService([&](auto& port) {
            require(port.complete(receipt, ticket.id, content).hasValue(), "No read receipt");
        }).hasValue(), "Read failure");
        WorkspaceReadArtifactKey key{{}, workspace, id, "read", ticket.selectionSha256, receipt.resultSha256, sha};
        key.id = workspaceReadArtifactId(ticket.id, key);
        require(permission().withService([&](auto& port) {
            require(!port.publish(receipt, "other", key).hasValue(), "Wrong ticket accepted");
            require(port.publish(receipt, ticket.id, key).hasValue() == keep, "Retention decision was ignored");
            require(!port.publish(receipt, ticket.id, key).hasValue(), "Published receipt twice");
        }).hasValue(), "Artifact publication failed");
        if (keep) store->key = key;
        step.continuation.append(QJsonObject{{"role", "tool"}, {"tool_call_id", "open"}, {"content", QString::fromUtf8(excerpt)}});
        step.tools.clear();
        issue({}, {});
        agent->finish({output->text, {}});
        until([&] { return !view.busy || !view.error.isEmpty(); }, "No terminal result");
        require(view.error.isEmpty() && view.turns.last().answer == "Report", "Search completion did not persist");
        require(state().artifacts.contains(id) == keep, "History visibility mismatch");
        return id;
    };
    const auto noGrant = run(false);
    const auto id = run(true);
    const auto owner = view.selectedId;
    require(!store->open(store->key).hasValue(), "Harness key alone authorized a read");
    observer.reset();
    wait(instance.stop());
    instance = kernel.mount(runtime).value();
    subscribe();
    command({SessionAction::Select, owner});
    require(state().artifacts == QStringList{id}, "Original reference missing after restart");
    auto preview = std::make_shared<ReadArtifactPreview>();
    auto open = [&](QString runId, bool ok = true) {
        wait(access().invoke([&](auto& port) { return port.openReadArtifact(owner, runId, preview); }), ok);
        if (ok) require(preview->text.contains("PRIVATE") && preview->fileSha256 == sha &&
                        !preview->text.contains('\r'), "Wrong local display");
        else require(preview->text.isEmpty(), "Stale preview leaked");
    };
    open(noGrant, false);
    store->skip = true;
    open(id, false);
    store->skip = false;
    store->bytes.append('X');
    open(id, false);
    store->bytes.chop(1);
    const auto local = gateway->route;
    gateway->route.endpoint = "https://example.invalid/v1/chat/completions";
    open(id);
    require(preview->permit.isEmpty(), "Remote route received an excerpt permit");
    gateway->route = local;
    open(id);
    SubmitIntent question{owner, "excerpt", "Explain", gateway->route};
    question.currentOnly = true;
    auto selection = [&] {
        const auto part = QStringLiteral("选择😀");
        return ReadArtifactExcerpt{id, preview->permit, digest(part.toUtf8()), preview->text.indexOf(part), part.size()};
    };
    auto send = [&](ReadArtifactExcerpt part, bool ok = false) {
        wait(access().invoke([&](auto& port) { return port.submitReadExcerpt(question, part); }), ok);
    };
    auto stale = selection();
    ++gateway->route.revision;
    question.route = gateway->route;
    send(stale);
    open(id);
    auto changed = selection();
    changed.selectionSha256 = sha;
    send(changed);
    open(id);
    auto split = selection();
    --split.length;
    split.selectionSha256 = digest(preview->text.mid(split.start, split.length).toUtf8());
    send(split);
    open(id);
    auto previous = selection();
    command({SessionAction::Select, {}});
    command({SessionAction::Select, owner});
    send(previous);
    open(id);
    auto oversized = selection();
    oversized.length = 4096;
    oversized.selectionSha256 = digest(preview->text.mid(oversized.start, oversized.length).toUtf8());
    send(oversized);
    open(id);
    const auto accepted = selection();
    const auto count = gateway->requests.size();
    send(accepted, true);
    until([&] { return gateway->requests.size() == count + 1; }, "No excerpt generation");
    const auto& request = gateway->requests.last();
    require(request.messages.size() == 1 && request.messages.first().text == "Explain" && request.materials.size() == 1 &&
            request.materials.first().text == QStringLiteral("选择😀"), "Sent more than the selected excerpt");
    gateway->respond("Done");
    until([&] { return !view.busy; }, "No excerpt completion");
    send(accepted);
    command({SessionAction::Archive, owner});
    command({SessionAction::Select, owner});
    open(id);
    require(preview->archived && preview->permit.isEmpty(), "Archived grant remained sendable");
    command({SessionAction::Restore, owner});
    command({SessionAction::Select, owner});
    open(id);
    command({SessionAction::SetWorkspaceRoot, workspace, {}});
    send(selection());
    open(id, false);
    require(originals.retire().hasValue(), "Cannot retire local artifact store");
    until([&] { return !state().available; }, "Retired store still exposed");
    observer.reset();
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
