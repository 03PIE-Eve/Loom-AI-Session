/** @file session_service.cpp
 * @brief 使用临时历史库和本地网关替身验证会话服务的订阅与恢复。
 */
#include "service_fixtures.hpp"

namespace {
using namespace fixtures;
/** @brief 在同一会话中撤销和重新接入增强，核对在途轮次及历史边界。 */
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

    require(!kernel.services().find<SessionPort>({"loom.ai.session", 1}).hasValue(), "old UI can still bind incompatible Session");
    require(!kernel.services().find<GatewayPort>({"loom.ai.gateway", 1}).hasValue(), "old caller can bind incompatible Gateway");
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
    auto policy = kernel.services().find<AutoCompactionSessionPort>({autoCompactionSessionKey}).value();
    wait(policy.invoke([&](AutoCompactionSessionPort& port) {
        const auto scope = port.autoCompaction(route);
        require(scope.supported && !scope.enabled, "Automatic compaction must be opt-in");
        return port.setAutoCompaction(scope.historyId, route, true);
    }));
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
    wait(compact.whenUnused());
    require(compact.release().hasValue(), "Strategy binding still retained");
    wait(preview(), false);
    wait(summaries.invoke([&](SessionSummaryPort& port) { return port.restore(sessionId); }));
    const auto liveSession = lookup().value();
    submit({sessionId, "s4", "Fourth prompt", route});
    until([&] { return gateway->requests.size() == count + 1; }, "Direct generation unavailable without compaction");
    const auto directRun = view.turns.last().runId;
    auto replacement = kernel.services().stage<CompactionPort>({compactionKey}, std::make_shared<Strategy>()).value();
    require(replacement.publish().hasValue(), "Replacement strategy failed to publish");
    until([&] { return summary.available; }, "Strategy did not rebind during direct generation");
    require(replacement.snapshot().value().committedLeases == 1, "Duplicate compaction binding");
    require(replacement.retire().hasValue(), "Replacement retirement failed");
    wait(replacement.whenUnused());
    require(replacement.release().hasValue() && !summary.available, "Replacement strategy did not detach");
    require(liveSession.withService([](SessionPort&) {}).hasValue() && view.selectedId == sessionId && view.busy &&
            view.turns.last().runId == directRun && !gateway->requests.last().cancel.isCancellationRequested(),
            "Optional strategy changes interrupted the direct generation");
    gateway->respond("Public answer");
    until([&] { return !view.busy; }, "Direct answer did not settle after compaction changes");
    require(view.turns.last().answer == "Public answer" && gateway->requests.size() == count + 1,
            "Direct answer lost or request duplicated");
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
    const auto beforeImage = view.historyApproval;
    require(!beforeImage.isEmpty(), "File history has no consent scope");
    send(image);
    require(gateway->requests.last().image && gateway->requests.last().image->bytes == image.image->bytes &&
            gateway->requests.last().materials.isEmpty(), "Image missing or prior material resent");
    require(gateway->requests.last().messages.size() == 1, "Sensitive history sent without approval");
    SubmitIntent follow{sessionId, "last", "Follow-up", gateway->route};
    follow.historyApproval = beforeImage;
    submit(follow, false);
    follow.historyApproval = view.historyApproval;
    follow.currentOnly = true;
    submit(follow, false);
    follow.currentOnly = false;
    send(follow);
    require(gateway->requests.last().messages.size() > 1, "Approved history omitted");
    require(!gateway->requests.last().image && gateway->requests.last().materials.isEmpty(), "Prior attachment resent");
    SubmitIntent selectedText{sessionId, "excerpt", "Explain the selection", gateway->route};
    selectedText.currentOnly = true;
    selectedText.document = SessionDocument{"excerpt.txt", "Public", route.model, route.endpoint};
    send(selectedText);
    require(gateway->requests.last().messages.size() == 1 && gateway->requests.last().materials.size() == 1 &&
            gateway->requests.last().materials.first().text == "Public", "Excerpt leaked its parent answer");

