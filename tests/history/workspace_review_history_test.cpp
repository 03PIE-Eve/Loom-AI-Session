#include "history_store.hpp"
#include "workspace_review_metadata.hpp"
#include "sqlite3.h"
#include <QCoreApplication>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <iostream>
#include <stdexcept>

using namespace loom_ai;
namespace {
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)
template<class F> void reject(F f)
{
    try { f(); } catch (const std::runtime_error&) { return; }
    throw std::runtime_error("Expected rejection");
}
QString compact(const QJsonObject& obj) { return QString::fromUtf8(QJsonDocument(obj).toJson(QJsonDocument::Compact)); }
QJsonObject file(QString path = QStringLiteral("notes/草稿📝.md"))
{
    return {{"path", path}, {"kind", "modified"}, {"added", 2}, {"removed", 0}, {"truncated", false}};
}
QJsonObject sample()
{
    return {{"state", "complete"}, {"files", QJsonArray{file()}},
        {"startedAtUtcMs", 1770000000000.0}, {"endedAtUtcMs", 1770000000001.0}};
}
QStringList summaries(const HistoryStore& db, const QString& conversation, const QString& run)
{
    QStringList result;
    for (const auto& e : db.eventsAfter(conversation, 0)) if (e.runId == run && e.kind.startsWith("workspace_review")) {
        CHECK(e.updateId.isEmpty()); result.append(e.kind + '=' + e.text);
    }
    return result;
}
void invalidMetadata()
{
    CHECK(validWorkspaceReviewMetadata(compact(sample())));
    for (const auto& path : {"../file", "/tmp/file", "C:foo", "a\\b.txt", "//a/b", "root/../x", "x//y",
        "a/<x>", "x/CON.txt", "prn /y", "docs/com¹.txt", "a/.. ", "wild?.txt", "x\nname", "x\u202ey.txt",
        "ends.", "trailing "}) {
        auto report = sample();
        report.insert("files", QJsonArray{file(QString::fromUtf8(path))});
        CHECK(!validWorkspaceReviewMetadata(compact(report)));
    }
    for (const QString& bad : {
        QStringLiteral(R"({"state":"complete","state":"partial","files":[]})"),
        QStringLiteral(R"({"state":"partial","files":[],"diff":"CONTENT"})"),
        QStringLiteral(R"({"state":"complete","files":[],"endedAtUtcMs":23})"),
        QStringLiteral(R"({"state":"unavailable","files":[],"startedAtUtcMs":10,"endedAtUtcMs":20})"),
        QStringLiteral(R"({"state":"partial","files":[],"startedAtUtcMs":10,"endedAtUtcMs":9})"),
        QStringLiteral(R"({"state":"partial","files":[],"startedAtUtcMs":0.5,"endedAtUtcMs":9})"),
        QStringLiteral(R"({"state":"other","files":[]})")})
        CHECK(!validWorkspaceReviewMetadata(bad));
    QJsonObject row = file();
    row["body"] = "CONTENT";
    auto report = sample();
    report["files"] = QJsonArray{row};
    CHECK(!validWorkspaceReviewMetadata(compact(report)));
    for (const auto& value : {QJsonValue(-1), QJsonValue(0.5), QJsonValue("1"), QJsonValue(2147483648.0)}) {
        row = file(); row["added"] = value;
        report["files"] = QJsonArray{row};
        CHECK(!validWorkspaceReviewMetadata(compact(report)));
    }
    report["files"] = QJsonArray{file(), file()};
    CHECK(!validWorkspaceReviewMetadata(compact(report)));
    QJsonArray many;
    for (int i = 0; i < 513; ++i) many.append(file(QString::number(i)));
    report["files"] = many;
    CHECK(!validWorkspaceReviewMetadata(compact(report)));
    CHECK(!validWorkspaceReviewMetadata(QString(512 * 1024, ' ') + compact(sample())));
}
void history()
{
    QTemporaryDir dir;
    HistoryAdmission original, plain, pending;
    const QString good = compact(sample());
    const QStringList expected{"workspace_review_requested=", "workspace_review=" + good};
    {
        HistoryStore db(dir.path());
        HistorySubmission input{{}, "same", "question", "replay", {}, {}};
        input.reviewFiles = true;
        original = db.submit(input);
        CHECK(db.submit(input).replayed);
        input.reviewFiles = false;
        reject([&] { db.submit(input); });
        CHECK(!db.finish(original.runId, "another-attempt", HistoryOutcome::Completed, "wrong", {}, {}, good));
        for (const auto& kind : {"workspace_review_requested", "workspace_review"})
            reject([&] { db.appendPublicEvent(original.runId, "bad", kind, "untrusted"); });
        reject([&] { db.finish(original.runId, original.attemptId, HistoryOutcome::Completed, "bad", {}, {}, "CONTENT"); });
        // Reference validation runs after review insertion, so both the review
        // and the terminal status must roll back when a reference is invalid.
        reject([&] { db.finish(original.runId, original.attemptId, HistoryOutcome::Completed, "bad", {"foreign"}, {}, good); });
        CHECK(db.turns(original.conversationId).first().status == "running");
        CHECK(summaries(db, original.conversationId, original.runId) == QStringList{"workspace_review_requested="});
        reject([&] { db.finish(original.runId, original.attemptId, HistoryOutcome::Failed, "bad", {}, {}, good); });
        CHECK(db.finish(original.runId, original.attemptId, HistoryOutcome::Completed, "ok", {}, {}, good));
        CHECK(!db.finish(original.runId, original.attemptId, HistoryOutcome::Completed, "replay", {}, {}, good));
        CHECK(summaries(db, original.conversationId, original.runId) == expected);
        plain = db.retry(original.taskId, "retry");
        reject([&] { db.finish(plain.runId, plain.attemptId, HistoryOutcome::Completed, "wrong", {}, {}, good); });
        CHECK(db.finish(plain.runId, plain.attemptId, HistoryOutcome::Completed, "retry"));
        CHECK(summaries(db, plain.conversationId, plain.runId).isEmpty());
        input.conversationId = original.conversationId;
        input.requestKey = "crash";
        input.reviewFiles = true;
        pending = db.submit(input);
    }
    // Simulate public events created by an older plugin before these names
    // were reserved. They must not become owner evidence in a branch or view.
    sqlite3* old = nullptr;
    CHECK(sqlite3_open(QDir(dir.path()).filePath("history.sqlite3").toUtf8().constData(), &old) == SQLITE_OK);
    const auto sql = QByteArray("INSERT INTO events(run,update_id,kind,text) VALUES('") + plain.runId.toUtf8() +
        "','spoof','workspace_review','CONTENT')";
    const auto rc = sqlite3_exec(old, sql.constData(), nullptr, nullptr, nullptr);
    sqlite3_close(old);
    CHECK(rc == SQLITE_OK);
    {
        HistoryStore db(dir.path());
        CHECK(db.turns(pending.conversationId).last().status == "interrupted");
        CHECK(summaries(db, pending.conversationId, pending.runId) == QStringList{"workspace_review_requested="});
        CHECK(summaries(db, plain.conversationId, plain.runId).isEmpty());
        const auto branch = db.branchFrom(plain.runId);
        const auto turns = db.turns(branch);
        CHECK(turns.size() == 2 && summaries(db, branch, turns.first().runId) == expected);
        CHECK(summaries(db, branch, turns.last().runId).isEmpty());
        auto retry = db.retry(turns.first().taskId, "branch-retry");
        CHECK(summaries(db, branch, retry.runId).isEmpty());
        CHECK(db.finish(retry.runId, retry.attemptId, HistoryOutcome::Completed, "ok"));
        HistorySubmission input{branch, "cancel", "question", "replay", {}, {}};
        input.reviewFiles = true;
        auto cancelled = db.submit(input);
        CHECK(db.requestCancel(cancelled.runId));
        CHECK(db.finish(cancelled.runId, cancelled.attemptId, HistoryOutcome::Cancelled, "stopped"));
        CHECK(summaries(db, branch, cancelled.runId).last() == R"(workspace_review={"files":[],"state":"unavailable"})");
    }
}
}
int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { invalidMetadata(); history(); }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
    return 0;
}
