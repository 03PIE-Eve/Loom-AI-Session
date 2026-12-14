#include "schema_fixture.hpp"
#include "history_store.hpp"
#include "../../src/context_scope.hpp"
#include "sqlite3.h"
#include <QCoreApplication>
#include <QDir>
#include <QTemporaryDir>
#include <iostream>
#include <stdexcept>

using namespace loom_ai;
namespace {
void check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
template<class F> void rejected(F function) {
    try { function(); } catch (const std::runtime_error&) { return; }
    throw std::runtime_error("Expected summary rejection");
}
void exercise()
{
    QTemporaryDir root;
    HistoryAdmission first, last;
    const QString answer = QStringLiteral("回答\nquoted \"private\" and %3");
    {
        HistoryStore db(root.path());
        first = db.submit({{}, "1", "Q1", "replay"});
        db.finish(first.runId, first.attemptId, HistoryOutcome::Completed, answer);
        auto gap = db.submit({first.conversationId, "2", "failed material", "replay"});
        db.finish(gap.runId, gap.attemptId, HistoryOutcome::Failed, "not selected");
        last = db.submit({first.conversationId, "3", "Q2", "replay"});
        db.finish(last.runId, last.attemptId, HistoryOutcome::Completed, "A2");
    }
    sqlite3* old = nullptr;
    const auto file = QDir(root.path()).filePath("history.sqlite3").toUtf8();
    check(sqlite3_open_v2(file.constData(), &old, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK, "fixture open");
    const int rc = sqlite3_exec(old, LOOM_TEST_REMOVE_WORKSPACES_SQL "DROP TABLE conversation_summaries; PRAGMA user_version=5", nullptr, nullptr, nullptr);
    sqlite3_close(old);
    check(rc == SQLITE_OK, "physical v5 fixture");
    const auto id = first.conversationId;
    QVector<ContextSummaryTurn> prefix{{first.runId, "Q1", answer}};
    HistorySummary summary{id, first.runId, "short", "http://127.0.0.1/v1/chat/completions", "local", contextSummaryDigest(id,prefix)};
    {
        HistoryStore db(root.path());
        check(!db.activeSummary(id), "migrating history defaults to full messages");
        db.applySummary(summary);
        const auto other = db.createConversation("Other");
        auto forged = summary;
        forged.conversationId = other;
        rejected([&] { db.applySummary(forged); });
        forged = summary; forged.endRunId = last.runId;
        rejected([&] { db.applySummary(forged); });
        forged.digest = contextSummaryDigest(id, {{last.runId,"Q2","A2"}});
        rejected([&] { db.applySummary(forged); });
        forged = summary; forged.digest = contextSummaryDigest(id, {{first.runId,"Q1","modified"}});
        rejected([&] { db.applySummary(forged); });
        check(db.activeSummary(id)->digest == summary.digest && !db.activeSummary(other), "failed replacement rolls back");
    }
    {
        HistoryStore db(root.path());
        const auto active = db.activeSummary(id);
        check(active && active->text == "short" && active->endpoint == summary.endpoint && active->model == summary.model
              && active->endRunId == first.runId, "choice, scope and receiving route survive reopen");
        prefix.append({last.runId, "Q2", "A2"});
        summary.endRunId = last.runId;
        summary.digest = contextSummaryDigest(id, prefix);
        summary.text = "new";
        db.applySummary(summary);
        auto branch = db.branchFrom(last.runId);
        check(!db.activeSummary(branch) && db.turns(branch).size() == 3, "branch inherits original messages only");
        auto retry = db.retry(first.taskId, "again");
        check(db.turns(id).last().prompt == "Q1" && db.turns(id).last().taskId == first.taskId, "retry retains original task");
        db.finish(retry.runId, retry.attemptId, HistoryOutcome::Cancelled, {});
        db.setArchived(id, true);
        check(db.activeSummary(id)->text == "new", "archive preserves user choice");
        db.restoreFullHistory(id);
        db.restoreFullHistory(id);
        check(!db.activeSummary(id) && db.turns(id).first().text == answer && db.turns(id).at(2).text == "A2",
              "restore drops selection and leaves original reports intact");
    }
}

HistorySubmission localText(const QString& id, const QString& key, const QString& question)
{
    return {id, key, question, QStringLiteral("vllm"), QStringLiteral("text-fixture"),
            QStringLiteral("http://127.0.0.1:8000/v1/chat/completions")};
}

ContextSummaryTurn complete(HistoryStore& db, const HistorySubmission& input, const QString& answer)
{
    const auto admission = db.submit(input);
    check(db.finish(admission.runId, admission.attemptId, HistoryOutcome::Completed, answer), "fixture run did not finish");
    return {admission.runId, input.prompt, answer};
}

HistoryImage fixtureImage()
{
    return {QStringLiteral("fixture.png"),
            QByteArray::fromBase64("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+/pLYAAAAASUVORK5CYII="),
            QStringLiteral("image/png"), {}};
}

void verifyRejectedSubmission(HistoryStore& db, const HistorySubmission& input, const HistorySummaryUpdate& update,
                              const std::function<bool()>& cancelled = {})
{
    const auto summary = db.activeSummary(input.conversationId);
    const auto stats = db.statistics(input.conversationId);
    const auto events = db.eventsAfter(input.conversationId, 0);
    rejected([&] { db.submit(input, update, cancelled); });
    const auto after = db.statistics(input.conversationId);
    check(db.activeSummary(input.conversationId) == summary && after.tasks == stats.tasks && after.runs == stats.runs &&
          after.completedRuns == stats.completedRuns && db.eventsAfter(input.conversationId, 0).size() == events.size(),
          "a rejected summary submission must not persist a summary, task, run, or event");
}

void atomicCompaction()
{
    QTemporaryDir root;
    check(root.isValid(), "temporary history root");
    QString id;
    HistoryAdmission admitted;
    HistorySummary replacement;
    {
        HistoryStore db(root.path());
        id = db.createConversation("Atomic text fixture");
        const auto input = localText(id, "next", "What is next for the Blue Water station?");
        QVector<ContextSummaryTurn> turns{
            complete(db, localText(id, "first", "Where are the old notebooks?"), "They are stored at the Blue Water station."),
            complete(db, localText(id, "second", "What should happen to the covers?"), "Inspect them before Friday."),
            complete(db, localText(id, "third", "Who reviews the report?"), "A separate local reviewer.")
        };
        HistorySummary prior{id, turns.first().runId, "Notebooks at Blue Water.", input.endpoint, input.model,
                             contextSummaryDigest(id, turns.mid(0, 1))};
        db.applySummary(prior);
        replacement = {id, turns.at(1).runId, "Blue Water checks notebook covers by Friday.", input.endpoint,
                       input.model, contextSummaryDigest(id, turns.mid(0, 2))};

        HistorySummaryUpdate update{replacement, prior, contextSummaryDigest(id, turns)};
        turns.append(complete(db, localText(id, "other-send", "When is the next session?"), "On Friday morning."));
        verifyRejectedSubmission(db, input, update); // New turns beyond the projected range still invalidate admission.
        update.contextDigest = contextSummaryDigest(id, turns);

        auto updatedPrior = prior;
        updatedPrior.text = "The user edited the previous summary.";
        db.applySummary(updatedPrior);
        verifyRejectedSubmission(db, input, update);
        update.expected = updatedPrior;

        auto forged = update;
        forged.replacement.digest = contextSummaryDigest(id, turns.mid(1, 1));
        verifyRejectedSubmission(db, input, forged);
        auto wrongInput = update;
        wrongInput.currentInputDigest = contextCompactionInputDigest(localText(id, "next", "Unmeasured prompt."));
        verifyRejectedSubmission(db, input, wrongInput);

        bool pendingAdmissionObserved = false;
        verifyRejectedSubmission(db, input, update, [&] {
            const auto pending = db.turns(id).last();
            pendingAdmissionObserved = db.activeSummary(id) == replacement &&
                pending.prompt == input.prompt && pending.status == "running";
            return true;
        });
        check(pendingAdmissionObserved, "cancellation must roll back the prepared summary and run before commit");

        const auto eligible = contextTextTurns(db.turns(id), input);
        check(eligible && contextSummaryDigest(id, *eligible) == update.contextDigest, "plain completed text must be eligible");
        admitted = db.submit(input, update);
        const auto admittedTurns = db.turns(id);
        check(!admitted.replayed && admitted.conversationId == id && admittedTurns.size() == 5 &&
              admittedTurns.last().runId == admitted.runId && admittedTurns.last().status == "running" &&
              admittedTurns.first().text == turns.first().answer && admittedTurns.at(2).text == turns.at(2).answer &&
              db.activeSummary(id) == replacement, "the new run and projected range must commit together without losing raw text");
        check(db.finish(admitted.runId, admitted.attemptId, HistoryOutcome::Completed, "Review the report."),
              "admitted fixture run did not finish");

        const auto events = db.eventsAfter(id, 0).size();
        forged.expected.reset();
        forged.contextDigest.clear();
        const auto replay = db.submit(input, forged);
        check(replay.replayed && replay.runId == admitted.runId && replay.taskId == admitted.taskId &&
              db.activeSummary(id) == replacement && db.turns(id).size() == 5 && db.eventsAfter(id, 0).size() == events,
              "idempotent replay must not admit another run or apply a stale summary");
    }
    HistoryStore reopened(root.path());
    const auto persisted = reopened.turns(id);
    check(reopened.activeSummary(id) == replacement && persisted.size() == 5 &&
          persisted.at(1).runId == replacement.endRunId && persisted.last().runId == admitted.runId &&
          persisted.last().status == "completed", "summary range and admitted run must survive cold reopen");
}

void compactionRejectsMixedContext()
{
    QTemporaryDir root;
    check(root.isValid(), "temporary eligibility root");
    HistoryStore db(root.path());
    const auto id = db.createConversation("Eligibility fixture");
    const auto input = localText(id, "mixed-request", "Continue the conversation.");
    const auto first = complete(db, localText(id, "text", "Where is the report?"), "In the notebook.");
    auto withImage = input;
    withImage.image = fixtureImage();
    auto withMaterial = input;
    withMaterial.materials.append({QStringLiteral("fixture.txt"), QByteArrayLiteral("private material")});
    auto withMode = input;
    withMode.mode = "agent";
    auto withModel = input;
    withModel.model = "another-local-model";
    auto withEndpoint = input;
    withEndpoint.endpoint = "http://127.0.0.1:8001/v1/chat/completions";
    auto withProvider = input;
    withProvider.provider = "replay";
    const auto prefix = contextSummaryDigest(id, {first});
    for (const auto& other : {withImage, withMaterial, withMode, withModel, withEndpoint, withProvider}) {
        check(!contextTextTurns(db.turns(id), other, true), "historical attachment consent allowed an ineligible new submission");
        const HistorySummaryUpdate update{{id, first.runId, "Report in notebook.", other.endpoint, other.model, prefix}, {}, prefix, true};
        verifyRejectedSubmission(db, other, update);

        const auto mixedId = db.createConversation("Mixed history fixture");
        const auto mixedBase = complete(db, localText(mixedId, "base", "Where is the report?"), "In the notebook.");
        auto mixedInput = other;
        mixedInput.conversationId = mixedId;
        const auto mixed = complete(db, mixedInput, "This context is not plain text on the requested route.");
        const auto next = localText(mixedId, "after-mixed", "Continue with the report.");
        check(!contextTextTurns(db.turns(mixedId), next), "an ineligible history turn produced a plain text prefix");
        const bool routeOrModeMismatch = !other.image && other.materials.isEmpty();
        if (routeOrModeMismatch)
            check(!contextTextTurns(db.turns(mixedId), next, true), "attachment consent bypassed mode or model route checks");
        const HistorySummaryUpdate mixedUpdate{
            {mixedId, mixedBase.runId, "Report in notebook.", next.endpoint, next.model, contextSummaryDigest(mixedId, {mixedBase})},
            {}, contextSummaryDigest(mixedId, {mixedBase, mixed}), routeOrModeMismatch};
        verifyRejectedSubmission(db, next, mixedUpdate);
    }

    const auto remoteId = db.createConversation("Remote route fixture");
    auto remote = localText(remoteId, "remote-history", "This route isn't local.");
    remote.endpoint = "https://example.invalid/v1/chat/completions";
    const auto remoteTurn = complete(db, remote, "No network is involved in this fixture.");
    remote.requestKey = "remote-next";
    const auto remoteDigest = contextSummaryDigest(remoteId, {remoteTurn});
    check(!contextTextTurns(db.turns(remoteId), remote, true), "matching nonlocal routes cannot authorize automatic compaction");
    verifyRejectedSubmission(db, remote, {{remoteId, remoteTurn.runId, "Short.", remote.endpoint, remote.model, remoteDigest},
                                          {}, remoteDigest});
}

void authorizedAttachedHistoryCompaction()
{
    QTemporaryDir root;
    check(root.isValid(), "temporary history root");
    HistoryStore db(root.path());
    const auto id = db.createConversation("Attached history fixture");
    const auto input = localText(id, "next-text", "Continue with the project.");
    auto imageInput = localText(id, "old-image", "What did the old picture show?");
    imageInput.image = fixtureImage();
    auto materialInput = localText(id, "old-material", "Which report should we finish?");
    const auto privateBytes = QByteArrayLiteral("private material snapshot");
    materialInput.materials.append({QStringLiteral("private-note.txt"), privateBytes, true, input.endpoint});
    QVector<ContextSummaryTurn> turns{
        complete(db, imageInput, "The front entrance."),
        complete(db, materialInput, "Review the inspection report."),
        complete(db, localText(id, "recent-turn", "Who will review it?"), "The site manager.")
    };
    const auto exactScope = contextSummaryDigest(id, turns);
    check(!contextTextTurns(db.turns(id), input), "history attachment presence requires explicit text consent");
    const auto projection = contextTextTurns(db.turns(id), input, true);
    check(projection && projection->size() == turns.size() && contextSummaryDigest(id, *projection) == exactScope,
          "authorized mixed history must project only the original ordered questions and answers");

    HistorySummary prior{id, turns.first().runId, "The photo showed the entrance.", input.endpoint, input.model,
                         contextSummaryDigest(id, turns.mid(0, 1))};
    db.applySummary(prior);
    const HistorySummary replacement{id, turns.at(1).runId, "Review the entrance inspection.", input.endpoint, input.model,
                                     contextSummaryDigest(id, turns.mid(0, 2))};
    HistorySummaryUpdate update{replacement, prior, exactScope, true};
    auto denied = update;
    denied.allowAttachedHistoryText = false;
    verifyRejectedSubmission(db, input, denied);

    auto changedRoute = input;
    changedRoute.endpoint = "http://127.0.0.1:8001/v1/chat/completions";
    auto wrongRoute = update;
    wrongRoute.replacement.endpoint = changedRoute.endpoint;
    verifyRejectedSubmission(db, changedRoute, wrongRoute);

    auto forged = update;
    forged.replacement.conversationId = db.createConversation("Unrelated conversation");
    verifyRejectedSubmission(db, input, forged);
    forged = update;
    forged.replacement.digest = contextSummaryDigest(id, turns.mid(1, 1));
    verifyRejectedSubmission(db, input, forged);

    prior.text = "A different approved stored summary.";
    db.applySummary(prior);
    verifyRejectedSubmission(db, input, update);
    update.expected = prior;

    turns.append(complete(db, localText(id, "more-text", "When is the review?"), "Tomorrow."));
    verifyRejectedSubmission(db, input, update);
    update.contextDigest = contextSummaryDigest(id, turns);
    verifyRejectedSubmission(db, input, update, [] { return true; });

    const auto admitted = db.submit(input, update);
    const auto history = db.turns(id);
    const auto snapshot = db.imageForPreview(id, turns.first().runId, false, std::nullopt);
    check(admitted.runId == history.last().runId && db.activeSummary(id) == replacement &&
              snapshot && snapshot->content == imageInput.image->content &&
              history.at(1).materials.size() == 1 && history.at(1).materials.first().content == privateBytes,
          "authorized summary admission should preserve the original attachment snapshots");
}

void authorizedCurrentAttachmentCompaction(bool attachImage)
{
    QTemporaryDir root;
    check(root.isValid(), "temporary history root");
    HistoryStore db(root.path());
    const auto id = db.createConversation("Current attachment fixture");
    auto oldInput = localText(id, "old", "What was in the old picture?");
    oldInput.image = fixtureImage();
    const auto first = complete(db, oldInput, "The site map.");
    const auto last = complete(db, localText(id, "last", "Which area?"), "The west block.");
    auto input = localText(id, "next", "Compare today's findings.");
    if (attachImage) {
        input.image = fixtureImage();
        input.image->name = "current.png";
    } else {
        input.materials.append({QStringLiteral("current.txt"), QByteArrayLiteral("New observations."), true,
                                input.endpoint});
    }

    const auto history = db.turns(id);
    const auto fullDigest = contextSummaryDigest(id, {first, last});
    check(!contextTextTurns(history, input, true) && !contextTextTurns(history, input, false, true),
          "current attachment and attached history approvals must be independent");
    const auto projection = contextTextTurns(history, input, true, true);
    check(projection && contextSummaryDigest(id, *projection) == fullDigest,
          "approved current attachments keep the summary source limited to earlier questions and answers");

    const HistorySummary replacement{id, first.runId, "The site map.", input.endpoint, input.model,
                                     contextSummaryDigest(id, {first})};
    HistorySummaryUpdate update{replacement, {}, fullDigest, true};
    verifyRejectedSubmission(db, input, update);
    update.currentInputDigest = contextCompactionInputDigest(input);

    auto changed = input;
    if (attachImage) {
        auto& bytes = changed.image->content;
        bytes[24] = char(bytes.at(24) ^ 1); // Preserve PNG framing while changing the measured bytes.
    } else {
        changed.materials.first().content = "Different observations.";
    }
    check(contextTextTurns(history, changed, true, true).has_value(), "changed attachment must retain its shape");
    verifyRejectedSubmission(db, changed, update);

    auto unauthorized = input;
    if (attachImage) {
        unauthorized.image->mimeType = "image/jpeg";
    } else {
        unauthorized.materials.first().allowModelSend = false;
    }
    auto unauthorizedUpdate = update;
    unauthorizedUpdate.currentInputDigest = contextCompactionInputDigest(unauthorized);
    check(!contextTextTurns(history, unauthorized, true, true), "a digest must not bypass attachment validation");
    verifyRejectedSubmission(db, unauthorized, unauthorizedUpdate);

    auto reviewing = input;
    reviewing.reviewFiles = true;
    auto reviewUpdate = update;
    reviewUpdate.currentInputDigest = contextCompactionInputDigest(reviewing);
    verifyRejectedSubmission(db, reviewing, reviewUpdate);
    verifyRejectedSubmission(db, input, update, [] { return true; });

    const auto admitted = db.submit(input, update);
    const auto persisted = db.turns(id).last();
    check(!admitted.replayed && persisted.runId == admitted.runId && db.activeSummary(id) == replacement,
          "summary and measured attachment must commit together");
    if (attachImage) {
        const auto image = db.imageForPreview(id, admitted.runId, false, std::nullopt);
        check(image && image->name == input.image->name && image->content == input.image->content,
              "image admission must preserve the exact measured snapshot");
    } else {
        check(persisted.materials.size() == 1 && persisted.materials.first().content == input.materials.first().content &&
              persisted.materials.first().allowModelSend && persisted.materials.first().approvedEndpoint == input.endpoint,
              "text admission must preserve the exact measured snapshot and approval");
    }
}
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    try {
        exercise();
        atomicCompaction();
        compactionRejectsMixedContext();
        authorizedAttachedHistoryCompaction();
        authorizedCurrentAttachmentCompaction(false);
        authorizedCurrentAttachmentCompaction(true);
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
    return 0;
}
