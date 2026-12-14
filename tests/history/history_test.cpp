#include "history_store.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>
#include <sqlite3.h>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <stdexcept>

using namespace loom_ai;

namespace {
void verify(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

template<class Operation> void expectFailure(Operation operation)
{
    try { operation(); }
    catch (const std::runtime_error&) { return; }
    throw std::runtime_error("Expected storage or admission failure");
}

HistorySubmission question(const QString& conversation)
{
    return {conversation, "request", QStringLiteral("阅读资料"), "replay", "fixed", "replay://local",
            {{QStringLiteral("资料.md"), QByteArray("first\0second", 12), true, "replay://local"}}};
}

void checkHistory(const QString& directory)
{
    QString conversation;
    QString runId;
    qint64 cursor = 0;
    {
        HistoryStore store(directory);
        expectFailure([&] { HistoryStore second(directory); });
        conversation = store.createConversation(QStringLiteral("设计讨论"));
        const QString other = store.createConversation("second");
        auto input = question(conversation);
        const auto first = store.submit(input);
        runId = first.runId;
        input.materials.front().materialId = QStringLiteral("");
        const auto duplicate = store.submit(input);
        verify(duplicate.replayed && duplicate.runId == runId && duplicate.taskId == first.taskId
               && duplicate.attemptId == first.attemptId, "Input replay changed identity");
        input.materials.front().content.append('!');
        expectFailure([&] { store.submit(input); });
        input.requestKey = "another";
        expectFailure([&] { store.submit(input); });
        verify(store.turns(conversation).size() == 1, "Conflicting submission changed history");
        const auto separate = store.submit(question(other));
        verify(store.finish(separate.runId, separate.attemptId, HistoryOutcome::Failed, "offline"),
               "Second conversation could not complete independently");
        verify(store.appendPublicEvent(runId, "upd-1", "progress", "ready"), "New event discarded");
        expectFailure([&] { store.appendPublicEvent(runId, "forged-ref", "reference", "m1"); });
        verify(!store.appendPublicEvent(runId, "upd-1", "progress", "ready"), "Repeated event inserted");
        expectFailure([&] { store.appendPublicEvent(runId, "upd-1", "progress", "changed"); });
        const auto early = store.eventsAfter(conversation, 0);
        verify(early.size() == 2 && early.back().kind == "progress", "Invalid initial event page");
        cursor = early.back().seq;
        verify(!store.finish(runId, "wrong attempt", HistoryOutcome::Completed, "late"), "Stale attempt accepted");
        const auto acceptedId = store.turns(conversation).front().materials.front().materialId;
        expectFailure([&] { store.finish(runId, first.attemptId, HistoryOutcome::Completed, "invalid",
                                        {acceptedId, "out-of-scope"}); });
        verify(store.eventsAfter(conversation, cursor).isEmpty() && store.turns(conversation).front().status == "running",
               "Partial reference or terminal state escaped failed report transaction");
        verify(store.finish(runId, first.attemptId, HistoryOutcome::Completed, QStringLiteral("公开结果"),
                            {acceptedId, acceptedId}),
               "Could not commit final response");
        verify(!store.requestCancel(runId), "Cancelled completed run");
        verify(!store.appendPublicEvent(runId, "late", "progress", "late"), "Accepted late public event");
        auto denied = question(conversation);
        denied.requestKey = "denied";
        denied.materials.front().approvedEndpoint = "https://elsewhere.invalid";
        expectFailure([&] { store.submit(denied); });
        verify(store.turns(conversation).size() == 1, "Invalid material left a task or run behind");
    }
    {
        HistoryStore store(directory);
        const auto history = store.turns(conversation);
        verify(history.size() == 1 && history.front().runId == runId
               && history.front().text == QStringLiteral("公开结果"), "Missing committed result");
        const auto material = history.front().materials.value(0);
        const auto original = question(conversation).materials.front().content;
        verify(!material.materialId.isEmpty() && material.content == original && material.allowModelSend
               && material.approvedEndpoint == "replay://local"
               && material.sha256 == QCryptographicHash::hash(original, QCryptographicHash::Sha256).toHex(),
               "Material bytes, identity, hash or authorization changed");
        const auto remaining = store.eventsAfter(conversation, cursor);
        verify(remaining.size() == 2 && remaining.front().kind == "reference" && remaining.front().text == material.materialId
               && remaining.back().kind == "completed" && remaining.back().text == history.front().text,
               "Cursor lost or duplicated committed event");
        verify(store.eventsAfter(conversation, remaining.back().seq).isEmpty(), "Unexpected replay tail");
        const auto retried = store.retry(history.front().taskId, "retry");
        verify(retried.runId != runId && retried.attemptId != history.front().attemptId
               && retried.taskId == history.front().taskId && store.retry(retried.taskId, "retry").replayed,
               "Retry identity invalid");
        verify(store.requestCancel(retried.runId), "Cancel not recorded");
        verify(!store.finish(retried.runId, retried.attemptId, HistoryOutcome::Completed, "late success"),
               "Completion overrode accepted cancellation");
        verify(store.finish(retried.runId, retried.attemptId, HistoryOutcome::Cancelled, "stopped"),
               "Cancellation did not settle");
        verify(!store.finish(retried.runId, retried.attemptId, HistoryOutcome::Failed, "late failure"),
               "Late terminal update accepted");
        const auto after = store.turns(conversation);
        verify(after.size() == 2 && after.back().status == "cancelled", "Retry missing from history");
        auto newQuestion = question({});
        newQuestion.requestKey = "new-session";
        const auto created = store.submit(newQuestion);
        const auto replay = store.submit(newQuestion);
        verify(!created.conversationId.isEmpty() && replay.conversationId == created.conversationId
               && replay.replayed && created.runId == replay.runId, "New conversation was duplicated on redelivery");
        newQuestion.requestKey = "invalid-new-session";
        newQuestion.materials.front().approvedEndpoint.clear();
        expectFailure([&] { store.submit(newQuestion); });
        verify(store.conversations().size() == 3, "Rejected first prompt left an empty conversation");
    }
}

void checkCrashRecovery(const QString& directory)
{
    QProcess child;
    child.start(QCoreApplication::applicationFilePath(), {"--crash", directory});
    verify(child.waitForFinished(15000) && child.exitStatus() == QProcess::NormalExit
           && child.exitCode() == 0, "Crash fixture failed");
    QString id;
    {
        HistoryStore store(directory);
        const auto conversations = store.conversations();
        verify(conversations.size() == 1, "Crashed conversation not durable");
        id = conversations.front().id;
        const auto turns = store.turns(id);
        const auto events = store.eventsAfter(id, 0);
        verify(turns.size() == 1 && turns.front().status == "interrupted", "Orphan run not interrupted");
        verify(events.size() == 2 && events.back().kind == "interrupted", "Recovery event missing");
    }
    HistoryStore store(directory);
    verify(store.eventsAfter(id, 0).size() == 2, "Recovery event duplicated");
    const auto retried = store.retry(store.turns(id).front().taskId, "after-crash");
    verify(store.finish(retried.runId, retried.attemptId, HistoryOutcome::Completed, "recovered"),
           "Explicit retry after crash failed");
}

void checkUsage(const QString& directory)
{
    QString conversation, branch;
    ModelUsage usage;
    usage.completedCalls = 2;
    usage.reportedCalls = 1;
    usage.inputTokens = 13;
    usage.outputTokens = 4;
    usage.totalTokens = 17;
    {
        HistoryStore store(directory);
        conversation = store.createConversation("usage");
        const auto admitted = store.submit(question(conversation));
        auto bad = usage;
        bad.totalTokens = 100;
        expectFailure([&] { store.finish(admitted.runId, admitted.attemptId, HistoryOutcome::Completed, "bad", {}, bad); });
        verify(!store.statistics(conversation).usage.completedCalls, "Rolled-back usage was counted");
        verify(store.finish(admitted.runId, admitted.attemptId, HistoryOutcome::Completed, "answer", {}, usage),
               "Missing successful usage");
        verify(!store.finish(admitted.runId, admitted.attemptId, HistoryOutcome::Completed, "duplicate", {}, usage),
               "Repeated completion counted usage twice");
        branch = store.branchFrom(admitted.runId);
        const auto retry = store.retry(admitted.taskId, "retry");
        ModelUsage missing;
        missing.completedCalls = 1;
        verify(store.finish(retry.runId, retry.attemptId, HistoryOutcome::Failed, "tool failed", {}, missing),
               "Prior completed model call was dropped after a tool failed");
    }
    HistoryStore reopened(directory);
    const auto stats = reopened.statistics(conversation);
    verify(stats.tasks == 1 && stats.runs == 2 && stats.completedRuns == 1 && stats.usage.reportedCalls == 1
           && stats.usage.completedCalls == 3 && stats.usage.totalTokens == 17, "Session statistics failed to reopen");
    const auto inherited = reopened.statistics(branch);
    verify(inherited.tasks == 1 && inherited.usage.completedCalls == 0, "Branch counted copied calls again");
    bool seen = false;
    for (const auto& event : reopened.eventsAfter(branch, 0)) if (event.kind == "model_usage") seen = true;
    verify(seen, "Copied turn lost public usage evidence");
}

void checkDiagnostics(const QString& directory)
{
    QString conversation, workspace, otherWorkspace, branch, failedId;
    QVector<QString> expectedCodes;
    const auto rememberCode = [&](const HistoryAdmission& admission) {
        const auto& code = admission.diagnosticCode;
        verify(!code.isEmpty() && code != admission.taskId && code != admission.runId && code != admission.attemptId &&
                   code != admission.conversationId && !expectedCodes.contains(code), "Fresh admission reused a correlation code or execution ID");
        expectedCodes.prepend(code);
    };
    const QString privateContent = QStringLiteral("DIAGNOSTIC-PRIVATE");
    ModelUsage usage;
    usage.completedCalls = 2;
    usage.reportedCalls = 1;
    usage.inputTokens = 9007199254740993LL;
    usage.outputTokens = 4;
    usage.totalTokens = usage.inputTokens + usage.outputTokens;
    {
        HistoryStore store(directory);
        workspace = store.createWorkspace("diagnostic workspace");
        otherWorkspace = store.createWorkspace("other diagnostic workspace");
        conversation = store.createConversation(privateContent, workspace);
        const auto empty = store.diagnostics(conversation, false, workspace);
        verify(empty && empty->toJson().object().value("runs").toArray().isEmpty() && empty->correlationCodes().isEmpty(),
               "An empty scoped conversation should return an empty diagnostic snapshot");
        verify(!store.diagnostics(conversation, false, otherWorkspace) &&
                   !store.diagnostics(conversation, false, QString{}) &&
                   !store.diagnostics("missing-conversation", false, std::nullopt),
               "Diagnostics exposed a missing or out-of-scope conversation");

        auto input = question(conversation);
        input.prompt = privateContent;
        input.model = privateContent;
        input.endpoint = QStringLiteral("https://diagnostic-private.invalid");
        input.materials.front().name = privateContent;
        input.materials.front().content = privateContent.toUtf8();
        input.materials.front().approvedEndpoint = input.endpoint;
        const auto failed = store.submit(input);
        rememberCode(failed);
        const auto replay = store.submit(input);
        verify(replay.replayed && replay.runId == failed.runId && replay.diagnosticCode.isEmpty(),
               "A replay reissued the original correlation code");
        failedId = failed.runId;
        verify(store.appendPublicEvent(failed.runId, privateContent + "-request", "approval_requested", privateContent) &&
                   store.appendPublicEvent(failed.runId, privateContent + "-deny", "decision_denied", privateContent) &&
                   store.appendPublicEvent(failed.runId, privateContent + "-failure", "tool_failed", privateContent),
               "Could not store public diagnostic events");
        verify(store.finish(failed.runId, failed.attemptId, HistoryOutcome::Failed, privateContent, {}, usage),
               "Could not settle diagnostic failure");
        const auto retry = store.retry(failed.taskId, "retry-diagnostic");
        rememberCode(retry);
        const auto replayedRetry = store.retry(failed.taskId, "retry-diagnostic");
        verify(replayedRetry.replayed && replayedRetry.runId == retry.runId && replayedRetry.diagnosticCode.isEmpty(),
               "A retried request reissued its correlation code on replay");
        verify(store.requestCancel(retry.runId), "Could not cancel diagnostic retry");
        const auto cancelling = store.diagnostics(conversation, false, std::nullopt);
        verify(cancelling && cancelling->toJson().object().value("runs").toArray().first().toObject().value("status") ==
                   QStringLiteral("cancelling"), "Diagnostics lost an in-progress cancellation");
        verify(store.finish(retry.runId, retry.attemptId, HistoryOutcome::Cancelled, privateContent),
               "Could not settle diagnostic cancellation");
        const auto completed = store.retry(failed.taskId, "complete-diagnostic");
        rememberCode(completed);
        verify(store.finish(completed.runId, completed.attemptId, HistoryOutcome::Completed, privateContent),
               "Could not settle diagnostic completion");
        branch = store.branchFrom(completed.runId);
        input.requestKey = "diagnostic-interruption";
        input.mode = privateContent;
        const auto pending = store.submit(input);
        rememberCode(pending);
        const auto running = store.diagnostics(conversation, false, workspace);
        verify(running && running->toJson().object().value("runs").toArray().first().toObject().value("status") ==
                   QStringLiteral("running"), "Diagnostics changed an outstanding run");
        verify(!pending.runId.isEmpty(), "Could not create an outstanding diagnostic run");
    }
    HistoryStore reopened(directory);
    const auto diagnostic = reopened.diagnostics(conversation, false, workspace);
    verify(diagnostic.has_value(), "Diagnostics could not reopen an in-scope conversation");
    const auto document = diagnostic->toJson();
    const auto report = document.object();
    const auto runs = report.value("runs").toArray();
    verify(report.keys() == QStringList{"runs", "schemaVersion", "truncated"} &&
               report.value("schemaVersion").toInt() == 1 && !report.value("truncated").toBool() && runs.size() == 4,
           "Diagnostics changed its versioned envelope or omitted runs");
    verify(diagnostic->correlationCodes() == expectedCodes, "Correlation codes were not restored in diagnostic JSON row order");
    const auto keys = QStringList{"approvalDenied", "approvalRequested", "index", "inherited", "mode",
                                  "modelUsage", "retry", "status", "toolFailure"};
    for (int index = 0; index < runs.size(); ++index) {
        const auto run = runs.at(index).toObject();
        verify(run.keys() == keys && run.value("index").toInt() == index + 1 && !run.value("inherited").toBool(),
               "A diagnostic record escaped its allowlist or order");
    }
    const auto interrupted = runs.at(0).toObject();
    const auto completed = runs.at(1).toObject();
    const auto cancelled = runs.at(2).toObject();
    const auto failed = runs.at(3).toObject();
    verify(interrupted.value("status") == QStringLiteral("interrupted") && interrupted.value("mode") == QStringLiteral("unknown") &&
               completed.value("status") == QStringLiteral("completed") && completed.value("retry").toBool() &&
               cancelled.value("status") == QStringLiteral("cancelled") && cancelled.value("retry").toBool() &&
               cancelled.value("modelUsage").isNull() && failed.value("status") == QStringLiteral("failed") &&
               failed.value("mode") == QStringLiteral("direct") && !failed.value("retry").toBool() &&
               failed.value("approvalRequested").toBool() && failed.value("approvalDenied").toBool() &&
               failed.value("toolFailure").toBool(), "Diagnostics lost run status, retry, or persisted decision evidence");
    const auto modelUsage = failed.value("modelUsage").toObject();
    verify(modelUsage.keys() == QStringList{"completedCalls", "inputTokens", "outputTokens", "reportedCalls", "totalTokens"} &&
               modelUsage.value("inputTokens") == QString::number(usage.inputTokens) &&
               modelUsage.value("totalTokens") == QString::number(usage.totalTokens),
           "Diagnostic usage changed fields or lost integer precision");
    const auto json = document.toJson(QJsonDocument::Compact);
    verify(!json.contains(privateContent.toUtf8()) && !json.contains("diagnostic-private.invalid") &&
               !json.contains(conversation.toUtf8()) && !json.contains(workspace.toUtf8()) && !json.contains(failedId.toUtf8()),
           "Diagnostic export leaked content, a route, or a stored identifier");
    for (const auto& code : expectedCodes)
        verify(!json.contains(code.toUtf8()), "Diagnostic JSON exported a copy-only correlation code");

    const auto child = reopened.diagnostics(branch, false, workspace);
    verify(child.has_value(), "Diagnostics lost the inherited conversation");
    const auto inherited = child->toJson().object().value("runs").toArray();
    verify(inherited.size() == 3 && inherited.last().toObject().value("inherited").toBool() &&
               inherited.last().toObject().value("modelUsage").isNull() && child->correlationCodes() == QVector<QString>(3),
           "Branch diagnostics inherited usage or a source correlation code");
    reopened.setArchived(conversation, true);
    verify(!reopened.diagnostics(conversation, false, workspace) &&
               reopened.diagnostics(conversation, true, workspace).has_value(), "Diagnostics ignored the archive boundary");
}

void checkDiagnosticsLimit(const QString& directory)
{
    HistoryStore store(directory);
    const auto conversation = store.createConversation("diagnostic window");
    auto input = question(conversation);
    const auto oldest = store.submit(input);
    verify(store.finish(oldest.runId, oldest.attemptId, HistoryOutcome::Failed, "out of window"),
           "Could not create the first attempt");
    for (int index = 0; index < 99; ++index) {
        input.requestKey = QStringLiteral("fill-diagnostics-%1").arg(index);
        const auto run = store.submit(input);
        verify(store.finish(run.runId, run.attemptId, HistoryOutcome::Completed, "filler"),
               "Could not fill the diagnostic window");
    }
    const auto latest = store.retry(oldest.taskId, "retry-outside-window");
    const auto snapshot = store.diagnostics(conversation, false, std::nullopt);
    verify(snapshot.has_value(), "Could not open the diagnostic window");
    const auto report = snapshot->toJson().object();
    const auto runs = report.value("runs").toArray();
    verify(runs.size() == 100 && report.value("truncated").toBool() &&
               runs.first().toObject().value("retry").toBool() && runs.last().toObject().value("index").toInt() == 100,
           "Diagnostic limit lost the retry outside the latest 100 runs");
    const auto codes = snapshot->correlationCodes();
    verify(codes.size() == runs.size() && codes.first() == latest.diagnosticCode && !codes.contains(oldest.diagnosticCode),
           "Correlation code rows escaped the diagnostic limit or order");
}

void checkLegacyDiagnosticCodes(const QString& directory)
{
    QString conversation;
    {
        HistoryStore store(directory);
        conversation = store.createConversation("legacy diagnostic run");
        const auto legacy = store.submit(question(conversation));
        verify(store.finish(legacy.runId, legacy.attemptId, HistoryOutcome::Completed, "legacy answer"),
               "Could not seed the legacy diagnostic run");
    }
    {
        sqlite3* raw = nullptr;
        const auto path = QDir(directory).filePath("history.sqlite3").toUtf8();
        const auto result = sqlite3_open(path.constData(), &raw);
        std::unique_ptr<sqlite3, decltype(&sqlite3_close)> database(raw, sqlite3_close);
        verify(result == SQLITE_OK && sqlite3_exec(raw, "DROP TABLE run_diagnostic_codes_v1", nullptr, nullptr, nullptr) == SQLITE_OK,
               "Could not remove the additive code table to represent the previous release");
    }
    HistoryStore upgraded(directory);
    auto next = question(conversation);
    next.requestKey = "new-diagnostic-run";
    const auto fresh = upgraded.submit(next);
    const auto diagnostics = upgraded.diagnostics(conversation, false, std::nullopt);
    verify(!fresh.diagnosticCode.isEmpty() && diagnostics &&
               diagnostics->correlationCodes() == QVector<QString>{fresh.diagnosticCode, QString{}},
           "An old run was assigned a retroactive code or lost its position");
}

void checkImages(const QString& directory)
{
    const QString endpoint("http://127.0.0.1:8000/v1/chat/completions");
    const QString model("vision-fixture");
    const auto png = QByteArray::fromBase64("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+/pLYAAAAASUVORK5CYII=");
    const auto sha = QCryptographicHash::hash(png, QCryptographicHash::Sha256).toHex();
    HistoryAdmission admitted;
    {
        HistoryStore store(directory);
        HistorySubmission input{{}, "image", "what is in this picture?", "vllm", model, endpoint};
        input.image = HistoryImage{QStringLiteral("样图.png"), png, "image/png", {}};
        admitted = store.submit(input);
        verify(store.submit(input).runId == admitted.runId && store.submit(input).replayed,
               "Image delivery did not reuse the original admission");

        auto bad = input;
        bad.image->content[16] = 0x10;
        expectFailure([&] { store.submit(bad); });
        bad = input;
        bad.image->name = "alternate.png";
        expectFailure([&] { store.submit(bad); });

        bad = input;
        bad.requestKey = "invalid-image";
        bad.image->sha256 = QByteArray(64, '0');
        expectFailure([&] { store.submit(bad); });
        bad.image->sha256.clear();
        bad.image->mimeType = "image/jpeg";
        expectFailure([&] { store.submit(bad); });
        bad.image = input.image;
        bad.image->name = "C:/private/fixture.png";
        expectFailure([&] { store.submit(bad); });
        bad.image = input.image;
        bad.image->content.resize(4 * 1024 * 1024 + 1);
        expectFailure([&] { store.submit(bad); });
        bad.image = input.image;
        bad.mode = "agent";
        expectFailure([&] { store.submit(bad); });
        bad.mode = "direct";
        bad.endpoint = "https://elsewhere.invalid/v1/chat/completions";
        expectFailure([&] { store.submit(bad); });
        bad.endpoint = endpoint;
        bad.materials.append({"manual.txt", "text", true, endpoint});
        expectFailure([&] { store.submit(bad); });
        verify(store.conversations().size() == 1 && store.turns(admitted.conversationId).size() == 1,
               "Rejected image input left a conversation or task behind");
        verify(store.finish(admitted.runId, admitted.attemptId, HistoryOutcome::Completed, "one blue square"),
               "Image task did not settle");
    }
    {
        HistoryStore store(directory);
        const auto& conversation = admitted.conversationId;
        const auto turn = store.turns(conversation).front();
        verify(turn.image && turn.image->name == QStringLiteral("样图.png") && turn.image->content.isEmpty() &&
               turn.image->mimeType == "image/png" && turn.image->sha256 == sha && turn.materials.isEmpty(),
               "Restored transcript lost image metadata or loaded image bytes into legacy materials");
        verify(!store.turns(conversation, HistoryTurnScope::OrdinaryContext).front().image,
               "Image metadata escaped into ordinary context");
        verify(store.searchMessages("blue square").size() == 1 && store.searchMessages(QStringLiteral("样图.png")).isEmpty(),
               "Image attachment changed message-only search behavior");
        const auto restored = store.imageForRetry(conversation, turn.taskId, model, endpoint);
        verify(restored && restored->content == png && restored->sha256 == sha, "Original image snapshot failed to restore");
        verify(!store.imageForRetry(conversation, turn.taskId, "changed-model", endpoint) &&
               !store.imageForRetry(conversation, turn.taskId, model, "http://127.0.0.1:8001/v1/chat/completions") &&
               !store.imageForRetry("other", turn.taskId, model, endpoint), "Image was released for the wrong owner or route");
        const auto preview = store.imageForPreview(conversation, admitted.runId, false, QString{});
        verify(preview && preview->name == turn.image->name && preview->content == png && preview->sha256 == sha,
               "Local preview did not restore the saved image by Run");
        const auto otherConversation = store.createConversation("Unrelated conversation");
        verify(!store.imageForPreview(otherConversation, admitted.runId, false, {}) &&
               !store.imageForPreview(conversation, turn.taskId, false, {}),
               "Local preview released an image without the matching conversation and Run");
        const auto workspace = store.createWorkspace("Photo conversation workspace");
        const auto otherWorkspace = store.createWorkspace("Unrelated workspace");
        store.moveConversation(conversation, workspace);
        verify(!store.imageForPreview(conversation, admitted.runId, false, QString{}) &&
               !store.imageForPreview(conversation, admitted.runId, false, otherWorkspace) &&
               store.imageForPreview(conversation, admitted.runId, false, workspace) &&
               store.imageForPreview(conversation, admitted.runId, false, {}),
               "Local preview did not verify the workspace as currently persisted");
        store.setArchived(conversation, true);
        verify(!store.imageForPreview(conversation, admitted.runId, false, workspace) &&
               store.imageForPreview(conversation, admitted.runId, true, workspace),
               "Local preview ignored the archive scope");
        store.setArchived(conversation, false);
        expectFailure([&] { store.retry(turn.taskId, "retry"); });
        expectFailure([&] { store.retry(turn.taskId, "retry", QByteArray(64, '0')); });
        const auto retry = store.retry(turn.taskId, "retry", sha);
        verify(retry.runId != admitted.runId && retry.taskId == admitted.taskId && store.retry(turn.taskId, "retry", sha).replayed,
               "Approved image retry did not create a distinct, idempotent attempt");
        verify(store.finish(retry.runId, retry.attemptId, HistoryOutcome::Cancelled, "stopped"), "Image retry did not settle");
        const auto retryPreview = store.imageForPreview(conversation, retry.runId, false, workspace);
        verify(retryPreview && retryPreview->content == png, "Retry lost the locally stored image preview");

        const auto branch = store.branchFrom(admitted.runId);
        const auto copied = store.turns(branch).front();
        verify(copied.taskId != turn.taskId && copied.materials.isEmpty() && copied.image && copied.image->sha256 == sha &&
               copied.image->content.isEmpty() && !store.turns(branch, HistoryTurnScope::OrdinaryContext).front().image,
               "Branch did not preserve photo metadata without forwarding it");
        const auto branchImage = store.imageForRetry(branch, copied.taskId, model, endpoint);
        verify(branchImage && branchImage->content == png && !store.imageForRetry(branch, turn.taskId, model, endpoint),
               "Branch retry did not validate the copied task's own scope");
        const auto branchPreview = store.imageForPreview(branch, copied.runId, false, workspace);
        verify(branchPreview && branchPreview->content == png && branchPreview->sha256 == sha &&
               !store.imageForPreview(branch, admitted.runId, false, workspace) &&
               !store.imageForPreview(conversation, copied.runId, false, workspace),
               "Branch preview did not use the copied Run's own scope");
    }
    {
        sqlite3* raw = nullptr;
        const auto opened = sqlite3_open_v2((directory + "/history.sqlite3").toUtf8().constData(), &raw, SQLITE_OPEN_READWRITE, nullptr);
        const std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> legacy(raw, sqlite3_close_v2);
        verify(opened == SQLITE_OK, "Legacy SQL fixture could not read the image database");
        sqlite3_stmt* statement = nullptr;
        const auto prepared = sqlite3_prepare_v2(raw, "SELECT user_version,(SELECT count(*) FROM materials) FROM pragma_user_version",
                                                 -1, &statement, nullptr);
        std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> proof(statement, sqlite3_finalize);
        verify(prepared == SQLITE_OK && sqlite3_step(statement) == SQLITE_ROW && sqlite3_column_int(statement, 0) == 10 &&
               sqlite3_column_int(statement, 1) == 0, "Image data reached legacy material rows or changed the history schema version");
        proof.reset();
        verify(sqlite3_exec(raw, "UPDATE task_image_snapshots_v1 SET content=CAST(substr(content,1,16)||X'10'||substr(content,18) AS BLOB)",
                            nullptr, nullptr, nullptr) == SQLITE_OK, "Could not simulate image data corruption");
    }
    HistoryStore reopened(directory);
    verify(!reopened.imageForRetry(admitted.conversationId, admitted.taskId, model, endpoint),
           "Corrupted image was available for retry");
    verify(!reopened.imageForPreview(admitted.conversationId, admitted.runId, false, {}),
           "Corrupted image was available for preview");
    expectFailure([&] { reopened.retry(admitted.taskId, "after-corruption", sha); });
    verify(reopened.turns(admitted.conversationId).size() == 2, "Corrupted image retry added a Run");
}
HistoryUserQuestionWire questionWire(const ports::UserQuestionBatch& batch)
{
    const auto& item = batch.questions.front();
    const QJsonObject arguments{{"questions", QJsonArray{QJsonObject{{"id", item.id}, {"question", item.prompt}}}}};
    const QJsonObject function{{"name", ports::userQuestionToolName},
        {"arguments", QString::fromUtf8(QJsonDocument(arguments).toJson(QJsonDocument::Compact))}};
    return {{}, {{"id", batch.modelCallId}, {"type", "function"}, {"function", function}}};
}

void checkUserQuestions(const QString& directory)
{
    using ports::UserQuestionBatch;
    using ports::UserQuestionScope;
    using ports::UserQuestionSubmission;
    using State = HistoryUserQuestionState;

    QString workspace;
    QString otherWorkspace;
    HistorySubmission input{{}, "question-first", QStringLiteral("配置报告"), "replay", "fixed", "local:replay",
        {}, "agent", "user-question"};
    const QJsonArray baseline{QJsonObject{{"role", "user"}, {"content", "Older prompt"}},
        QJsonObject{{"role", "assistant"}, {"content", "Older reply"}},
        QJsonObject{{"role", "user"}, {"content", input.prompt}}};
    const ModelUsage usage{{10, 2, 12}, 1, 1};
    auto batchFor = [](const UserQuestionScope& scope, int sequence) {
        return UserQuestionBatch{scope, sequence, QStringLiteral("call_%1").arg(sequence),
            {{QStringLiteral("question"), QStringLiteral("选择格式"), {}, {}, false}}};
    };
    auto submissionFor = [](const UserQuestionBatch& batch) {
        return UserQuestionSubmission{ports::userQuestionDigest(batch),
            {{QStringLiteral("question"), {}, QStringLiteral("纯文本"), false}}};
    };
    UserQuestionScope scope;
    UserQuestionBatch first, second;
    QString changedRouteConversation;
    UserQuestionBatch changedRoute, changedWire;
    QString changedRouteTask;
    {
        HistoryStore store(directory);
        workspace = store.createWorkspace("original");
        otherWorkspace = store.createWorkspace("other");
        input.conversationId = store.createConversation("questions", workspace);
        const auto admission = store.submit(input);
        scope = {store.reminderScope(), input.conversationId, workspace, admission.runId};
        const QJsonArray wrong{QJsonObject{{"role", "user"}, {"content", "Different prompt"}}};
        verify(!store.openUserQuestion(admission, scope, wrong), "Question froze the wrong prompt");
        verify(store.openUserQuestion(admission, scope, baseline), "Question opening failed");
        first = batchFor(scope, 1);
        second = batchFor(scope, 2);
        verify(!store.saveUserQuestionBatch(scope, second, questionWire(second), usage), "Question skipped a sequence");
        verify(store.saveUserQuestionBatch(scope, first, questionWire(first), usage), "First question did not pause run");
        verify(store.turns(scope.conversationId).first().status == "awaiting_input", "Wait status is not authoritative");
        verify(store.turns(scope.conversationId, HistoryTurnScope::OrdinaryContext).isEmpty(), "Unanswered question entered context");
        verify(!store.requestCancel(scope.runId), "Generic cancel modified a question wait");
        auto conflicting = input;
        conflicting.requestKey = "competing-direct";
        conflicting.mode = "direct";
        conflicting.presetId.clear();
        expectFailure([&] { store.submit(conflicting); });
        expectFailure([&] { store.branchFrom(scope.runId); });
    }
    {
        HistoryStore store(directory);
        const auto pending = store.userQuestion(scope.conversationId, false, workspace);
        verify(pending && pending->state == State::Pending && pending->baseline == baseline &&
               pending->exchanges.size() == 1 && pending->exchanges.first().wire.toolCall == questionWire(first).toolCall,
               "Question or exact prior wire was lost on reopen");
        verify(!store.userQuestion(scope.conversationId, false, otherWorkspace), "Question was visible in another workspace");
        verify(!store.claimUserQuestion(scope, ports::userQuestionDigest(first)), "Unanswered question was claimed");
        auto staleScope = scope;
        staleScope.workspaceId = otherWorkspace;
        verify(!store.answerUserQuestion(staleScope, submissionFor(first)), "Wrong workspace could answer");
        verify(store.answerUserQuestion(scope, submissionFor(first)).has_value(), "First answer was not saved");
        verify(store.answerUserQuestion(scope, submissionFor(first)).has_value(), "Exact durable answer was not idempotent");
        auto divergent = submissionFor(first);
        divergent.answers[0].customText = "changed answer";
        verify(!store.answerUserQuestion(scope, divergent), "Accepted answer was overwritten");
    }
    {
        HistoryStore store(directory);
        const auto accepted = store.userQuestion(scope.conversationId, false, workspace);
        verify(accepted && accepted->state == State::Answered && accepted->exchanges.first().submission.has_value(),
               "Accepted answer did not survive restart before claim");
        verify(store.claimUserQuestion(scope, ports::userQuestionDigest(first)).has_value(), "Accepted answer was not claimed");
        verify(!store.claimUserQuestion(scope, ports::userQuestionDigest(first)), "Claim was replayed");
        verify(store.saveUserQuestionBatch(scope, second, questionWire(second), usage), "Second question did not pause same run");
        verify(!store.answerUserQuestion(scope, submissionFor(first)), "Earlier answer accepted on latest batch");
        verify(store.answerUserQuestion(scope, submissionFor(second)).has_value() &&
               store.claimUserQuestion(scope, ports::userQuestionDigest(second)).has_value(), "Second answer could not resume");
        verify(!store.finish(scope.runId, accepted->admission.attemptId, HistoryOutcome::Completed, "generic"),
               "Generic completion bypassed the question state machine");
        verify(store.finishUserQuestion(scope, HistoryOutcome::Completed, "public answer", usage), "Final answer did not settle run");
        const auto turns = store.turns(scope.conversationId, HistoryTurnScope::OrdinaryContext);
        const auto stats = store.statistics(scope.conversationId);
        verify(turns.size() == 1 && turns.first().text == "public answer" && turns.first().runId == scope.runId &&
               stats.usage.completedCalls == 3 && stats.usage.totalTokens == 36,
               "Final answer or aggregate usage did not stay on original run");
        const auto branch = store.branchFrom(scope.runId);
        verify(store.turns(branch).size() == 1 && store.userQuestions(branch, false, workspace).isEmpty(),
               "Fork copied the private question ledger");

        input.requestKey = "question-moved";
        const auto movedRun = store.submit(input);
        const UserQuestionScope moved{scope.historyId, scope.conversationId, workspace, movedRun.runId};
        const auto batch = batchFor(moved, 1);
        verify(store.openUserQuestion(movedRun, moved, baseline) && store.saveUserQuestionBatch(moved, batch, questionWire(batch), {}),
               "Moved fixture failed to pause");
        store.moveConversation(scope.conversationId, otherWorkspace);
        store.moveConversation(scope.conversationId, workspace);
        const auto all = store.userQuestions(scope.conversationId, false, workspace);
        verify(all.size() == 2 && all.first().state == State::Expired && all.last().state == State::Completed &&
               !store.answerUserQuestion(moved, submissionFor(batch)), "Move away and back reactivated a prior question");
        input.requestKey = "question-interrupted";
        const auto started = store.submit(input);
        scope.runId = started.runId;
        first = batchFor(scope, 1);
        verify(store.openUserQuestion(started, scope, baseline) && store.saveUserQuestionBatch(scope, first, questionWire(first), {}) &&
               store.answerUserQuestion(scope, submissionFor(first)) && store.claimUserQuestion(scope, ports::userQuestionDigest(first)),
               "Interrupted fixture failed to claim");
    }
    {
        HistoryStore store(directory);
        const auto interrupted = store.userQuestion(scope.conversationId, false, workspace);
        verify(interrupted && interrupted->state == State::Interrupted &&
               !store.claimUserQuestion(scope, ports::userQuestionDigest(first)), "Restart permitted replay of a claimed question");
        input.requestKey = "question-cancel";
        const auto cancelled = store.submit(input);
        scope.runId = cancelled.runId;
        const auto batch = batchFor(scope, 1);
        verify(store.openUserQuestion(cancelled, scope, baseline) && store.saveUserQuestionBatch(scope, batch, questionWire(batch), usage) &&
               store.cancelUserQuestion(scope, ports::userQuestionDigest(batch)) &&
               store.cancelUserQuestion(scope, ports::userQuestionDigest(batch)) &&
               !store.answerUserQuestion(scope, submissionFor(batch)), "Exact cancellation was not terminal and idempotent");

        input.requestKey = "question-archive";
        const auto archiveAdmission = store.submit(input);
        scope.runId = archiveAdmission.runId;
        const auto archived = batchFor(scope, 1);
        verify(store.openUserQuestion(archiveAdmission, scope, baseline) &&
               store.saveUserQuestionBatch(scope, archived, questionWire(archived), {}), "Archive fixture failed to pause");
        store.setArchived(scope.conversationId, true);
        const auto archivedRecord = store.userQuestion(scope.conversationId, true, workspace);
        verify(archivedRecord && archivedRecord->state == State::Expired &&
               !store.answerUserQuestion(scope, submissionFor(archived)), "Archived question remained actionable");
        store.setArchived(scope.conversationId, false);
        verify(!store.claimUserQuestion(scope, ports::userQuestionDigest(archived)), "Restoring a conversation revived an expired question");

        input.requestKey = "changed-wire";
        const auto wireAdmission = store.submit(input);
        scope.runId = wireAdmission.runId;
        changedWire = batchFor(scope, 1);
        verify(store.openUserQuestion(wireAdmission, scope, baseline) &&
               store.saveUserQuestionBatch(scope, changedWire, questionWire(changedWire), {}), "Wire corruption fixture failed to pause");
        changedRouteConversation = store.createConversation("changed route", workspace);
        input.conversationId = changedRouteConversation;
        input.requestKey = "changed-route";
        const auto routeAdmission = store.submit(input);
        changedRouteTask = routeAdmission.taskId;
        const UserQuestionScope routeScope{scope.historyId, changedRouteConversation, workspace, routeAdmission.runId};
        changedRoute = batchFor(routeScope, 1);
        verify(store.openUserQuestion(routeAdmission, routeScope, baseline) &&
               store.saveUserQuestionBatch(routeScope, changedRoute, questionWire(changedRoute), {}), "Route corruption fixture failed to pause");
    }
    {
        sqlite3* raw = nullptr;
        const auto path = QDir(directory).filePath("history.sqlite3").toUtf8();
        const auto opened = sqlite3_open_v2(path.constData(), &raw, SQLITE_OPEN_READWRITE, nullptr);
        std::unique_ptr<sqlite3, decltype(&sqlite3_close)> database(raw, sqlite3_close);
        const auto sql = QStringLiteral("UPDATE user_question_batches_v1 SET assistant_text='changed text' WHERE run='%1'; "
                                        "UPDATE tasks SET endpoint='local:changed' WHERE id='%2';")
                             .arg(changedWire.scope.runId, changedRouteTask).toUtf8();
        verify(opened == SQLITE_OK && sqlite3_exec(raw, sql.constData(), nullptr, nullptr, nullptr) == SQLITE_OK,
               "Could not alter scoped wire and route fixtures");
    }
    {
        HistoryStore store(directory);
        verify(!store.answerUserQuestion(changedWire.scope, submissionFor(changedWire)),
               "Question accepted a changed wire envelope");
        verify(!store.userQuestion(changedRouteConversation, false, workspace) &&
               !store.answerUserQuestion(changedRoute.scope, submissionFor(changedRoute)), "Question accepted a changed model route");
    }
}
void checkTemplateWorkflows(const QString& directory)
{
    using ports::WorkflowRunIdentity;
    using ports::WorkflowRunSnapshot;
    using ports::WorkflowStageState;
    using Status = ports::WorkflowStatus;
    const QString templateId = "requirements-coverage/v1";
    const QString extract = "extract-requirements";
    const QString review = "review-coverage";
    const QVector<ports::WorkflowTextField> fields{{"requirements", QStringLiteral("验收项只驻留在私有工作流")},
                                                   {"proposal", QStringLiteral("方案只驻留在私有工作流")}};
    const QByteArray extractionDigest(64, 'a');
    const QByteArray reviewDigest(64, 'b');
    const QJsonObject response{{"requirements", QJsonArray{QJsonObject{{"criterion", "Title"}, {"quote", "original"}}}}};
    const QJsonObject reviewed{{"coverage", QJsonArray{QJsonObject{{"id", "R1"}, {"status", "covered"}}}}};
    const ModelUsage usage{{10, 2, 12}, 1, 1};
    const QVector<WorkflowStageState> done{{extract, "Extract", Status::Completed, {}},
        {review, "Review", Status::Completed, {}}, {"publish-report", "Publish", Status::Completed, {}}};
    HistorySubmission input{{}, "workflow-1", "Acceptance review", "replay", "fixed", "local:replay", {}, "agent", "workflow-template"};
    WorkflowRunIdentity identity;
    QString alternate;
    {
        HistoryStore store(directory);
        input.workspaceId = store.createWorkspace("original");
        alternate = store.createWorkspace("alternate");
        const auto started = store.startWorkflow(input, templateId, fields);
        verify(started && ports::validWorkflowRequest(started->request) && started->snapshot.status == Status::Pending,
               "Workflow admission did not pin the exact field and model route");
        identity = started->request.identity;
        verify(store.conversation(identity.owner.conversationId)->preferredPreset.isEmpty(),
               "Launching a template changed the ordinary composer preset");
        const auto replay = store.startWorkflow(input, templateId, fields);
        verify(replay && replay->admission.replayed && replay->admission.runId == identity.owner.runId,
               "Exact repeated command created a duplicate workflow");
        auto changed = fields;
        changed[0].text += " altered";
        expectFailure([&] { store.startWorkflow(input, templateId, changed); });
        input.conversationId = identity.owner.conversationId;
        const auto publicTurn = store.turns(input.conversationId).first();
        verify(publicTurn.prompt == input.prompt && publicTurn.text.isEmpty() && store.searchMessages(fields.first().text).isEmpty(),
               "Workflow inputs leaked into public history or search");
        verify(!store.workflowHasAttempts(identity) && !store.workflowExtraction(identity), "Inspection issued a model receipt");
        auto running = done;
        running[1].status = Status::Running;
        running[2].status = Status::Pending;
        verify(store.saveWorkflowSnapshot({identity, Status::Running, running, {}}), "Running snapshot was not admitted");
        const auto first = store.reserveWorkflowStage(identity, extract, 2, extractionDigest);
        verify(first && !first->cached && !store.reserveWorkflowStage(identity, extract, 2, extractionDigest) &&
               !store.reserveWorkflowStage(identity, extract, 3, extractionDigest),
               "Model call reservation was not at most once per attempt");
        verify(!store.finishWorkflowStage(identity, extract, 2, reviewDigest, response, usage) &&
               store.finishWorkflowStage(identity, extract, 2, extractionDigest, response, usage),
               "Workflow stage request proof was not checked");
        verify(store.workflowExtraction(identity) == std::optional<QJsonObject>{response}, "Exact extraction was not saved");
        verify(store.reserveWorkflowStage(identity, review, 4, reviewDigest).has_value(), "Review was not reserved");
    }
    {
        HistoryStore store(directory);
        const auto records = store.workflows(input.conversationId, false, input.workspaceId);
        verify(records.size() == 1 && records.first().snapshot.status == Status::Interrupted &&
               records.first().snapshot.stages.at(0).status == Status::Completed &&
               records.first().snapshot.stages.at(1).status == Status::Interrupted && store.workflowHasAttempts(identity),
               "Cold restart failed to preserve stage progress and interrupt the active run");
        verify(store.workflows(input.conversationId, false, alternate).isEmpty(), "Workflow private request crossed workspaces");
        auto wrong = identity;
        wrong.modelBindingSha256 = reviewDigest;
        verify(!store.claimWorkflow(wrong) && !store.workflowExtraction(wrong), "Changed model authority was accepted");
        verify(!store.saveWorkflowSnapshot({identity, Status::Completed, done, "public report"}),
               "Ordinary callback adopted an interrupted terminal result without explicit inspect");
        verify(store.claimWorkflow(identity).has_value() && !store.claimWorkflow(identity), "Resume claim was reusable");
        verify(!store.finishWorkflowStage(identity, review, 4, reviewDigest, reviewed, usage),
               "Old in-flight stage finished across an interruption");
        const auto reused = store.reserveWorkflowStage(identity, extract, 7, extractionDigest);
        verify(reused && reused->cached == std::optional<QJsonObject>{response} &&
               !store.finishWorkflowStage(identity, extract, 7, extractionDigest, response, usage) &&
               !store.reserveWorkflowStage(identity, extract, 8, reviewDigest), "Cache was replaced or billed twice");
        const auto pending = store.reserveWorkflowStage(identity, review, 8, reviewDigest);
        verify(pending && !pending->cached && store.finishWorkflowStage(identity, review, 8, reviewDigest, reviewed, usage),
               "A deliberate new attempt failed to settle");
        verify(store.saveWorkflowSnapshot({identity, Status::Interrupted, done, {}}), "Terminal-gap fixture failed to persist");
    }
    {
        HistoryStore store(directory);
        auto direct = input;
        direct.mode = "direct";
        direct.presetId.clear();
        direct.requestKey = "workflow-neighbor";
        direct.prompt = "Independent work";
        const auto other = store.submit(direct);
        verify(!store.claimWorkflow(identity), "Workflow resume overlapped another active run");
        verify(store.saveWorkflowSnapshot({identity, Status::Completed, done, "public report"}, true),
               "A scoped terminal inspect could not adopt the existing result");
        verify(store.finish(other.runId, other.attemptId, HistoryOutcome::Completed, "independent result"), "Neighbor failed");
        const auto turns = store.turns(input.conversationId, HistoryTurnScope::OrdinaryContext);
        const auto stats = store.statistics(input.conversationId);
        verify(turns.size() == 1 && turns.first().text == "independent result" && stats.usage.completedCalls == 2 &&
               stats.usage.totalTokens == 24, "Report entered ordinary context or cached stages inflated model usage");
        store.setPreferredPreset(input.conversationId, "materials");
        const auto branch = store.branchFrom(identity.owner.runId);
        verify(store.turns(branch).size() == 1 && store.turns(branch).first().text == "public report" &&
               store.workflows(branch, false, input.workspaceId).isEmpty() && store.conversation(branch)->preferredPreset == "materials",
               "Fork lost its public report or inherited a workflow-only route");

        input.requestKey = "cancel-workflow";
        const auto cancellable = store.startWorkflow(input, templateId, fields);
        verify(cancellable.has_value(), "Cancel fixture could not start");
        const auto& cancelIdentity = cancellable->request.identity;
        verify(store.cancelWorkflow(cancelIdentity) && store.cancelWorkflow(cancelIdentity) &&
               !store.reserveWorkflowStage(cancelIdentity, extract, 1, extractionDigest), "Cancelled workflow remained actionable");
        input.requestKey = "move-workflow";
        const auto moving = store.startWorkflow(input, templateId, fields);
        verify(moving.has_value(), "Move fixture could not start");
        const auto& moved = moving->request.identity;
        store.moveConversation(input.conversationId, alternate);
        verify(store.workflows(input.conversationId, false, alternate).isEmpty(), "Moved workflow inputs were exposed");
        store.moveConversation(input.conversationId, input.workspaceId);
        const auto visible = store.workflows(input.conversationId, false, input.workspaceId);
        verify(!visible.isEmpty() && visible.front().revoked && visible.front().snapshot.status == Status::Interrupted &&
               !store.claimWorkflow(moved) && !store.cancelWorkflow(moved), "Move away and back renewed revoked authority");

        input.requestKey = "archive-workflow";
        const auto archivedWorkflow = store.startWorkflow(input, templateId, fields);
        verify(archivedWorkflow.has_value(), "Archive fixture could not start");
        const auto& archived = archivedWorkflow->request.identity;
        verify(store.saveWorkflowSnapshot({archived, Status::Interrupted, {}, {}}), "Archive fixture could not interrupt");
        store.setArchived(input.conversationId, true);
        const auto archiveView = store.workflows(input.conversationId, true, input.workspaceId);
        verify(!archiveView.isEmpty() && archiveView.front().revoked &&
               archiveView.front().snapshot.status == Status::Interrupted, "Archive left active authority running");
        store.setArchived(input.conversationId, false);
        verify(!store.claimWorkflow(archived) && !store.saveWorkflowSnapshot({archived, Status::Completed, done, "stale report"}, true),
               "Restoring the conversation renewed revoked authority");
    }
}

void checkTemplateSchedules(const QString& directory)
{
    using Status = ports::WorkflowStatus;
    using State = HistoryTemplateScheduleState;
    using Decision = TemplateScheduleResolution::Decision;
    const HistoryScheduledRoute route{"vllm", "scheduled-review", "http://127.0.0.1:8000/v1/chat/completions"};
    auto changedRoute = route;
    changedRoute.model = "other-model";
    const QVector<ports::WorkflowTextField> fields{{"requirements", "Private approved requirements"},
                                                   {"proposal", "Private approved proposal"}};
    const QVector<ports::WorkflowStageState> done{{"extract-requirements", "Extract", Status::Completed, {}},
        {"review-coverage", "Review", Status::Completed, {}}, {"publish-report", "Publish", Status::Completed, {}}};
    const QByteArray digest(64, 'a');
    const QJsonObject response{{"requirements", QJsonArray{"Title"}}};
    const ModelUsage usage{{10, 2, 12}, 1, 1};
    HistoryTemplateScheduleGrant grant;
    TemplateScheduleOccurrence occurrence;
    ports::WorkflowRunIdentity identity;
    QString workspace, alternate, conversation;
    const auto databaseName = QStringLiteral("history.sqlite3");
    const auto fileName = QDir(directory).filePath(databaseName).toUtf8();
    const auto userVersion = [&] {
        sqlite3* raw = nullptr;
        const auto opened = sqlite3_open_v2(fileName.constData(), &raw, SQLITE_OPEN_READONLY, nullptr);
        const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
        verify(opened == SQLITE_OK, "Could not read history schema version");
        sqlite3_stmt* query = nullptr;
        const auto prepared = sqlite3_prepare_v2(raw, "PRAGMA user_version", -1, &query, nullptr);
        const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(query, sqlite3_finalize);
        verify(prepared == SQLITE_OK && sqlite3_step(query) == SQLITE_ROW, "History schema version is missing");
        return sqlite3_column_int(query, 0);
    };
    {
        HistoryStore store(directory);
        workspace = store.createWorkspace("Scheduled owner");
        alternate = store.createWorkspace("Other workspace");
        conversation = store.createConversation("Template schedule", workspace);
    }
    verify(userVersion() == 10, "History with no template schedule lost older compatibility");
    {
        HistoryStore store(directory);
        const auto once = ports::ScheduledWorkflowDefinition{"once-1", store.templateScheduleScope(), conversation, 2000};
        verify(once.scope != store.scheduledWorkflowScope() && once.scope != store.templateScheduleScope(true) &&
               store.templateScheduleScope(true) != store.recurringWorkflowScope(), "Template timing scopes overlapped another scheduler");
        grant = {once, workspace, "Review template", "requirements-coverage/v1", fields, route, 3000, 1};
        verify(store.saveTemplateSchedule(grant, 1000).has_value() && store.saveTemplateSchedule(grant, 1000).has_value() &&
               store.markTemplateScheduleArmed(once), "Template grant registration was not exact and durable");
        auto changed = grant;
        changed.fields[0].text += " altered";
        verify(!store.saveTemplateSchedule(changed, 1000), "Template grant silently authorized different inputs");
        auto wrongOwner = once;
        wrongOwner.scope = store.scheduledWorkflowScope();
        verify(store.resolveTemplateSchedule(ports::ScheduledWorkflowEntry{wrongOwner, 2000}, route, true, 2000).decision == Decision::Wait &&
               store.resolveTemplateSchedule(ports::ScheduledWorkflowEntry{once, 2000}, route, true, 1999).decision == Decision::Wait &&
               store.resolveTemplateSchedule(ports::ScheduledWorkflowEntry{once, 2000}, route, false, 2000).decision == Decision::Wait,
               "Foreign, early or unavailable occurrence acquired an admission");
        const auto accepted = store.resolveTemplateSchedule(ports::ScheduledWorkflowEntry{once, 2000}, route, true, 2000);
        verify(accepted.decision == Decision::AckAdmitted, "Valid due occurrence was not admitted");
        occurrence = accepted.occurrence;
        const auto runs = store.workflows(conversation, false, workspace);
        verify(runs.size() == 1 && runs.first().schedule && !runs.first().schedule->dispatchStarted &&
               store.templateSchedules(conversation).first().unsettledRun &&
               store.searchMessages(fields.first().text).isEmpty(), "Private schedule inputs leaked or the original Run was missing");
        identity = runs.first().request.identity;
        verify(!store.claimTemplateScheduleDispatch(occurrence, route, 2000) &&
               !store.reserveWorkflowStage(identity, "extract-requirements", 1, digest, HistoryWorkflowExecution{route, 2000}),
               "Run dispatched before timing acknowledgement");
    }
    verify(userVersion() == 11, "Template approval did not fence older LLM history access");
    {
        HistoryStore store(directory);
        const auto once = std::get<ports::ScheduledWorkflowDefinition>(grant.definition);
        auto pending = store.pendingTemplateScheduleDispatches();
        verify(pending.size() == 1 && !pending.first().acknowledged &&
               !store.claimWorkflow(identity, HistoryWorkflowExecution{route, 2050}) &&
               store.resolveTemplateSchedule(ports::ScheduledWorkflowEntry{once, 2000}, route, true, 2050).decision == Decision::AckExisting &&
               store.templateSchedules(conversation).first().admittedCount == 1, "Restart lost the receipt or spent a second admission");
        auto wrong = occurrence;
        ++wrong.dueAtUtcMs;
        verify(!store.confirmTemplateScheduleAck(wrong) && store.confirmTemplateScheduleAck(occurrence) &&
               store.confirmTemplateScheduleAck(occurrence) && !store.claimTemplateScheduleDispatch(occurrence, changedRoute, 2050),
               "Wrong timing or route could acknowledge or claim a Run");
        pending = store.pendingTemplateScheduleDispatches();
        verify(pending.size() == 1 && pending.first().acknowledged &&
               !store.claimWorkflow(identity, HistoryWorkflowExecution{route, 2050}), "Explicit resume bypassed first dispatch claim");
        const auto claimed = store.claimTemplateScheduleDispatch(occurrence, route, 2050);
        verify(claimed && claimed->schedule->dispatchStarted && claimed->snapshot.status == Status::Running &&
               ports::sameWorkflowIdentity(claimed->request.identity, identity) &&
               !store.claimTemplateScheduleDispatch(occurrence, route, 2050) && store.pendingTemplateScheduleDispatches().isEmpty(),
               "First dispatch was not an exclusive claim of the original Run");
        verify(!store.reserveWorkflowStage(identity, "extract-requirements", 1, digest) &&
               store.reserveWorkflowStage(identity, "extract-requirements", 1, digest, HistoryWorkflowExecution{route, 2050}).has_value() &&
               store.finishWorkflowStage(identity, "extract-requirements", 1, digest, response, usage, HistoryWorkflowExecution{route, 2050}),
               "Stage reservation failed to enforce the scheduled execution grant");
    }
    {
        HistoryStore store(directory);
        const auto execution = HistoryWorkflowExecution{route, 2100};
        verify(!store.claimTemplateScheduleDispatch(occurrence, route, 2100) && store.claimWorkflow(identity, execution).has_value(),
               "A possibly dispatched Run was automatically replayed or explicitly lost");
        const auto cached = store.reserveWorkflowStage(identity, "extract-requirements", 2, digest, execution);
        verify(cached && cached->cached == std::optional<QJsonObject>{response} &&
               store.saveWorkflowSnapshot({identity, Status::Completed, done, "Original scheduled report"}) &&
               !store.templateSchedules(conversation).first().unsettledRun &&
               store.statistics(conversation).usage.completedCalls == 1, "Explicit resume duplicated a committed model response");
        const auto branch = store.branchFrom(identity.owner.runId);
        verify(store.templateSchedules(branch).isEmpty() && store.workflows(branch, false, workspace).isEmpty() &&
               store.turns(branch).first().text == "Original scheduled report" &&
               store.turns(conversation, HistoryTurnScope::OrdinaryContext).isEmpty(),
               "Workflow branch or ordinary history inherited private schedule authority");

        const ports::RecurringWorkflowDefinition recurring{"series", store.templateScheduleScope(true), conversation,
            {ports::ReminderCalendarKind::Daily, "UTC", 9, 0, 0, {}}};
        grant.definition = recurring;
        grant.expiresAtUtcMs = 9000;
        grant.maxAdmitted = 2;
        verify(store.saveTemplateSchedule(grant, 3000).has_value(), "Recurring template grant failed");
        const auto slot = [&](qint64 due, qint64 next, qint64 lastAck, qint64 now) {
            return store.resolveTemplateSchedule(ports::RecurringWorkflowEntry{recurring, 4000, next, due, lastAck}, route, true, now);
        };
        verify(slot(4000, 5000, 0, 5000).decision == Decision::AckSkipped, "Stale recurring slot was dispatched");
        for (qint64 due : {5000, 6000}) {
            const auto admitted = slot(due, due + 1000, due - 1000, due);
            verify(admitted.decision == Decision::AckAdmitted && store.confirmTemplateScheduleAck(admitted.occurrence),
                   "Fresh recurring slot was not admitted");
            const auto run = store.claimTemplateScheduleDispatch(admitted.occurrence, route, due);
            verify(run && store.canExecuteWorkflow(run->request.identity, {route, due}), "Valid last allowed Run lost its lease");
            if (due == 5000) {
                verify(store.cancelWorkflow(run->request.identity), "First recurring Run could not settle");
            } else {
                const auto final = run->request.identity;
                verify(slot(7000, 8000, 6000, 7000).decision == Decision::AckSkipped &&
                       store.reserveWorkflowStage(final, "extract-requirements", 1, digest, HistoryWorkflowExecution{route, 7000}).has_value() &&
                       !store.canExecuteWorkflow(final, {route, 9000}) &&
                       !store.finishWorkflowStage(final, "extract-requirements", 1, digest, response, usage,
                                                  HistoryWorkflowExecution{route, 9000}) &&
                       store.expireTemplateSchedules(9000).size() == 1 &&
                       !store.finishWorkflowStage(final, "extract-requirements", 1, digest, response, usage,
                                                  HistoryWorkflowExecution{route, 8999}) &&
                       !store.claimWorkflow(final, HistoryWorkflowExecution{route, 8999}), "Cap or expiry did not fence an occurrence");
            }
        }
        for (const auto& row : store.templateSchedules(conversation)) {
            if (std::holds_alternative<ports::RecurringWorkflowDefinition>(row.definition))
                verify(row.admittedCount == 2 && row.state == State::Expired, "Skipped slots spent the cap or expiration did not persist");
        }
        auto once = std::get<ports::ScheduledWorkflowDefinition>(store.templateSchedules(conversation).last().definition);
        once.id = "revoke";
        once.dueAtUtcMs = 11000;
        grant.definition = once;
        grant.expiresAtUtcMs = 12000;
        grant.maxAdmitted = 1;
        verify(store.saveTemplateSchedule(grant, 10000).has_value(), "Cancellation fixture could not register");
        const auto accepted = store.resolveTemplateSchedule(ports::ScheduledWorkflowEntry{once, 11000}, route, true, 11000);
        const auto run = store.claimTemplateScheduleDispatch(accepted.occurrence, route, 11000);
        verify(accepted.decision == Decision::AckAdmitted && !run && !store.revokeTemplateSchedule(conversation, alternate, once.id),
               "Wrong workspace or missing ACK acquired Run authority");
        const auto stopped = store.revokeTemplateSchedule(conversation, workspace, once.id);
        verify(stopped && stopped->size() == 1 && store.confirmTemplateScheduleAck(accepted.occurrence) &&
               !store.claimTemplateScheduleDispatch(accepted.occurrence, route, 11000), "Cancellation did not settle before later ACK");

        once.id = "move";
        grant.definition = once;
        verify(store.saveTemplateSchedule(grant, 10000).has_value(), "Scope fixture could not register");
        store.moveConversation(conversation, alternate);
        store.moveConversation(conversation, workspace);
        verify(store.resolveTemplateSchedule(ports::ScheduledWorkflowEntry{once, 11000}, route, true, 11000).decision == Decision::AckSkipped,
               "Moving away and back reactivated schedule authority");
        once.id = "archive";
        grant.definition = once;
        verify(store.saveTemplateSchedule(grant, 10000).has_value(), "Archive fixture could not register");
        store.setArchived(conversation, true);
        store.setArchived(conversation, false);
        verify(store.resolveTemplateSchedule(ports::ScheduledWorkflowEntry{once, 11000}, route, true, 11000).decision == Decision::AckSkipped,
               "Archiving and restoring reactivated schedule authority");
        once.id = "route";
        grant.definition = once;
        verify(store.saveTemplateSchedule(grant, 10000).has_value(), "Route fixture could not register");
        store.invalidateTemplateScheduleRoutes(changedRoute);
        verify(store.resolveTemplateSchedule(ports::ScheduledWorkflowEntry{once, 11000}, route, true, 11000).decision == Decision::AckSkipped,
               "Returning to a previous route revived an invalidated grant");
    }
    QTemporaryDir copy;
    verify(copy.isValid() && QFile::copy(QDir(directory).filePath(databaseName), copy.filePath(databaseName)),
           "Could not copy the closed history database");
    {
        HistoryStore cloned(copy.path());
        verify(cloned.templateSchedules(conversation).isEmpty() && cloned.templateScheduleScope() != occurrence.scope &&
               !cloned.confirmTemplateScheduleAck(occurrence) && !cloned.claimWorkflow(identity, HistoryWorkflowExecution{route, 2100}),
               "A copied database inherited the original history's schedule authority");
    }
    {
        sqlite3* raw = nullptr;
        const auto opened = sqlite3_open_v2(fileName.constData(), &raw, SQLITE_OPEN_READWRITE, nullptr);
        const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
        verify(opened == SQLITE_OK && sqlite3_exec(raw, "DELETE FROM template_schedule_occurrences_v1 WHERE schedule='once-1'",
                                                    nullptr, nullptr, nullptr) == SQLITE_OK, "Could not simulate a missing receipt");
    }
    HistoryStore store(directory);
    verify(!store.canExecuteWorkflow(identity, {route, 2100}) && !store.claimWorkflow(identity, HistoryWorkflowExecution{route, 2100}),
           "A scheduled Run without its receipt reverted to manual authority");
}
} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try {
        const auto args = app.arguments();
        if (args.size() == 3 && args[1] == "--crash") {
            HistoryStore store(args[2]);
            store.submit(question(store.createConversation("interrupted")));
            std::_Exit(0); // Simulate process death without connection cleanup.
        }
        QTemporaryDir history;
        QTemporaryDir crash;
        QTemporaryDir images;
        QTemporaryDir legacyDiagnostics;
        QTemporaryDir userQuestions;
        QTemporaryDir templateWorkflows;
        QTemporaryDir templateSchedules;
        verify(history.isValid() && crash.isValid() && images.isValid() && legacyDiagnostics.isValid(), "Could not create test directories");
        verify(userQuestions.isValid(), "Could not create question history directory");
        verify(templateWorkflows.isValid(), "Could not create workflow history directory");
        verify(templateSchedules.isValid(), "Could not create template schedule directory");
        checkHistory(history.path());
        checkUsage(history.path());
        checkDiagnostics(history.path());
        checkDiagnosticsLimit(history.path());
        checkLegacyDiagnosticCodes(legacyDiagnostics.path());
        checkCrashRecovery(crash.path());
        checkImages(images.path());
        checkUserQuestions(userQuestions.path());
        checkTemplateWorkflows(templateWorkflows.path());
        checkTemplateSchedules(templateSchedules.path());
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    return 0;
}
