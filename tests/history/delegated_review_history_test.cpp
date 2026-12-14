#include "history_store.hpp"

#include <loom_ai/delegated_review.hpp>
#include <QCoreApplication>
#include <QDir>
#include <QTemporaryDir>
#include <sqlite3.h>

#include <iostream>
#include <memory>
#include <stdexcept>

using namespace loom_ai;
using loom_ai::ports::delegatedReviewChildId;

namespace {
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)

const QString prompt = QStringLiteral("审阅这一段");
const QString report = QStringLiteral("第一段可以补一条证据。");
const QString model = QStringLiteral("local-reviewer");

HistoryAdmission submit(HistoryStore& store, const QString& conversation, const QString& key,
                        const QString& preset = QStringLiteral("delegated-review"))
{
    HistorySubmission input{conversation, key, prompt, "vllm", model, "http://localhost:8000/v1"};
    input.mode = preset.isEmpty() ? "direct" : "agent";
    input.presetId = preset;
    return store.submit(input);
}

void started(HistoryStore& store, const QString& run, const QString& child)
{
    CHECK(store.appendPublicEvent(run, "delegation.started", "delegation_started", child));
}

void completed(HistoryStore& store, const QString& run, const QString& child)
{
    CHECK(store.appendPublicEvent(run, "delegation.completed", "delegation_completed", child));
}

void finish(HistoryStore& store, const HistoryAdmission& run, HistoryOutcome outcome = HistoryOutcome::Completed,
            const QString& text = report)
{
    CHECK(store.finish(run.runId, run.attemptId, outcome, text));
}

void complete(HistoryStore& store, const HistoryAdmission& run)
{
    const auto child = delegatedReviewChildId(run.runId);
    started(store, run.runId, child);
    completed(store, run.runId, child);
    finish(store, run);
}

void checkReview(const HistoryDelegatedReview& review, const QString& run, const QString& original, bool copied)
{
    CHECK(review.runId == run);
    CHECK(review.childId == delegatedReviewChildId(original));
    CHECK(review.prompt == prompt && review.report == report && review.model == model);
    CHECK(review.copied == copied);
}

void persistedPair()
{
    QTemporaryDir directory;
    CHECK(directory.isValid());
    HistoryStore store(directory.path());
    const auto correct = submit(store, {}, "correct");
    complete(store, correct);
    const auto conversation = correct.conversationId;
    const auto foreign = submit(store, {}, "foreign");
    complete(store, foreign);
    const auto ordinary = submit(store, conversation, "ordinary", "plan-progress");
    complete(store, ordinary);
    const auto direct = submit(store, conversation, "direct", {});
    complete(store, direct);

    const auto incomplete = submit(store, conversation, "incomplete");
    started(store, incomplete.runId, delegatedReviewChildId(incomplete.runId));
    finish(store, incomplete);

    const auto wrongChild = submit(store, conversation, "wrong-child");
    started(store, wrongChild.runId, delegatedReviewChildId(wrongChild.runId));
    completed(store, wrongChild.runId, delegatedReviewChildId(correct.runId));
    finish(store, wrongChild);

    const auto bothWrong = submit(store, conversation, "both-wrong");
    started(store, bothWrong.runId, delegatedReviewChildId(correct.runId));
    completed(store, bothWrong.runId, delegatedReviewChildId(correct.runId));
    finish(store, bothWrong);

    const auto wrongOrder = submit(store, conversation, "wrong-order");
    completed(store, wrongOrder.runId, delegatedReviewChildId(wrongOrder.runId));
    started(store, wrongOrder.runId, delegatedReviewChildId(wrongOrder.runId));
    finish(store, wrongOrder);

    const auto wrongIdentity = submit(store, conversation, "wrong-update-id");
    const auto wrongIdentityChild = delegatedReviewChildId(wrongIdentity.runId);
    CHECK(store.appendPublicEvent(wrongIdentity.runId, "injected-start", "delegation_started", wrongIdentityChild));
    completed(store, wrongIdentity.runId, wrongIdentityChild);
    finish(store, wrongIdentity);

    const auto wrongKind = submit(store, conversation, "wrong-event-kind");
    const auto wrongKindChild = delegatedReviewChildId(wrongKind.runId);
    started(store, wrongKind.runId, wrongKindChild);
    CHECK(store.appendPublicEvent(wrongKind.runId, "delegation.completed", "progress", wrongKindChild));
    finish(store, wrongKind);

    const auto failed = submit(store, conversation, "failed");
    started(store, failed.runId, delegatedReviewChildId(failed.runId));
    completed(store, failed.runId, delegatedReviewChildId(failed.runId));
    finish(store, failed, HistoryOutcome::Failed);

    const auto blank = submit(store, conversation, "blank-report");
    started(store, blank.runId, delegatedReviewChildId(blank.runId));
    completed(store, blank.runId, delegatedReviewChildId(blank.runId));
    finish(store, blank, HistoryOutcome::Completed, " ");

    const auto running = submit(store, conversation, "running");
    started(store, running.runId, delegatedReviewChildId(running.runId));
    completed(store, running.runId, delegatedReviewChildId(running.runId));

    const auto reviews = store.delegatedReviews(conversation);
    CHECK(reviews.size() == 1);
    checkReview(reviews.first(), correct.runId, correct.runId, false);
    CHECK(store.delegatedReviews("unknown").isEmpty());
    const auto otherReviews = store.delegatedReviews(foreign.conversationId);
    CHECK(otherReviews.size() == 1);
    checkReview(otherReviews.first(), foreign.runId, foreign.runId, false);
}