    auto harness = std::make_shared<Harness>();
    auto agent = std::make_shared<Agent>();
    auto harnessBinding = kernel.services().stage<HarnessPort>({harnessKey}, harness).value();
    auto agentBinding = kernel.services().stage<AgentPort>({agentKey}, agent).value();
    SubmitIntent enhanced = file;
    enhanced.route = gateway->route;
    enhanced.submissionId = "enhanced";
    enhanced.agent = true;
    submit(enhanced, false);
    require(agentBinding.publish().hasValue() && harnessBinding.publish().hasValue(), "Cannot bind agent and harness");
    until([&] { return view.agentAvailable; }, "Missing enhanced mode");
    const auto model = kernel.services().find<ModelPort>({modelKey}).value();
    const auto source = kernel.services().find<MaterialSourcePort>({materialSourceKey}).value();
    auto decide = [&](const QString& action, bool allow, bool ok) {
        wait(lookup().value().invoke([&](SessionPort& session) {
            return session.answer(agent->input.runId, action, allow);
        }), ok);
    };
    auto ask = [&](ModelStep step, std::shared_ptr<ModelReply> output) {
        return model.invoke([&, step, output](ModelPort& port) {
            return port.generate(step, agent->stream, output);
        });
    };
    auto checkout = [&](const QString& ticket, bool success) {
        require(source.withService([&](MaterialSourcePort& port) {
            const auto item = port.checkout(agent->input.runId, "action", ticket);
            require(item.hasValue() == success && (!success || item.value().bytes == files->data),
                    "Ticket scope or bytes invalid");
        }).hasValue(), "Material source unavailable");
    };
    for (bool allowed : {false, true}) {
        enhanced.submissionId = allowed ? "allow" : "deny";
        auto count = gateway->requests.size();
        submit(enhanced);
        until([&] { return agent->input.runId == view.turns.last().runId; }, "Agent did not receive admitted run");
        require(view.turns.last().agent && agent->input.snapshots.size() == 1 &&
                agent->input.snapshots.first().bytes.isEmpty(), "Unapproved bytes reached Agent");
        const auto metadata = agent->input.snapshots.first();
        const auto live = agent->input.runId;
        const auto output = std::make_shared<ModelReply>();
        ModelStep step{live, {}, harness->tools(), {}, agent->input.cancel};
        auto pending = ask(step, output);
        until([&] { return gateway->requests.size() == count + 1; }, "First agent model call missing");
        require(gateway->requests.last().materialIds == QStringList{metadata.id} &&
                gateway->requests.last().materials.isEmpty() && gateway->requests.last().tools.size() == 1,
                "Material disclosed before approval or missing tool");
        const auto arguments = QString::fromUtf8(QJsonDocument(QJsonObject{{"materialId", metadata.id}}).toJson(QJsonDocument::Compact));
        QJsonObject call{{"id", "wire"}, {"type", "function"},
                         {"function", QJsonObject{{"name", "read_material"}, {"arguments", arguments}}}};
        gateway->stream = {};
        gateway->reply.resolve(GatewayReply{"", 10, 3, false, {call}});
        wait(pending);
        QString ticket;
        require(source.withService([&](MaterialSourcePort& port) {
            auto reserved = port.prepare(live, "action", metadata);
            if (reserved.hasValue()) ticket = reserved.value();
        }).hasValue() && !ticket.isEmpty(), "No material reservation");
        checkout(ticket, false);
        agent->update({"action", "approval_requested", "Untrusted label"});
        until([&] { return view.turns.last().pendingActionId == "action"; }, "Approval not visible");
        require(view.turns.last().pendingActionSummary.contains(QString::fromLatin1(metadata.sha256)) &&
                !view.turns.last().pendingActionSummary.contains("Untrusted"), "Approval used unverified scope");
        observer.reset();
        subscribe();
        require(view.turns.last().pendingActionId == "action", "Reopening lost pending approval");
        decide("stale", allowed, false);
        decide("action", allowed, true);
        decide("action", allowed, false);
        require(agent->decision && *agent->decision == allowed, "Decision not delivered");
        checkout(ticket, allowed);
        checkout(ticket, false);
        if (!allowed) {
            agent->done.reject(pr::makeError(pr::ErrorCode::InvalidArgument, "Denied"));
            until([&] { return !view.busy; }, "Denial never completed");
            require(!view.turns.last().error.isEmpty() && view.turns.last().references.isEmpty() &&
                    gateway->requests.size() == count + 1, "Denied report leaked reference");
            continue;
        }
        step.continuation = {QJsonObject{{"role", "assistant"}, {"tool_calls", output->toolCalls}, {"content", output->text}},
                             QJsonObject{{"role", "tool"}, {"tool_call_id", "wire"}, {"content", QString::fromUtf8(files->data)}}};
        wait(ask(step, output), false);
        step.referencedMaterials.append(metadata.id);
        pending = ask(step, output);
        until([&] { return gateway->requests.size() == count + 2; }, "Verified continuation not forwarded");
        require(gateway->requests.last().continuation == step.continuation, "Continuation changed");
        gateway->stream("Result");
        gateway->respond("Result");
        wait(pending);
        agent->finish({output->text, step.referencedMaterials});
        until([&] { return !view.busy; }, "Agent did not finish");
        command({SessionAction::Select, {}});
        command({SessionAction::Select, sessionId});
        const auto turn = view.turns.last();
        require(turn.answer == "Result" && turn.events.size() >= 3 && turn.pendingActionId.isEmpty() &&
                turn.references == step.referencedMaterials && turn.inputTokens == 21 && turn.outputTokens == 9 &&
                turn.materialName == "file.txt" && turn.agent, "Reopened report or accounting missing");
    }
    auto literal = std::make_shared<Literal>();
    auto read = std::make_shared<Read>();
    auto artifacts = std::make_shared<Artifacts>();
    auto literalBinding = kernel.services().stage<WorkspaceSearchToolPort>({workspaceSearchToolKey}, literal).value();
    auto readBinding = kernel.services().stage<WorkspaceReadToolPort>({workspaceReadToolKey}, read).value();
    auto artifactBinding = kernel.services().stage<WorkspaceSearchArtifactPort>({workspaceSearchArtifactKey}, artifacts).value();
    auto presetBinding = kernel.services().stage<AgentPresetPort>({agentPresetsKey}, agent).value();
    require(literalBinding.publish().hasValue() && readBinding.publish().hasValue() && artifactBinding.publish().hasValue() &&
            presetBinding.publish().hasValue(), "Search services not published");
    until([&] { return view.searchAvailable; }, "Search not enabled");
    auto searching = enhanced;
    searching.submissionId = "search";
    searching.search = SessionSearch{scoped, "verified-identity", "nested"};
    submit(searching, false);
    searching.file.reset();
    submit(searching);
    until([&] { return agent->input.runId == view.turns.last().runId; }, "Search did not start");
    auto searchId = agent->input.runId;
    ModelStep step{searchId, {}, {literal->describe()}, {}, agent->input.cancel};
    auto output = std::make_shared<ModelReply>();
    auto execute = [&](QString wire, QJsonObject arguments) {
        const auto number = gateway->requests.size();
        auto task = ask(step, output);
        until([&] { return gateway->requests.size() == number + 1 || task.isReady(); }, "Workspace model call absent");
        require(gateway->requests.size() == number + 1, "Workspace model call rejected");
        auto request = gateway->requests.last();
        require(request.messages.size() == 2 && request.messages.first().role == "system" &&
                request.messages.last().text == searching.text && request.materialIds.isEmpty(),
                "Search leaked historical content");
        gateway->stream = {};
        if (wire.isEmpty()) gateway->respond("Search report");
        else {
            QJsonObject fn{{"name", step.tools.first().name}, {"arguments", QString::fromUtf8(
                QJsonDocument(arguments).toJson(QJsonDocument::Compact))}};
            QJsonObject call{{"id", wire}, {"type", "function"}, {"function", fn}};
            gateway->reply.resolve(GatewayReply{"", 4, 2, false, {call}});
        }
        wait(task);
        if (!wire.isEmpty()) step.continuation.append(QJsonObject{{"role", "assistant"}, {"tool_calls", output->toolCalls},
                                                                  {"content", output->text}});
    };
    execute("find-wire", {{"query", "File"}});
    WorkspaceSearchAction searchAction{searchId, "action", "find-wire", "literal", "File"};
    auto scope = kernel.services().find<WorkspaceSearchAuthorizationPort>({workspaceSearchAuthorizationKey}).value();
    WorkspaceSearchTicket searchTicket;
    require(scope.withService([&](WorkspaceSearchAuthorizationPort& port) {
        auto wrong = searchAction;
        wrong.query = "Changed";
        require(!port.prepare(wrong).hasValue(), "Forged query approved");
        searchTicket = port.prepare(searchAction).value();
        require(!port.checkout(searchAction, searchTicket.id).hasValue(), "Early search checkout");
    }).hasValue(), "Search ticket issuance failed");
    agent->update({"action", "approval_requested", "untrusted"});
    until([&] { return view.turns.last().pendingActionId == "action"; }, "No search approval");
    decide("action", true, true);
    WorkspaceMatches hits{{{"nested/file.txt", 1, "File contents", files->digest}}, 0, true};
    const auto body = workspaceSearchToolBody(hits);
    WorkspaceSearchReceipt receipt{searchAction, searchTicket.scopeSha256, workspaceSearchArtifactDigest(body)};
    artifacts->key = {{}, searchId, "action", receipt.scopeSha256, receipt.resultSha256};
    artifacts->key.id = workspaceSearchArtifactId(searchTicket.id, artifacts->key);
    auto retention = kernel.services().find<WorkspaceSearchRetentionPort>({workspaceSearchRetentionKey}).value();
    auto retain = [&](const WorkspaceSearchArtifactKey& key) {
        bool allowed = false;
        require(retention.withService([&](auto& port) { allowed = port.allowExtendedMatches(key); }).hasValue(),
                "Retention port not active");
        return allowed;
    };
    require(!retain(artifacts->key), "Authorized retention before checkout");
    require(scope.withService([&](WorkspaceSearchAuthorizationPort& port) {
        const auto accepted = port.checkout(searchAction, searchTicket.id);
        require(!retain(artifacts->key), "Authorized retention without receipt");
        require(accepted.hasValue() && accepted.value().relativeDirectory == "nested" &&
                port.complete(receipt, searchTicket.id, hits).hasValue(), "Scope or search result incorrect");
    }).hasValue(), "Search receipt not accepted");
    require(retain(artifacts->key), "Ordinary truncated literal did not permit a local artifact");
    for (int field = 0; field < 5; ++field) {
        auto forged = artifacts->key;
        if (field == 0) forged.id = workspaceSearchArtifactId("wrong ticket", forged);
        if (field == 1) forged.runId += "-other";
        if (field == 2) forged.actionId += "-other";
        if (field == 3) forged.scopeSha256 = QByteArray(64, 'a');
        if (field == 4) forged.projectionSha256 = QByteArray(64, 'b');
        if (field) forged.id = workspaceSearchArtifactId(searchTicket.id, forged);
        require(!retain(forged), "Forged artifact key accepted");
    }
    literal->generation = "replaced";
    require(!retain(artifacts->key), "Obsolete tool generation accepted");
    literal->generation = "literal";
    step.continuation.append(QJsonObject{{"role", "tool"}, {"tool_call_id", "find-wire"}, {"content", QString::fromUtf8(body)}});
    step.tools = {read->describe()};
    execute("read-wire", {{"file", "nested/file.txt"}});
    require(!retain(artifacts->key), "Retention survived the follow-up model call");
    WorkspaceReadAction readAction{searchId, "read", "read-wire", "read", "nested/file.txt"};
    const auto reader = kernel.services().find<WorkspaceReadAuthorizationPort>({workspaceReadAuthorizationKey}).value();
    WorkspaceReadTicket readTicket;
    require(reader.withService([&](WorkspaceReadAuthorizationPort& port) {
        auto wrong = readAction;
        wrong.relativeFile = "nested/other.txt";
        require(!port.prepare(wrong).hasValue(), "Undiscovered file accepted");
        readTicket = port.prepare(readAction).value();
        require(!port.checkout(readAction, readTicket.id).hasValue(), "Search permission covered a subsequent read");
    }).hasValue(), "Read ticket issue failure");
    agent->decision.reset();
    agent->update({"read", "approval_requested", "untrusted"});
    until([&] { return view.turns.last().pendingActionId == "read"; }, "Missing second approval");
    decide("read", true, true);
    QByteArray excerpt;
    require(reader.withService([&](WorkspaceReadAuthorizationPort& port) {
        const auto authorized = port.checkout(readAction, readTicket.id);
        require(authorized.hasValue() && authorized.value().expectedSha256 == files->digest, "Read digest not pinned");
        const WorkspaceText content{files->data, files->digest};
        excerpt = *workspaceReadToolBody(authorized.value(), content);
        WorkspaceReadReceipt verified{readAction, readTicket.selectionSha256, files->digest, workspaceSearchArtifactDigest(excerpt)};
        require(port.complete(verified, readTicket.id, content).hasValue(), "Invalid read receipt");
    }).hasValue(), "Read receipt failure");
    step.continuation.append(QJsonObject{{"role", "tool"}, {"tool_call_id", "read-wire"}, {"content", QString::fromUtf8(excerpt)}});
    step.tools.clear();
    execute({}, {});
    agent->finish({output->text, {}});
    until([&] { return !view.busy; }, "Search never completed");
    require(!retain(artifacts->key), "Retention survived the search");
    require(view.turns.last().hasSearchArtifact && view.turns.last().searchMetadata.contains("nested/file.txt") &&
            !view.turns.last().searchMetadata.contains("File contents"), "Search metadata missing or contains raw bytes");
    auto record = std::make_shared<WorkspaceSearchArtifact>();
    auto open = [&] {
        return lookup().value().invoke([&](SessionPort& port) { return port.openSearchArtifact(sessionId, searchId, record); });
    };
    wait(open());
    require(record->body == artifacts->bytes, "Search artifact mismatch");
    artifacts->bytes = "replaced";
    wait(open(), false);
    require(literalBinding.retire().hasValue() && readBinding.retire().hasValue() &&
            artifactBinding.retire().hasValue() && presetBinding.retire().hasValue(), "Search retirement failed");
    until([&] { return !view.searchAvailable; }, "Search still available");
    enhanced.submissionId = "cancel";
    submit(enhanced);
    until([&] { return agent->input.runId == view.turns.last().runId; }, "Agent did not start");
    wait(lookup().value().invoke([&](SessionPort& port) { return port.cancel(agent->input.runId); }));
    require(agent->input.cancel.isCancellationRequested(), "Agent did not receive cancellation");
    agent->finish({"late", {}});
    until([&] { return !view.busy; }, "Cancelled agent remained busy");
    require(view.turns.last().cancelled && view.turns.last().answer != "late", "Late reply won");
    require(agentBinding.retire().hasValue() && harnessBinding.retire().hasValue(), "Agent retirement failed");
    until([&] { return !view.agentAvailable; }, "Enhanced mode remained active");
    send({sessionId, "direct", "Plain chat", gateway->route});
    command({SessionAction::SetWorkspaceRoot, scoped, {}});
    require(view.workspaces.first().rootIdentity.isEmpty(), "Workspace root was not cleared");
    require(fileService.retire().hasValue(), "Files retirement failed");
    auto titles = kernel.services().find<TitleSessionPort>({titleSessionKey}).value();
    bool enabled = true;
    require(titles.withService([&](TitleSessionPort& port) { enabled = port.autoTitle(); }).hasValue() && !enabled,
            "Automatic title was not opt-in");
    auto setTitles = [&](bool value) { wait(titles.invoke([=](TitleSessionPort& port) { return port.setAutoTitle(value); })); };
    setTitles(true);
    command({SessionAction::Select, {}, {}});
    auto requestTitle = [&](const QString& key) {
        const auto n = gateway->requests.size();
        send({{}, key, "First public question", gateway->route});
        until([&] { return gateway->requests.size() == n + 2; }, "No title request");
        const auto& title = gateway->requests.last();
        require(title.output == GatewayOutput::ConversationTitle && title.messages.size() == 1 &&
                title.messages.first().text == "First public question" && title.messages.first().role == "user" &&
                !title.image && title.materials.isEmpty(), "Title sent unapproved data");
    };
    requestTitle("title-1");
    gateway->respond("New title");
    auto hasTitle = [&](const QString& value) {
        for (const auto& row : view.sessions) if (row.id == view.selectedId) return row.title == value;
        return false;
    };
    until([&] { return hasTitle("New title"); }, "Title not persisted");
    command({SessionAction::Select, {}, {}});
    requestTitle("title-2");
    command({SessionAction::Rename, view.selectedId, "User name"});
    gateway->respond("Ignore this title");
    command({SessionAction::Select, {}, {}});
    requestTitle("title-3");
    setTitles(false);
    require(gateway->requests.last().cancel.isCancellationRequested(), "Title grant not revoked");
    gateway->respond("Too late");
    command({SessionAction::Search, {}, "User name"});
    require(view.sessions.size() == 1 && view.sessions.first().title == "User name", "Late title replaced a rename");
    watch.reset();
    observer.reset();
    wait(instance.stop());
    require(provider.retire().hasValue(), "Cannot retire gateway");
    require(wait(kernel.close())->value().quiescent, "Kernel not drained");
}
}

/** @brief 启动 Qt 事件循环环境，失败时输出未满足的约束。 */
int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { verify(); return 0; }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
