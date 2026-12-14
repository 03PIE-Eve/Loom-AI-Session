#include "schema_fixture.hpp"
#include "history_store.hpp"
#include "sqlite3.h"
#include <QCoreApplication>
#include <QDir>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <iostream>
#include <memory>
#include <stdexcept>

using namespace loom_ai;
namespace {
void check(bool ok, const char* error) { if (!ok) throw std::runtime_error(error); }
template<class F> void rejected(F f) {
    try { f(); } catch (const std::runtime_error&) { return; }
    throw std::runtime_error("Unexpectedly accepted plan progress update");
}
bool checked(HistoryStore& db, const HistoryAdmission& owner, const QString& step)
{
    for (const auto& event : db.eventsAfter(owner.conversationId, 0))
        if (event.kind == "plan_step" && event.runId == owner.runId && event.updateId == step) return event.planStepChecked;
    throw std::runtime_error("Source step missing");
}
void exercise()
{
    QTemporaryDir root;
    const auto s1 = QStringLiteral("plan.step.1"), s2 = QStringLiteral("plan.step.2");
    const auto report = QStringLiteral("- [ ] 草拟提纲\n- [ ] 审阅原稿");
    HistoryAdmission owner, failed;
    {
        HistoryStore db(root.path());
        owner = db.submit({{}, "a", "request", "replay", {}, {}, {}, "agent", "plan"});
        const auto& r = owner.runId;
        check(db.appendPublicEvent(r, s1, "plan_step", "草拟提纲") && db.appendPublicEvent(r, s2, "plan_step", "审阅原稿"), "add plan");
        db.appendPublicEvent(r, "other", "tool_result", "public message");
        rejected([&]{ db.appendPublicEvent(r, "fake", "plan_progress", "{}"); });
        rejected([&]{ db.setPlanStepChecked(owner.conversationId, r, s1, true); });
        db.finish(r, owner.attemptId, HistoryOutcome::Completed, report);
        failed = db.submit({{}, "b", "failed", "replay"});
        db.appendPublicEvent(failed.runId, s1, "plan_step", "Partial step");
        db.finish(failed.runId, failed.attemptId, HistoryOutcome::Failed, "Unavailable");
    }
    sqlite3* old = nullptr;
    const auto path = QDir(root.path()).filePath("history.sqlite3").toUtf8();
    check(sqlite3_open_v2(path.constData(), &old, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK, "open fixture");
    const int rc = sqlite3_exec(old, LOOM_TEST_REMOVE_WORKSPACES_SQL "DROP TABLE conversation_summaries; DROP TABLE checked_plan_steps; PRAGMA user_version=4",
                                nullptr, nullptr, nullptr);
    sqlite3_close(old);
    check(rc == SQLITE_OK, "create physical v4 fixture with completed plan");
    {
        HistoryStore db(root.path());
        const auto& id = owner.conversationId; const auto& r = owner.runId;
        check(!checked(db, owner, s1), "upgraded step starts unchecked");
        rejected([&]{ db.setPlanStepChecked(failed.conversationId, r, s1, true); });
        rejected([&]{ db.setPlanStepChecked(failed.conversationId, failed.runId, s1, true); });
        rejected([&]{ db.setPlanStepChecked(id, r, "missing", true); });
        rejected([&]{ db.setPlanStepChecked(id, r, "other", true); });
        const auto cursor = db.eventsAfter(id, 0).last().seq;
        db.setPlanStepChecked(id, r, s1, true);
        db.setPlanStepChecked(id, r, s1, true);
        db.setPlanStepChecked(id, r, s2, false);
        const auto changed = db.eventsAfter(id, cursor);
        check(changed.size() == 1 && changed.first().kind == "plan_progress", "only genuine change appends one public cursor event");
        const auto note = QJsonDocument::fromJson(changed.first().text.toUtf8()).object();
        check(note.value("stepId") == s1 && note.value("checked").toBool(), "annotation identifies selected step");
        check(db.turns(id).first().text == report && checked(db, owner, s1) && !checked(db, owner, s2), "original report intact");
        db.setArchived(id, true);
    }
    {
        HistoryStore db(root.path());
        check(checked(db, owner, s1), "reopen archived plan retains state");
        db.setPlanStepChecked(owner.conversationId, owner.runId, s2, true);
        const auto branch = db.branchFrom(owner.runId, "fork");
        HistoryAdmission copy; copy.conversationId = branch; copy.runId = db.turns(branch).first().runId;
        check(copy.runId != owner.runId && checked(db, copy, s1) && checked(db, copy, s2), "branch snapshots both ticks");
        rejected([&]{ db.setPlanStepChecked(branch, owner.runId, s1, false); });
        db.setPlanStepChecked(branch, copy.runId, s1, false);
        check(!checked(db, copy, s1) && checked(db, owner, s1), "branched plan changes independently");
        db.setArchived(owner.conversationId, false);
        db.setPlanStepChecked(owner.conversationId, owner.runId, s2, false);
        check(!checked(db, owner, s2) && checked(db, copy, s2), "updated original does not mutate branch");
    }
}

void reviewExercise()
{
    using State = HistoryPlanReviewState;
    using Choice = ports::PlanReviewChoice;
    QTemporaryDir root;
    check(root.isValid(), "create review fixture");
    QString conversation, workspace, other;
    const auto input = [&](const QString& key) {
        return HistorySubmission{conversation, key, "Private draft request", "replay", "fixed", "local:replay", {}, "agent", "plan-review"};
    };
    const auto proposal = [&](HistoryStore& db, const HistoryAdmission& admission) {
        return ports::PlanReviewDraft{{db.reminderScope(), conversation, workspace, admission.runId},
                                     {{{QStringLiteral("草拟提纲")}, {QStringLiteral("审阅原稿")}}}};
    };
    const auto state = [&](HistoryStore& db, bool archived = false) {
        const auto review = db.planReview(conversation, archived, workspace);
        check(review.has_value(), "review missing from current owner");
        return review->state;
    };
    ports::PlanReviewDraft draft;
    HistoryAdmission admission;
    QString removedRunId;
    {
        HistoryStore db(root.path());
        workspace = db.createWorkspace("owner");
        other = db.createWorkspace("other");
        conversation = db.createConversation("plan review", workspace);
        admission = db.submit(input("first"));
        draft = proposal(db, admission);
        auto wrongDraft = draft;
        wrongDraft.scope.workspaceId = other;
        auto replay = db.submit(input("first"));
        check(replay.replayed && !db.savePlanReviewDraft(replay, draft, {}), "replay cannot publish a draft");
        check(!db.savePlanReviewDraft(admission, wrongDraft, {}) && !db.planReview(conversation, false, workspace), "wrong workspace cannot publish");
        check(!db.appendPublicEvent(admission.runId, "plan.step.1", "plan_step", "forged") &&
              !db.finish(admission.runId, admission.attemptId, HistoryOutcome::Completed, "bypass"), "old public calls cannot publish a reviewed plan");
        const ModelUsage usage{{6, 3, 9}, 1, 1};
        check(db.savePlanReviewDraft(admission, draft, usage) && !db.savePlanReviewDraft(admission, draft, usage),
              "prepare settles once and stores usage");
        const auto prepared = db.planReview(conversation, false, workspace);
        const auto text = db.turns(conversation).last();
        check(prepared && prepared->state == State::Pending && prepared->choice == Choice::Unspecified &&
              prepared->digest == ports::planReviewDigest(draft) && text.status == "completed" && text.text.isEmpty() &&
              db.statistics(conversation).usage.totalTokens == 9 && db.turns(conversation, HistoryTurnScope::OrdinaryContext).isEmpty() &&
              !db.planReview(conversation, false, other) && !db.planReview(conversation, true, workspace), "prepared draft scope and isolation");
        rejected([&] { db.branchFrom(admission.runId); });
        rejected([&] { db.setPlanStepChecked(conversation, admission.runId, "plan.step.1", true); });
        for (const auto& event : db.eventsAfter(conversation, 0))
            check(event.kind != "plan_step" && !event.text.contains(QStringLiteral("草拟提纲")), "draft escaped into public history");
        const ports::PlanReviewDecision yes{prepared->digest, Choice::Approve};
        const ports::PlanReviewDecision no{prepared->digest, Choice::Reject};
        check(!db.finishPlanReviewDecision(draft.scope, yes) && !db.recordPlanReviewDecision(wrongDraft.scope, yes) &&
              !db.recordPlanReviewDecision(draft.scope, {QByteArray(64, '0'), Choice::Approve}), "unrecorded or stale decision accepted");
        const auto decided = db.recordPlanReviewDecision(draft.scope, yes);
        check(decided && decided->state == State::Decided && !db.recordPlanReviewDecision(draft.scope, no) &&
              !db.finishPlanReviewDecision(draft.scope, no) && db.turns(conversation).last().text.isEmpty(), "decision changed choice or published early");
    }
    {
        HistoryStore db(root.path());
        const ports::PlanReviewDecision yes{ports::planReviewDigest(draft), Choice::Approve};
        const auto reopened = db.planReview(conversation, false, workspace);
        check(reopened && reopened->state == State::Decided && reopened->choice == Choice::Approve &&
              db.recordPlanReviewDecision(draft.scope, yes) && db.finishPlanReviewDecision(draft.scope, yes) &&
              !db.recordPlanReviewDecision(draft.scope, yes) && !db.finishPlanReviewDecision(draft.scope, yes),
              "cold retry completes exactly once without reauthorizing terminal approval");
        const auto approved = db.planReview(conversation, false, workspace);
        const auto visible = db.turns(conversation, HistoryTurnScope::OrdinaryContext).last();
        check(approved && approved->state == State::Approved && visible.runId == admission.runId &&
              visible.text == QStringLiteral("- [ ] 草拟提纲\n- [ ] 审阅原稿") && checked(db, admission, "plan.step.1") == false &&
              checked(db, admission, "plan.step.2") == false, "approval published the original checklist once");
        const auto branch = db.branchFrom(admission.runId);
        check(!db.planReview(branch, false, workspace) && db.turns(branch, HistoryTurnScope::OrdinaryContext).last().text == visible.text,
              "branch should copy public checklist without the approval record");

        const auto unwantedRun = db.submit(input("reject"));
        const auto unwanted = proposal(db, unwantedRun);
        const ports::PlanReviewDecision no{ports::planReviewDigest(unwanted), Choice::Reject};
        check(db.savePlanReviewDraft(unwantedRun, unwanted, {}) && db.recordPlanReviewDecision(unwanted.scope, no) &&
              db.finishPlanReviewDecision(unwanted.scope, no) && !db.recordPlanReviewDecision(unwanted.scope, no) &&
              state(db) == State::Rejected &&
              db.turns(conversation, HistoryTurnScope::OrdinaryContext).size() == 1, "rejected drafts remain outside committed context");

        const auto staleRun = db.submit(input("stale"));
        const auto stale = proposal(db, staleRun);
        const ports::PlanReviewDecision allowStale{ports::planReviewDigest(stale), Choice::Approve};
        check(db.savePlanReviewDraft(staleRun, stale, {}) && db.recordPlanReviewDecision(stale.scope, allowStale), "seed a decided draft");
        rejected([&] { db.submit(input("rolled-back"), {}, [] { return true; }); });
        check(state(db) == State::Decided, "rolled-back Run expired prior decision");
        const auto nextRun = db.submit(input("next"));
        check(state(db) == State::Expired &&
              !db.recordPlanReviewDecision(stale.scope, allowStale) && !db.finishPlanReviewDecision(stale.scope, allowStale),
              "new admitted review does not supersede older decisions");
        const auto next = proposal(db, nextRun);
        const ports::PlanReviewDecision allowNext{ports::planReviewDigest(next), Choice::Approve};
        check(db.savePlanReviewDraft(nextRun, next, {}), "save a fresh draft");
        db.moveConversation(conversation, workspace);
        check(state(db) == State::Pending, "same workspace move expired a current draft");
        db.moveConversation(conversation, other);
        check(!db.planReview(conversation, false, other), "move exposed old private draft to another workspace");
        db.moveConversation(conversation, workspace);
        check(state(db) == State::Expired && !db.recordPlanReviewDecision(next.scope, allowNext),
              "move away and back reauthorized a draft");

        const auto archiveRun = db.submit(input("archive"));
        const auto archive = proposal(db, archiveRun);
        check(db.savePlanReviewDraft(archiveRun, archive, {}), "prepare for archive");
        db.setArchived(conversation, true);
        check(state(db, true) == State::Expired, "archive failed to expire review");
        db.setArchived(conversation, false);
        check(!db.recordPlanReviewDecision(archive.scope, {ports::planReviewDigest(archive), Choice::Approve}), "restore reactivated expired review");

        const auto ordinary = db.submit({conversation, "ordinary", "ordinary prompt", "replay", "fixed", "local:replay"});
        check(db.finish(ordinary.runId, ordinary.attemptId, HistoryOutcome::Completed, "ordinary answer"), "ordinary turn after reviews");
        QVector<ContextSummaryTurn> prefix{{visible.runId, visible.prompt, visible.text},
                                            {ordinary.runId, "ordinary prompt", "ordinary answer"}};
        db.applySummary({conversation, ordinary.runId, "summary", "local:replay", "fixed", contextSummaryDigest(conversation, prefix)});
        check(db.activeSummary(conversation).has_value(), "unpublished reviews polluted the ordinary summary prefix");

        const auto removedRun = db.submit(input("workspace-deletion"));
        removedRunId = removedRun.runId;
        const auto removed = proposal(db, removedRun);
        check(db.savePlanReviewDraft(removedRun, removed, {}), "prepare for workspace deletion");
        db.removeWorkspace(workspace);
        check(!db.planReview(conversation, false, {}) && !db.recordPlanReviewDecision(removed.scope,
            {ports::planReviewDigest(removed), Choice::Approve}), "workspace removal retained access to an old draft");
    }
    sqlite3* raw = nullptr;
    const auto path = QDir(root.path()).filePath("history.sqlite3").toUtf8();
    const int opened = sqlite3_open_v2(path.constData(), &raw, SQLITE_OPEN_READONLY, nullptr);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> database(raw, sqlite3_close);
    sqlite3_stmt* statement = nullptr;
    const auto removedKey = removedRunId.toUtf8();
    check(opened == SQLITE_OK && sqlite3_prepare_v2(raw, "SELECT state='expired' FROM plan_reviews_v1 WHERE run=?", -1, &statement, nullptr) == SQLITE_OK,
          "read raw review state after workspace deletion");
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> query(statement, sqlite3_finalize);
    check(sqlite3_bind_text(statement, 1, removedKey.constData(), removedKey.size(), SQLITE_TRANSIENT) == SQLITE_OK &&
          sqlite3_step(statement) == SQLITE_ROW && sqlite3_column_int(statement, 0) == 1, "foreign-key workspace removal did not expire the draft");
}
}
int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { exercise(); reviewExercise(); } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
    return 0;
}
