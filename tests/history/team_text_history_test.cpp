#include "history_store.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <sqlite3.h>
#include <algorithm>
#include <cstdio>
#include <memory>
#include <stdexcept>

using namespace loom_ai;
using namespace loom_ai::ports;
using Role = TeamTextRole;
using Status = TeamTextRoleStatus;
using Error = TeamTextRoleError;

#define CHECK(condition) do { if (!(condition)) throw std::runtime_error(#condition); } while (false)

namespace {

const QString source = QStringLiteral("  原始获准文字\n只能发送本轮  ");
const QString provider = QStringLiteral("vllm");
const QString model = QStringLiteral("local-fixture");
const QString endpoint = QStringLiteral("http://127.0.0.1:8000/v1/chat/completions");
const QString reviewText = QStringLiteral("已核验的审阅");
const QString summaryText = QStringLiteral("已核验的摘要");
const ModelUsage usage{{15, 3, 18}, 1, 1};

QString token()
{
    return skillPresetId("loom.summary", "1.0.0", QString(64, 'a'), "Approved summary instructions");
}

struct Approved {
    HistoryAdmission admission;
    TeamTextIdentity identity;
};

Approved submit(HistoryStore& store, const QString& conversation, const QString& request, const QString& workspace = {})
{
    Approved approved;
    approved.admission = store.submitTeamText(conversation, request, source, token(), provider, model, endpoint,
                                              &approved.identity, workspace);
    CHECK(validTeamTextIdentity(approved.identity));
    CHECK(approved.identity.owner.runId == approved.admission.runId && approved.identity.owner.taskId == approved.admission.taskId);
    return approved;
}

TeamTextChild child(const TeamTextIdentity& parent, Role role)
{
    return {parent, role, teamTextChildId(parent, role)};
}

QString report(const QString& review, const QString& summary)
{
    return QStringLiteral("## 审阅\n\n%1\n\n## 摘要\n\n%2").arg(review, summary);
}

template<class F> void denied(F&& call)
{
    try { call(); }
    catch (const std::runtime_error&) { return; }
    throw std::runtime_error("Expected team admission rejection");
}

template<class Exercise> void readDatabase(const QString& directory, Exercise exercise)
{
    const auto fileName = QDir(directory).filePath(QStringLiteral("history.sqlite3")).toUtf8();
    sqlite3* raw = nullptr;
    const auto opened = sqlite3_open_v2(fileName.constData(), &raw, SQLITE_OPEN_READWRITE, nullptr);
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    CHECK(opened == SQLITE_OK);
    exercise(raw);
}

void checkApprovalAndSettlement(const QString& directory)
{
    QString originalTask;
    QString originalConversation;
    {
        HistoryStore store(directory);
        const auto workspace = store.createWorkspace("Approved workspace");
        const auto approved = submit(store, {}, "team-request", workspace);
        const auto& identity = approved.identity;
        originalTask = approved.admission.taskId;
        const auto& conversation = approved.admission.conversationId;
        originalConversation = conversation;
        CHECK(identity.owner.workspaceId == workspace && identity.inputSha256 == teamTextInputDigest(source));
        CHECK(store.teamTextCurrent(identity));
        const auto replay = submit(store, {}, "team-request", workspace);
        CHECK(replay.admission.replayed && sameTeamTextIdentity(replay.identity, identity));
        denied([&] { submit(store, conversation, "new-awarded-key", {}); });
        denied([&] {
            TeamTextIdentity unexpected;
            store.submitTeamText(conversation, "team-request", source + " changed", token(), provider, model, endpoint, &unexpected, workspace);
        });
        denied([&] { store.submit({conversation, "generic-team", source, provider, model, endpoint, {}, "agent", teamTextPreset}); });
        denied([&] { store.retry(approved.admission.taskId, "forged-retry"); });
        CHECK(!store.finish(approved.admission.runId, approved.admission.attemptId, HistoryOutcome::Completed, "generic report"));

        const auto reviewer = child(identity, Role::Reviewer);
        const auto summarizer = child(identity, Role::Summarizer);
        const auto runningBoard = store.teamBoardRun(conversation, approved.admission.runId, false, workspace);
        CHECK(runningBoard && runningBoard->live && sameTeamTextIdentity(runningBoard->identity, identity) &&
              runningBoard->prompt == source && runningBoard->model == model);
        CHECK(!store.teamBoardRun(conversation, approved.admission.runId, false, QStringLiteral("foreign-workspace")));
        CHECK(!store.teamBoardRun(conversation, approved.admission.runId, true, workspace));
        CHECK(store.teamResultLinks(conversation, false, workspace).isEmpty());
        CHECK(!store.teamRoleResult(conversation, approved.admission.runId, reviewer.childId, false, workspace));
        auto spoofed = reviewer;
        spoofed.childId = summarizer.childId;
        auto foreign = identity;
        foreign.owner.workspaceId = "wrong-workspace";
        foreign.modelBindingSha256 = teamTextModelBindingDigest(foreign, provider, model, endpoint);
        CHECK(!store.claimTeamTextRole(spoofed) && !store.claimTeamTextRole(child(foreign, Role::Reviewer)));
        CHECK(store.claimTeamTextRole(reviewer) && store.claimTeamTextRole(summarizer));
        CHECK(!store.claimTeamTextRole(reviewer) && !store.claimTeamTextRole(summarizer));

        const TeamTextRoleResult summary{summarizer, Status::Completed, Error::None, summaryText};
        const TeamTextRoleResult review{reviewer, Status::Failed, Error::Refused, {}};
        auto twoCalls = usage;
        twoCalls.completedCalls = 2;
        CHECK(!store.settleTeamTextRole(summary, twoCalls));
        CHECK(store.settleTeamTextRole(summary, usage) && !store.settleTeamTextRole(summary, usage));
        CHECK(store.settleTeamTextRole(review, {}));
        const TeamTextResult result{identity, {review, summary}};
        auto swapped = result;
        std::swap(swapped.roles[0], swapped.roles[1]);
        auto replaced = result;
        replaced.roles[1].text = "Unverified result";
        CHECK(!store.finishTeamText(identity, swapped) && !store.finishTeamText(identity, replaced));
        CHECK(store.finishTeamText(identity, result) && !store.finishTeamText(identity, result));
        CHECK(!store.teamTextCurrent(identity) && store.interruptTeamText(identity));
        const auto turns = store.turns(conversation);
        CHECK(turns.size() == 1 && turns.first().runId == approved.admission.runId && turns.first().status == "completed");
        CHECK(turns.first().text == report(QStringLiteral("模型拒绝了本次请求。"), summaryText));
        CHECK(store.turns(conversation, HistoryTurnScope::OrdinaryContext).isEmpty());
        const auto totals = store.statistics(conversation).usage;
        CHECK(totals.completedCalls == 1 && totals.reportedCalls == 1 && totals.totalTokens == 18);

        const auto checkLinks = [&](bool archived) {
            const auto board = store.teamBoardRun(conversation, approved.admission.runId, archived, workspace);
            CHECK(board && !board->live && sameTeamTextIdentity(board->identity, identity));
            const auto links = store.teamResultLinks(conversation, archived, workspace);
            CHECK(links.size() == 2);
            CHECK(links[0].runId == approved.admission.runId && links[0].childId == reviewer.childId &&
                  links[0].role == Role::Reviewer);
            CHECK(links[1].runId == approved.admission.runId && links[1].childId == summarizer.childId &&
                  links[1].role == Role::Summarizer);
            const auto summaryRole = store.teamRoleResult(conversation, links[1].runId, links[1].childId, archived, workspace);
            CHECK(summaryRole && summaryRole->role == Role::Summarizer && summaryRole->status == "completed" &&
                  summaryRole->report == summaryText && summaryRole->prompt == source && summaryRole->model == model &&
                  summaryRole->error.isEmpty());
            const auto reviewRole = store.teamRoleResult(conversation, links[0].runId, links[0].childId, archived, workspace);
            CHECK(reviewRole && reviewRole->role == Role::Reviewer && reviewRole->status == "failed" &&
                  reviewRole->report.isEmpty() && reviewRole->error == "refused");
        };
        checkLinks(false);
        CHECK(store.teamResultLinks(conversation, true, workspace).isEmpty());
        CHECK(!store.teamRoleResult(conversation, approved.admission.runId, "unknown-child", false, workspace));

        const auto branch = store.branchFrom(approved.admission.runId);
        const auto copied = store.turns(branch);
        CHECK(copied.size() == 1 && copied.first().text == turns.first().text && store.statistics(branch).usage.completedCalls == 0);
        CHECK(store.conversation(branch)->preferredPreset.isEmpty());
        denied([&] { store.retry(copied.first().taskId, "branch-retry"); });
        CHECK(store.teamResultLinks(branch, false, workspace).isEmpty());
        CHECK(!store.teamBoardRun(branch, approved.admission.runId, false, workspace));
        CHECK(!store.teamBoardRun(branch, copied.first().runId, false, workspace));
        CHECK(!store.teamRoleResult(branch, copied.first().runId, summarizer.childId, false, workspace));
        CHECK(!store.teamRoleResult(branch, approved.admission.runId, summarizer.childId, false, workspace));

        store.setArchived(conversation, true);
        CHECK(store.teamResultLinks(conversation, false, workspace).isEmpty());
        CHECK(!store.teamRoleResult(conversation, approved.admission.runId, summarizer.childId, false, workspace));
        checkLinks(true);
        const auto other = store.createWorkspace("Another workspace");
        store.moveConversation(conversation, other);
        CHECK(store.teamResultLinks(conversation, true, other).isEmpty());
        CHECK(!store.teamBoardRun(conversation, approved.admission.runId, true, other));
        CHECK(!store.teamBoardRun(conversation, approved.admission.runId, true, workspace));
        CHECK(!store.teamRoleResult(conversation, approved.admission.runId, summarizer.childId, true, other));
        CHECK(!store.teamRoleResult(conversation, approved.admission.runId, summarizer.childId, true, workspace));
    }
    // A downgraded reader cannot create another attempt on the original Team task.
    readDatabase(directory, [&](sqlite3* db) {
        sqlite3_stmt* raw = nullptr;
        CHECK(sqlite3_prepare_v2(db, "INSERT INTO runs(id,task,conversation,attempt,status) VALUES('legacy-run',?,?,'legacy-attempt','running')",
                                 -1, &raw, nullptr) == SQLITE_OK);
        const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> query(raw, sqlite3_finalize);
        const auto task = originalTask.toUtf8();
        const auto conversation = originalConversation.toUtf8();
        CHECK(sqlite3_bind_text(raw, 1, task.constData(), task.size(), SQLITE_TRANSIENT) == SQLITE_OK);
        CHECK(sqlite3_bind_text(raw, 2, conversation.constData(), conversation.size(), SQLITE_TRANSIENT) == SQLITE_OK);
        CHECK(sqlite3_step(raw) == SQLITE_CONSTRAINT);
    });
}

void checkCancellation(const QString& directory)
{
    HistoryStore store(directory);
    const auto first = submit(store, {}, "stop-after-one-role");
    const auto& identity = first.identity;
    const auto reviewer = child(identity, Role::Reviewer);
    const auto summarizer = child(identity, Role::Summarizer);
    const TeamTextRoleResult review{reviewer, Status::Completed, Error::None, reviewText};
    const TeamTextRoleResult summary{summarizer, Status::Cancelled, Error::None, {}};
    CHECK(store.claimTeamTextRole(reviewer) && store.settleTeamTextRole(review, usage));
    CHECK(store.requestCancel(first.admission.runId) && !store.claimTeamTextRole(summarizer));
    CHECK(store.finishTeamText(identity, {identity, {review, summary}}));
    const auto kept = store.turns(first.admission.conversationId);
    CHECK(kept.size() == 1 && kept.first().status == "completed" &&
          kept.first().text == report(reviewText, QStringLiteral("已取消。")));
    const auto partialLinks = store.teamResultLinks(first.admission.conversationId, false, {});
    CHECK(partialLinks.size() == 2);
    const auto partialReview = store.teamRoleResult(first.admission.conversationId, partialLinks[0].runId,
                                                    partialLinks[0].childId, false, {});
    const auto partialSummary = store.teamRoleResult(first.admission.conversationId, partialLinks[1].runId,
                                                     partialLinks[1].childId, false, {});
    CHECK(partialReview && partialReview->status == "completed" && partialReview->report == reviewText);
    CHECK(partialSummary && partialSummary->status == "cancelled" && partialSummary->report.isEmpty());

    const auto second = submit(store, {}, "cancel-both");
    const auto& cancelled = second.identity;
    const auto a = child(cancelled, Role::Reviewer);
    const auto b = child(cancelled, Role::Summarizer);
    CHECK(store.claimTeamTextRole(a) && store.claimTeamTextRole(b));
    CHECK(store.requestCancel(second.admission.runId));
    CHECK(!store.settleTeamTextRole({a, Status::Completed, Error::None, reviewText}, usage));
    const TeamTextRoleResult stoppedA{a, Status::Cancelled, Error::None, {}};
    const TeamTextRoleResult stoppedB{b, Status::Cancelled, Error::None, {}};
    CHECK(store.settleTeamTextRole(stoppedA, {}) && store.settleTeamTextRole(stoppedB, {}));
    CHECK(store.finishTeamText(cancelled, {cancelled, {stoppedA, stoppedB}}));
    const auto stopped = store.turns(second.admission.conversationId);
    CHECK(stopped.size() == 1 && stopped.first().status == "cancelled" &&
          stopped.first().text == report(QStringLiteral("已取消。"), QStringLiteral("已取消。")));
    CHECK(store.statistics(second.admission.conversationId).usage.completedCalls == 0);
}

void checkDurableStops(const QString& directory)
{
    const auto cancelled = QStringLiteral("已取消。");
    const auto interrupted = QStringLiteral("已中断。");
    Approved beforeAgent, retired, partialRetirement;
    {
        HistoryStore store(directory);
        const auto partial = submit(store, {}, "explicit-stop-after-summary");
        const auto review = child(partial.identity, Role::Reviewer);
        const auto summary = child(partial.identity, Role::Summarizer);
        const TeamTextRoleResult existing{summary, Status::Completed, Error::None, summaryText};
        CHECK(store.claimTeamTextRole(summary) && store.settleTeamTextRole(existing, usage));
        CHECK(store.claimTeamTextRole(review));
        auto foreign = partial.identity;
        foreign.owner.workspaceId = "different-workspace";
        foreign.modelBindingSha256 = teamTextModelBindingDigest(foreign, provider, model, endpoint);
        CHECK(!store.requestTeamTextStop(foreign, HistoryTeamStop::Cancelled));
        CHECK(!store.requestTeamTextStop(partial.identity, static_cast<HistoryTeamStop>(87)));
        CHECK(store.teamTextCurrent(partial.identity));
        CHECK(store.requestTeamTextStop(partial.identity, HistoryTeamStop::Cancelled));
        CHECK(store.turns(partial.admission.conversationId).first().status == "cancelling");
        const auto stoppingBoard = store.teamBoardRun(partial.admission.conversationId, partial.admission.runId, false, {});
        CHECK(stoppingBoard && stoppingBoard->live);
        CHECK(store.requestTeamTextStop(partial.identity, HistoryTeamStop::Interrupted));
        CHECK(!store.teamTextCurrent(partial.identity) && !store.claimTeamTextRole(review));
        CHECK(!store.settleTeamTextRole({review, Status::Completed, Error::None, reviewText}, usage));
        const TeamTextRoleResult late{review, Status::Failed, Error::ModelFailed, {}};
        CHECK(!store.settleTeamTextRole(late, usage));
        CHECK(!store.settleTeamTextRole({review, Status::Cancelled, Error::None, {}}, {}));
        CHECK(!store.finishTeamText(partial.identity, {partial.identity, {late, existing}}));
        CHECK(store.interruptTeamText(partial.identity) && store.interruptTeamText(partial.identity));
        CHECK(!store.requestTeamTextStop(partial.identity, HistoryTeamStop::Cancelled));
        const auto partialTurns = store.turns(partial.admission.conversationId);
        CHECK(partialTurns.size() == 1 && partialTurns.first().status == "completed" &&
              partialTurns.first().text == report(cancelled, summaryText));
        const auto keptUsage = store.statistics(partial.admission.conversationId).usage;
        CHECK(keptUsage.completedCalls == 1 && keptUsage.reportedCalls == 1 && keptUsage.totalTokens == 18);
        QStringList lifecycle;
        for (const auto& event : store.eventsAfter(partial.admission.conversationId, 0))
            if (event.kind == "cancelling" || event.kind == "model_usage" || event.kind == "completed")
                lifecycle.push_back(event.kind);
        CHECK(lifecycle == (QStringList{"cancelling", "model_usage", "completed"}));

        const auto original = store.createWorkspace("Original");
        const auto other = store.createWorkspace("Other");
        const auto moving = submit(store, {}, "stop-before-workspace-move", original);
        const auto refused = child(moving.identity, Role::Reviewer);
        CHECK(store.claimTeamTextRole(refused));
        CHECK(store.settleTeamTextRole({refused, Status::Failed, Error::Refused, {}}, {}));
        CHECK(store.requestTeamTextStop(moving.identity, HistoryTeamStop::Cancelled));
        CHECK(!store.claimTeamTextRole(child(moving.identity, Role::Summarizer)));
        store.moveConversation(moving.admission.conversationId, other);
        CHECK(!store.requestTeamTextStop(moving.identity, HistoryTeamStop::Interrupted));
        CHECK(store.interruptTeamText(moving.identity));
        const auto movedTurns = store.turns(moving.admission.conversationId);
        CHECK(movedTurns.size() == 1 && movedTurns.first().status == "cancelled" &&
              movedTurns.first().text == report(QStringLiteral("模型拒绝了本次请求。"), cancelled));

        // The retiring worker can report cancellation before the provider
        // withdrawal is recorded. Only the parent knows why it stopped.
        partialRetirement = submit(store, {}, "retirement-after-summary");
        const auto stopped = child(partialRetirement.identity, Role::Reviewer);
        const auto done = child(partialRetirement.identity, Role::Summarizer);
        CHECK(store.claimTeamTextRole(done) && store.claimTeamTextRole(stopped));
        CHECK(store.settleTeamTextRole({done, Status::Completed, Error::None, summaryText}, usage));
        CHECK(store.settleTeamTextRole({stopped, Status::Cancelled, Error::None, {}}, {}));
        CHECK(store.requestTeamTextStop(partialRetirement.identity, HistoryTeamStop::Interrupted));
        CHECK(store.requestTeamTextStop(partialRetirement.identity, HistoryTeamStop::Cancelled));
        CHECK(store.interruptTeamText(partialRetirement.identity));
        CHECK(store.turns(partialRetirement.admission.conversationId).first().text == report(interrupted, summaryText));

        beforeAgent = submit(store, {}, "explicit-stop-before-agent");
        CHECK(store.requestTeamTextStop(beforeAgent.identity, HistoryTeamStop::Cancelled));
        CHECK(!store.claimTeamTextRole(child(beforeAgent.identity, Role::Reviewer)));
        CHECK(!store.finishTeamText(beforeAgent.identity, {beforeAgent.identity, {
            {child(beforeAgent.identity, Role::Reviewer), Status::Failed, Error::Unavailable, {}},
            {child(beforeAgent.identity, Role::Summarizer), Status::Cancelled, Error::None, {}}
        }}));

        retired = submit(store, {}, "retirement-first-stop");
        CHECK(store.claimTeamTextRole(child(retired.identity, Role::Reviewer)));
        CHECK(store.settleTeamTextRole({child(retired.identity, Role::Reviewer), Status::Cancelled, Error::None, {}}, {}));
        CHECK(store.requestTeamTextStop(retired.identity, HistoryTeamStop::Interrupted));
        CHECK(store.requestTeamTextStop(retired.identity, HistoryTeamStop::Cancelled));
        CHECK(store.turns(retired.admission.conversationId).first().status == "cancelling");
    }
    {
        HistoryStore store(directory);
        const auto cancelledTurns = store.turns(beforeAgent.admission.conversationId);
        CHECK(cancelledTurns.size() == 1 && cancelledTurns.first().status == "cancelled" &&
              cancelledTurns.first().text == report(cancelled, cancelled));
        const auto retiredTurns = store.turns(retired.admission.conversationId);
        const auto partial = store.turns(partialRetirement.admission.conversationId);
        CHECK(partial.size() == 1 && partial.first().status == "completed" && partial.first().text == report(interrupted, summaryText));
        CHECK(store.statistics(partialRetirement.admission.conversationId).usage.totalTokens == 18);
        CHECK(retiredTurns.size() == 1 && retiredTurns.first().status == "interrupted" &&
              retiredTurns.first().text == report(interrupted, interrupted));
        CHECK(store.statistics(beforeAgent.admission.conversationId).usage.completedCalls == 0 &&
              store.statistics(retired.admission.conversationId).usage.completedCalls == 0);
        for (const auto& admission : {beforeAgent, retired}) {
            CHECK(!store.teamTextCurrent(admission.identity) && store.interruptTeamText(admission.identity));
            const auto events = store.eventsAfter(admission.admission.conversationId, 0);
            CHECK(std::count_if(events.cbegin(), events.cend(), [](const auto& event) { return event.kind == "cancelling"; }) == 1);
            CHECK(std::count_if(events.cbegin(), events.cend(), [](const auto& event) {
                return event.kind == "cancelled" || event.kind == "interrupted";
            }) == 1);
        }
    }
}

void checkColdAndRevoked(const QString& directory)
{
    Approved first;
    Approved vacant;
    Approved failedBeforeExit, cancelledBeforeExit;
    {
        HistoryStore store(directory);
        first = submit(store, {}, "exit-after-role");
        vacant = submit(store, {}, "exit-before-roles");
        const auto review = child(first.identity, Role::Reviewer);
        const auto summary = child(first.identity, Role::Summarizer);
        CHECK(store.claimTeamTextRole(review) && store.claimTeamTextRole(summary));
        CHECK(store.settleTeamTextRole({summary, Status::Completed, Error::None, summaryText}, usage));

        failedBeforeExit = submit(store, {}, "exit-after-both-failed");
        cancelledBeforeExit = submit(store, {}, "exit-after-both-cancelled");
        for (const auto role : {Role::Reviewer, Role::Summarizer}) {
            const auto failed = child(failedBeforeExit.identity, role);
            CHECK(store.claimTeamTextRole(failed));
            CHECK(store.settleTeamTextRole({failed, Status::Failed, Error::Refused, {}}, {}));
            CHECK(store.claimTeamTextRole(child(cancelledBeforeExit.identity, role)));
        }
        CHECK(store.requestCancel(cancelledBeforeExit.admission.runId));
        for (const auto role : {Role::Reviewer, Role::Summarizer})
            CHECK(store.settleTeamTextRole({child(cancelledBeforeExit.identity, role), Status::Cancelled, Error::None, {}}, {}));
    }
    QTemporaryDir copied;
    CHECK(copied.isValid() && QFile::copy(QDir(directory).filePath("history.sqlite3"), copied.filePath("history.sqlite3")));
    {
        HistoryStore clone(copied.path());
        CHECK(!clone.teamTextCurrent(first.identity) && !clone.claimTeamTextRole(child(first.identity, Role::Reviewer)) &&
              !clone.interruptTeamText(first.identity));
        CHECK(clone.teamResultLinks(first.admission.conversationId, false, {}).isEmpty());
        CHECK(!clone.teamBoardRun(first.admission.conversationId, first.admission.runId, false, {}));
        CHECK(!clone.teamRoleResult(first.admission.conversationId, first.admission.runId,
                                    child(first.identity, Role::Summarizer).childId, false, {}));
        denied([&] { submit(clone, {}, "exit-after-role"); });
    }
    // An older history has no scoped stop table and already recorded startup interruption.
    readDatabase(directory, [](sqlite3* db) {
        CHECK(sqlite3_exec(db, "DROP TABLE team_text_stops_v1;"
                              "INSERT INTO events(run,kind,text) SELECT id,'interrupted','' FROM runs WHERE status='running';"
                              "UPDATE runs SET status='interrupted' WHERE status='running';", nullptr, nullptr, nullptr) == SQLITE_OK);
    });
    {
        HistoryStore reopened(directory);
        const auto original = reopened.turns(first.admission.conversationId);
        const auto unused = reopened.turns(vacant.admission.conversationId);
        CHECK(original.size() == 1 && original.first().runId == first.admission.runId && original.first().status == "completed");
        CHECK(original.first().text == report(QStringLiteral("已中断。"), summaryText));
        const auto links = reopened.teamResultLinks(first.admission.conversationId, false, {});
        CHECK(links.size() == 2);
        const auto interruptedRole = reopened.teamRoleResult(first.admission.conversationId, links[0].runId,
                                                              links[0].childId, false, {});
        const auto completedRole = reopened.teamRoleResult(first.admission.conversationId, links[1].runId,
                                                            links[1].childId, false, {});
        CHECK(interruptedRole && interruptedRole->status == "interrupted" && interruptedRole->report.isEmpty());
        CHECK(completedRole && completedRole->status == "completed" && completedRole->report == summaryText);
        CHECK(unused.size() == 1 && unused.first().status == "interrupted");
        const auto failed = reopened.turns(failedBeforeExit.admission.conversationId);
        const auto cancelled = reopened.turns(cancelledBeforeExit.admission.conversationId);
        CHECK(failed.size() == 1 && failed.first().status == "failed");
        CHECK(cancelled.size() == 1 && cancelled.first().status == "cancelled");
        CHECK(reopened.statistics(first.admission.conversationId).usage.completedCalls == 1);
        CHECK(!reopened.teamTextCurrent(first.identity) && reopened.interruptTeamText(first.identity));
        const auto oldEvents = reopened.eventsAfter(vacant.admission.conversationId, 0);
        CHECK(std::count_if(oldEvents.cbegin(), oldEvents.cend(), [](const auto& event) { return event.kind == "interrupted"; }) == 1);
        CHECK(!reopened.claimTeamTextRole(child(first.identity, Role::Reviewer)));

        const auto initialWorkspace = reopened.createWorkspace("Initial");
        const auto otherWorkspace = reopened.createWorkspace("Other");
        const auto moved = submit(reopened, {}, "move-after-role", initialWorkspace);
        const auto review = child(moved.identity, Role::Reviewer);
        const auto summary = child(moved.identity, Role::Summarizer);
        CHECK(reopened.claimTeamTextRole(review) && reopened.claimTeamTextRole(summary));
        CHECK(reopened.settleTeamTextRole({review, Status::Completed, Error::None, reviewText}, usage));
        reopened.moveConversation(moved.admission.conversationId, otherWorkspace);
        reopened.moveConversation(moved.admission.conversationId, initialWorkspace);
        CHECK(!reopened.teamTextCurrent(moved.identity) &&
              !reopened.settleTeamTextRole({summary, Status::Completed, Error::None, summaryText}, usage));
        CHECK(reopened.interruptTeamText(moved.identity) && reopened.interruptTeamText(moved.identity));
        const auto retained = reopened.turns(moved.admission.conversationId);
        CHECK(retained.size() == 1 && retained.first().text == report(reviewText, QStringLiteral("已中断。")));
        CHECK(reopened.statistics(moved.admission.conversationId).usage.completedCalls == 1);
    }

    readDatabase(directory, [](sqlite3* db) {
        CHECK(sqlite3_exec(db, "UPDATE team_text_roles_v1 SET text='tampered' "
                              "WHERE role='summarizer' AND status='completed'",
                           nullptr, nullptr, nullptr) == SQLITE_OK);
        CHECK(sqlite3_changes(db) == 1);
    });
    HistoryStore reopened(directory);
    const auto links = reopened.teamResultLinks(first.admission.conversationId, false, {});
    CHECK(links.size() == 2);
    CHECK(reopened.teamRoleResult(first.admission.conversationId, links[0].runId, links[0].childId, false, {}));
    CHECK(!reopened.teamRoleResult(first.admission.conversationId, links[1].runId, links[1].childId, false, {}));
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try {
        QTemporaryDir approval, cancellation, durableStop, cold;
        CHECK(approval.isValid() && cancellation.isValid() && durableStop.isValid() && cold.isValid());
        checkApprovalAndSettlement(approval.path());
        checkCancellation(cancellation.path());
        checkDurableStops(durableStop.path());
        checkColdAndRevoked(cold.path());
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