void update(sqlite3* db, const char* sql, const QString& value, const QString& run)
{
    sqlite3_stmt* raw = nullptr;
    CHECK(sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) == SQLITE_OK);
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(raw, sqlite3_finalize);
    CHECK(sqlite3_bind_text(raw, 1, value.toUtf8().constData(), -1, SQLITE_TRANSIENT) == SQLITE_OK);
    CHECK(sqlite3_bind_text(raw, 2, run.toUtf8().constData(), -1, SQLITE_TRANSIENT) == SQLITE_OK);
    CHECK(sqlite3_step(raw) == SQLITE_DONE && sqlite3_changes(db) >= 1);
}

void pointAt(sqlite3* db, const QString& copy, const QString& source)
{
    update(db, "UPDATE events SET text=? WHERE run=? AND kind='branch_origin'", source, copy);
    update(db, "UPDATE events SET text=? WHERE run=? AND kind IN ('delegation_started','delegation_completed')",
           delegatedReviewChildId(source), copy);
}

void branching()
{
    QTemporaryDir directory;
    CHECK(directory.isValid());
    HistoryAdmission original, later, foreign, fresh;
    QString branch, nested, futureBranch, foreignBranch, cycleBranch, alteredBranch;
    QString copy, nestedCopy, futureCopy, foreignCopy, cycleCopy, alteredCopy;
    {
        HistoryStore store(directory.path());
        original = submit(store, {}, "parent");
        complete(store, original);
        later = submit(store, original.conversationId, "parent-later");
        complete(store, later);
        foreign = submit(store, {}, "other-parent");
        complete(store, foreign);
        const auto branchAtOriginal = [&] (QString& conversation, QString& run) {
            conversation = store.branchFrom(original.runId);
            const auto turns = store.turns(conversation);
            CHECK(turns.size() == 1);
            run = turns.first().runId;
        };
        branchAtOriginal(branch, copy);
        branchAtOriginal(futureBranch, futureCopy);
        branchAtOriginal(foreignBranch, foreignCopy);
        branchAtOriginal(cycleBranch, cycleCopy);
        branchAtOriginal(alteredBranch, alteredCopy);
        nested = store.branchFrom(copy);
        nestedCopy = store.turns(nested).first().runId;
        fresh = submit(store, nested, "branch-fresh");
        complete(store, fresh);
    }

    {
        sqlite3* raw = nullptr;
        const auto path = QDir(directory.path()).filePath("history.sqlite3").toUtf8();
        const int status = sqlite3_open_v2(path.constData(), &raw, SQLITE_OPEN_READWRITE, nullptr);
        const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
        CHECK(status == SQLITE_OK);
        // The later source exists and precedes the copy, but it was outside the copied prefix.
        pointAt(raw, futureCopy, later.runId);
        pointAt(raw, foreignCopy, foreign.runId);
        pointAt(raw, cycleCopy, cycleCopy);
        update(raw, "UPDATE conversations SET source_run=? WHERE id=?", cycleCopy, cycleBranch);
        // Keep the local terminal event consistent so the source comparison must catch this change.
        update(raw, "UPDATE runs SET text=? WHERE id=?", "altered report", alteredCopy);
        update(raw, "UPDATE events SET text=? WHERE run=? AND kind='completed'", "altered report", alteredCopy);
    }

    HistoryStore reopened(directory.path());
    const auto parentReviews = reopened.delegatedReviews(original.conversationId);
    CHECK(parentReviews.size() == 2);
    checkReview(parentReviews.first(), original.runId, original.runId, false);
    checkReview(parentReviews.last(), later.runId, later.runId, false);
    const auto branchReviews = reopened.delegatedReviews(branch);
    CHECK(branchReviews.size() == 1);
    checkReview(branchReviews.first(), copy, original.runId, true);
    const auto nestedReviews = reopened.delegatedReviews(nested);
    CHECK(nestedReviews.size() == 2);
    checkReview(nestedReviews.first(), nestedCopy, original.runId, true);
    checkReview(nestedReviews.last(), fresh.runId, fresh.runId, false);
    CHECK(reopened.delegatedReviews(futureBranch).isEmpty());
    CHECK(reopened.delegatedReviews(foreignBranch).isEmpty());
    CHECK(reopened.delegatedReviews(cycleBranch).isEmpty());
    CHECK(reopened.delegatedReviews(alteredBranch).isEmpty());
}
}

int main(int argc, char** argv)
{
    QCoreApplication application(argc, argv);
    try {
        persistedPair();
        branching();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
