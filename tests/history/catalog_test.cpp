#include "schema_fixture.hpp"
#include "history_store.hpp"
#include <loom_ai/workspace_search_skill.hpp>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <sqlite3.h>
#include <cstdio>
#include <stdexcept>

using namespace loom_ai;

static void check(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }
template<class F> void rejected(F&& apply)
{
    try { apply(); }
    catch (const std::runtime_error&) { return; }
    throw std::runtime_error("Expected operation to be rejected");
}

static HistorySubmission input(const QString& id, const QString& key)
{
    HistorySubmission question{id, key, "read this", "deepseek", "fixed", "https://example.invalid/chat"};
    question.materials = {{"sample.md", "accepted material", true, question.endpoint}};
    return question;
}

static void workspaceSearchArtifacts()
{
    QTemporaryDir dir, copy;
    check(dir.isValid() && copy.isValid(), "history artifact fixtures");
    HistoryAdmission admitted;
    QString compact;
    {
        HistoryStore store(dir.path());
        const auto workspace = store.createWorkspace("artifact workspace");
        store.changeWorkspaceRoot(store.workspaces().front(), "C:/artifact-root", "volume:file");
        const auto conversation = store.createConversation("search history", workspace);
        auto search = input(conversation, "search-with-artifact");
        search.materials.clear();
        search.mode = "agent";
        search.presetId = ports::workspaceSearchPreset;
        admitted = store.submit(search);
        const ports::WorkspaceSearchScope scope{workspace, {"C:/artifact-root", "volume:file"}, "selected"};
        ports::WorkspaceSearchArtifactKey key{{}, admitted.runId, "step-1-action-1",
            ports::workspaceSearchScopeDigest(scope), ports::workspaceSearchArtifactDigest("projection")};
        key.id = ports::workspaceSearchArtifactId("synthetic-ticket", key);
        const auto checksum = ports::workspaceSearchArtifactDigest("private body");
        compact = QString::fromUtf8(QJsonDocument(QJsonObject{{"version", 1}, {"workspace", workspace},
            {"directory", "selected"}, {"query", "needle"}, {"hits", QJsonArray{}}, {"truncated", true},
            {"scope_sha256", QString::fromLatin1(key.scopeSha256)}}).toJson(QJsonDocument::Compact));
        rejected([&] { store.appendPublicEvent(admitted.runId, "pretend", "workspace_search_artifact", compact); });
        auto wrongKey = key;
        wrongKey.runId = "another-run";
        rejected([&] { store.finish(admitted.runId, admitted.attemptId, HistoryOutcome::Completed, "done",
                                    {}, {}, {}, compact, HistoryWorkspaceSearchReference{wrongKey, checksum}); });
        check(store.finish(admitted.runId, admitted.attemptId, HistoryOutcome::Completed, "done", {}, {}, {},
                           compact, HistoryWorkspaceSearchReference{key, checksum}), "artifact settlement failed");
        const auto saved = store.workspaceSearchRecord(conversation, admitted.runId);
        check(saved && saved->metadata == compact && saved->artifact && saved->artifact->key.id == key.id &&
              saved->artifact->sha256 == checksum, "committed artifact lost exact identity");
        const auto branch = store.branchFrom(admitted.runId, "artifact branch");
        check(!store.workspaceSearchRecord(branch, admitted.runId), "branch looked up the original conversation's Run");
        const auto branchRun = store.turns(branch).front().runId;
        const auto branched = store.workspaceSearchRecord(branch, branchRun);
        check(branched && branched->metadata == compact && !branched->artifact,
              "history branch inherited the private reference or lost its compact card");
        store.changeWorkspaceRoot(store.workspaces().front(), "C:/another-root", "volume:replacement");
        const auto moved = store.workspaceSearchRecord(conversation, admitted.runId);
        check(moved && !moved->artifact, "different root reused a previous result artifact");
        store.changeWorkspaceRoot(store.workspaces().front(), "C:/artifact-root", "volume:file");
    }
    {
        HistoryStore reopened(dir.path());
        const auto record = reopened.workspaceSearchRecord(admitted.conversationId, admitted.runId);
        check(record && record->artifact, "owned artifact was not recoverable from the original history");
    }
    check(QFile::copy(dir.filePath("history.sqlite3"), copy.filePath("history.sqlite3")), "cannot copy original history");
    HistoryStore copied(copy.path());
    const auto record = copied.workspaceSearchRecord(admitted.conversationId, admitted.runId);
    check(record && record->metadata == compact && !record->artifact,
          "copied history opened the original owner's private artifact");
}

