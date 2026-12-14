#include "service_fixtures.hpp"
#include <QTemporaryFile>

namespace {
using namespace fixtures;

// Run the switch between the history worker's commit and the queued delivery.
// The isolated service has no other pending disk operations at this point.
class SwitchAtDelivery final : public QObject {
public:
    SwitchAtDelivery(SessionService& session, QString path) : session_(session), path_(std::move(path)) {}
    std::optional<pr::Task<void>> switching;
    bool eventFilter(QObject* target, QEvent* event) override
    {
        if (!switching && event->type() == QEvent::MetaCall && dynamic_cast<HistoryLane*>(target))
            switching = session_.command({SessionAction::OpenHistory, {}, path_});
        return false;
    }
private:
    SessionService& session_;
    QString path_;
};

void verify()
{
    QTemporaryDir temp;
    require(temp.isValid(), "Missing temporary history");
    const auto profile = temp.filePath("app");
    const auto location = defaultHistoryLocation(profile, {"app"});
    QString group, owner, ungrouped, archived, run;
    {
        HistoryStore store(location.directory);
        group = store.createWorkspace("search group");
        owner = store.createConversation("In group", group);
        ungrouped = store.createConversation("Unassigned");
        archived = store.createConversation("Archive", group);
        auto insert = [&](QString id, QString key, QString prompt, QString answer, HistoryOutcome status) {
            const auto record = store.submit({id, key, prompt, "vllm", "fixture", "http://127.0.0.1:8000/v1/chat/completions"});
            require(store.finish(record.runId, record.attemptId, status, answer), "Failed to seed public history");
            return record.runId;
        };
        run = insert(owner, "a", "蓝色 100%_? Public term", "Public\nterm 100%_? 内容", HistoryOutcome::Completed);
        insert(ungrouped, "b", "public term", "private failure text", HistoryOutcome::Failed);
        insert(archived, "c", "archive", "PUBLIC TERM", HistoryOutcome::Completed);
        store.setArchived(archived, true);
        auto hit = store.searchMessages("蓝色").first();
        require(store.matchesSearchHit(hit, "蓝色", false), "Original message not found");
        hit.kind = HistorySearchKind::Answer;
        require(!store.matchesSearchHit(hit, "蓝色", false), "The other side of a turn was accepted");
        hit.kind = HistorySearchKind::Prompt;
        hit.runId = store.turns(ungrouped).first().runId;
        require(!store.matchesSearchHit(hit, "蓝色", false), "Run from a different conversation accepted");
    }

    pr::Kernel kernel(std::make_shared<pr::qt::QtScheduler>());
    auto gateway = std::make_shared<Gateway>();
    auto provider = kernel.services().stage<GatewayPort>({gatewayKey}, gateway).value();
    require(provider.publish().hasValue(), "Gateway unavailable");
    auto runtime = kernel.registerPlugin("session", [profile, location](pr::Context root) {
        return activateSession(std::move(root), location, profile);
    }).value();
    auto instance = kernel.mount(runtime).value();
    wait(instance.whenActiveAfter());
    auto lookup = [&] { return kernel.services().find<HistorySearchSessionPort>({historySearchSessionKey}); };
    until([&] { return lookup().hasValue(); }, "Missing search service");
    auto service = lookup().value();
    auto session = kernel.services().find<SessionPort>({sessionKey}).value();
    auto details = kernel.services().find<SessionDetailsPort>({sessionDetailsKey}).value();
    SessionSnapshot view;
    QString history;
    std::unique_ptr<SessionSubscription> watch, info;
    session.withService([&](auto& port) { watch = port.subscribe([&](const auto& state) { view = state; }); });
    details.withService([&](auto& port) { info = port.watch([&](const auto& state) { history = state.historyId; }); });
    require(!history.isEmpty() && watch && info, "Missing history snapshot");
    const auto initial = history;
    auto command = [&](SessionCommand input) {
        wait(session.invoke([=](auto& port) { return port.command(input); }));
    };
    auto find = [&](HistoryQuery query, bool ok = true) {
        auto output = std::make_shared<HistoryResults>();
        wait(service.invoke([=](auto& port) { return port.search(query, {}, output); }), ok);
        require(ok != output->resultId.isEmpty(), "Missing result ID or invalid output was published");
        return *output;
    };
    auto open = [&](QString scope, QString id, int index, bool ok = true) {
        wait(service.invoke([=](auto& port) { return port.openHit(scope, id, index); }), ok);
    };
    const HistoryQuery all{history, "public term"};
    const HistoryQuery ranked{history, "Public  term", group, false, true};
    find({"wrong", "public"}, false);
    find({history, " \t"}, false);
    find({history, QString(129, 'x')}, false);
    find({history, QString(QChar::Null)}, false);
    wait(service.invoke([=](auto& port) { return port.search(all, {}, nullptr); }), false);
    require(find({history, "private failure"}).hits.isEmpty(), "Failed model output leaked");
    const auto literal = find(all);
    require(!literal.ranked && literal.hits.size() == 3 && literal.hits.first().sessionId == ungrouped,
            "All workspaces or literal ordering incorrect");
    const auto single = find({history, "public term", QString{}});
    require(single.hits.size() == 1 && single.hits.first().sessionId == ungrouped, "Ungrouped filter incorrect");
    open(history, literal.resultId, 0, false);
    const auto shortQuery = find({history, "蓝色", group, false, true});
    require(!shortQuery.ranked && shortQuery.hits.size() == 1 && !shortQuery.hits.first().answer,
            "Short term did not fall back to literal search");
    auto result = find(ranked);
    require(result.ranked && result.hits.size() == 2 && result.hits.first().answer != result.hits.last().answer,
            "Did not rank the two public messages independently");
    for (const auto& hit : result.hits)
        require(hit.sessionId == owner && hit.runId == run && hit.title == "In group" && hit.snippet.contains("100%_?"),
                "Wrong public hit projection");
    open("another", result.resultId, 0, false);
    open(history, "forged", 0, false);
    open(history, result.resultId, -1, false);
    open(history, result.resultId, 2, false);
    command({SessionAction::Search, {}, "no such conversation"});
    require(view.sessions.isEmpty(), "Missing directory filter");
    result.hits[0].sessionId = ungrouped;
    open(history, result.resultId, 0);
    require(view.selectedId == owner && view.selectedWorkspaceId == group && view.sessions.size() == 3 &&
            view.turns.size() == 1 && view.turns.first().runId == run,
            "Open trusted caller data, failed to clear the filter or completed before publishing selection");

    command({SessionAction::Select, ungrouped});
    command({SessionAction::Move, owner, {}});
    open(history, result.resultId, 0, false);
    command({SessionAction::Move, owner, group});
    result = find(ranked);
    command({SessionAction::Archive, owner});
    open(history, result.resultId, 0, false);
    require(view.selectedId == ungrouped, "An obsolete hit changed selection");
    result = find({history, "public", group, true, true});
    require(result.ranked && result.hits.size() == 3, "Archive filter incorrect");
    open(history, result.resultId, 0);
    require(view.selectedId == result.hits.first().sessionId, "Cannot open archived hit");
    command({SessionAction::Restore, owner});
    result = find(ranked);
    command({SessionAction::Rename, owner, "New title"});
    open(history, result.resultId, 0, false);
    result = find(ranked);
    wait(service.invoke([](auto& port) { return port.releaseIndex(); }));
    open(history, result.resultId, 0, false);
    require(find(ranked).ranked, "Index was not rebuilt");

    // Start and invalidate before the application thread can process a queued delivery.
    auto discarded = std::make_shared<HistoryResults>();
    auto kept = std::make_shared<HistoryResults>();
    pr::CancellationSource dialog;
    wait(service.invoke([&](auto& port) { return port.search(ranked, dialog.token(), kept); }));
    dialog.requestCancel();
    open(history, kept->resultId, 0, false);
    auto releasing = pr::completedTask();
    wait(service.invoke([&](auto& port) {
        auto pending = port.search(ranked, {}, discarded);
        releasing = port.releaseIndex();
        return pending;
    }), false);
    wait(releasing);
    require(discarded->resultId.isEmpty(), "Index release delivered obsolete hits");
    pr::CancellationSource cancelled;
    wait(service.invoke([&](auto& port) {
        auto pending = port.search(ranked, cancelled.token(), discarded);
        cancelled.requestCancel();
        return pending;
    }), false);
    wait(service.invoke([&](auto& port) { return port.search(all, cancelled.token(), discarded); }), false);
    auto replaced = pr::completedTask();
    wait(service.invoke([&](auto& port) {
        replaced = port.search(ranked, {}, discarded);
        return port.search(all, {}, kept);
    }));
    wait(replaced, false);
    require(discarded->resultId.isEmpty() && kept->hits.size() == 3, "Superseded results were published");
    const auto previous = kept->resultId;
    command({SessionAction::OpenHistory, {}, temp.filePath("other")});
    command({SessionAction::OpenHistory, {}, location.directory});
    open(history, previous, 0, false);
    auto switching = pr::completedTask();
    wait(service.invoke([&](auto& port) {
        auto pending = port.search(ranked, {}, discarded);
        session.withService([&](auto& commands) {
            switching = commands.command({SessionAction::OpenHistory, {}, temp.filePath("other")});
        });
        return pending;
    }), false);
    wait(switching);
    require(history != initial && view.sessions.isEmpty() && discarded->resultId.isEmpty(), "Cross-history result delivered");
    find(all, false);
    open(history, previous, 0, false);
    command({SessionAction::OpenHistory, {}, location.directory});
    require(history == initial, "Reopened a different history");
    open(history, previous, 0, false);
    require(find(ranked).hits.size() == 2 && gateway->requests.isEmpty(), "Search changed history or called the model");

    watch.reset();
    info.reset();
    wait(instance.stop());
    require(!lookup().hasValue(), "Search service was not retired");
    {
        auto model = kernel.services().find<GatewayPort>({gatewayKey}).value();
        SessionService retiring(model, location, profile);
        pr::CancellationSource lifetime;
        wait(retiring.open(lifetime.token()));
        {
            auto selection = retiring.subscribe([&](const auto& state) { view = state; });
            wait(retiring.command({SessionAction::Select, ungrouped}));
            auto matches = std::make_shared<HistoryResults>();
            wait(retiring.search(ranked, {}, matches));
            require(!matches->hits.isEmpty() && matches->hits.first().sessionId == owner &&
                    view.selectedId == ungrouped, "Missing competing selections");
            QTemporaryFile file(temp.filePath("not-a-directory-XXXXXX"));
            require(file.open(), "Missing blocked history directory");
            SwitchAtDelivery switcher(retiring, file.fileName());
            QCoreApplication::instance()->installEventFilter(&switcher);
            wait(retiring.openHit(initial, matches->resultId, 0));
            QCoreApplication::instance()->removeEventFilter(&switcher);
            require(switcher.switching.has_value(), "History switch never raced the committed hit");
            wait(*switcher.switching, false);
            require(view.selectedId == owner, "A failed history switch hid the committed selection");
            wait(retiring.command({SessionAction::Search, {}, "no such conversation"}));
            require(view.selectedId == owner && view.sessions.isEmpty(), "Worker and published selections diverged");
        }
        auto pending = retiring.search(ranked, {}, discarded);
        lifetime.requestCancel();
        auto closed = retiring.stop();
        wait(pending, false);
        wait(closed);
        require(discarded->resultId.isEmpty(), "Retirement published stale hits");
    }
    require(wait(kernel.close())->value().quiescent, "Session did not drain");
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { verify(); return 0; }
    catch (const std::exception& ex) { std::cerr << ex.what() << '\n'; return 1; }
}