static void workspaceSearchSkillHistory()
{
    QTemporaryDir dir, copy;
    check(dir.isValid() && copy.isValid(), "workspace search skill history fixtures");
    HistoryAdmission saved;
    QString compact;
    {
        HistoryStore store(dir.path());
        const auto workspace = store.createWorkspace("Skill workspace");
        const ports::WorkspaceSearchScope selection{workspace, {"C:/original-root", "volume:original"}, "selected"};
        store.changeWorkspaceRoot(store.workspaces().front(), selection.root.path, selection.root.identity);
        const auto away = store.createWorkspace("Other workspace");
        const auto conversation = store.createConversation("Skill reports", workspace);
        HistorySubmission prompt{conversation, "workspace-skill", "Review relevant notes", "vllm", "local-model",
                                 "http://127.0.0.1:8000/v1/chat/completions"};
        prompt.mode = "agent";
        prompt.presetId = ports::skillPresetId(ports::workspaceSearchSkillId, "1.0.0", QString(64, 'a'), "Pinned reviewer instructions");
        check(!prompt.presetId.isEmpty(), "Could not identify the exact skill revision");
        rejected([&] { store.submit(prompt); });
        prompt.workspaceSearchSkill = HistoryWorkspaceSearchSkillSelection{selection, "literal-generation"};
        saved = store.submit(prompt);
        check(store.turns(conversation).back().presetId == prompt.presetId, "Pinned skill revision was changed at admission");
        auto different = prompt;
        different.workspaceSearchSkill->generation = "replaced-generation";
        rejected([&] { store.submit(different); });
        const QString action = "step-1-action-1";
        const QString summary = "Directory selected\nQuery needle\nModel local-model";
        check(!store.appendPublicEvent(saved.runId, "llm.decision/" + action, "decision_allowed", summary), "Public update forged skill approval");
        auto wrongAttempt = saved;
        wrongAttempt.attemptId = "wrong-attempt";
        auto wrongSelection = selection;
        wrongSelection.relativeDirectory = "neighbor";
        const auto wrongPreset = ports::skillPresetId(ports::workspaceSearchSkillId, "2.0.0", QString(64, 'a'), "Pinned reviewer instructions");
        check(!store.recordWorkspaceSearchSkillDecision(wrongAttempt, selection, prompt.presetId, action, true, summary) &&
              !store.recordWorkspaceSearchSkillDecision(saved, wrongSelection, prompt.presetId, action, true, summary) &&
              !store.recordWorkspaceSearchSkillDecision(saved, selection, wrongPreset, action, true, summary),
              "Skill approval accepted a different attempt, directory or revision");

        QJsonObject metadata{{"version", 1}, {"workspace", workspace}, {"directory", "selected"}, {"query", "needle"},
            {"scope_sha256", QString::fromLatin1(ports::workspaceSearchScopeDigest(selection))},
            {"hits", QJsonArray{QJsonObject{{"file", "selected/notes.md"}, {"line", 2}, {"sha256", QString(64, 'b')}}}},
            {"truncated", false}, {"skipped_files", 0}};
        compact = QString::fromUtf8(QJsonDocument(metadata).toJson(QJsonDocument::Compact));
        const auto finish = [&](const QString& record, const std::optional<HistoryWorkspaceSearchReference>& artifact = {}) {
            return store.finish(saved.runId, saved.attemptId, HistoryOutcome::Completed, "Scoped review", {}, {}, {}, record, artifact);
        };
        check(!finish(compact), "Skill result bypassed approval");
        check(store.recordWorkspaceSearchSkillDecision(saved, selection, prompt.presetId, action, true, summary) &&
              !store.recordWorkspaceSearchSkillDecision(saved, selection, prompt.presetId, "step-1-action-2", true, summary),
              "One skill Run accepted multiple permissions");
        auto leak = metadata;
        leak.insert("excerpt", "large raw content");
        check(!finish({}) && !finish(QString::fromUtf8(QJsonDocument(leak).toJson(QJsonDocument::Compact))) &&
              !finish(compact, HistoryWorkspaceSearchReference{}), "Skill settlement lost its result or accepted unapproved raw data");
        check(finish(compact), "Skill report and compact result did not settle");
        bool visibleDecision = false;
        for (const auto& event : store.eventsAfter(conversation, 0))
            if (event.runId == saved.runId && event.kind == "decision_allowed" && event.updateId == "llm.decision/" + action)
                visibleDecision = event.text == summary;
        check(visibleDecision, "The actual approval was not visible in the original history");
        const auto record = store.workspaceSearchRecord(conversation, saved.runId);
        check(record && record->metadata == compact && !record->artifact, "Original skill result lookup lost its bounded report");
        rejected([&] { store.retry(saved.taskId, "old-permission"); });
        const auto branch = store.branchFrom(saved.runId, "Skill branch");
        check(!store.workspaceSearchRecord(branch, store.turns(branch).front().runId), "Branch inherited the skill's protected search result");
        for (const auto& event : store.eventsAfter(branch, 0))
            check(!event.kind.startsWith("workspace_search") && event.kind != "decision_allowed", "Branch inherited the source permission");

        prompt.requestKey = "denied-scope";
        const auto denied = store.submit(prompt);
        check(store.recordWorkspaceSearchSkillDecision(denied, selection, prompt.presetId, action, false, summary) &&
              !store.recordWorkspaceSearchSkillDecision(denied, selection, prompt.presetId, action, true, summary) &&
              !store.finish(denied.runId, denied.attemptId, HistoryOutcome::Completed, "Denied tool", {}, {}, {}, compact) &&
              store.finish(denied.runId, denied.attemptId, HistoryOutcome::Cancelled, {}), "Denied search yielded a report or changed its decision");

        prompt.requestKey = "moving-scope";
        const auto moving = store.submit(prompt);
        store.moveConversation(conversation, workspace);
        check(store.recordWorkspaceSearchSkillDecision(moving, selection, prompt.presetId, action, true, summary), "A no-op move revoked approval");
        store.moveConversation(conversation, away);
        check(!store.workspaceSearchRecord(conversation, saved.runId), "Destination exposed an old workspace result");
        store.moveConversation(conversation, workspace);
        check(!store.finish(moving.runId, moving.attemptId, HistoryOutcome::Completed, "Late result", {}, {}, {}, compact) &&
              store.turns(conversation).back().status == "cancelled", "Moving away and back revived an approved Run");

        prompt.requestKey = "root-changed";
        const auto rootRun = store.submit(prompt);
        const auto root = store.workspaces().front();
        store.changeWorkspaceRoot(root, root.rootPath, root.rootIdentity);
        check(store.turns(conversation).back().status == "running", "Same root invalidated the active skill");
        store.changeWorkspaceRoot(root, "C:/other-root", "volume:other");
        store.changeWorkspaceRoot(store.workspaces().front(), root.rootPath, root.rootIdentity);
        check(!store.recordWorkspaceSearchSkillDecision(rootRun, selection, prompt.presetId, action, true, summary) &&
              store.turns(conversation).back().status == "cancelled", "Replacing and restoring the root revived an old Run");
    }
    {
        HistoryStore reopened(dir.path());
        const auto record = reopened.workspaceSearchRecord(saved.conversationId, saved.runId);
        check(record && record->metadata == compact, "Cold reopen lost the original search skill result");
    }
    check(QFile::copy(dir.filePath("history.sqlite3"), copy.filePath("history.sqlite3")), "Cannot copy search skill history");
    HistoryStore copied(copy.path());
    check(!copied.workspaceSearchRecord(saved.conversationId, saved.runId), "Copied history inherited the owner's search authorization");
}

static void restoreV1Layout(const QString& dir)
{
    sqlite3* db = nullptr;
    const auto path = QDir(dir).filePath("history.sqlite3").toUtf8();
    check(sqlite3_open_v2(path.constData(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK, "Fixture database not found");
    // v1 had exactly the same history tables. Remove every v2 catalog change
    // to exercise the production upgrade against committed conversations.
    const int result = sqlite3_exec(db, "BEGIN;" LOOM_TEST_REMOVE_WORKSPACES_SQL R"sql(
        DROP TABLE conversation_summaries;
        DROP TABLE checked_plan_steps;
        ALTER TABLE tasks DROP COLUMN preset;
        ALTER TABLE conversations DROP COLUMN preferred_preset;
        DROP TABLE run_usage;
        DROP INDEX conversation_visibility;
        ALTER TABLE conversations DROP COLUMN source_run;
        ALTER TABLE conversations DROP COLUMN archived;
        ALTER TABLE conversations DROP COLUMN pinned;
        PRAGMA user_version=1; COMMIT;)sql", nullptr, nullptr, nullptr);
    sqlite3_close(db);
    check(result == SQLITE_OK, "Could not construct v1 fixture");
}

static void presets(const QString& dir)
{
    HistoryStore store(dir);
    auto enhanced = input({}, "new-with-preset");
    enhanced.mode = "agent";
    enhanced.presetId = "standard";
    const auto first = store.submit(enhanced);
    const auto id = first.conversationId;
    const auto preferred = [&] {
        for (const auto& row : store.conversations()) if (row.id == id) return row.preferredPreset;
        throw std::runtime_error("Missing preset test conversation");
    };
    check(preferred() == "standard", "New conversation did not adopt accepted preset");
    auto changed = enhanced;
    changed.presetId = "minimal";
    rejected([&] { store.submit(changed); });
    check(store.finish(first.runId, first.attemptId, HistoryOutcome::Completed, "done"), "Preset run failed");
    store.setPreferredPreset(id, "minimal");
    auto direct = store.submit(input(id, "direct"));
    check(store.finish(direct.runId, direct.attemptId, HistoryOutcome::Completed, "direct reply"), "Direct run failed");
    auto retried = store.retry(first.taskId, "retry-with-original-preset");
    const auto turns = store.turns(id);
    check(turns.size() == 3 && turns[0].presetId == "standard" && turns[1].presetId.isEmpty() &&
          turns[2].presetId == "standard" && preferred() == "minimal", "Preference changed historical Run routing");
    check(store.finish(retried.runId, retried.attemptId, HistoryOutcome::Completed, "retried"), "Retried preset failed");
    const auto branch = store.branchFrom(first.runId, "preset fork");
    check(store.turns(branch).front().presetId == "standard" &&
          store.searchConversations("preset fork").front().preferredPreset == "standard", "Branch lost actual preset");
    check(store.submit(enhanced).replayed && preferred() == "minimal", "Redelivery reset an edited preference");
    store.setPreferredPreset(id, {});
    check(preferred().isEmpty() && store.turns(id).first().presetId == "standard", "Clearing preset destroyed history");
}

static void workspaceRootsUpgrade()
{
    QTemporaryDir dir;
    check(dir.isValid(), "workspace root fixture");
    QString group, chat;
    {
        HistoryStore current(dir.path());
        group = current.createWorkspace("named group");
        chat = current.createConversation("existing chat", group);
    }
    sqlite3* db = nullptr;
    const auto file = dir.filePath("history.sqlite3").toUtf8();
    check(sqlite3_open_v2(file.constData(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK, "v7 fixture open");
    const int result = sqlite3_exec(db, "BEGIN;" LOOM_TEST_REMOVE_REMINDERS_SQL "ALTER TABLE workspaces DROP COLUMN root_path;"
        "ALTER TABLE workspaces DROP COLUMN root_identity; PRAGMA user_version=7; COMMIT;", nullptr, nullptr, nullptr);
    sqlite3_close(db);
    check(result == SQLITE_OK, "v7 fixture downgrade");
    {
        HistoryStore upgraded(dir.path());
        const auto previous = upgraded.workspaces().front();
        check(previous.id == group && previous.rootPath.isEmpty() && previous.rootIdentity.isEmpty() &&
              upgraded.conversation(chat)->workspaceId == group, "migration assigned a directory to an existing workspace");
        upgraded.changeWorkspaceRoot(previous, "C:/selected", "volume:file");
        rejected([&] { upgraded.changeWorkspaceRoot(previous, {}, {}); });
    }
    HistoryStore reopened(dir.path());
    const auto saved = reopened.workspaces().front();
    check(saved.rootPath == "C:/selected" && saved.rootIdentity == "volume:file", "root not persisted");
    rejected([&] { reopened.changeWorkspaceRoot(saved, "C:/another", {}); });
    reopened.renameWorkspace(group, "renamed");
    reopened.changeWorkspaceRoot(saved, "C:/new", "volume:other");
    check(!reopened.workspaceRootMatches(group, saved.rootPath, saved.rootIdentity), "stale identity still matches");
    reopened.changeWorkspaceRoot(reopened.workspaces().front(), {}, {});
    check(reopened.workspaceRootMatches(group, {}, {}) && reopened.conversation(chat)->workspaceId == group,
          "clearing the association removed conversation membership");
}

static void workspaces()
{
    QTemporaryDir dir;
    check(dir.isValid(), "Could not create workspace history");
    QString group, id, firstRun, branch;
    auto question = input({}, "scoped-initial-key");
    question.prompt = QStringLiteral("Where is 蓝色 100%_?");
    question.materials.front().content = "attachment-only-secret";
    {
        HistoryStore store(dir.path());
        group = store.createWorkspace("project A");
        const auto other = store.createWorkspace("project B");
        store.renameWorkspace(group, "renamed project A");
        rejected([&] { store.renameWorkspace(other, "renamed project A"); });
        question.workspaceId = group;
        const auto first = store.submit(question);
        firstRun = first.runId;
        id = first.conversationId;
        check(store.finish(firstRun, first.attemptId, HistoryOutcome::Failed, "private-error"),
              "failed first attempt fixture");
        const auto retry = store.retry(first.taskId, "retry");
        check(store.appendPublicEvent(retry.runId, "side", "tool_completed", "event-only"), "event fixture");
        check(store.finish(retry.runId, retry.attemptId, HistoryOutcome::Completed,
                           QString(220, 'a') + QStringLiteral(" BLUE\n\tresult ") + QString(160,'z')), "finish retry");
        const auto prompts = store.searchMessages(QStringLiteral("蓝色 100%_?"), false, group);
        const auto answers = store.searchMessages("blue result", false, group);
        check(prompts.size() == 1 && prompts[0].runId == firstRun && prompts[0].kind == HistorySearchKind::Prompt,
              "retried task should have one public prompt hit");
        check(answers.size() == 1 && answers[0].runId == retry.runId && answers[0].kind == HistorySearchKind::Answer &&
              answers[0].snippet.contains("BLUE result") && answers[0].snippet.size() <= 160, "answer match or snippet incorrect");
        for (const auto term : {"private-error", "attachment-only-secret", "event-only", "  "})
            check(store.searchMessages(term).isEmpty(), "search exposed a non-message");
        check(store.searchMessages("blue result", false, other).isEmpty() && store.searchMessages("blue", false, QString{}).isEmpty(),
              "unrelated scope exposed a result");
        branch = store.branchFrom(retry.runId);
        check(store.conversation(branch)->workspaceId == group, "branch lost group");
        store.setArchived(branch, true);
        check(store.searchMessages("blue", true, group).front().conversationId == branch &&
              store.searchMessages("blue", false, group).size() == 1, "archive scope did not select real messages");
        store.moveConversation(id, other);
        check(store.searchConversations({}, false, group).isEmpty() && store.conversation(id)->workspaceId == other,
              "move retained old membership");
        check(store.submit(question).replayed, "original scoped request did not replay after move");
        auto conflicting = question;
        conflicting.workspaceId = other;
        rejected([&] { store.submit(conflicting); });
        store.removeWorkspace(group);
        check(store.submit(question).replayed, "deleting initial group lost idempotency");
        check(store.conversation(branch)->workspaceId.isEmpty(), "deleted group retained an orphan membership");
        rejected([&] { store.moveConversation(id, group); });
    }
    HistoryStore reopened(dir.path());
    check(reopened.workspaces().size() == 1 && reopened.conversation(id)->workspaceId == reopened.workspaces()[0].id,
          "workspace move did not survive reopening");
    const auto archived = reopened.searchMessages("blue", true, QString{});
    check(archived.size() == 1 && archived[0].conversationId == branch && reopened.submit(question).runId == firstRun,
          "ungrouped branch, hit identity or scoped receipt lost on reopen");
}

static void indexedMessageSearch()
{
    QTemporaryDir dir;
    check(dir.isValid(), "indexed history fixture");
    QString group, original;
    {
        HistoryStore store(dir.path());
        group = store.createWorkspace("search workspace");
        const auto excluded = store.createWorkspace("excluded workspace");
        original = store.createConversation("original", group);
        const auto other = store.createConversation("other", excluded);
        auto question = input(original, "question");
        question.prompt = QStringLiteral("连写总部报告内容 蓝色 100%_? a\"b OR NEAR* 🙂🙂");
        question.materials.front().content = "attachment-only marker";
        const auto first = store.submit(question);
        check(store.finish(first.runId, first.attemptId, HistoryOutcome::Failed, "failed-only marker"), "finish primary attempt");
        const auto beforeRetry = store.searchIndexedMessages("mission ranking", false, group);
        check(beforeRetry.ranked && beforeRetry.hits.isEmpty(), "empty result did not execute ranked search");

        const auto retry = store.retry(first.taskId, "retry");
        check(store.appendPublicEvent(retry.runId, "diagnostic", "tool_completed", "event-only marker"), "append event fixture");
        check(store.finish(retry.runId, retry.attemptId, HistoryOutcome::Completed,
                           "mission ranking mission ranking mission ranking"), "finish indexed retry");
        const auto recent = store.submit(input(original, "recent"));
        check(store.finish(recent.runId, recent.attemptId, HistoryOutcome::Completed,
                           QString(800, 'x') + " MISSION\n\tRANKING"), "finish recent response");
        auto messageRank = input(original, "individual messages");
        messageRank.prompt = QString(800, 'z') + " message-specific ranking";
        const auto combined = store.submit(messageRank);
        check(store.finish(combined.runId, combined.attemptId, HistoryOutcome::Completed,
                           "message-specific ranking message-specific ranking"), "finish separate message ranks");

        for (int index = 0; index != 102; ++index) {
            const auto run = store.submit(input(other, QString::number(index)));
            check(store.finish(run.runId, run.attemptId, HistoryOutcome::Completed, "mission ranking mission ranking"),
                  "finish other workspace fixture");
        }

        const auto ranked = store.searchIndexedMessages("MISSION RANKING", false, group);
        const auto literal = store.searchMessages("MISSION RANKING", false, group);
        check(ranked.ranked && ranked.hits.size() == 2 && ranked.hits.front().runId == retry.runId &&
              literal.size() == 2 && literal.front().runId == recent.runId,
              "index did not rank by relevance after applying the workspace scope");
        check(store.searchIndexedMessages("mission ranking", false, excluded).hits.size() == 100,
              "indexed search did not cap results within the selected scope");
        const auto sameRun = store.searchIndexedMessages("message-specific ranking", false, group);
        check(sameRun.ranked && sameRun.hits.size() == 2 && sameRun.hits.front().runId == combined.runId &&
              sameRun.hits.front().kind == HistorySearchKind::Answer && sameRun.hits.back().kind == HistorySearchKind::Prompt,
              "separate public messages on one run did not receive separate relevance");

        for (const auto& term : {QStringLiteral("总部报告"), QStringLiteral("100%_?"), QStringLiteral("a\"b OR NEAR*")}) {
            const auto result = store.searchIndexedMessages(term, false, group);
            check(result.ranked && result.hits.size() == 1 && result.hits.front().runId == first.runId &&
                  result.hits.front().kind == HistorySearchKind::Prompt, "indexed literal or retry projection changed");
        }
        const auto shortQuery = store.searchIndexedMessages(QStringLiteral("蓝色"), false, group);
        check(!shortQuery.ranked && shortQuery.hits.size() == 1 && shortQuery.hits.front().runId == first.runId,
              "short Unicode query did not fall back to literal matching");
        const auto supplementary = store.searchIndexedMessages(QStringLiteral("🙂🙂"), false, group);
        check(!supplementary.ranked && supplementary.hits.size() == 1 && supplementary.hits.front().runId == first.runId,
              "two supplementary characters should be short despite their UTF-16 length");
        for (const auto term : {"attachment-only marker", "failed-only marker", "event-only marker"})
            check(store.searchIndexedMessages(term, false, group).hits.isEmpty(), "index exposed content outside the message projection");

        const auto branch = store.branchFrom(retry.runId);
        store.setArchived(branch, true);
        const auto archive = store.searchIndexedMessages("mission ranking", true, group);
        check(archive.ranked && archive.hits.size() == 1 && archive.hits.front().conversationId == branch,
              "branch content or archive scope is stale");
        store.moveConversation(original, excluded);
        check(store.searchIndexedMessages("mission ranking", false, group).hits.isEmpty(), "workspace move retained obsolete hits");
        store.removeWorkspace(group);
        const auto unassigned = store.searchIndexedMessages("mission ranking", true, QString{});
        check(unassigned.ranked && unassigned.hits.size() == 1 && unassigned.hits.front().conversationId == branch,
              "removed workspace did not expose its formerly scoped archive in the unassigned scope");

        store.releaseSearchIndex();
        int checks = 0;
        const auto cancelled = store.searchIndexedMessages("mission ranking", false, excluded, [&] { return ++checks == 6; });
        check(!cancelled.ranked && cancelled.hits.isEmpty(), "cancelled rebuild returned partial hits");
        const auto rebuilt = store.searchIndexedMessages("mission ranking", false, excluded);
        check(rebuilt.ranked && rebuilt.hits.size() == 100, "cancelled rebuild did not leave a usable history index");
        checks = 0;
        check(store.searchMessages("mission ranking", false, excluded, [&] { return ++checks == 5; }).isEmpty(),
              "cancelled literal scan returned partial hits");
        store.releaseSearchIndex();
    }
    check(QDir(dir.path()).entryList(QDir::Files | QDir::Hidden) == QStringList{"history.sqlite3"},
          "derived index or journal survived closing the history");
    HistoryStore reopened(dir.path());
    const auto scoped = reopened.searchIndexedMessages("mission ranking", false, group);
    check(scoped.ranked && scoped.hits.isEmpty() && reopened.conversation(original).has_value(),
          "cold index rebuild changed canonical history or restored removed scope");
}

static void firstTurnTitles()
{
    QTemporaryDir dir;
    check(dir.isValid(), "title history fixture");
    HistorySubmission question{{}, "initial", QStringLiteral("  本地模型配置  "), "vllm",
                               "qwen", "http://127.0.0.1:8000/v1/chat/completions"};
    question.allowAutomaticTitle = true;
    question.materials = {{"private.md", "private attachment", true, question.endpoint}};
    HistoryAdmission generated, unconsumed;
    {
        HistoryStore store(dir.path());
        const auto prompt = [&](const HistoryAdmission& admission) {
            return store.firstTurnTitlePrompt(admission, question.model, question.endpoint);
        };
        const auto title = [&](const HistoryAdmission& admission, const QString& result = QStringLiteral("  模型 · 配置  ")) {
            return store.applyFirstTurnTitle(admission, question.model, question.endpoint, result);
        };
        const auto submit = [&](QString key, HistoryOutcome outcome = HistoryOutcome::Completed) {
            question.requestKey = std::move(key);
            const auto admission = store.submit(question);
            check(!prompt(admission), "unfinished first question is not eligible");
            check(store.finish(admission.runId, admission.attemptId, outcome, "private answer"), "finish first turn");
            return admission;
        };

        generated = submit("generated");
        check(prompt(generated) == question.prompt, "title prompt contains only original question");
        check(!store.firstTurnTitlePrompt(generated, "changed-model", question.endpoint) &&
              !store.firstTurnTitlePrompt(generated, question.model, "http://localhost:8000/v1/chat/completions"),
              "title prompt honored exact model and endpoint");
        auto wrongAttempt = generated;
        wrongAttempt.attemptId = "another-attempt";
        check(!prompt(wrongAttempt) && !title(wrongAttempt), "foreign attempt cannot use title eligibility");
        auto wrongConversation = generated;
        wrongConversation.conversationId = store.createConversation("Existing manual title");
        check(!prompt(wrongConversation) && !title(wrongConversation), "foreign conversation cannot use title eligibility");
        const auto replay = store.submit(question);
        check(replay.replayed && !prompt(replay) && !title(replay), "idempotent replay cannot request title");
        check(title(generated) && store.conversation(generated.conversationId)->title == QStringLiteral("模型 · 配置")
              && !prompt(generated) && !title(generated), "only one generated title is applied");

        const auto renamed = submit("manual");
        store.renameConversation(renamed.conversationId, question.prompt.simplified());
        check(!prompt(renamed) && !title(renamed), "manual rename to initial text still wins");

        const auto archived = submit("archived");
        store.setArchived(archived.conversationId, true);
        store.setArchived(archived.conversationId, false);
        check(!prompt(archived) && !title(archived), "archive invalidates pending title after restore");

        const auto moved = submit("moved");
        question.workspaceId = store.createWorkspace("temporary workspace");
        store.moveConversation(moved.conversationId, question.workspaceId);
        store.moveConversation(moved.conversationId, {});
        check(!prompt(moved) && !title(moved), "workspace move invalidates pending title after moving back");
        const auto workspaceRemoved = submit("workspace removed");
        store.removeWorkspace(question.workspaceId);
        question.workspaceId.clear();
        check(!prompt(workspaceRemoved) && !title(workspaceRemoved), "removing workspace invalidates pending title");

        const auto cancelled = submit("cancelled", HistoryOutcome::Cancelled);
        check(!prompt(cancelled) && !title(cancelled), "cancelled first answer cannot generate title");
        const auto failed = submit("failed", HistoryOutcome::Failed);
        const auto retry = store.retry(failed.taskId, "retry");
        check(store.finish(retry.runId, retry.attemptId, HistoryOutcome::Completed, "retry answer") &&
              !prompt(retry) && !title(retry), "retry cannot generate a new first title");

        const auto rejectedResult = submit("invalid title");
        check(!title(rejectedResult, QString(65, QChar('x'))) && !prompt(rejectedResult) &&
              store.conversation(rejectedResult.conversationId)->title == question.prompt.simplified(),
              "unusable title keeps fallback and consumes eligibility");
        const auto discardedResult = submit("discarded");
        check(!title(discardedResult, {}) && !prompt(discardedResult), "empty title consumes eligibility");
        question.allowAutomaticTitle = false;
        check(!prompt(submit("disabled")), "automatic title needs explicit opt-in");

        question.allowAutomaticTitle = true;
        question.prompt = QString(1023, QChar('q')) + QString::fromUtf8("\xF0\x9F\x98\x80");
        unconsumed = submit("bounded prompt");
        check(prompt(unconsumed) == QString(1023, QChar('q')), "bounded title prompt keeps UTF-16 intact");
    }
    HistoryStore reopened(dir.path());
    check(reopened.conversation(generated.conversationId)->title == QStringLiteral("模型 · 配置") &&
          !reopened.firstTurnTitlePrompt(unconsumed, question.model, question.endpoint),
          "saved title survives reopen and pending title does not");
}

static void recentCatalogOrder()
{
    QTemporaryDir dir;
    check(dir.isValid(), "recent catalog fixture");
    QString first, later, untouched, empty, fork, workspace;
    {
        HistoryStore store(dir.path());
        workspace = store.createWorkspace("Recent workspace");
        untouched = store.createConversation("Original empty", workspace);
        first = store.createConversation("First thread", workspace);
        const auto question = input(first, "first");
        const auto original = store.submit(question);
        check(store.finish(original.runId, original.attemptId, HistoryOutcome::Failed, "Offline"), "Original failed Run");

        later = store.createConversation("Later thread", workspace);
        auto agentQuestion = input(later, "later");
        agentQuestion.mode = "agent";
        agentQuestion.presetId = "material-workflow";
        const auto agentRun = store.submit(agentQuestion);
        check(store.finish(agentRun.runId, agentRun.attemptId, HistoryOutcome::Completed, "Agent result"), "Later agent Run");
        empty = store.createConversation("Latest empty", workspace);
        const auto expectScope = [&](const QStringList& expected) {
            QStringList actual;
            for (const auto& thread : store.searchConversations({}, false, workspace)) actual.append(thread.id);
            check(actual == expected, "Scoped recent conversation order differs");
        };
        expectScope({later, first, empty, untouched});

        check(store.submit(question).replayed, "Earlier submission did not replay");
        const auto retry = store.retry(original.taskId, "retry");
        check(store.finish(retry.runId, retry.attemptId, HistoryOutcome::Completed, "Recovered"), "Retry did not settle");
        expectScope({later, first, empty, untouched});

        fork = store.branchFrom(retry.runId);
        const auto inherited = store.turns(fork).front();
        const auto retryCopy = store.retry(inherited.taskId, "retry-in-fork");
        check(store.finish(retryCopy.runId, retryCopy.attemptId, HistoryOutcome::Completed, "Recovered branch"),
              "Branch retry did not settle");
        expectScope({later, first, fork, empty, untouched});
        check(store.conversation(fork)->sourceConversationId == first, "Branch source conversation missing");

        const auto followup = store.submit(input(first, "follow-up"));
        check(store.finish(followup.runId, followup.attemptId, HistoryOutcome::Completed, "Follow-up"), "Follow-up did not settle");
        expectScope({first, later, fork, empty, untouched});
        store.setPinned(untouched, true);
        expectScope({untouched, first, later, fork, empty});
        store.setArchived(later, true);
        expectScope({untouched, first, fork, empty});
        const auto archived = store.searchConversations("LATER", true, workspace);
        check(archived.size() == 1 && archived.front().id == later, "Archived filtered catalog lost its scope");
        check(store.searchConversations({}, false, QString{}).isEmpty(), "Assigned threads appeared in the unassigned catalog");
    }
    HistoryStore reopened(dir.path());
    const auto catalog = reopened.catalogConversations();
    QStringList ids;
    for (const auto& thread : catalog) ids.append(thread.id);
    check(ids == QStringList{untouched, first, later, fork, empty} && catalog.at(2).archived &&
          catalog.at(3).sourceConversationId == first, "Complete recent catalog lost archive or fork provenance on reopen");
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try {
        QTemporaryDir dir;
        check(dir.isValid(), "Could not create test directory");
        QString original, failedRun, completedRun, sourceMaterial, originalTask, laterRun, branch;
        {
            HistoryStore store(dir.path());
            original = store.createConversation("Existing v1");
            const auto failure = store.submit(input(original, "first"));
            failedRun = failure.runId;
            originalTask = failure.taskId;
            check(store.finish(failure.runId, failure.attemptId, HistoryOutcome::Failed, "offline"), "Expected failed turn");
            const auto retry = store.retry(failure.taskId, "retry");
            sourceMaterial = store.turns(original).front().materials.front().materialId;
            completedRun = retry.runId;
            check(store.finish(retry.runId, retry.attemptId, HistoryOutcome::Completed, "answer", {sourceMaterial}),
                  "Expected completed turn");
        }
        restoreV1Layout(dir.path());
        {
            HistoryStore store(dir.path());
            const auto initial = store.conversations();
            check(initial.size() == 1 && initial.front().id == original
                  && !initial.front().pinned && !initial.front().archived,
                  "Migration lost existing conversation");
            check(store.turns(original).size() == 2, "Migration lost old turns");
            store.renameConversation(original, QStringLiteral("  资料·Alpha%_  "));
            store.createConversation("another");
            check(store.searchConversations(QStringLiteral("ALPHA%_")).size() == 1, "Literal title search failed");
            check(store.searchConversations(QStringLiteral("资料")).front().id == original, "Unicode title search failed");
            store.setPinned(original, true);
            check(store.conversations().front().id == original,
                  "Pinned conversation did not sort first");
            auto later = store.submit(input(original, "later"));
            laterRun = later.runId;
            rejected([&] { store.setArchived(original, true); });
            rejected([&] { store.branchFrom(later.runId); });
            rejected([&] { store.branchFrom(failedRun); });
            check(store.finish(later.runId, later.attemptId, HistoryOutcome::Completed, "later"), "Could not settle source");
            store.setArchived(original, true);
            const auto archived = store.searchConversations(QStringLiteral("ALPHA"), true);
            check(archived.size() == 1 && archived.front().archived
                  && !archived.front().pinned && store.conversations().size() == 1,
                  "Invalid archived or active listing");
            rejected([&] { store.retry(originalTask, "new-retry"); });
            rejected([&] { store.submit(input(original, "new")); });
            check(store.submit(input(original, "first")).runId == failedRun, "Archived replay lost original idempotency");
            branch = store.branchFrom(completedRun, "branch");
            check(!branch.isEmpty() && branch != original, "Branch shares conversation identity");
            const auto turns = store.turns(branch);
            check(turns.size() == 2 && turns[0].taskId == turns[1].taskId && turns[0].taskId != originalTask
                  && turns[0].runId != failedRun && turns[1].runId != completedRun && turns[1].runId != laterRun
                  && turns[1].attemptId != store.turns(original)[1].attemptId,
                  "Branch escaped its prefix or retained execution identities");
            const auto snapshot = turns[1].materials.front();
            check(snapshot.materialId == sourceMaterial && snapshot.content == "accepted material"
                  && snapshot.sha256 == store.turns(original)[1].materials.front().sha256
                  && snapshot.allowModelSend && snapshot.approvedEndpoint == "https://example.invalid/chat",
                  "Lost branch snapshot provenance");
            const auto events = store.eventsAfter(branch, 0);
            check(events.size() == 7 && events[0].kind == "branch_origin" && events[0].text == failedRun
                  && events[3].kind == "branch_origin" && events[3].text == completedRun
                  && events[5].kind == "reference" && events[5].text == snapshot.materialId
                  && events[5].runId == turns[1].runId && events[5].taskId == turns[1].taskId,
                  "Branch report reference did not resolve to its copied turn");
            const auto nested = store.branchFrom(turns[1].runId, "nested");
            const auto nestedEvents = store.eventsAfter(nested, 0);
            check(nestedEvents.size() == 7 && nestedEvents[3].kind == "branch_origin"
                  && nestedEvents[3].text == turns[1].runId, "Nested branch lost the immediate approval owner");
            check(store.searchConversations("branch").front().sourceRunId == completedRun,
                  "Branch lacks its provenance");
            check(!store.submit(input(branch, "first")).replayed, "Branch inherited an old request key");
            check(store.turns(original).size() == 3, "Branch mutation reached original");
            store.setArchived(original, false);
            check(store.searchConversations("Alpha").size() == 1
                  && !store.searchConversations("Alpha").front().pinned, "Restore changed pin state");
        }
        {
            HistoryStore reopened(dir.path());
            check(reopened.searchConversations("branch").front().sourceRunId == completedRun
                  && reopened.turns(branch).back().status == "interrupted", "Branch catalog did not survive process reopen");
        }
        presets(dir.path());
        workspaces();
        workspaceRootsUpgrade();
        workspaceSearchArtifacts();
        workspaceSearchSkillHistory();
        indexedMessageSearch();
        firstTurnTitles();
        recentCatalogOrder();
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
