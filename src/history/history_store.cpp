#include "history_store.hpp"
#include "../image_input_limits.hpp"
#include "workspace_review_metadata.hpp"

#include <loom_ai/delegated_review.hpp>
#include <loom_ai/platform_tools.hpp>
#include <loom_ai/workspace_search_skill.hpp>
#include <plugin_runtime/module/qt_local_data_files.hpp>

#include <QCryptographicHash>
#include <QDataStream>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <QTextCodec>
#include <QUrl>
#include <QUuid>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>

namespace loom_ai {
namespace {

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

void check(sqlite3* db, int result)
{
    if (result != SQLITE_OK) throw std::runtime_error(sqlite3_errmsg(db));
}

void execute(sqlite3* db, const char* sql)
{
    check(db, sqlite3_exec(db, sql, nullptr, nullptr, nullptr));
}

class Statement final {
public:
    Statement(sqlite3* db, const char* sql) : db_(db)
    {
        check(db_, sqlite3_prepare_v2(db_, sql, -1, &stmt_, nullptr));
    }
    ~Statement() { sqlite3_finalize(stmt_); }
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;

    void bind(int index, const QString& value)
    {
        const QByteArray bytes = value.toUtf8();
        check(db_, sqlite3_bind_text(stmt_, index, bytes.constData(), bytes.size(), SQLITE_TRANSIENT));
    }
    void bind(int index, const QByteArray& value)
    {
        check(db_, sqlite3_bind_blob(stmt_, index, value.constData(), value.size(), SQLITE_TRANSIENT));
    }
    void bind(int index, qint64 value) { check(db_, sqlite3_bind_int64(stmt_, index, value)); }
    void bindNull(int index) { check(db_, sqlite3_bind_null(stmt_, index)); }
    void reset() { check(db_, sqlite3_reset(stmt_)); }
    bool next()
    {
        const int result = sqlite3_step(stmt_);
        if (result == SQLITE_ROW) return true;
        if (result == SQLITE_DONE) return false;
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
    QString string(int column) const
    {
        const auto* data = reinterpret_cast<const char*>(sqlite3_column_text(stmt_, column));
        return QString::fromUtf8(data, sqlite3_column_bytes(stmt_, column));
    }
    QByteArray bytes(int column) const
    {
        const auto* data = static_cast<const char*>(sqlite3_column_blob(stmt_, column));
        return QByteArray(data, sqlite3_column_bytes(stmt_, column));
    }
    qint64 number(int column) const { return sqlite3_column_int64(stmt_, column); }

private:
    sqlite3* db_;
    sqlite3_stmt* stmt_ = nullptr;
};

class Transaction final {
public:
    explicit Transaction(sqlite3* db) : db_(db) { execute(db_, "BEGIN IMMEDIATE"); }
    ~Transaction() { if (!committed_) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr); }
    void commit() { execute(db_, "COMMIT"); committed_ = true; }
private:
    sqlite3* db_;
    bool committed_ = false;
};

QString newId() { return QUuid::createUuid().toString(QUuid::WithoutBraces); }

QString conversationTitle(const QString& prompt)
{
    auto title = prompt.simplified().left(64);
    if (!title.isEmpty() && title.at(title.size() - 1).isHighSurrogate()) title.chop(1);
    return title;
}

QByteArray digest(const QByteArray& data)
{
    return QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex();
}

QByteArray workspaceSearchOwner(const QString& historyIdentity)
{
    return historyIdentity.isEmpty() ? QByteArray{} :
        digest(QByteArrayLiteral("loom.ai.workspace-search-artifact/v1:") + historyIdentity.toLatin1());
}

QByteArray workspaceReadArtifactOwner(const QString& historyIdentity)
{
    return historyIdentity.isEmpty() ? QByteArray{} :
        digest(QByteArrayLiteral("loom.ai.workspace-read-history/v1:") + historyIdentity.toLatin1());
}

bool hexDigest(const QByteArray& value)
{
    return value.size() == 64 && QByteArray::fromHex(value).toHex() == value;
}

bool validWorkspaceSearchSelection(const QString& workspaceId, const ports::WorkspaceSearchScope& scope)
{
    return !workspaceId.isEmpty() && workspaceId == scope.workspaceId && QDir::isAbsolutePath(scope.root.path) &&
        !scope.root.identity.isEmpty() && (scope.relativeDirectory.isEmpty() ||
        (ports::validWorkspaceReadPath(scope.relativeDirectory) && scope.relativeDirectory.isValidUtf16()));
}

bool validImageMetadata(const HistoryImage& image)
{
    return !image.name.trimmed().isEmpty() && image.name.size() <= 255 &&
        !image.name.contains('/') && !image.name.contains('\\') &&
        QString::fromUtf8(image.name.toUtf8()) == image.name &&
        std::none_of(image.name.cbegin(), image.name.cend(), [](QChar ch) { return ch.category() == QChar::Other_Control; }) &&
        (image.mimeType == "image/png" || image.mimeType == "image/jpeg");
}

bool validImageBytes(const HistoryImage& image)
{
    if (image.content.isEmpty() || image.content.size() > maxModelImageBytes) return false;
    if (image.mimeType == "image/png") {
        return image.content.startsWith(QByteArrayLiteral("\x89PNG\r\n\x1a\n")) &&
               image.content.endsWith(QByteArrayLiteral("\x00\x00\x00\x00IEND\xae\x42\x60\x82"));
    }
    return image.mimeType == "image/jpeg" && image.content.startsWith(QByteArrayLiteral("\xff\xd8\xff")) &&
           image.content.endsWith(QByteArrayLiteral("\xff\xd9"));
}

std::optional<HistoryImage> readImageSnapshot(Statement& snapshot)
{
    if (!snapshot.next()) return {};
    HistoryImage image{snapshot.string(0), snapshot.bytes(1), snapshot.string(2), snapshot.bytes(3)};
    if (!validImageMetadata(image) || !validImageBytes(image) || image.sha256 != digest(image.content)) return {};
    return image;
}

QByteArray fingerprint(const HistorySubmission& input)
{
    QByteArray data;
    QDataStream stream(&data, QIODevice::WriteOnly);
    stream.setVersion(QDataStream::Qt_5_15);
    // SQLite and the public comparison treat a missing and an empty QString
    // alike. Qt's binary stream encodes those two string values differently.
    const auto field = [&stream](const QString& value) {
        stream << (value.isNull() ? QStringLiteral("") : value);
    };
    field(input.prompt);
    field(input.provider);
    field(input.model);
    field(input.endpoint);
    field(input.mode);
    if (!input.searchScopeSha256.isEmpty()) stream << input.searchScopeSha256;
    for (const auto& material : input.materials) {
        field(material.name);
        stream << digest(material.content) << material.allowModelSend;
        field(material.approvedEndpoint);
        field(material.materialId);
    }
    QByteArray tag = QByteArrayLiteral("submit:");
    if (!input.presetId.isEmpty()) {
        field(input.presetId);
        tag = QByteArrayLiteral("submit-preset:");
    }
    if (input.reviewFiles) tag.prepend("review-");
    if (input.image) {
        field(input.image->name);
        field(input.image->mimeType);
        stream << digest(input.image->content);
        tag.prepend("image-");
    }
    if (input.workspaceSearchSkill) {
        stream << ports::workspaceSearchScopeDigest(input.workspaceSearchSkill->scope);
        field(input.workspaceSearchSkill->generation);
        tag.prepend("workspace-search-skill-");
    }
    return tag + digest(data);
}

constexpr const char* Schema = R"sql(
CREATE TABLE conversations(id TEXT PRIMARY KEY NOT NULL, title TEXT NOT NULL);
CREATE TABLE first_submissions(request_key TEXT PRIMARY KEY NOT NULL,
                               conversation TEXT UNIQUE NOT NULL REFERENCES conversations(id));
CREATE TABLE tasks(id TEXT PRIMARY KEY NOT NULL, conversation TEXT NOT NULL REFERENCES conversations(id),
                   prompt TEXT NOT NULL, provider TEXT NOT NULL, model TEXT NOT NULL,
                   endpoint TEXT NOT NULL, mode TEXT NOT NULL, UNIQUE(id,conversation));
CREATE TABLE runs(id TEXT PRIMARY KEY NOT NULL, task TEXT NOT NULL, conversation TEXT NOT NULL,
                  attempt TEXT UNIQUE NOT NULL, status TEXT NOT NULL, text TEXT NOT NULL DEFAULT '',
                  FOREIGN KEY(task,conversation) REFERENCES tasks(id,conversation));
CREATE UNIQUE INDEX one_active_run ON runs(conversation) WHERE status IN ('running','cancelling');
CREATE TABLE admissions(conversation TEXT NOT NULL REFERENCES conversations(id), request_key TEXT NOT NULL,
                        fingerprint BLOB NOT NULL, run TEXT NOT NULL REFERENCES runs(id),
                        PRIMARY KEY(conversation,request_key));
CREATE TABLE materials(task TEXT NOT NULL REFERENCES tasks(id), id TEXT NOT NULL, name TEXT NOT NULL,
                       content BLOB NOT NULL, sha256 BLOB NOT NULL, allow_send INTEGER NOT NULL,
                       approved_endpoint TEXT NOT NULL, PRIMARY KEY(task,id));
CREATE TABLE events(seq INTEGER PRIMARY KEY, run TEXT NOT NULL REFERENCES runs(id), update_id TEXT,
                    kind TEXT NOT NULL, text TEXT NOT NULL, UNIQUE(run,update_id));
CREATE INDEX run_conversation ON runs(conversation);
CREATE INDEX event_run ON events(run);
PRAGMA application_id=1280529230;
PRAGMA user_version=1;
)sql";

constexpr const char* CatalogMigration = R"sql(
ALTER TABLE conversations ADD COLUMN pinned INTEGER NOT NULL DEFAULT 0;
ALTER TABLE conversations ADD COLUMN archived INTEGER NOT NULL DEFAULT 0;
ALTER TABLE conversations ADD COLUMN source_run TEXT REFERENCES runs(id);
CREATE INDEX conversation_visibility ON conversations(archived,pinned);
PRAGMA user_version=2;
)sql";

constexpr const char* UsageMigration = R"sql(
CREATE TABLE run_usage(run TEXT PRIMARY KEY NOT NULL REFERENCES runs(id), calls INTEGER NOT NULL,
                       reported INTEGER NOT NULL, input_tokens INTEGER NOT NULL,
                       output_tokens INTEGER NOT NULL,total_tokens INTEGER NOT NULL);
PRAGMA user_version=3;
)sql";

constexpr const char* PresetMigration = R"sql(
ALTER TABLE conversations ADD COLUMN preferred_preset TEXT NOT NULL DEFAULT '';
ALTER TABLE tasks ADD COLUMN preset TEXT NOT NULL DEFAULT '';
PRAGMA user_version=4;
)sql";

constexpr const char* PlanProgressMigration = R"sql(
CREATE TABLE checked_plan_steps(run TEXT NOT NULL,step TEXT NOT NULL,
    PRIMARY KEY(run,step),FOREIGN KEY(run,step) REFERENCES events(run,update_id)) WITHOUT ROWID;
PRAGMA user_version=5;
)sql";

constexpr const char* SummaryMigration = R"sql(
CREATE TABLE conversation_summaries(conversation TEXT PRIMARY KEY REFERENCES conversations(id),
    end_run TEXT NOT NULL REFERENCES runs(id), digest BLOB NOT NULL, endpoint TEXT NOT NULL, model TEXT NOT NULL,
    text TEXT NOT NULL) WITHOUT ROWID;
PRAGMA user_version=6;
)sql";

constexpr const char* WorkspacesMigration = R"sql(
CREATE TABLE workspaces(id TEXT PRIMARY KEY NOT NULL, name TEXT NOT NULL UNIQUE);
ALTER TABLE conversations ADD COLUMN workspace TEXT REFERENCES workspaces(id) ON DELETE SET NULL;
ALTER TABLE first_submissions ADD COLUMN initial_workspace TEXT NOT NULL DEFAULT '';
CREATE INDEX workspace_conversations ON conversations(workspace);
CREATE INDEX task_runs ON runs(task);
PRAGMA user_version=7;
)sql";

constexpr const char* RemindersMigration = R"sql(
CREATE TABLE reminder_identity(slot INTEGER PRIMARY KEY CHECK(slot=1),scope TEXT NOT NULL CHECK(length(scope)=64));
CREATE TABLE reminder_inbox(id TEXT NOT NULL,due_ms INTEGER NOT NULL CHECK(due_ms>0),
    conversation TEXT NOT NULL REFERENCES conversations(id), title TEXT NOT NULL,prompt TEXT NOT NULL,
    PRIMARY KEY(id,due_ms));
CREATE INDEX reminder_inbox_conversation ON reminder_inbox(conversation,due_ms);
PRAGMA user_version=9;
)sql";

// This optional domain is additive. The v10 reader can still open ordinary history.
constexpr const char* ScheduledWorkflowSchema = R"sql(
CREATE TABLE IF NOT EXISTS scheduled_workflow_grants_v1(
    id TEXT PRIMARY KEY NOT NULL, origin_scope TEXT NOT NULL,
    conversation TEXT NOT NULL REFERENCES conversations(id),
    title TEXT NOT NULL, prompt TEXT NOT NULL,
    provider TEXT NOT NULL CHECK(provider='vllm'), model TEXT NOT NULL, endpoint TEXT NOT NULL,
    material_id TEXT NOT NULL, material_name TEXT NOT NULL, material_bytes BLOB NOT NULL,
    material_sha256 BLOB NOT NULL CHECK(length(material_sha256)=64),
    approved_ms INTEGER NOT NULL CHECK(approved_ms>0), due_ms INTEGER NOT NULL CHECK(due_ms>approved_ms),
    expires_ms INTEGER NOT NULL CHECK(expires_ms>due_ms),
    state TEXT NOT NULL CHECK(state IN ('arming','armed','due','admitted','cancelled','missed','expired','route_changed')),
    run TEXT UNIQUE REFERENCES runs(id),
    CHECK(state<>'admitted' OR run IS NOT NULL));
CREATE INDEX IF NOT EXISTS scheduled_workflow_owner_v1 ON scheduled_workflow_grants_v1(origin_scope,conversation,due_ms);
)sql";

constexpr const char* RecurringWorkflowSchema = R"sql(
CREATE TABLE IF NOT EXISTS recurring_workflow_grants_v1(
    id TEXT PRIMARY KEY NOT NULL, origin_scope TEXT NOT NULL,
    conversation TEXT NOT NULL REFERENCES conversations(id),
    title TEXT NOT NULL, prompt TEXT NOT NULL,
    provider TEXT NOT NULL CHECK(provider='vllm'), model TEXT NOT NULL, endpoint TEXT NOT NULL,
    material_id TEXT NOT NULL, material_name TEXT NOT NULL, material_bytes BLOB NOT NULL,
    material_sha256 BLOB NOT NULL CHECK(length(material_sha256)=64),
    calendar_rule BLOB NOT NULL, approved_ms INTEGER NOT NULL CHECK(approved_ms>0),
    expires_ms INTEGER NOT NULL CHECK(expires_ms>approved_ms), approved_runs INTEGER NOT NULL CHECK(approved_runs>0),
    state TEXT NOT NULL CHECK(state IN ('arming','armed','cancelled','expired','route_changed','exhausted','invalid_rule')),
    UNIQUE(origin_scope,id));
CREATE TABLE IF NOT EXISTS recurring_workflow_occurrences_v1(
    origin_scope TEXT NOT NULL, schedule TEXT NOT NULL, pending_ms INTEGER NOT NULL CHECK(pending_ms>0),
    disposition TEXT NOT NULL CHECK(disposition IN ('admitted','skipped')),
    run TEXT UNIQUE REFERENCES runs(id),
    CHECK((disposition='admitted')=(run IS NOT NULL)),
    PRIMARY KEY(origin_scope,schedule,pending_ms),
    FOREIGN KEY(origin_scope,schedule) REFERENCES recurring_workflow_grants_v1(origin_scope,id)) WITHOUT ROWID;
CREATE INDEX IF NOT EXISTS recurring_workflow_owner_v1 ON recurring_workflow_grants_v1(origin_scope,conversation,id);
CREATE INDEX IF NOT EXISTS recurring_workflow_admitted_v1 ON recurring_workflow_occurrences_v1(origin_scope,schedule,pending_ms)
    WHERE run IS NOT NULL;
CREATE VIEW IF NOT EXISTS scheduled_workflow_run_authority_v1 AS
    SELECT s.run,s.origin_scope,s.conversation,s.due_ms,s.expires_ms,s.provider,s.model,s.endpoint,s.material_id,
           s.material_sha256,s.state='admitted' AS active
    FROM scheduled_workflow_grants_v1 s WHERE s.run IS NOT NULL
        AND NOT EXISTS(SELECT 1 FROM recurring_workflow_occurrences_v1 o WHERE o.run=s.run)
    UNION ALL
    SELECT o.run,g.origin_scope,g.conversation,o.pending_ms,g.expires_ms,g.provider,g.model,g.endpoint,g.material_id,
           g.material_sha256,g.state IN ('armed','exhausted')
    FROM recurring_workflow_occurrences_v1 o JOIN recurring_workflow_grants_v1 g
        ON g.id=o.schedule AND g.origin_scope=o.origin_scope WHERE o.run IS NOT NULL;
)sql";

constexpr const char* GoalsMigration = R"sql(
CREATE TABLE conversation_goals(conversation TEXT PRIMARY KEY NOT NULL REFERENCES conversations(id),
    id TEXT UNIQUE NOT NULL, revision INTEGER NOT NULL CHECK(revision>0), objective TEXT NOT NULL,
    round_limit INTEGER NOT NULL CHECK(round_limit BETWEEN 1 AND 256),
    admitted_rounds INTEGER NOT NULL CHECK(admitted_rounds BETWEEN 0 AND round_limit),
    status TEXT NOT NULL CHECK(status IN ('paused','ready','running','completed','blocked')),
    detail TEXT NOT NULL, active_run TEXT UNIQUE REFERENCES runs(id),
    CHECK((status='running')=(active_run IS NOT NULL)));
CREATE TABLE goal_rounds(run TEXT PRIMARY KEY NOT NULL REFERENCES runs(id),goal TEXT NOT NULL,
    revision INTEGER NOT NULL CHECK(revision>0), ordinal INTEGER NOT NULL CHECK(ordinal BETWEEN 1 AND 256),
    UNIQUE(goal,revision,ordinal));
PRAGMA user_version=10;
)sql";

constexpr const char* ImageSnapshotSchema = R"sql(
CREATE TABLE IF NOT EXISTS task_image_snapshots_v1(
    task TEXT PRIMARY KEY NOT NULL REFERENCES tasks(id),
    name TEXT NOT NULL CHECK(length(name) BETWEEN 1 AND 255),
    content BLOB NOT NULL CHECK(typeof(content)='blob' AND length(content) BETWEEN 1 AND 4194304),
    mime_type TEXT NOT NULL CHECK(mime_type IN ('image/png','image/jpeg')),
    sha256 BLOB NOT NULL CHECK(typeof(sha256)='blob' AND length(sha256)=64));
)sql";
static_assert(maxModelImageBytes == 4194304, "Image snapshot limit changes require a schema migration");

// Private locators are outside the event table and the compatible v10 projection.
constexpr const char* WorkspaceReadArtifactSchema = R"sql(
CREATE TABLE IF NOT EXISTS workspace_read_artifact_refs_v1(
    run TEXT PRIMARY KEY NOT NULL REFERENCES runs(id) ON DELETE CASCADE,
    owner_sha256 BLOB NOT NULL CHECK(length(owner_sha256)=64),
    workspace TEXT NOT NULL REFERENCES workspaces(id) ON DELETE CASCADE,
    relative_file TEXT NOT NULL,
    scope_sha256 BLOB NOT NULL CHECK(length(scope_sha256)=64),
    artifact_id BLOB NOT NULL CHECK(length(artifact_id)=64),
    action_id TEXT NOT NULL,
    selection_sha256 BLOB NOT NULL CHECK(length(selection_sha256)=64),
    projection_sha256 BLOB NOT NULL CHECK(length(projection_sha256)=64),
    file_sha256 BLOB NOT NULL CHECK(length(file_sha256)=64)) WITHOUT ROWID;
)sql";

constexpr const char* RunDiagnosticCodeSchema = R"sql(
CREATE TABLE IF NOT EXISTS run_diagnostic_codes_v1(
    run TEXT PRIMARY KEY NOT NULL REFERENCES runs(id) ON DELETE CASCADE,
    code TEXT NOT NULL UNIQUE CHECK(length(code)=36)) WITHOUT ROWID;
)sql";

constexpr const char* PlanReviewSchema = R"sql(
CREATE TABLE IF NOT EXISTS plan_reviews_v1(
    run TEXT PRIMARY KEY NOT NULL REFERENCES runs(id) ON DELETE CASCADE,
    history_id TEXT NOT NULL, workspace TEXT NOT NULL,
    draft BLOB NOT NULL CHECK(typeof(draft)='blob' AND length(draft) BETWEEN 1 AND 16384),
    digest BLOB NOT NULL CHECK(typeof(digest)='blob' AND length(digest)=64),
    state TEXT NOT NULL CHECK(state IN ('pending','decided','approved','rejected','expired')),
    choice TEXT CHECK(choice IN ('approve','reject')),
    CHECK(CASE state WHEN 'pending' THEN choice IS NULL WHEN 'decided' THEN choice IS NOT NULL
        WHEN 'approved' THEN choice IS 'approve' WHEN 'rejected' THEN choice IS 'reject' ELSE 1 END)) WITHOUT ROWID;
CREATE TRIGGER IF NOT EXISTS expire_plan_review_on_conversation_scope_v1
    AFTER UPDATE OF workspace,archived ON conversations
    WHEN NEW.workspace IS NOT OLD.workspace OR NEW.archived IS NOT OLD.archived
    BEGIN
        UPDATE plan_reviews_v1 SET state='expired' WHERE state IN ('pending','decided')
            AND run IN (SELECT id FROM runs WHERE conversation=NEW.id);
    END;
CREATE TRIGGER IF NOT EXISTS expire_plan_review_on_run_v1
    AFTER INSERT ON runs
    WHEN NEW.status='running' AND (SELECT preset FROM tasks WHERE id=NEW.task)='plan-review'
    BEGIN
        UPDATE plan_reviews_v1 SET state='expired' WHERE state IN ('pending','decided')
            AND run IN (SELECT id FROM runs WHERE conversation=NEW.conversation);
    END;
)sql";

constexpr const char* UserQuestionSchema = R"sql(
CREATE TABLE IF NOT EXISTS user_question_runs_v1(
    run TEXT PRIMARY KEY NOT NULL REFERENCES runs(id) ON DELETE CASCADE,
    history_id TEXT NOT NULL, workspace TEXT NOT NULL,
    baseline BLOB NOT NULL CHECK(typeof(baseline)='blob' AND length(baseline) BETWEEN 1 AND 8388608),
    baseline_digest BLOB NOT NULL CHECK(typeof(baseline_digest)='blob' AND length(baseline_digest)=64),
    state TEXT NOT NULL CHECK(state IN ('pending','answered','running','completed','cancelled','failed','interrupted','expired')))
    WITHOUT ROWID;
CREATE TABLE IF NOT EXISTS user_question_batches_v1(
    run TEXT NOT NULL REFERENCES user_question_runs_v1(run) ON DELETE CASCADE,
    sequence INTEGER NOT NULL CHECK(sequence BETWEEN 1 AND 15),
    call_id TEXT NOT NULL,
    questions BLOB NOT NULL CHECK(typeof(questions)='blob' AND length(questions) BETWEEN 1 AND 524288),
    batch_digest BLOB NOT NULL CHECK(typeof(batch_digest)='blob' AND length(batch_digest)=64),
    assistant_text TEXT NOT NULL CHECK(length(CAST(assistant_text AS BLOB))<=524288),
    tool_call BLOB NOT NULL CHECK(typeof(tool_call)='blob' AND length(tool_call) BETWEEN 1 AND 524288),
    wire_digest BLOB NOT NULL CHECK(typeof(wire_digest)='blob' AND length(wire_digest)=64),
    submission BLOB CHECK(typeof(submission)='null' OR (typeof(submission)='blob' AND length(submission) BETWEEN 1 AND 524288)),
    submission_digest BLOB CHECK(typeof(submission_digest)='null' OR
        (typeof(submission_digest)='blob' AND length(submission_digest)=64)),
    CHECK((submission IS NULL)=(submission_digest IS NULL)),
    PRIMARY KEY(run,sequence), UNIQUE(run,call_id)) WITHOUT ROWID;
CREATE UNIQUE INDEX IF NOT EXISTS one_active_or_question_run_v1 ON runs(conversation)
    WHERE status IN ('running','cancelling','awaiting_input');
CREATE TRIGGER IF NOT EXISTS expire_user_question_on_conversation_scope_v1
    AFTER UPDATE OF workspace,archived ON conversations
    WHEN NEW.workspace IS NOT OLD.workspace OR NEW.archived IS NOT OLD.archived
    BEGIN
        INSERT INTO events(run,kind,text) SELECT r.id,'interrupted',''
            FROM runs r JOIN user_question_runs_v1 q ON q.run=r.id
            WHERE r.conversation=NEW.id AND q.state IN ('pending','answered','running');
        UPDATE runs SET status='interrupted'
            WHERE conversation=NEW.id AND id IN (SELECT run FROM user_question_runs_v1 WHERE state IN ('pending','answered','running'));
        UPDATE user_question_runs_v1 SET state='expired'
            WHERE state IN ('pending','answered','running') AND run IN (SELECT id FROM runs WHERE conversation=NEW.id);
    END;
)sql";

constexpr const char* WorkflowTemplateSchema = R"sql(
CREATE TABLE IF NOT EXISTS workflow_template_runs_v1(
    run TEXT PRIMARY KEY NOT NULL REFERENCES runs(id) ON DELETE CASCADE,
    history_id TEXT NOT NULL, workspace TEXT NOT NULL, template TEXT NOT NULL,
    input_digest BLOB NOT NULL CHECK(typeof(input_digest)='blob' AND length(input_digest)=64),
    binding_digest BLOB NOT NULL CHECK(typeof(binding_digest)='blob' AND length(binding_digest)=64),
    fields BLOB NOT NULL CHECK(typeof(fields)='blob' AND length(fields) BETWEEN 1 AND 8388608),
    stages BLOB NOT NULL DEFAULT X'5B5D' CHECK(typeof(stages)='blob' AND length(stages) BETWEEN 2 AND 262144),
    status TEXT NOT NULL CHECK(status IN ('pending','running','completed','failed','cancelled','interrupted')),
    revoked INTEGER NOT NULL DEFAULT 0 CHECK(revoked IN (0,1))) WITHOUT ROWID;
CREATE TABLE IF NOT EXISTS workflow_stage_attempts_v1(
    run TEXT NOT NULL REFERENCES workflow_template_runs_v1(run) ON DELETE CASCADE,
    stage TEXT NOT NULL,
    attempt INTEGER NOT NULL CHECK(attempt BETWEEN 1 AND 2147483647),
    payload_digest BLOB NOT NULL CHECK(typeof(payload_digest)='blob' AND length(payload_digest)=64),
    closed INTEGER NOT NULL DEFAULT 0 CHECK(closed IN (0,1)),
    response BLOB CHECK(response IS NULL OR (typeof(response)='blob' AND length(response) BETWEEN 1 AND 1048576)),
    response_digest BLOB CHECK(response_digest IS NULL OR (typeof(response_digest)='blob' AND length(response_digest)=64)),
    CHECK((response IS NULL)=(response_digest IS NULL)),
    PRIMARY KEY(run,stage,attempt)) WITHOUT ROWID;
CREATE TRIGGER IF NOT EXISTS revoke_workflow_on_conversation_scope_v1
    AFTER UPDATE OF workspace,archived ON conversations
    WHEN NEW.workspace IS NOT OLD.workspace OR NEW.archived IS NOT OLD.archived
    BEGIN
        INSERT INTO events(run,kind,text) SELECT r.id,'interrupted',''
            FROM runs r JOIN workflow_template_runs_v1 w ON w.run=r.id WHERE r.conversation=NEW.id
            AND w.status IN ('pending','running') AND w.revoked=0;
        UPDATE runs SET status='interrupted'
            WHERE conversation=NEW.id AND id IN (SELECT run FROM workflow_template_runs_v1
                WHERE status IN ('pending','running') AND revoked=0);
        UPDATE workflow_template_runs_v1
            SET revoked=1,status=CASE WHEN status IN ('pending','running') THEN 'interrupted' ELSE status END
            WHERE run IN (SELECT id FROM runs WHERE conversation=NEW.id);
    END;
)sql";

constexpr const char* TemplateScheduleSchema = R"sql(
CREATE TABLE IF NOT EXISTS template_schedule_grants_v1(
    scope TEXT NOT NULL, id TEXT NOT NULL,
    conversation TEXT NOT NULL REFERENCES conversations(id) ON DELETE CASCADE, workspace TEXT NOT NULL,
    due_ms INTEGER NOT NULL, calendar_rule BLOB NOT NULL,
    title TEXT NOT NULL, template TEXT NOT NULL,
    provider TEXT NOT NULL, model TEXT NOT NULL, endpoint TEXT NOT NULL,
    fields BLOB NOT NULL, input_digest BLOB NOT NULL CHECK(typeof(input_digest)='blob' AND length(input_digest)=64),
    approved_ms INTEGER NOT NULL CHECK(approved_ms>0), expires_ms INTEGER NOT NULL CHECK(expires_ms>approved_ms),
    max_admitted INTEGER NOT NULL CHECK(max_admitted>0),
    state TEXT NOT NULL CHECK(state IN ('arming','armed','cancelled','expired','exhausted','route_changed',
                                        'scope_changed','invalid_rule','missed')),
    CHECK((due_ms>0 AND length(calendar_rule)=0 AND max_admitted=1) OR (due_ms=0 AND length(calendar_rule)>0)),
    PRIMARY KEY(scope,id)) WITHOUT ROWID;
CREATE TABLE IF NOT EXISTS template_schedule_occurrences_v1(
    scope TEXT NOT NULL, schedule TEXT NOT NULL, due_ms INTEGER NOT NULL CHECK(due_ms>0),
    disposition TEXT NOT NULL CHECK(disposition IN ('admitted','skipped')),
    run TEXT UNIQUE REFERENCES workflow_template_runs_v1(run) ON DELETE SET NULL,
    acknowledged INTEGER NOT NULL DEFAULT 0 CHECK(acknowledged IN (0,1)),
    dispatch_started INTEGER NOT NULL DEFAULT 0 CHECK(dispatch_started IN (0,1)),
    CHECK(disposition='admitted' OR (run IS NULL AND dispatch_started=0 AND acknowledged=0)),
    CHECK(dispatch_started=0 OR acknowledged=1),
    PRIMARY KEY(scope,schedule,due_ms),
    FOREIGN KEY(scope,schedule) REFERENCES template_schedule_grants_v1(scope,id) ON DELETE CASCADE) WITHOUT ROWID;
CREATE INDEX IF NOT EXISTS template_schedule_conversation_v1 ON template_schedule_grants_v1(conversation);
CREATE TRIGGER IF NOT EXISTS revoke_template_schedule_on_conversation_scope_v1
    AFTER UPDATE OF workspace,archived ON conversations
    WHEN NEW.workspace IS NOT OLD.workspace OR NEW.archived IS NOT OLD.archived
    BEGIN
        UPDATE template_schedule_grants_v1 SET state='scope_changed',fields=X''
            WHERE conversation=NEW.id AND state IN ('arming','armed','exhausted');
    END;
)sql";

constexpr const char* TeamTextSchema = R"sql(
CREATE TABLE IF NOT EXISTS team_text_runs_v1(
    run TEXT PRIMARY KEY NOT NULL REFERENCES runs(id) ON DELETE CASCADE,
    history_id TEXT NOT NULL, workspace TEXT NOT NULL, definition TEXT NOT NULL, summary_token TEXT NOT NULL,
    input_digest BLOB NOT NULL CHECK(typeof(input_digest)='blob' AND length(input_digest)=64),
    binding_digest BLOB NOT NULL CHECK(typeof(binding_digest)='blob' AND length(binding_digest)=64),
    finalized INTEGER NOT NULL DEFAULT 0 CHECK(finalized IN (0,1)),
    revoked INTEGER NOT NULL DEFAULT 0 CHECK(revoked IN (0,1))) WITHOUT ROWID;
CREATE TABLE IF NOT EXISTS team_text_roles_v1(
    run TEXT NOT NULL REFERENCES team_text_runs_v1(run) ON DELETE CASCADE,
    role TEXT NOT NULL CHECK(role IN ('reviewer','summarizer')),
    child TEXT NOT NULL UNIQUE CHECK(length(child)=64),
    status TEXT NOT NULL CHECK(status IN ('pending','reserved','completed','failed','cancelled','interrupted')),
    error TEXT NOT NULL DEFAULT '' CHECK(error IN ('','refused','unavailable','model_failed','invalid_reply')),
    text TEXT NOT NULL DEFAULT '',
    outcome_digest BLOB NOT NULL DEFAULT X'' CHECK(typeof(outcome_digest)='blob' AND
        (length(outcome_digest)=0 OR length(outcome_digest)=64)),
    CHECK((status='completed' AND text<>'' AND error='') OR
          (status='failed' AND text='' AND error<>'') OR
          (status NOT IN ('completed','failed') AND text='' AND error='')),
    PRIMARY KEY(run,role)) WITHOUT ROWID;
CREATE TABLE IF NOT EXISTS team_text_stops_v1(
    run TEXT PRIMARY KEY NOT NULL REFERENCES team_text_runs_v1(run) ON DELETE CASCADE,
    reason TEXT NOT NULL CHECK(reason IN ('cancelled','interrupted'))) WITHOUT ROWID;
CREATE TRIGGER IF NOT EXISTS reject_team_text_retry_v1
    BEFORE INSERT ON runs
    WHEN EXISTS(SELECT 1 FROM tasks WHERE id=NEW.task AND preset='team-text')
        AND EXISTS(SELECT 1 FROM runs WHERE task=NEW.task)
    BEGIN
        SELECT RAISE(ABORT,'Team text tasks require a fresh admission');
    END;
CREATE TRIGGER IF NOT EXISTS revoke_team_text_on_conversation_scope_v1
    AFTER UPDATE OF workspace,archived ON conversations
    WHEN NEW.workspace IS NOT OLD.workspace OR NEW.archived IS NOT OLD.archived
    BEGIN
        UPDATE team_text_runs_v1 SET revoked=1 WHERE finalized=0
            AND run IN (SELECT id FROM runs WHERE conversation=NEW.id);
    END;
)sql";

// A title job is scoped to this open history and never restarts after reopening it.
// Invalidate even an explicit rename to the unchanged fallback, and workspace removal via ON DELETE SET NULL.
constexpr const char* PendingTitleSchema = R"sql(
CREATE TEMP TABLE pending_first_turn_titles(
    conversation TEXT PRIMARY KEY NOT NULL,
    run TEXT NOT NULL UNIQUE,
    fallback TEXT NOT NULL) WITHOUT ROWID;
CREATE TEMP TRIGGER invalidate_first_turn_title_on_edit
    AFTER UPDATE OF title,archived,workspace ON main.conversations
    BEGIN DELETE FROM pending_first_turn_titles WHERE conversation=OLD.id; END;
CREATE TEMP TRIGGER invalidate_first_turn_title_on_delete
    AFTER DELETE ON main.conversations
    BEGIN DELETE FROM pending_first_turn_titles WHERE conversation=OLD.id; END;
)sql";

void bindWorkspaceFilter(Statement& statement, int index, const std::optional<QString>& workspace)
{
    if (workspace) statement.bind(index, *workspace);
    else statement.bindNull(index);
}

HistoryConversation conversationRecord(const Statement& row)
{
    return {row.string(0), row.string(1), row.number(2) != 0, row.number(3) != 0,
            row.string(4), row.string(5), row.string(6), row.string(7)};
}

constexpr auto conversationProjection = R"sql(SELECT c.id,c.title,c.pinned,c.archived,c.source_run,
    c.preferred_preset,c.workspace,source.conversation FROM conversations c
    LEFT JOIN runs source ON source.id=c.source_run)sql";

// A task row marks the original admission. Inspect its first Run for provenance
// so retries, copied branch turns and automatic workflow launches cannot take its place.
constexpr auto conversationRecentOrder = R"sql( ORDER BY c.pinned DESC,coalesce((
    SELECT max(t.rowid) FROM runs r JOIN tasks t ON t.id=r.task
    WHERE r.conversation=c.id AND t.mode IN ('direct','agent')
      AND r.rowid=(SELECT min(first.rowid) FROM runs first WHERE first.task=r.task)
      AND NOT EXISTS(SELECT 1 FROM events e WHERE e.run=r.id AND e.kind='branch_origin' AND e.update_id IS NULL)
      AND NOT EXISTS(SELECT 1 FROM scheduled_workflow_run_authority_v1 s WHERE s.run=r.id)
    ),0) DESC,c.rowid DESC)sql";

QVector<HistoryConversation> readConversationCatalog(Statement& query, const QString& needle = {})
{
    QVector<HistoryConversation> result;
    while (query.next()) {
        if (needle.isEmpty() || query.string(1).contains(needle, Qt::CaseInsensitive))
            result.push_back(conversationRecord(query));
    }
    return result;
}

QString matchSnippet(QString text, const QString& needle)
{
    text = text.simplified();
    const int match = text.indexOf(needle, 0, Qt::CaseInsensitive);
    if (match < 0) return {};
    constexpr int excerptLength = 158; // Allow two additional ellipsis characters.
    int begin = qMax(0, match - qMax(0, (excerptLength - needle.size()) / 2));
    int end = qMin(text.size(), begin + excerptLength);
    if (text.at(begin).isLowSurrogate()) ++begin;
    if (text.at(end - 1).isHighSurrogate()) --end;
    auto excerpt = text.mid(begin, end - begin);
    if (begin > 0) excerpt.prepend(QChar(0x2026));
    if (end < text.size()) excerpt.append(QChar(0x2026));
    return excerpt;
}

// Both search modes use the same public message projection. Retries only expose
// the original question once. Failed and unfinished answers remain outside it.
constexpr auto searchProjection = R"sql(SELECT c.id,c.title,c.workspace,r.id,
    CASE WHEN r.rowid=(SELECT min(first.rowid) FROM main.runs first WHERE first.task=r.task) THEN t.prompt END,
    CASE WHEN r.status='completed' THEN r.text END,r.rowid
    FROM main.runs r JOIN main.tasks t ON t.id=r.task JOIN main.conversations c ON c.id=r.conversation)sql";
constexpr auto searchScope = R"sql( WHERE c.archived=?1 AND (?2 IS NULL OR ifnull(c.workspace, '')=?2))sql";

class SearchCancellation final {
public:
    explicit SearchCancellation(const std::function<bool()>& cancelled) : cancelled_(cancelled) {}
    bool requested() const noexcept
    {
        if (!stopped_ && cancelled_) {
            // A user predicate must never unwind through a SQLite callback.
            try { stopped_ = cancelled_(); }
            catch (...) { stopped_ = true; }
        }
        return stopped_;
    }
    bool enabled() const { return bool(cancelled_); }
private:
    const std::function<bool()>& cancelled_;
    mutable bool stopped_ = false;
};

class SearchProgress final {
public:
    SearchProgress(sqlite3* db, SearchCancellation& cancellation) : db_(cancellation.enabled() ? db : nullptr)
    {
        if (db_) sqlite3_progress_handler(db_, 1000, [](void* owner) {
            return static_cast<const SearchCancellation*>(owner)->requested() ? 1 : 0;
        }, &cancellation);
    }
    ~SearchProgress() { if (db_) sqlite3_progress_handler(db_, 0, nullptr, nullptr); }
    SearchProgress(const SearchProgress&) = delete;
    SearchProgress& operator=(const SearchProgress&) = delete;
private:
    sqlite3* db_;
};

constexpr int searchHitLimit = 100;

void appendSearchHit(QVector<HistorySearchHit>& hits, const Statement& row, const QString& needle,
                     HistorySearchKind kind)
{
    const auto snippet = matchSnippet(row.string(kind == HistorySearchKind::Prompt ? 4 : 5), needle);
    if (!snippet.isEmpty())
        hits.push_back({row.string(0), row.string(1), row.string(2), row.string(3), snippet, kind});
}

class MessageSearchIndex final {
public:
    explicit MessageSearchIndex(sqlite3* db) : db_(db)
    {
        execute(db_, "ATTACH DATABASE ':memory:' AS loom_search");
        try {
            // Bound index pages without changing the canonical or TEMP database.
            execute(db_, "PRAGMA loom_search.page_size=4096; PRAGMA loom_search.max_page_count=32768");
            execute(db_, R"sql(CREATE VIRTUAL TABLE loom_search.message_search USING fts5(
                body,content='',contentless_delete=1,tokenize='trigram case_sensitive 1'))sql");
        } catch (...) {
            sqlite3_exec(db_, "DETACH DATABASE loom_search", nullptr, nullptr, nullptr);
            throw;
        }
        sqlite3_update_hook(db_, recordUpdate, this);
    }
    ~MessageSearchIndex()
    {
        sqlite3_update_hook(db_, nullptr, nullptr);
        sqlite3_exec(db_, "DETACH DATABASE loom_search", nullptr, nullptr, nullptr);
    }

    bool refresh(SearchCancellation& cancel)
    {
        if (cancel.requested()) return false;
        if (!needsRebuild_ && dirtyRuns_.isEmpty()) return true;
        // Keep dirty rows until commit. A rolled-back canonical edit is harmless
        // because the index always rereads current rows after that edit ends.
        Transaction transaction(db_);
        SearchProgress progress(db_, cancel);
        Statement write(db_, "INSERT OR REPLACE INTO loom_search.message_search(rowid,body) VALUES(?,?)");
        Statement remove(db_, "DELETE FROM loom_search.message_search WHERE rowid=?");
        const auto erase = [&](qint64 document) {
            remove.bind(1, document);
            remove.next();
            remove.reset();
        };
        const auto replace = [&](qint64 run, const Statement* row) {
            // One document per public message. Even IDs are questions and odd
            // IDs are answers. Unusual legacy rowids use the literal fallback.
            require(run > 0 && run <= (std::numeric_limits<qint64>::max() - 1) / 2,
                    "Run cannot be represented by a search document ID");
            for (int role = 0; role != 2; ++role) {
                const auto content = row ? row->string(4 + role).simplified().toCaseFolded() : QString{};
                const auto document = run * 2 + role;
                if (content.isEmpty()) {
                    if (!needsRebuild_) erase(document);
                } else {
                    write.bind(1, document);
                    write.bind(2, content);
                    write.next();
                    write.reset();
                }
            }
        };
        if (needsRebuild_) {
            execute(db_, "INSERT INTO loom_search.message_search(message_search) VALUES('delete-all')");
            Statement rows(db_, searchProjection);
            while (!cancel.requested() && rows.next()) replace(rows.number(6), &rows);
        } else {
            const auto rowSql = QByteArray(searchProjection) + " WHERE r.rowid=?";
            Statement row(db_, rowSql.constData());
            for (const auto id : dirtyRuns_) {
                if (cancel.requested()) return false;
                row.bind(1, id);
                replace(id, row.next() ? &row : nullptr);
                row.reset();
            }
        }
        if (cancel.requested()) return false;
        transaction.commit();
        needsRebuild_ = false;
        dirtyRuns_.clear();
        return true;
    }

private:
    static void recordUpdate(void* owner, int operation, const char* schema, const char* table, sqlite3_int64 rowid) noexcept
    {
        auto& index = *static_cast<MessageSearchIndex*>(owner);
        if (index.needsRebuild_ || std::strcmp(schema, "main") != 0) return;
        if (std::strcmp(table, "tasks") == 0 && operation != SQLITE_INSERT) {
            index.invalidate();
        } else if (std::strcmp(table, "runs") == 0) {
            // Deleting the first attempt can make a later run own the question.
            constexpr int pendingRunLimit = 4096;
            if (operation == SQLITE_DELETE || index.dirtyRuns_.size() >= pendingRunLimit) {
                index.invalidate();
            } else {
                try { index.dirtyRuns_.insert(rowid); }
                catch (...) { index.invalidate(); }
            }
        }
    }

    void invalidate() noexcept
    {
        needsRebuild_ = true;
        dirtyRuns_.clear();
    }

    sqlite3* db_;
    QSet<qint64> dirtyRuns_;
    bool needsRebuild_ = true;
};

qint64 scalar(sqlite3* db, const char* query)
{
    Statement statement(db, query);
    require(statement.next(), "Missing database metadata");
    return statement.number(0);
}

void storeEvent(sqlite3* db, const QString& runId, const QString& kind, const QString& text)
{
    Statement event(db, "INSERT INTO events(run,kind,text) VALUES(?,?,?)");
    event.bind(1, runId);
    event.bind(2, kind);
    event.bind(3, text);
    event.next();
}

std::optional<QString> ownedEventText(sqlite3* db, const QString& runId, const QString& kind)
{
    Statement event(db, "SELECT text FROM events WHERE run=? AND kind=? AND update_id IS NULL");
    event.bind(1, runId);
    event.bind(2, kind);
    if (!event.next()) return std::nullopt;
    const auto text = event.string(0);
    require(!event.next(), "Conflicting owned history records");
    return text;
}

constexpr auto searchSkillAuthorityKind = "workspace_search_skill_authority";
constexpr auto searchSkillDecisionKind = "workspace_search_skill_decision";

QString searchSkillAuthority(const HistoryWorkspaceSearchSkillSelection& selection, const QString& historyId)
{
    const auto& scope = selection.scope;
    const QJsonObject authority{{"version", 1}, {"history", historyId}, {"workspace", scope.workspaceId},
        {"directory", scope.relativeDirectory}, {"scope_sha256", QString::fromLatin1(ports::workspaceSearchScopeDigest(scope))},
        {"generation", selection.generation}};
    return QString::fromUtf8(QJsonDocument(authority).toJson(QJsonDocument::Compact));
}

struct SearchSkillRun {
    QString taskId, attemptId, conversationId, status, preset;
    bool archived;
    ports::WorkspaceSearchScope scope;
};

std::optional<SearchSkillRun> searchSkillRun(sqlite3* db, const QString& runId)
{
    Statement run(db, R"sql(SELECT r.task,r.attempt,c.id,r.status,t.preset,c.archived,w.id,w.root_path,w.root_identity
        FROM runs r JOIN conversations c ON c.id=r.conversation JOIN tasks t ON t.id=r.task AND t.conversation=c.id
        LEFT JOIN workspaces w ON w.id=c.workspace
        WHERE r.id=? AND t.mode='agent' AND NOT EXISTS(SELECT 1 FROM events origin WHERE origin.run=r.id AND origin.kind='branch_origin'))sql");
    run.bind(1, runId);
    if (!run.next() || !ports::isWorkspaceSearchSkillPreset(run.string(4))) return std::nullopt;
    return SearchSkillRun{run.string(0), run.string(1), run.string(2), run.string(3), run.string(4), run.number(5) != 0,
                          {run.string(6), {run.string(7), run.string(8)}, {}}};
}

std::optional<ports::WorkspaceSearchScope> searchSkillScope(sqlite3* db, const QString& runId, const SearchSkillRun& run,
                                                          const QString& historyId)
{
    const auto stored = ownedEventText(db, runId, searchSkillAuthorityKind);
    if (!stored || historyId.isEmpty()) return {};
    const auto authority = QJsonDocument::fromJson(stored->toUtf8()).object();
    auto scope = run.scope;
    scope.relativeDirectory = authority.value("directory").toString();
    const auto generation = authority.value("generation").toString();
    if (!validWorkspaceSearchSelection(scope.workspaceId, scope) || !ports::goal_control_detail::validId(generation) ||
        *stored != searchSkillAuthority({scope, generation}, historyId)) return {};
    return scope;
}

bool validSearchSkillMetadata(const QString& metadata, const ports::WorkspaceSearchScope& scope)
{
    const auto bytes = metadata.toUtf8();
    if (bytes.size() > 16384) return false;
    const auto document = QJsonDocument::fromJson(bytes);
    if (!document.isObject() || document.toJson(QJsonDocument::Compact) != bytes) return false;
    const auto record = document.object();
    const auto query = record.value("query").toString();
    const auto hits = record.value("hits").toArray();
    const int skippedFiles = record.value("skipped_files").toInt(-1);
    if (record.size() != 8 || record.value("version").toInt() != 1 || record.value("workspace").toString() != scope.workspaceId ||
        !record.value("directory").isString() || record.value("directory").toString() != scope.relativeDirectory ||
        record.value("scope_sha256").toString().toLatin1() != ports::workspaceSearchScopeDigest(scope) ||
        query.trimmed().isEmpty() || query.size() > 160 || !query.isValidUtf16() || query.contains(QChar::Null) ||
        query.contains('\r') || query.contains('\n') || query.contains(QChar::LineSeparator) || query.contains(QChar::ParagraphSeparator) ||
        !record.value("hits").isArray() || hits.size() > ports::maxWorkspaceToolMatches ||
        !record.value("truncated").isBool() || skippedFiles < 0 || skippedFiles > 5000) return false;
    const auto prefix = scope.relativeDirectory.isEmpty() ? QString{} : scope.relativeDirectory + '/';
    return std::all_of(hits.cbegin(), hits.cend(), [&](const QJsonValue& value) {
        const auto hit = value.toObject();
        const auto file = hit.value("file").toString();
        return hit.size() == 3 && ports::validWorkspaceReadPath(file) && file.startsWith(prefix) && file.isValidUtf16() &&
            hit.value("line").toInt() > 0 && hexDigest(hit.value("sha256").toString().toLatin1());
    });
}

bool approvedSearchSkillDecision(const QString& decision, const ports::WorkspaceSearchScope& scope)
{
    const auto record = QJsonDocument::fromJson(decision.toUtf8()).object();
    return record.size() == 4 && record.value("version").toInt() == 1 && record.value("allow").toBool() &&
        ports::goal_control_detail::validId(record.value("action_id").toString()) &&
        record.value("scope_sha256").toString().toLatin1() == ports::workspaceSearchScopeDigest(scope);
}

QString createTask(sqlite3* db, const QString& conversation, const HistorySubmission& input)
{
    const auto taskId = newId();
    Statement task(db, "INSERT INTO tasks(id,conversation,prompt,provider,model,endpoint,mode,preset) VALUES(?,?,?,?,?,?,?,?)");
    task.bind(1, taskId);
    task.bind(2, conversation);
    task.bind(3, input.prompt);
    task.bind(4, input.provider);
    task.bind(5, input.model);
    task.bind(6, input.endpoint);
    task.bind(7, input.mode);
    task.bind(8, input.presetId);
    task.next();
    return taskId;
}

std::optional<HistoryAdmission> previousAdmission(sqlite3* db, const QString& conversation,
                                                  const QString& key, const QByteArray& fingerprint)
{
    Statement previous(db, R"sql(SELECT r.task,r.id,r.attempt,a.fingerprint FROM admissions a
        JOIN runs r ON r.id=a.run WHERE a.conversation=? AND a.request_key=?)sql");
    previous.bind(1, conversation);
    previous.bind(2, key);
    if (!previous.next()) return std::nullopt;
    require(previous.bytes(3) == fingerprint, "Request key already used for a different input");
    return HistoryAdmission{previous.string(0), previous.string(1), previous.string(2), true, conversation};
}

HistoryAdmission createRun(sqlite3* db, const QString& conversation, const QString& taskId,
                           const QString& key, const QByteArray& fingerprint)
{
    Statement session(db, "SELECT archived FROM conversations WHERE id=?");
    session.bind(1, conversation);
    require(session.next() && !session.number(0), "Restore the archived conversation before submitting work");
    Statement awaiting(db, "SELECT 1 FROM runs WHERE conversation=? AND status='awaiting_input'");
    awaiting.bind(1, conversation);
    require(!awaiting.next(), "Answer or cancel the pending user question before submitting work");
    const HistoryAdmission entry{taskId, newId(), newId(), false, conversation, newId()};
    Statement run(db, "INSERT INTO runs(id,task,conversation,attempt,status) VALUES(?,?,?,?,'running')");
    run.bind(1, entry.runId);
    run.bind(2, entry.taskId);
    run.bind(3, conversation);
    run.bind(4, entry.attemptId);
    run.next();
    Statement diagnostic(db, "INSERT INTO run_diagnostic_codes_v1(run,code) VALUES(?,?)");
    diagnostic.bind(1, entry.runId);
    diagnostic.bind(2, entry.diagnosticCode);
    diagnostic.next();
    Statement request(db, "INSERT INTO admissions(conversation,request_key,fingerprint,run) VALUES(?,?,?,?)");
    request.bind(1, conversation);
    request.bind(2, key);
    request.bind(3, fingerprint);
    request.bind(4, entry.runId);
    request.next();
    storeEvent(db, entry.runId, QStringLiteral("running"), {});
    return entry;
}

HistoryAdmission submitInConversation(sqlite3* db, const HistorySubmission& input, const QString& conversation,
                                      const QByteArray& hash)
{
    if (const auto known = previousAdmission(db, conversation, input.requestKey, hash)) return *known;
    const auto taskId = createTask(db, conversation, input);
    for (const auto& material : input.materials) {
        require(!material.allowModelSend || (!material.approvedEndpoint.isEmpty()
                && material.approvedEndpoint == input.endpoint), "Material authorization refers to a different endpoint");
        Statement snapshot(db, "INSERT INTO materials(task,id,name,content,sha256,allow_send,approved_endpoint)"
                               " VALUES(?,?,?,?,?,?,?)");
        snapshot.bind(1, taskId);
        snapshot.bind(2, material.materialId.isEmpty() ? newId() : material.materialId);
        snapshot.bind(3, material.name);
        snapshot.bind(4, material.content);
        snapshot.bind(5, digest(material.content));
        snapshot.bind(6, qint64(material.allowModelSend));
        snapshot.bind(7, material.approvedEndpoint);
        snapshot.next();
    }
    if (input.image) {
        Statement snapshot(db, "INSERT INTO task_image_snapshots_v1(task,name,content,mime_type,sha256) VALUES(?,?,?,?,?)");
        snapshot.bind(1, taskId);
        snapshot.bind(2, input.image->name);
        snapshot.bind(3, input.image->content);
        snapshot.bind(4, input.image->mimeType);
        snapshot.bind(5, digest(input.image->content));
        snapshot.next();
    }
    const auto admitted = createRun(db, conversation, taskId, input.requestKey, hash);
    if (input.reviewFiles) storeEvent(db, admitted.runId, QStringLiteral("workspace_review_requested"), {});
    return admitted;
}

bool cancelRun(sqlite3* db, const QString& runId)
{
    Statement update(db, "UPDATE runs SET status='cancelling' WHERE id=? AND status='running'");
    update.bind(1, runId);
    update.next();
    if (sqlite3_changes(db) == 0) return false;
    storeEvent(db, runId, QStringLiteral("cancelling"), {});
    return true;
}

void sealInterruptedTeamRuns(sqlite3* db, bool startup);
void revokeWorkspaceGoals(sqlite3* db, const std::optional<QString>& conversationId, const QString& workspaceId,
                          bool searchOnly = false);
void revokeWorkspaceSearchSkills(sqlite3* db, const std::optional<QString>& conversationId, const QString& workspaceId);

} // namespace

struct HistoryStore::Database {
    sqlite3* handle = nullptr;
    QByteArray canonicalFile;
    std::unique_ptr<MessageSearchIndex> searchIndex;
    bool searchIndexFailed = false;
    ~Database()
    {
        searchIndex.reset();
        if (handle) sqlite3_close_v2(handle);
    }
};

/** @brief 用原路径标识历史库，仅在 SQLite 打开文件时转换为本机长路径。 */
HistoryStore::HistoryStore(const QString& directory) : database_(std::make_unique<Database>())
{
    require(QDir::isAbsolutePath(directory), "History directory must be absolute");
    QDir dir(plugin_runtime::module::local_data::fixedDrivePath(directory));
    const auto path = dir.absoluteFilePath(QStringLiteral("history.sqlite3"));
    const auto native = plugin_runtime::module::local_data::nativeFilePath(path).toUtf8();
    require(dir.mkpath(QStringLiteral(".")), "Cannot create history directory");
    // 扩展前缀处理 Windows 的文件名上限，长路径 VFS 同时容纳多字节目录和事务日志。
    const int rc = sqlite3_open_v2(native.constData(), &database_->handle,
                                   SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_PRIVATECACHE, "win32-longpath");
    require(database_->handle != nullptr, "Cannot allocate history database connection");
    auto* db = database_->handle;
    check(db, rc);
    database_->canonicalFile = QFileInfo(path).canonicalFilePath().toUtf8();
    execute(db, "PRAGMA locking_mode=EXCLUSIVE; PRAGMA journal_mode=DELETE;"
                "PRAGMA synchronous=FULL; PRAGMA foreign_keys=ON;");
    Transaction transaction(db);
    const auto version = scalar(db, "PRAGMA user_version");
    const auto application = scalar(db, "PRAGMA application_id");
    if (version == 0 && application == 0 && scalar(db, "SELECT count(*) FROM sqlite_schema") == 0) {
        execute(db, Schema);
    } else {
        require(version >= 1 && version <= 11 && application == 1280529230, "Unsupported history database");
    }
    if (version < 2) execute(db, CatalogMigration);
    if (version < 3) execute(db, UsageMigration);
    if (version < 4) execute(db, PresetMigration);
    if (version < 5) execute(db, PlanProgressMigration);
    if (version < 6) execute(db, SummaryMigration);
    if (version < 7) execute(db, WorkspacesMigration);
    if (version < 8) execute(db, "ALTER TABLE workspaces ADD COLUMN root_path TEXT NOT NULL DEFAULT '';"
                                 "ALTER TABLE workspaces ADD COLUMN root_identity TEXT NOT NULL DEFAULT '';"
                                 "PRAGMA user_version=8;");
    if (version < 9) {
        execute(db, RemindersMigration);
        Statement identity(db, "INSERT INTO reminder_identity(slot,scope) VALUES(1,?)");
        identity.bind(1, QString::fromLatin1(digest(newId().toUtf8())));
        identity.next();
    }
    if (version < 10) execute(db, GoalsMigration);
    execute(db, ScheduledWorkflowSchema);
    execute(db, RecurringWorkflowSchema);
    execute(db, ImageSnapshotSchema);
    execute(db, WorkspaceReadArtifactSchema);
    execute(db, RunDiagnosticCodeSchema);
    execute(db, PlanReviewSchema);
    execute(db, UserQuestionSchema);
    execute(db, WorkflowTemplateSchema);
    execute(db, TemplateScheduleSchema);
    execute(db, TeamTextSchema);
    execute(db, PendingTitleSchema);
    sealInterruptedTeamRuns(db, true);
    execute(db, "INSERT INTO events(run,kind,text) SELECT id,'interrupted','' FROM runs"
                " WHERE status IN ('running','cancelling');"
                "UPDATE runs SET status='interrupted' WHERE status IN ('running','cancelling');"
                "UPDATE user_question_runs_v1 SET state='interrupted' WHERE state='running';"
                "UPDATE workflow_template_runs_v1 SET status='interrupted' WHERE status IN ('pending','running');"
                "UPDATE workflow_stage_attempts_v1 SET closed=1 WHERE response IS NULL AND closed=0"
                " AND run IN (SELECT run FROM workflow_template_runs_v1 WHERE status='interrupted');"
                "UPDATE conversation_goals SET status='paused',detail='interrupted',active_run=NULL"
                " WHERE status IN ('ready','running');");
    transaction.commit();
}

HistoryStore::~HistoryStore() = default;

QString HistoryStore::reminderScope() const
{
    if (database_->canonicalFile.isEmpty()) return {};
    Statement identity(database_->handle, "SELECT scope FROM reminder_identity WHERE slot=1");
    require(identity.next(), "Missing history reminder identity");
    return QString::fromLatin1(digest(identity.string(0).toUtf8() + '\0' + database_->canonicalFile));
}

bool HistoryStore::recordReminder(const QString& scope, const HistoryReminder& reminder)
{
    require(!scope.isEmpty() && scope == reminderScope(), "Reminder targets another history");
    require(!reminder.id.isEmpty() && !reminder.conversationId.isEmpty() && reminder.dueAtUtcMs > 0 &&
            !reminder.title.trimmed().isEmpty(), "Invalid reminder delivery");
    auto* db = database_->handle;
    Transaction transaction(db);
    Statement previous(db, "SELECT conversation,title,prompt FROM reminder_inbox WHERE id=? AND due_ms=?");
    previous.bind(1, reminder.id);
    previous.bind(2, reminder.dueAtUtcMs);
    if (previous.next()) {
        require(previous.string(0) == reminder.conversationId && previous.string(1) == reminder.title &&
                previous.string(2) == reminder.prompt, "Reminder delivery differs from the committed occurrence");
        transaction.commit();
        return false;
    }
    Statement insert(db, "INSERT INTO reminder_inbox(id,due_ms,conversation,title,prompt) VALUES(?,?,?,?,?)");
    insert.bind(1, reminder.id);
    insert.bind(2, reminder.dueAtUtcMs);
    insert.bind(3, reminder.conversationId);
    insert.bind(4, reminder.title);
    insert.bind(5, reminder.prompt);
    insert.next();
    transaction.commit();
    return true;
}

QVector<HistoryReminder> HistoryStore::reminderInbox(const QString& conversationId) const
{
    Statement inbox(database_->handle, R"sql(
        SELECT id,conversation,title,prompt,due_ms FROM reminder_inbox WHERE ?='' OR conversation=?
        ORDER BY due_ms DESC,id LIMIT 100)sql");
    inbox.bind(1, conversationId);
    inbox.bind(2, conversationId);
    QVector<HistoryReminder> result;
    while (inbox.next())
        result.append({inbox.string(0), inbox.string(1), inbox.string(2), inbox.string(3), inbox.number(4)});
    return result;
}

namespace {
using ScheduledDefinition = ports::ScheduledWorkflowDefinition;
using ScheduledEntry = ports::ScheduledWorkflowEntry;

constexpr qint64 lastScheduleUtcMs = 253402300799999LL;
constexpr int scheduledMaterialLimit = 4 * 1024 * 1024;
constexpr char scheduledProjection[] =
    "SELECT id,origin_scope,conversation,due_ms,title,prompt,provider,model,endpoint,"
    "material_name,material_sha256,expires_ms,state,run FROM scheduled_workflow_grants_v1 ";

bool scheduledText(const QString& text, int limit)
{
    return !text.trimmed().isEmpty() && text.size() <= limit &&
        QString::fromUtf8(text.toUtf8()) == text &&
        std::none_of(text.cbegin(), text.cend(), [](QChar ch) {
            return ch.category() == QChar::Other_Control && ch != '\n' && ch != '\r' && ch != '\t';
        });
}

} // namespace

bool localModelRouteValid(const HistoryScheduledRoute& route)
{
    if (route.provider != "vllm" || route.model != route.model.trimmed() || !scheduledText(route.model, 512) ||
        route.model.contains('\r') || route.model.contains('\n') || route.model.contains('\t') ||
        route.endpoint.size() > 2048) return false;
    const QUrl url(route.endpoint, QUrl::StrictMode);
    if (!url.isValid() || url.toString() != route.endpoint || (url.scheme() != "http" && url.scheme() != "https") ||
        url.path().size() < 2 || !url.userInfo().isEmpty() || url.hasQuery() || url.hasFragment() ||
        url.port(80) <= 0 || url.port(80) > 65535) return false;
    const auto host = url.host();
    if (host == "localhost" || host == "::1") return true;
    const auto parts = host.split('.');
    if (parts.size() != 4 || parts.front() != "127") return false;
    return std::all_of(parts.cbegin(), parts.cend(), [](const QString& part) {
        bool parsed = false;
        const auto value = part.toUInt(&parsed);
        return parsed && value <= 255 && QString::number(value) == part;
    });
}

namespace {
bool sameScheduledRoute(const HistoryScheduledRoute& a, const HistoryScheduledRoute& b)
{
    return a.provider == b.provider && a.model == b.model && a.endpoint == b.endpoint;
}

bool scheduledDefinitionValid(const ScheduledDefinition& definition, const QString& scope)
{
    return !scope.isEmpty() && definition.scope == scope && scheduledText(definition.conversationId, 256) &&
        !definition.id.isEmpty() && definition.id.size() <= 128 &&
        std::all_of(definition.id.cbegin(), definition.id.cend(), [](QChar ch) {
            return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') ||
                   (ch >= 'A' && ch <= 'Z') || ch == '-' || ch == '_';
        }) &&
        definition.dueAtUtcMs > 0 && definition.dueAtUtcMs <= lastScheduleUtcMs;
}

bool sameScheduledDefinition(const ScheduledDefinition& a, const ScheduledDefinition& b)
{
    return a.id == b.id && a.scope == b.scope && a.conversationId == b.conversationId && a.dueAtUtcMs == b.dueAtUtcMs;
}

bool scheduledPending(const ScheduledEntry& entry, const QString& scope, qint64 nowUtcMs)
{
    return scheduledDefinitionValid(entry.definition, scope) && !entry.cancelled &&
        !entry.lastAcknowledgedAtUtcMs && entry.pendingAtUtcMs == entry.definition.dueAtUtcMs &&
        nowUtcMs >= entry.pendingAtUtcMs && nowUtcMs <= lastScheduleUtcMs;
}

bool scheduledMaterialValid(const QByteArray& bytes)
{
    if (bytes.isEmpty() || bytes.size() > scheduledMaterialLimit) return false;
    QTextCodec::ConverterState state;
    const auto text = QTextCodec::codecForName("UTF-8")->toUnicode(bytes.constData(), bytes.size(), &state);
    return !state.invalidChars && !state.remainingChars && !text.contains(QChar::Null);
}

bool scheduledMaterialNameValid(const QString& name)
{
    return scheduledText(name, 256) && !name.contains('/') && !name.contains('\\') && !name.contains(':');
}

bool scheduledConversationIdle(sqlite3* db, const QString& conversation)
{
    Statement eligible(db, R"sql(SELECT 1 FROM conversations c WHERE c.id=? AND c.archived=0
        AND NOT EXISTS(SELECT 1 FROM runs r WHERE r.conversation=c.id AND r.status IN ('running','cancelling','awaiting_input')))sql");
    eligible.bind(1, conversation);
    return eligible.next();
}

HistoryScheduledWorkflowAdmission createScheduledRun(sqlite3* db, const QString& conversation, const QString& requestKey,
                                                     const QString& prompt, const HistoryScheduledRoute& route,
                                                     HistoryMaterial material)
{
    require(!material.materialId.isEmpty() && scheduledMaterialValid(material.content) &&
            digest(material.content) == material.sha256, "Scheduled material snapshot does not match its approval");
    HistorySubmission input{conversation, requestKey, prompt, route.provider, route.model, route.endpoint,
        {std::move(material)}, "agent", "material-workflow"};
    auto admitted = submitInConversation(db, input, conversation, fingerprint(input));
    require(!admitted.replayed, "Scheduled admission already exists without a committed occurrence");
    return {std::move(admitted), std::move(input)};
}

void bindScheduledDefinition(Statement& query, const ScheduledDefinition& definition, int start = 1)
{
    query.bind(start, definition.id);
    query.bind(start + 1, definition.scope);
    query.bind(start + 2, definition.conversationId);
    query.bind(start + 3, definition.dueAtUtcMs);
}

HistoryScheduledWorkflow scheduledProjectionRow(const Statement& row)
{
    static const QHash<QString, HistoryScheduledWorkflowState> states{
        {"arming", HistoryScheduledWorkflowState::Arming}, {"armed", HistoryScheduledWorkflowState::Armed},
        {"due", HistoryScheduledWorkflowState::Due}, {"admitted", HistoryScheduledWorkflowState::Admitted},
        {"cancelled", HistoryScheduledWorkflowState::Cancelled}, {"missed", HistoryScheduledWorkflowState::Missed},
        {"expired", HistoryScheduledWorkflowState::Expired}, {"route_changed", HistoryScheduledWorkflowState::RouteChanged}
    };
    const auto state = states.constFind(row.string(12));
    require(state != states.cend(), "Invalid scheduled workflow state");
    return {{row.string(0), row.string(1), row.string(2), row.number(3)}, row.string(4), row.string(5),
            {row.string(6), row.string(7), row.string(8)}, row.string(9), row.bytes(10), row.number(11),
            state.value(), row.string(13)};
}

std::optional<HistoryScheduledWorkflow> scheduledWorkflow(sqlite3* db, const QString& scope, const QString& id)
{
    const auto sql = QByteArray(scheduledProjection) + "WHERE origin_scope=? AND id=?";
    Statement query(db, sql.constData());
    query.bind(1, scope);
    query.bind(2, id);
    return query.next() ? std::optional<HistoryScheduledWorkflow>(scheduledProjectionRow(query)) : std::nullopt;
}
} // namespace

QString HistoryStore::scheduledWorkflowScope() const
{
    const auto scope = reminderScope();
    return scope.isEmpty() ? QString{} :
        QString::fromLatin1(digest(QByteArrayLiteral("loom.ai.scheduled-workflow/v1:") + scope.toLatin1()));
}

HistoryScheduledWorkflow HistoryStore::saveScheduledWorkflow(const HistoryScheduledWorkflowGrant& grant, qint64 nowUtcMs)
{
    const auto& definition = grant.definition;
    const auto materialHash = digest(grant.materialBytes);
    require(scheduledDefinitionValid(definition, scheduledWorkflowScope()) && scheduledText(grant.title, 160) &&
            scheduledText(grant.prompt, 4096) && localModelRouteValid(grant.route) &&
            scheduledMaterialNameValid(grant.materialName) && scheduledMaterialValid(grant.materialBytes) && nowUtcMs > 0 &&
            grant.expiresAtUtcMs > definition.dueAtUtcMs && grant.expiresAtUtcMs <= lastScheduleUtcMs,
            "Invalid scheduled workflow grant");
    auto* db = database_->handle;
    Transaction transaction(db);
    if (const auto existing = scheduledWorkflow(db, definition.scope, definition.id)) {
        require(sameScheduledDefinition(existing->definition, definition) && existing->title == grant.title &&
                existing->prompt == grant.prompt && sameScheduledRoute(existing->route, grant.route) &&
                existing->materialName == grant.materialName && existing->materialSha256 == materialHash &&
                existing->expiresAtUtcMs == grant.expiresAtUtcMs, "Scheduled workflow ID already has a different grant");
        transaction.commit();
        return *existing;
    }
    const auto target = conversation(definition.conversationId);
    require(target && !target->archived && nowUtcMs < definition.dueAtUtcMs,
            "Schedule a future workflow in an active conversation");
    Statement add(db, R"sql(INSERT INTO scheduled_workflow_grants_v1(
        id,origin_scope,conversation,due_ms,title,prompt,provider,model,endpoint,material_id,material_name,material_bytes,
        material_sha256,approved_ms,expires_ms,state) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,'arming'))sql");
    bindScheduledDefinition(add, definition);
    add.bind(5, grant.title);
    add.bind(6, grant.prompt);
    add.bind(7, grant.route.provider);
    add.bind(8, grant.route.model);
    add.bind(9, grant.route.endpoint);
    add.bind(10, newId());
    add.bind(11, grant.materialName);
    add.bind(12, grant.materialBytes);
    add.bind(13, materialHash);
    add.bind(14, nowUtcMs);
    add.bind(15, grant.expiresAtUtcMs);
    add.next();
    transaction.commit();
    return {definition, grant.title, grant.prompt, grant.route, grant.materialName, materialHash, grant.expiresAtUtcMs};
}

QVector<HistoryScheduledWorkflow> HistoryStore::scheduledWorkflows(const QString& conversationId) const
{
    const auto scope = scheduledWorkflowScope();
    if (scope.isEmpty()) return {};
    const auto sql = QByteArray(scheduledProjection) +
        "WHERE origin_scope=? AND (?='' OR conversation=?) ORDER BY due_ms,id";
    Statement query(database_->handle, sql.constData());
    query.bind(1, scope);
    query.bind(2, conversationId);
    query.bind(3, conversationId);
    QVector<HistoryScheduledWorkflow> result;
    while (query.next()) result.append(scheduledProjectionRow(query));
    return result;
}

bool HistoryStore::markScheduledWorkflowArmed(const ScheduledDefinition& definition)
{
    if (!scheduledDefinitionValid(definition, scheduledWorkflowScope())) return false;
    auto* db = database_->handle;
    Transaction transaction(db);
    Statement update(db, R"sql(UPDATE scheduled_workflow_grants_v1
        SET state=CASE WHEN state='arming' THEN 'armed' ELSE state END
        WHERE id=? AND origin_scope=? AND conversation=? AND due_ms=? AND state IN ('arming','armed','due','admitted'))sql");
    bindScheduledDefinition(update, definition);
    update.next();
    const bool marked = sqlite3_changes(db) == 1;
    transaction.commit();
    return marked;
}

bool HistoryStore::markScheduledWorkflowDue(const ScheduledEntry& entry, qint64 nowUtcMs)
{
    if (!scheduledPending(entry, scheduledWorkflowScope(), nowUtcMs)) return false;
    auto* db = database_->handle;
    Transaction transaction(db);
    Statement update(db, R"sql(UPDATE scheduled_workflow_grants_v1
        SET state=CASE WHEN state='admitted' THEN state ELSE 'due' END
        WHERE id=? AND origin_scope=? AND conversation=? AND due_ms=?
        AND (state='admitted' OR (state IN ('arming','armed','due') AND expires_ms>?)))sql");
    bindScheduledDefinition(update, entry.definition);
    update.bind(5, nowUtcMs);
    update.next();
    const bool marked = sqlite3_changes(db) == 1;
    transaction.commit();
    return marked;
}

bool HistoryStore::markScheduledWorkflowMissed(const ScheduledDefinition& definition, qint64 nowUtcMs)
{
    if (!scheduledDefinitionValid(definition, scheduledWorkflowScope()) ||
        nowUtcMs < definition.dueAtUtcMs || nowUtcMs > lastScheduleUtcMs) return false;
    auto* db = database_->handle;
    Transaction transaction(db);
    Statement update(db, R"sql(UPDATE scheduled_workflow_grants_v1 SET state='missed',material_bytes=X''
        WHERE id=? AND origin_scope=? AND conversation=? AND due_ms=? AND state IN ('arming','armed','due','missed'))sql");
    bindScheduledDefinition(update, definition);
    update.next();
    const bool marked = sqlite3_changes(db) == 1;
    transaction.commit();
    return marked;
}

bool HistoryStore::markScheduledWorkflowRouteChanged(const ScheduledDefinition& definition, const HistoryScheduledRoute& route)
{
    if (!scheduledDefinitionValid(definition, scheduledWorkflowScope())) return false;
    auto* db = database_->handle;
    Transaction transaction(db);
    Statement update(db, R"sql(UPDATE scheduled_workflow_grants_v1 SET state='route_changed',material_bytes=X''
        WHERE id=? AND origin_scope=? AND conversation=? AND due_ms=? AND state IN ('due','route_changed')
        AND (provider<>? OR model<>? OR endpoint<>?))sql");
    bindScheduledDefinition(update, definition);
    update.bind(5, route.provider);
    update.bind(6, route.model);
    update.bind(7, route.endpoint);
    update.next();
    const bool marked = sqlite3_changes(db) == 1;
    transaction.commit();
    return marked;
}

void HistoryStore::expireScheduledWorkflows(qint64 nowUtcMs)
{
    const auto scope = scheduledWorkflowScope();
    if (scope.isEmpty() || nowUtcMs <= 0 || nowUtcMs > lastScheduleUtcMs) return;
    auto* db = database_->handle;
    Transaction transaction(db);
    Statement update(db, R"sql(UPDATE scheduled_workflow_grants_v1 SET state='expired',material_bytes=X''
        WHERE origin_scope=? AND expires_ms<=? AND state IN ('arming','armed','due'))sql");
    update.bind(1, scope);
    update.bind(2, nowUtcMs);
    update.next();
    transaction.commit();
}

bool HistoryStore::cancelScheduledWorkflow(const QString& conversationId, const QString& id)
{
    const auto scope = scheduledWorkflowScope();
    if (scope.isEmpty() || conversationId.isEmpty() || id.isEmpty()) return false;
    auto* db = database_->handle;
    Transaction transaction(db);
    Statement lookup(db, R"sql(SELECT COALESCE(s.run,''),s.state FROM scheduled_workflow_grants_v1 s
        LEFT JOIN runs r ON r.id=s.run WHERE s.id=? AND s.origin_scope=? AND s.conversation=?
        AND (s.state IN ('arming','armed','due','cancelled')
             OR (s.state='admitted' AND r.status IN ('running','cancelling'))))sql");
    lookup.bind(1, id);
    lookup.bind(2, scope);
    lookup.bind(3, conversationId);
    if (!lookup.next()) return false;
    if (lookup.string(1) != "cancelled") {
        const auto run = lookup.string(0);
        Statement update(db, "UPDATE scheduled_workflow_grants_v1 SET state='cancelled',material_bytes=X'' WHERE id=?");
        update.bind(1, id);
        update.next();
        if (!run.isEmpty()) cancelRun(db, run);
    }
    transaction.commit();
    return true;
}

std::optional<HistoryScheduledWorkflowAdmission> HistoryStore::admitScheduledWorkflow(
    const ScheduledEntry& entry, const HistoryScheduledRoute& route, qint64 nowUtcMs)
{
    const auto& definition = entry.definition;
    if (!scheduledPending(entry, scheduledWorkflowScope(), nowUtcMs)) return {};
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto grant = scheduledWorkflow(db, definition.scope, definition.id);
    if (!grant || !sameScheduledDefinition(grant->definition, definition)) return {};
    if (grant->state == HistoryScheduledWorkflowState::Admitted) {
        Statement run(db, "SELECT task,attempt FROM runs WHERE id=? AND conversation=?");
        run.bind(1, grant->runId);
        run.bind(2, definition.conversationId);
        require(run.next(), "Missing scheduled workflow Run");
        HistoryAdmission existing{run.string(0), grant->runId, run.string(1), true, definition.conversationId};
        transaction.commit();
        return HistoryScheduledWorkflowAdmission{std::move(existing), {}};
    }
    if (grant->state != HistoryScheduledWorkflowState::Due || !sameScheduledRoute(route, grant->route) ||
        nowUtcMs >= grant->expiresAtUtcMs) return {};
    if (!scheduledConversationIdle(db, definition.conversationId)) return {};
    Statement snapshot(db, "SELECT material_id,material_bytes FROM scheduled_workflow_grants_v1 WHERE id=?");
    snapshot.bind(1, definition.id);
    require(snapshot.next(), "Missing scheduled material");
    const auto request = QStringLiteral("schedule/%1/%2").arg(definition.id).arg(definition.dueAtUtcMs);
    auto launch = createScheduledRun(db, definition.conversationId, request, grant->prompt, route,
        {grant->materialName, snapshot.bytes(1), true, route.endpoint, snapshot.string(0), grant->materialSha256});
    Statement claim(db, R"sql(UPDATE scheduled_workflow_grants_v1 SET state='admitted',run=?,material_bytes=X''
        WHERE id=? AND origin_scope=? AND conversation=? AND due_ms=? AND run IS NULL AND state='due' AND expires_ms>?)sql");
    claim.bind(1, launch.admission.runId);
    bindScheduledDefinition(claim, definition, 2);
    claim.bind(6, nowUtcMs);
    claim.next();
    require(sqlite3_changes(db) == 1, "Scheduled occurrence changed while claiming the Run");
    transaction.commit();
    return launch;
}

bool HistoryStore::canDispatchScheduledWorkflow(const HistoryAdmission& admission, const HistoryScheduledRoute& route,
                                                qint64 nowUtcMs) const
{
    const auto once = scheduledWorkflowScope();
    if (once.isEmpty() || admission.replayed || nowUtcMs <= 0 || nowUtcMs > lastScheduleUtcMs) return false;
    Statement query(database_->handle, R"sql(SELECT 1 FROM scheduled_workflow_run_authority_v1 s
        JOIN runs r ON r.id=s.run AND r.conversation=s.conversation JOIN tasks t ON t.id=r.task
        JOIN conversations c ON c.id=r.conversation
        WHERE s.origin_scope IN (?,?) AND s.active AND s.due_ms<=? AND s.expires_ms>?
        AND c.archived=0 AND r.status='running' AND r.id=? AND r.attempt=? AND r.task=? AND r.conversation=?
        AND t.mode='agent' AND t.preset='material-workflow' AND t.provider=s.provider AND t.model=s.model
        AND t.endpoint=s.endpoint AND s.provider=? AND s.model=? AND s.endpoint=?)sql");
    query.bind(1, once);
    query.bind(2, recurringWorkflowScope());
    query.bind(3, nowUtcMs);
    query.bind(4, nowUtcMs);
    query.bind(5, admission.runId);
    query.bind(6, admission.attemptId);
    query.bind(7, admission.taskId);
    query.bind(8, admission.conversationId);
    query.bind(9, route.provider);
    query.bind(10, route.model);
    query.bind(11, route.endpoint);
    return query.next();
}

bool HistoryStore::recordScheduledWorkflowRead(const HistoryAdmission& admission, const HistoryScheduledRoute& route,
                                              const QString& materialId, const QByteArray& materialSha256,
                                              const QString& approvalText, qint64 nowUtcMs)
{
    if (materialId.isEmpty() || !hexDigest(materialSha256) || !scheduledText(approvalText, 4096)) return false;
    auto* db = database_->handle;
    Transaction transaction(db);
    if (!canDispatchScheduledWorkflow(admission, route, nowUtcMs)) return false;
    Statement approvedMaterial(db, R"sql(SELECT m.content FROM scheduled_workflow_run_authority_v1 s
        JOIN runs r ON r.id=s.run JOIN materials m ON m.task=r.task AND m.id=s.material_id
        WHERE s.run=? AND s.material_id=? AND s.material_sha256=? AND m.sha256=s.material_sha256
        AND m.allow_send=1 AND m.approved_endpoint=s.endpoint
        AND EXISTS(SELECT 1 FROM events e WHERE e.run=r.id AND e.update_id='workflow-read'
                   AND e.kind='approval_requested' AND e.text=?))sql");
    approvedMaterial.bind(1, admission.runId);
    approvedMaterial.bind(2, materialId);
    approvedMaterial.bind(3, materialSha256);
    approvedMaterial.bind(4, approvalText);
    if (!approvedMaterial.next() || digest(approvedMaterial.bytes(0)) != materialSha256) return false;
    Statement decision(db, R"sql(INSERT INTO events(run,update_id,kind,text)
        VALUES(?,'llm.decision/workflow-read','decision_allowed',?) ON CONFLICT(run,update_id) DO NOTHING)sql");
    decision.bind(1, admission.runId);
    decision.bind(2, approvalText);
    decision.next();
    const bool recorded = sqlite3_changes(db) == 1;
    transaction.commit();
    return recorded;
}

namespace {
using RecurringDefinition = ports::RecurringWorkflowDefinition;
using RecurringEntry = ports::RecurringWorkflowEntry;
using RecurringState = HistoryRecurringWorkflowState;

bool recurringRuleShape(const ports::ReminderCalendarRule& rule)
{
    using Kind = ports::ReminderCalendarKind;
    if (!scheduledText(rule.timeZone, 128) || rule.timeZone != rule.timeZone.trimmed() ||
        rule.timeZone.contains('\n') || rule.timeZone.contains('\r') || rule.timeZone.contains('\t')) return false;
    if (rule.kind == Kind::Cron)
        return !rule.hour && !rule.minute && !rule.weekdays && scheduledText(rule.expression, 255) &&
               rule.expression == rule.expression.trimmed();
    if (!rule.expression.isEmpty() || rule.hour < 0 || rule.hour > 23 || rule.minute < 0 || rule.minute > 59)
        return false;
    return (rule.kind == Kind::Daily && !rule.weekdays) ||
           (rule.kind == Kind::Weekly && rule.weekdays >= 1 && rule.weekdays <= 127);
}

QByteArray recurringRuleBytes(const ports::ReminderCalendarRule& rule)
{
    return QJsonDocument(QJsonObject{{"kind", static_cast<int>(rule.kind)}, {"zone", rule.timeZone},
        {"hour", rule.hour}, {"minute", rule.minute}, {"weekdays", static_cast<int>(rule.weekdays)},
        {"expression", rule.expression}}).toJson(QJsonDocument::Compact);
}

ports::ReminderCalendarRule recurringRule(const QByteArray& bytes)
{
    const auto object = QJsonDocument::fromJson(bytes).object();
    const ports::ReminderCalendarRule rule{static_cast<ports::ReminderCalendarKind>(object.value("kind").toInt(-1)),
        object.value("zone").toString(), object.value("hour").toInt(-1), object.value("minute").toInt(-1),
        static_cast<unsigned>(object.value("weekdays").toInt(-1)), object.value("expression").toString()};
    require(recurringRuleShape(rule) && recurringRuleBytes(rule) == bytes, "Invalid recurring workflow calendar");
    return rule;
}

bool recurringDefinitionValid(const RecurringDefinition& definition, const QString& scope)
{
    return scheduledDefinitionValid({definition.id, definition.scope, definition.conversationId, 1}, scope) &&
           recurringRuleShape(definition.rule);
}

bool recurringPending(const RecurringEntry& entry, const QString& scope, qint64 nowUtcMs)
{
    return recurringDefinitionValid(entry.definition, scope) && !entry.cancelled && entry.firstAtUtcMs > 0 &&
        entry.pendingAtUtcMs >= entry.firstAtUtcMs && entry.pendingAtUtcMs <= nowUtcMs && nowUtcMs <= lastScheduleUtcMs &&
        (entry.nextAtUtcMs == 0 || (entry.nextAtUtcMs > entry.pendingAtUtcMs && entry.nextAtUtcMs <= lastScheduleUtcMs)) &&
        (entry.lastAcknowledgedAtUtcMs == 0 || (entry.lastAcknowledgedAtUtcMs >= entry.firstAtUtcMs &&
         entry.lastAcknowledgedAtUtcMs < entry.pendingAtUtcMs));
}

void bindRecurringDefinition(Statement& query, const RecurringDefinition& definition)
{
    query.bind(1, definition.id);
    query.bind(2, definition.scope);
    query.bind(3, definition.conversationId);
    query.bind(4, recurringRuleBytes(definition.rule));
}

constexpr char recurringProjection[] = R"sql(
    SELECT g.id,g.origin_scope,g.conversation,g.calendar_rule,g.title,g.prompt,g.provider,g.model,g.endpoint,
           g.material_name,g.material_sha256,g.expires_ms,g.approved_runs,g.state,g.approved_ms,
           (SELECT count(*) FROM recurring_workflow_occurrences_v1 o WHERE o.origin_scope=g.origin_scope
                AND o.schedule=g.id AND o.run IS NOT NULL),
           (SELECT o.run FROM recurring_workflow_occurrences_v1 o JOIN runs r ON r.id=o.run
                WHERE o.origin_scope=g.origin_scope AND o.schedule=g.id
                ORDER BY (r.status IN ('running','cancelling')) DESC,o.pending_ms DESC LIMIT 1)
    FROM recurring_workflow_grants_v1 g
)sql";

HistoryRecurringWorkflow recurringProjectionRow(const Statement& row)
{
    static const QHash<QString, RecurringState> states{
        {"arming", RecurringState::Arming}, {"armed", RecurringState::Armed}, {"cancelled", RecurringState::Cancelled},
        {"expired", RecurringState::Expired}, {"route_changed", RecurringState::RouteChanged},
        {"exhausted", RecurringState::Exhausted}, {"invalid_rule", RecurringState::InvalidRule}
    };
    const auto state = states.constFind(row.string(13));
    require(state != states.cend(), "Invalid recurring workflow state");
    return {{row.string(0), row.string(1), row.string(2), recurringRule(row.bytes(3))}, row.string(4), row.string(5),
            {row.string(6), row.string(7), row.string(8)}, row.string(9), row.bytes(10), row.number(11),
            static_cast<int>(row.number(12)), static_cast<int>(row.number(15)), state.value(), row.string(16)};
}

void recordRecurringOccurrence(sqlite3* db, const RecurringEntry& entry, const QString& runId = {})
{
    Statement insert(db, R"sql(INSERT INTO recurring_workflow_occurrences_v1(origin_scope,schedule,pending_ms,disposition,run)
        VALUES(?,?,?,?,?))sql");
    insert.bind(1, entry.definition.scope);
    insert.bind(2, entry.definition.id);
    insert.bind(3, entry.pendingAtUtcMs);
    insert.bind(4, runId.isEmpty() ? QStringLiteral("skipped") : QStringLiteral("admitted"));
    if (runId.isEmpty()) insert.bindNull(5); else insert.bind(5, runId);
    insert.next();
}

void bindRecurringSlot(Statement& query, const RecurringEntry& entry)
{
    query.bind(1, entry.definition.scope);
    query.bind(2, entry.definition.id);
    query.bind(3, entry.pendingAtUtcMs);
}

void clearRecurringGrant(sqlite3* db, const RecurringDefinition& definition, const QString& state)
{
    Statement update(db, "UPDATE recurring_workflow_grants_v1 SET state=?,material_bytes=X'' WHERE id=? AND origin_scope=?");
    update.bind(1, state);
    update.bind(2, definition.id);
    update.bind(3, definition.scope);
    update.next();
}

void preserveLegacyBranchFilter(sqlite3* db, const HistoryRecurringWorkflow& grant,
                                const HistoryScheduledWorkflowAdmission& launch, qint64 approvedUtcMs, qint64 dueUtcMs)
{
    // The 0.17 branch copier recognizes scheduled Runs through this table. The
    // terminal row is outside its one-time scope and never authorizes dispatch.
    Statement legacy(db, R"sql(INSERT INTO scheduled_workflow_grants_v1(
        id,origin_scope,conversation,title,prompt,provider,model,endpoint,material_id,material_name,material_bytes,
        material_sha256,approved_ms,due_ms,expires_ms,state,run)
        VALUES(?,?,?,'','','vllm','','','','',X'',?,?,?,?,'cancelled',?))sql");
    legacy.bind(1, QStringLiteral("recurring-shadow-") + launch.admission.runId);
    legacy.bind(2, grant.definition.scope);
    legacy.bind(3, grant.definition.conversationId);
    legacy.bind(4, grant.materialSha256);
    legacy.bind(5, approvedUtcMs);
    legacy.bind(6, dueUtcMs);
    legacy.bind(7, grant.expiresAtUtcMs);
    legacy.bind(8, launch.admission.runId);
    legacy.next();
}
} // namespace

QString HistoryStore::recurringWorkflowScope() const
{
    const auto scope = reminderScope();
    return scope.isEmpty() ? QString{} :
        QString::fromLatin1(digest(QByteArrayLiteral("loom.ai.recurring-workflow/v1:") + scope.toLatin1()));
}

HistoryRecurringWorkflow HistoryStore::saveRecurringWorkflow(const HistoryRecurringWorkflowGrant& grant, qint64 nowUtcMs)
{
    const auto& definition = grant.definition;
    require(recurringDefinitionValid(definition, recurringWorkflowScope()) && scheduledText(grant.title, 160) &&
            scheduledText(grant.prompt, 4096) && localModelRouteValid(grant.route) &&
            scheduledMaterialNameValid(grant.materialName) && scheduledMaterialValid(grant.materialBytes) &&
            nowUtcMs > 0 && grant.expiresAtUtcMs <= lastScheduleUtcMs && grant.approvedRuns > 0,
            "Invalid recurring workflow grant");
    const auto hash = digest(grant.materialBytes);
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto lookup = QByteArray(recurringProjection) + "WHERE g.origin_scope=? AND g.id=?";
    Statement previous(db, lookup.constData());
    previous.bind(1, definition.scope);
    previous.bind(2, definition.id);
    if (previous.next()) {
        auto row = recurringProjectionRow(previous);
        require(row.definition.conversationId == definition.conversationId &&
                recurringRuleBytes(row.definition.rule) == recurringRuleBytes(definition.rule) &&
                row.title == grant.title && row.prompt == grant.prompt && sameScheduledRoute(row.route, grant.route) &&
                row.materialName == grant.materialName && row.materialSha256 == hash &&
                row.expiresAtUtcMs == grant.expiresAtUtcMs && row.approvedRuns == grant.approvedRuns,
                "Recurring workflow ID already has different permission");
        transaction.commit();
        return row;
    }
    const auto target = conversation(definition.conversationId);
    require(target && !target->archived && nowUtcMs < grant.expiresAtUtcMs, "Approve an unexpired workflow in an active conversation");
    Statement insert(db, R"sql(INSERT INTO recurring_workflow_grants_v1(id,origin_scope,conversation,calendar_rule,
        title,prompt,provider,model,endpoint,material_id,material_name,material_bytes,material_sha256,approved_ms,
        expires_ms,approved_runs,state) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,'arming'))sql");
    bindRecurringDefinition(insert, definition);
    insert.bind(5, grant.title);
    insert.bind(6, grant.prompt);
    insert.bind(7, grant.route.provider);
    insert.bind(8, grant.route.model);
    insert.bind(9, grant.route.endpoint);
    insert.bind(10, newId());
    insert.bind(11, grant.materialName);
    insert.bind(12, grant.materialBytes);
    insert.bind(13, hash);
    insert.bind(14, nowUtcMs);
    insert.bind(15, grant.expiresAtUtcMs);
    insert.bind(16, qint64(grant.approvedRuns));
    insert.next();
    transaction.commit();
    return {definition, grant.title, grant.prompt, grant.route, grant.materialName, hash,
            grant.expiresAtUtcMs, grant.approvedRuns};
}

QVector<HistoryRecurringWorkflow> HistoryStore::recurringWorkflows(const QString& conversationId) const
{
    const auto scope = recurringWorkflowScope();
    if (scope.isEmpty()) return {};
    const auto sql = QByteArray(recurringProjection) +
        "WHERE g.origin_scope=? AND (?='' OR g.conversation=?) ORDER BY g.approved_ms,g.id";
    Statement query(database_->handle, sql.constData());
    query.bind(1, scope);
    query.bind(2, conversationId);
    query.bind(3, conversationId);
    QVector<HistoryRecurringWorkflow> rows;
    while (query.next()) rows.append(recurringProjectionRow(query));
    return rows;
}

bool HistoryStore::markRecurringWorkflowArmed(const RecurringDefinition& definition)
{
    if (!recurringDefinitionValid(definition, recurringWorkflowScope())) return false;
    auto* db = database_->handle;
    Transaction transaction(db);
    Statement update(db, R"sql(UPDATE recurring_workflow_grants_v1 SET state='armed'
        WHERE id=? AND origin_scope=? AND conversation=? AND calendar_rule=? AND state IN ('arming','armed'))sql");
    bindRecurringDefinition(update, definition);
    update.next();
    const bool changed = sqlite3_changes(db) == 1;
    transaction.commit();
    return changed;
}

bool HistoryStore::markRecurringWorkflowInvalidRule(const RecurringDefinition& definition)
{
    if (!recurringDefinitionValid(definition, recurringWorkflowScope())) return false;
    auto* db = database_->handle;
    Transaction transaction(db);
    Statement update(db, R"sql(UPDATE recurring_workflow_grants_v1 SET state='invalid_rule',material_bytes=X''
        WHERE id=? AND origin_scope=? AND conversation=? AND calendar_rule=? AND state IN ('arming','invalid_rule'))sql");
    bindRecurringDefinition(update, definition);
    update.next();
    const bool changed = sqlite3_changes(db) == 1;
    transaction.commit();
    return changed;
}

void HistoryStore::expireRecurringWorkflows(qint64 nowUtcMs)
{
    const auto scope = recurringWorkflowScope();
    if (scope.isEmpty() || nowUtcMs <= 0 || nowUtcMs > lastScheduleUtcMs) return;
    auto* db = database_->handle;
    Transaction transaction(db);
    Statement update(db, R"sql(UPDATE recurring_workflow_grants_v1 SET state='expired',material_bytes=X''
        WHERE origin_scope=? AND expires_ms<=? AND state IN ('arming','armed'))sql");
    update.bind(1, scope);
    update.bind(2, nowUtcMs);
    update.next();
    transaction.commit();
}

std::optional<QString> HistoryStore::cancelRecurringWorkflow(const QString& conversationId, const QString& id)
{
    const auto scope = recurringWorkflowScope();
    if (scope.isEmpty() || conversationId.isEmpty() || id.isEmpty()) return {};
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto sql = QByteArray(recurringProjection) + "WHERE g.origin_scope=? AND g.id=? AND g.conversation=?";
    Statement selected(db, sql.constData());
    selected.bind(1, scope);
    selected.bind(2, id);
    selected.bind(3, conversationId);
    if (!selected.next()) return {};
    const auto row = recurringProjectionRow(selected);
    Statement active(db, "SELECT id FROM runs WHERE id=? AND conversation=? AND status IN ('running','cancelling')");
    active.bind(1, row.runId);
    active.bind(2, conversationId);
    const auto activeRun = active.next() ? active.string(0) : QString{};
    if (row.state != RecurringState::Arming && row.state != RecurringState::Armed &&
        row.state != RecurringState::Cancelled && activeRun.isEmpty()) return {};
    if (row.state != RecurringState::Cancelled) clearRecurringGrant(db, row.definition, QStringLiteral("cancelled"));
    if (!activeRun.isEmpty()) cancelRun(db, activeRun);
    transaction.commit();
    return activeRun;
}

RecurringResolution HistoryStore::resolveRecurringWorkflow(const RecurringEntry& entry, const HistoryScheduledRoute& route,
                                                           bool mayAdmit, qint64 nowUtcMs)
{
    using Decision = RecurringResolution::Decision;
    const auto& definition = entry.definition;
    if (!recurringPending(entry, recurringWorkflowScope(), nowUtcMs)) return {};
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto sql = QByteArray(recurringProjection) +
        "WHERE g.id=? AND g.origin_scope=? AND g.conversation=? AND g.calendar_rule=?";
    Statement selected(db, sql.constData());
    bindRecurringDefinition(selected, definition);
    if (!selected.next()) return {};
    const auto approved = selected.number(14);
    if (entry.firstAtUtcMs <= approved) return {};
    const auto grant = recurringProjectionRow(selected);

    Statement existing(db, R"sql(SELECT 1 FROM recurring_workflow_occurrences_v1
        WHERE origin_scope=? AND schedule=? AND pending_ms=?)sql");
    bindRecurringSlot(existing, entry);
    if (existing.next()) {
        transaction.commit();
        return {Decision::AckExisting, {}};
    }

    const auto skip = [&] {
        recordRecurringOccurrence(db, entry);
        transaction.commit();
        return RecurringResolution{Decision::AckSkipped, {}};
    };
    if (grant.state != RecurringState::Arming && grant.state != RecurringState::Armed) return skip();
    if (nowUtcMs >= grant.expiresAtUtcMs) {
        clearRecurringGrant(db, definition, QStringLiteral("expired"));
        return skip();
    }
    if (!sameScheduledRoute(route, grant.route)) {
        clearRecurringGrant(db, definition, QStringLiteral("route_changed"));
        return skip();
    }
    if (grant.admittedRuns >= grant.approvedRuns) {
        clearRecurringGrant(db, definition, QStringLiteral("exhausted"));
        return skip();
    }
    if (grant.state == RecurringState::Arming) {
        Statement armed(db, "UPDATE recurring_workflow_grants_v1 SET state='armed' WHERE id=? AND origin_scope=?");
        armed.bind(1, definition.id);
        armed.bind(2, definition.scope);
        armed.next();
    }
    Statement newer(db, R"sql(SELECT 1 FROM recurring_workflow_occurrences_v1
        WHERE origin_scope=? AND schedule=? AND pending_ms>?)sql");
    bindRecurringSlot(newer, entry);
    if ((entry.nextAtUtcMs && entry.nextAtUtcMs <= nowUtcMs) || newer.next()) return skip();
    if (!mayAdmit || !scheduledConversationIdle(db, definition.conversationId)) {
        transaction.commit();
        return {};
    }

    Statement snapshot(db, "SELECT material_id,material_bytes FROM recurring_workflow_grants_v1 WHERE id=?");
    snapshot.bind(1, definition.id);
    require(snapshot.next(), "Missing recurring material");
    const auto key = QStringLiteral("recurring-schedule/%1/%2/%3").arg(definition.scope, definition.id).arg(entry.pendingAtUtcMs);
    auto launch = createScheduledRun(db, definition.conversationId, key, grant.prompt, grant.route,
        {grant.materialName, snapshot.bytes(1), true, grant.route.endpoint, snapshot.string(0), grant.materialSha256});
    recordRecurringOccurrence(db, entry, launch.admission.runId);
    preserveLegacyBranchFilter(db, grant, launch, approved, entry.pendingAtUtcMs);
    if (grant.admittedRuns + 1 == grant.approvedRuns) clearRecurringGrant(db, definition, QStringLiteral("exhausted"));
    transaction.commit();
    return {Decision::AckThenDispatch, std::move(launch)};
}

QString HistoryStore::createWorkspace(const QString& name)
{
    const auto label = name.trimmed();
    require(!label.isEmpty(), "Workspace requires a name");
    const auto id = newId();
    Statement insert(database_->handle, "INSERT INTO workspaces(id,name) VALUES(?,?)");
    insert.bind(1, id);
    insert.bind(2, label);
    insert.next();
    return id;
}

QVector<HistoryWorkspace> HistoryStore::workspaces() const
{
    Statement query(database_->handle, "SELECT id,name,root_path,root_identity FROM workspaces ORDER BY rowid");
    QVector<HistoryWorkspace> result;
    while (query.next()) result.push_back({query.string(0), query.string(1), query.string(2), query.string(3)});
    return result;
}

bool HistoryStore::workspaceRootMatches(const QString& id, const QString& path, const QString& identity) const
{
    Statement check(database_->handle, "SELECT 1 FROM workspaces WHERE id=? AND root_path=? AND root_identity=?");
    check.bind(1, id);
    check.bind(2, path);
    check.bind(3, identity);
    return check.next();
}

void HistoryStore::changeWorkspaceRoot(const HistoryWorkspace& expected, const QString& path, const QString& identity)
{
    require(path.isEmpty() == identity.isEmpty(), "Incomplete root identity");
    auto* db = database_->handle;
    Transaction transaction(db);
    Statement update(db, "UPDATE workspaces SET root_path=?,root_identity=? WHERE id=? AND root_path=? AND root_identity=?");
    update.bind(1, path);
    update.bind(2, identity);
    update.bind(3, expected.id);
    update.bind(4, expected.rootPath);
    update.bind(5, expected.rootIdentity);
    update.next();
    require(sqlite3_changes(db) == 1, "Workspace or its selected root has changed");
    if (path != expected.rootPath || identity != expected.rootIdentity) {
        revokeWorkspaceGoals(db, std::nullopt, expected.id, true);
        revokeWorkspaceSearchSkills(db, std::nullopt, expected.id);
    }
    transaction.commit();
}

void HistoryStore::renameWorkspace(const QString& id, const QString& name)
{
    const auto label = name.trimmed();
    require(!label.isEmpty(), "Workspace requires a name");
    auto* db = database_->handle;
    Statement update(db, "UPDATE workspaces SET name=? WHERE id=?");
    update.bind(1, label);
    update.bind(2, id);
    update.next();
    require(sqlite3_changes(db) == 1, "Unknown workspace");
}

void HistoryStore::removeWorkspace(const QString& id)
{
    auto* db = database_->handle;
    Transaction transaction(db);
    revokeWorkspaceGoals(db, std::nullopt, id);
    revokeWorkspaceSearchSkills(db, std::nullopt, id);
    Statement remove(db, "DELETE FROM workspaces WHERE id=?");
    remove.bind(1, id);
    remove.next();
    require(sqlite3_changes(db) == 1, "Unknown workspace");
    sealInterruptedTeamRuns(db, false);
    transaction.commit();
}

void HistoryStore::moveConversation(const QString& id, const QString& workspaceId)
{
    auto* db = database_->handle;
    Transaction transaction(db);
    Statement current(db, "SELECT ifnull(workspace,'') FROM conversations WHERE id=?");
    current.bind(1, id);
    require(current.next(), "Unknown conversation");
    if (current.string(0) == workspaceId) {
        transaction.commit();
        return;
    }
    revokeWorkspaceGoals(db, id, {});
    revokeWorkspaceSearchSkills(db, id, {});
    Statement update(db, "UPDATE conversations SET workspace=NULLIF(?, '') WHERE id=?");
    update.bind(1, workspaceId);
    update.bind(2, id);
    update.next();
    require(sqlite3_changes(db) == 1, "Unknown conversation");
    sealInterruptedTeamRuns(db, false);
    transaction.commit();
}

QString HistoryStore::createConversation(const QString& title, const QString& workspaceId)
{
    require(!title.trimmed().isEmpty(), "Conversation requires a title");
    const auto id = newId();
    Statement insert(database_->handle, "INSERT INTO conversations(id,title,workspace) VALUES(?,?,NULLIF(?, ''))");
    insert.bind(1, id);
    insert.bind(2, title);
    insert.bind(3, workspaceId);
    insert.next();
    return id;
}

QVector<HistoryConversation> HistoryStore::conversations() const
{
    return searchConversations({}, false);
}

std::optional<HistoryConversation> HistoryStore::conversation(const QString& id) const
{
    const auto sql = QByteArray(conversationProjection) + " WHERE c.id=?";
    Statement query(database_->handle, sql.constData());
    query.bind(1, id);
    return query.next() ? std::optional<HistoryConversation>{conversationRecord(query)} : std::nullopt;
}

QVector<HistoryConversation> HistoryStore::catalogConversations() const
{
    const auto sql = QByteArray(conversationProjection) + conversationRecentOrder;
    Statement query(database_->handle, sql.constData());
    return readConversationCatalog(query);
}

QVector<HistoryConversation> HistoryStore::searchConversations(const QString& title, bool archived,
                                                               std::optional<QString> workspace) const
{
    const auto sql = QByteArray(conversationProjection) +
        " WHERE c.archived=?1 AND (?2 IS NULL OR ifnull(c.workspace, '')=?2)" + conversationRecentOrder;
    Statement query(database_->handle, sql.constData());
    query.bind(1, qint64(archived));
    bindWorkspaceFilter(query, 2, workspace);
    return readConversationCatalog(query, title.trimmed());
}

QVector<HistorySearchHit> HistoryStore::searchMessages(const QString& literal, bool archived,
                                                      std::optional<QString> workspace,
                                                      const std::function<bool()>& cancelled) const
{
    const auto needle = literal.simplified();
    SearchCancellation cancel(cancelled);
    if (needle.isEmpty() || cancel.requested()) return {};
    auto* db = database_->handle;
    SearchProgress progress(db, cancel);
    try {
        const auto sql = QByteArray(searchProjection) + searchScope + " ORDER BY r.rowid DESC";
        Statement query(db, sql.constData());
        query.bind(1, qint64(archived));
        bindWorkspaceFilter(query, 2, workspace);
        QVector<HistorySearchHit> hits;
        while (hits.size() < searchHitLimit && !cancel.requested() && query.next()) {
            appendSearchHit(hits, query, needle, HistorySearchKind::Prompt);
            if (hits.size() < searchHitLimit) appendSearchHit(hits, query, needle, HistorySearchKind::Answer);
        }
        if (cancel.requested()) return {};
        return hits;
    } catch (const std::runtime_error&) {
        if (cancel.requested()) return {};
        throw;
    }
}

HistoryIndexedSearchResult HistoryStore::searchIndexedMessages(const QString& literal, bool archived,
                                                                std::optional<QString> workspace,
                                                                const std::function<bool()>& cancelled)
{
    const auto needle = literal.simplified();
    SearchCancellation cancel(cancelled);
    if (needle.isEmpty() || cancel.requested()) return {};
    auto phrase = needle.toCaseFolded();
    if (database_->searchIndexFailed || needle.left(6).toUcs4().size() < 3 ||
        phrase.contains(QChar::Null) || !phrase.isValidUtf16())
        return {searchMessages(literal, archived, std::move(workspace), cancelled), false};
    // Quote the entire expression as one literal FTS5 phrase, then bind it.
    phrase.replace('"', QStringLiteral("\"\""));
    phrase.prepend('"');
    phrase.append('"');

    auto* db = database_->handle;
    try {
        if (!database_->searchIndex) database_->searchIndex = std::make_unique<MessageSearchIndex>(db);
        if (!database_->searchIndex->refresh(cancel)) return {};
        SearchProgress progress(db, cancel);
        // Sort only IDs and relevance. Read canonical text after filtering,
        // so the sorter never holds or spills question/answer content.
        const auto candidateSql = QByteArrayLiteral(R"sql(SELECT r.rowid,hit.rowid % 2
            FROM loom_search.message_search(?3) hit JOIN main.runs r ON r.rowid=hit.rowid / 2
            JOIN main.conversations c ON c.id=r.conversation)sql") + searchScope +
            " ORDER BY hit.rank,r.rowid DESC,hit.rowid";
        Statement candidate(db, candidateSql.constData());
        candidate.bind(1, qint64(archived));
        bindWorkspaceFilter(candidate, 2, workspace);
        candidate.bind(3, phrase);
        const auto hitSql = QByteArray(searchProjection) + " WHERE r.rowid=?";
        Statement row(db, hitSql.constData());
        QVector<HistorySearchHit> hits;
        while (hits.size() < searchHitLimit && !cancel.requested() && candidate.next()) {
            row.bind(1, candidate.number(0));
            if (row.next()) appendSearchHit(hits, row, needle,
                candidate.number(1) == 0 ? HistorySearchKind::Prompt : HistorySearchKind::Answer);
            row.reset();
        }
        if (cancel.requested()) return {};
        return {std::move(hits), true};
    } catch (const std::runtime_error&) {
        if (cancel.requested()) return {};
        // Index errors cannot affect canonical history or make search unusable.
        database_->searchIndex.reset();
        database_->searchIndexFailed = true;
        return {searchMessages(literal, archived, std::move(workspace), cancelled), false};
    }
}

void HistoryStore::releaseSearchIndex()
{
    database_->searchIndex.reset();
    database_->searchIndexFailed = false;
}

bool HistoryStore::matchesSearchHit(const HistorySearchHit& hit, const QString& literal, bool archived) const
{
    // Project just the original public message. Newer hits may have changed its rank.
    const auto sql = QByteArray(searchProjection) + searchScope + " AND c.id=?3 AND r.id=?4";
    Statement row(database_->handle, sql.constData());
    row.bind(1, qint64(archived));
    row.bind(2, hit.workspaceId);
    row.bind(3, hit.conversationId);
    row.bind(4, hit.runId);
    const auto needle = literal.simplified();
    if (needle.isEmpty() || hit.snippet.isEmpty() || !row.next() || row.string(1) != hit.title) return false;
    return matchSnippet(row.string(hit.kind == HistorySearchKind::Prompt ? 4 : 5), needle) == hit.snippet;
}

void HistoryStore::renameConversation(const QString& id, const QString& title)
{
    const auto trimmed = title.trimmed();
    require(!trimmed.isEmpty(), "Conversation requires a title");
    auto* db = database_->handle;
    Statement update(db, "UPDATE conversations SET title=? WHERE id=?");
    update.bind(1, trimmed);
    update.bind(2, id);
    update.next();
    require(sqlite3_changes(db) == 1, "Unknown conversation");
}

void HistoryStore::setPinned(const QString& id, bool pinned)
{
    auto* db = database_->handle;
    Statement update(db, "UPDATE conversations SET pinned=? WHERE id=? AND archived=0");
    update.bind(1, qint64(pinned));
    update.bind(2, id);
    update.next();
    require(sqlite3_changes(db) == 1, "Select an active conversation to change its pin");
}

void HistoryStore::setArchived(const QString& id, bool archived)
{
    auto* db = database_->handle;
    Transaction transaction(db);
    Statement update(db, R"sql(UPDATE conversations SET archived=?1,pinned=CASE WHEN ?1 THEN 0 ELSE pinned END
        WHERE id=?2 AND (?1=0 OR NOT EXISTS
        (SELECT 1 FROM runs WHERE conversation=?2 AND status IN ('running','cancelling'))))sql");
    update.bind(1, qint64(archived));
    update.bind(2, id);
    update.next();
    require(sqlite3_changes(db) == 1, "Unknown conversation or a run is still active");
    if (archived) {
        Statement pause(db, "UPDATE conversation_goals SET status='paused',detail='paused' WHERE conversation=? AND status='ready'");
        pause.bind(1, id);
        pause.next();
    }
    sealInterruptedTeamRuns(db, false);
    transaction.commit();
}

void HistoryStore::setPreferredPreset(const QString& id, const QString& presetId)
{
    auto* db = database_->handle;
    Statement update(db, "UPDATE conversations SET preferred_preset=? WHERE id=?");
    update.bind(1, presetId);
    update.bind(2, id);
    update.next();
    require(sqlite3_changes(db) == 1, "Unknown preset preference owner");
}

QString HistoryStore::branchFrom(const QString& completedRunId, const QString& title)
{
    auto* db = database_->handle;
    Transaction transaction(db);
    Statement source(db, R"sql(SELECT r.conversation,r.rowid,c.title,
        CASE WHEN t.preset IN ('workflow-template','team-text') THEN c.preferred_preset ELSE t.preset END,c.workspace FROM runs r
        JOIN conversations c ON c.id=r.conversation JOIN tasks t ON t.id=r.task WHERE r.id=? AND r.status='completed'
        AND (t.preset NOT IN ('plan-review','user-question','workflow-template','team-text') OR r.text<>''))sql");
    source.bind(1, completedRunId);
    require(source.next(), "A branch requires a completed turn");
    const auto sourceId = source.string(0);
    const auto through = source.number(1);
    const auto branchTitle = title.trimmed().isEmpty() ? QStringLiteral("%1 · 分支").arg(source.string(2)) : title.trimmed();
    const auto branch = createConversation(branchTitle, source.string(4));
    Statement lineage(db, "UPDATE conversations SET source_run=?,preferred_preset=? WHERE id=?");
    lineage.bind(1, completedRunId);
    lineage.bind(2, source.string(3));
    lineage.bind(3, branch);
    lineage.next();

    Statement prefix(db, R"sql(SELECT r.id,r.task,t.preset FROM runs r JOIN tasks t ON t.id=r.task
        WHERE r.conversation=? AND r.rowid<=? AND (t.preset<>'plan-review' OR r.status<>'completed' OR r.text<>'')
        AND (t.preset NOT IN ('user-question','workflow-template','team-text') OR (r.status='completed' AND r.text<>''))
        ORDER BY r.rowid)sql");
    prefix.bind(1, sourceId);
    prefix.bind(2, through);
    QHash<QString, QString> copiedTasks;
    while (prefix.next()) {
        const auto sourceRun = prefix.string(0);
        const auto sourceTask = prefix.string(1);
        if (!copiedTasks.contains(sourceTask)) {
            const auto copy = newId();
            Statement task(db, R"sql(INSERT INTO tasks(id,conversation,prompt,provider,model,endpoint,mode,preset)
                SELECT ?,?,prompt,provider,model,endpoint,mode,preset FROM tasks WHERE id=?)sql");
            task.bind(1, copy);
            task.bind(2, branch);
            task.bind(3, sourceTask);
            task.next();
            Statement material(db, R"sql(INSERT INTO materials(task,id,name,content,sha256,allow_send,approved_endpoint)
                SELECT ?,m.id,m.name,m.content,m.sha256,m.allow_send,m.approved_endpoint FROM materials m
                WHERE m.task=? AND NOT EXISTS(SELECT 1 FROM scheduled_workflow_run_authority_v1 s JOIN runs r ON r.id=s.run
                    WHERE r.task=m.task) ORDER BY m.rowid)sql");
            material.bind(1, copy);
            material.bind(2, sourceTask);
            material.next();
            Statement image(db, R"sql(INSERT INTO task_image_snapshots_v1(task,name,content,mime_type,sha256)
                SELECT ?,name,content,mime_type,sha256 FROM task_image_snapshots_v1 WHERE task=?)sql");
            image.bind(1, copy);
            image.bind(2, sourceTask);
            image.next();
            copiedTasks.insert(sourceTask, copy);
        }
        const auto runId = newId();
        Statement run(db, R"sql(INSERT INTO runs(id,task,conversation,attempt,status,text)
            SELECT ?,?,?,?,status,text FROM runs WHERE id=? AND status NOT IN ('running','cancelling'))sql");
        run.bind(1, runId);
        run.bind(2, copiedTasks.value(sourceTask));
        run.bind(3, branch);
        run.bind(4, newId());
        run.bind(5, sourceRun);
        run.next();
        require(sqlite3_changes(db) == 1, "Branch prefix contains unfinished work");
        // Copied approvals describe a settled action on the source Run. Keep
        // that exact identity addressable even after several nested branches.
        storeEvent(db, runId, QStringLiteral("branch_origin"), sourceRun);
        Statement events(db, R"sql(INSERT INTO events(run,update_id,kind,text)
            SELECT ?,update_id,kind,text FROM events WHERE run=?
            AND kind NOT IN ('branch_origin','workspace_search_artifact','goal_control_paused',
                'goal_workspace_search_authority','goal_workspace_search_decision','goal_workspace_search_result',
                'workspace_search_skill_authority','workspace_search_skill_decision')
            AND (NOT ? OR kind NOT IN ('workspace_search_result','approval_requested','decision_allowed','decision_denied'))
            AND (update_id IS NULL OR kind NOT IN ('workspace_review_requested','workspace_review'))
            AND (update_id IS NULL OR update_id<>'llm.decision/workflow-read'
                OR NOT EXISTS(SELECT 1 FROM scheduled_workflow_run_authority_v1 s WHERE s.run=events.run)) ORDER BY seq)sql");
        events.bind(1, runId);
        events.bind(2, sourceRun);
        events.bind(3, qint64(ports::isWorkspaceSearchSkillPreset(prefix.string(2))));
        events.next();
        Statement progress(db, "INSERT INTO checked_plan_steps(run,step) SELECT ?,step FROM checked_plan_steps WHERE run=?");
        progress.bind(1, runId);
        progress.bind(2, sourceRun);
        progress.next();
    }
    transaction.commit();
    return branch;
}

std::optional<QVector<ContextSummaryTurn>> contextTextTurns(const QVector<HistoryTurn>& history,
                                                           const HistorySubmission& input, bool allowAttachedHistoryText,
                                                           bool allowCurrentAttachment)
{
    if (input.mode != "direct" || !localModelRouteValid({input.provider, input.model, input.endpoint}) ||
        input.reviewFiles)
        return {};
    if (input.image || !input.materials.isEmpty()) {
        if (!allowCurrentAttachment || QUrl(input.endpoint).path(QUrl::FullyEncoded) != "/v1/chat/completions")
            return {};
        if (input.image) {
            const auto& image = *input.image;
            if (!input.materials.isEmpty() || !validImageMetadata(image) || !validImageBytes(image) ||
                (!image.sha256.isEmpty() && image.sha256 != digest(image.content)))
                return {};
        } else {
            const auto& material = input.materials.first();
            if (input.materials.size() != 1 || !material.allowModelSend || material.approvedEndpoint != input.endpoint)
                return {};
        }
    }
    QVector<ContextSummaryTurn> turns;
    for (const auto& turn : history) {
        if (turn.status != "completed" || turn.mode == "goal" || turn.presetId == "workflow-template" || turn.presetId == teamTextPreset ||
            ((turn.presetId == "plan-review" || turn.presetId == "user-question") && turn.text.isEmpty())) continue;
        if (turn.mode != "direct" || turn.provider != input.provider || turn.model != input.model ||
            turn.endpoint != input.endpoint ||
            (!allowAttachedHistoryText && (turn.image || !turn.materials.isEmpty())) ||
            turn.prompt.trimmed().isEmpty() || turn.text.trimmed().isEmpty())
            return {};
        turns.append({turn.runId, turn.prompt, turn.text});
    }
    return turns;
}

QByteArray contextCompactionInputDigest(const HistorySubmission& input)
{
    return fingerprint(input);
}

std::optional<HistoryAdmission> HistoryStore::priorSubmission(const HistorySubmission& input) const
{
    auto conversation = input.conversationId;
    if (conversation.isEmpty()) {
        Statement first(database_->handle, "SELECT conversation,initial_workspace FROM first_submissions WHERE request_key=?");
        first.bind(1, input.requestKey);
        if (!first.next()) return {};
        require(first.string(1) == input.workspaceId, "Request key already used in a different workspace");
        conversation = first.string(0);
    }
    return previousAdmission(database_->handle, conversation, input.requestKey, fingerprint(input));
}

HistoryAdmission HistoryStore::submit(const HistorySubmission& input, const std::optional<HistorySummaryUpdate>& summary,
                                      const std::function<bool()>& cancelled)
{
    require(!input.requestKey.isEmpty() && !input.prompt.trimmed().isEmpty(), "Missing request key or prompt");
    require(input.mode != "goal", "Goal rounds require a current conversation goal");
    require(input.presetId != "workflow-template", "Workflow templates require scoped admission");
    require(input.presetId != teamTextPreset, "Team text requires scoped admission");
    require(input.presetId.isEmpty() || input.mode == "agent", "Only Agent tasks select a preset");
    require(ports::isWorkspaceSearchSkillPreset(input.presetId) == input.workspaceSearchSkill.has_value(),
            "Workspace search skills require exact search admission");
    if (input.workspaceSearchSkill) {
        require(input.materials.isEmpty() && !input.image && !input.reviewFiles && !summary &&
                localModelRouteValid({input.provider, input.model, input.endpoint}) &&
                ports::goal_control_detail::validId(input.workspaceSearchSkill->generation),
                "Workspace search skills require current text, a local model, and a valid tool generation");
    }
    if (input.image) {
        const auto& image = *input.image;
        require(input.mode == "direct" && input.materials.isEmpty() &&
                localModelRouteValid({input.provider, input.model, input.endpoint}),
                "Image authorization requires the pinned direct local model and no other attachments");
        require(validImageMetadata(image) && validImageBytes(image) &&
                (image.sha256.isEmpty() || image.sha256 == digest(image.content)), "Invalid image snapshot");
    }
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto hash = fingerprint(input);
    QString conversation = input.conversationId;
    QString fallbackTitle;
    if (conversation.isEmpty()) {
        Statement previous(db, "SELECT conversation,initial_workspace FROM first_submissions WHERE request_key=?");
        previous.bind(1, input.requestKey);
        if (previous.next()) {
            require(previous.string(1) == input.workspaceId, "Request key already used in a different workspace");
            conversation = previous.string(0);
        } else {
            fallbackTitle = conversationTitle(input.prompt);
            conversation = createConversation(fallbackTitle, input.workspaceId);
            Statement link(db, "INSERT INTO first_submissions(request_key,conversation,initial_workspace) VALUES(?,?,?)");
            link.bind(1, input.requestKey);
            link.bind(2, conversation);
            link.bind(3, input.workspaceId);
            link.next();
        }
    }
    QString searchAuthority;
    if (input.workspaceSearchSkill) {
        const auto owner = this->conversation(conversation);
        const auto& scope = input.workspaceSearchSkill->scope;
        const auto historyId = reminderScope();
        require(owner && !owner->archived && validWorkspaceSearchSelection(owner->workspaceId, scope) && !historyId.isEmpty() &&
                workspaceRootMatches(scope.workspaceId, scope.root.path, scope.root.identity), "Workspace search skill scope changed before admission");
        searchAuthority = searchSkillAuthority(*input.workspaceSearchSkill, historyId);
    }
    const auto admitted = submitInConversation(db, input, conversation, hash);
    if (!admitted.replayed && !searchAuthority.isEmpty()) storeEvent(db, admitted.runId, searchSkillAuthorityKind, searchAuthority);
    if (!fallbackTitle.isEmpty() && input.allowAutomaticTitle && input.mode == "direct" &&
        localModelRouteValid({input.provider, input.model, input.endpoint}) &&
        QUrl(input.endpoint).path(QUrl::FullyEncoded) == "/v1/chat/completions") {
        Statement title(db, "INSERT INTO pending_first_turn_titles(conversation,run,fallback) VALUES(?,?,?)");
        title.bind(1, conversation);
        title.bind(2, admitted.runId);
        title.bind(3, fallbackTitle);
        title.next();
    }
    if (!admitted.replayed && summary) {
        const auto& replacement = summary->replacement;
        const bool hasCurrentInputDigest = !summary->currentInputDigest.isEmpty();
        require(!hasCurrentInputDigest || summary->currentInputDigest == hash,
                "The message or attachment changed during automatic context preparation. Please try again.");
        const auto turns = contextTextTurns(this->turns(conversation), input, summary->allowAttachedHistoryText,
                                            hasCurrentInputDigest);
        require(input.conversationId == conversation && replacement.conversationId == conversation &&
                replacement.model == input.model && replacement.endpoint == input.endpoint &&
                activeSummary(conversation) == summary->expected && turns &&
                contextSummaryDigest(conversation, *turns) == summary->contextDigest,
                "The conversation context changed before sending. Please try again.");
        writeSummary(replacement);
    }
    if (!admitted.replayed && !input.presetId.isEmpty()) setPreferredPreset(conversation, input.presetId);
    require(!cancelled || !cancelled(), "The automatic context preparation was cancelled.");
    transaction.commit();
    return admitted;
}

HistoryAdmission HistoryStore::retry(const QString& taskId, const QString& requestKey, const QByteArray& approvedImageSha256)
{
    require(!requestKey.isEmpty(), "Missing retry request key");
    auto* db = database_->handle;
    Transaction transaction(db);
    Statement task(db, R"sql(SELECT t.conversation,i.sha256,t.model,t.endpoint,t.preset FROM tasks t
        LEFT JOIN task_image_snapshots_v1 i ON i.task=t.id WHERE t.id=? AND t.mode<>'goal'
        AND t.preset NOT IN ('workflow-template','team-text'))sql");
    task.bind(1, taskId);
    require(task.next(), "Unknown task");
    require(task.string(4) != ports::platformPreset, "Platform actions require a new submission and fresh approval");
    require(!ports::isWorkspaceSearchSkillPreset(task.string(4)), "Run the selected workspace search skill with a newly confirmed directory");
    const auto conversation = task.string(0);
    const auto storedImageSha256 = task.bytes(1);
    require(storedImageSha256 == approvedImageSha256, "Retry requires approval of the saved image digest");
    if (!approvedImageSha256.isEmpty()) {
        require(imageForRetry(conversation, taskId, task.string(2), task.string(3)).has_value(),
                "The approved image snapshot is unavailable or changed");
    }
    const auto hash = approvedImageSha256.isEmpty() ? QByteArrayLiteral("retry:") + taskId.toUtf8() :
        QByteArrayLiteral("retry-image:") + taskId.toUtf8() + ':' + approvedImageSha256;
    if (const auto known = previousAdmission(db, conversation, requestKey, hash)) return *known;
    const auto admitted = createRun(db, conversation, taskId, requestKey, hash);
    transaction.commit();
    return admitted;
}

std::optional<QByteArray> HistoryStore::materialForPreview(const ports::MaterialReference& ref, bool archived,
                                                           const QString& workspace) const
{
    if (ref.historyId != reminderScope() || ref.runId.isEmpty() || ref.materialId.isEmpty() ||
        !hexDigest(ref.sha256)) return {};
    Statement snapshot(database_->handle, R"sql(SELECT m.content
        FROM runs r JOIN tasks t ON t.id=r.task AND t.conversation=r.conversation
        JOIN conversations c ON c.id=r.conversation JOIN materials m ON m.task=t.id
        WHERE r.id=?1 AND r.conversation=?2 AND c.archived=?3 AND ifnull(c.workspace,'')=?4
        AND m.id=?5 AND m.name=?6 AND m.sha256=?7 AND m.allow_send=1 AND m.approved_endpoint=t.endpoint
        AND typeof(m.content)='blob' AND length(m.content)<=4194304
        AND EXISTS(SELECT 1 FROM events WHERE run=r.id AND kind='reference' AND text=m.id)=?8)sql");
    snapshot.bind(1, ref.runId);
    snapshot.bind(2, ref.sessionId);
    snapshot.bind(3, qint64(archived));
    snapshot.bind(4, workspace);
    snapshot.bind(5, ref.materialId);
    snapshot.bind(6, ref.name);
    snapshot.bind(7, ref.sha256);
    snapshot.bind(8, qint64(ref.cited));
    if (!snapshot.next()) return {};
    const auto content = snapshot.bytes(0);
    if (digest(content) != ref.sha256 || content.contains('\0') ||
        QString::fromUtf8(content).toUtf8() != content) return {};
    return content;
}

std::optional<HistoryImage> HistoryStore::imageForPreview(const QString& conversationId, const QString& runId,
                                                          bool archived, const std::optional<QString>& workspace) const
{
    Statement snapshot(database_->handle, R"sql(SELECT i.name,i.content,i.mime_type,i.sha256
        FROM runs r JOIN tasks t ON t.id=r.task AND t.conversation=r.conversation
        JOIN conversations c ON c.id=r.conversation JOIN task_image_snapshots_v1 i ON i.task=t.id
        WHERE r.id=?1 AND r.conversation=?2 AND c.archived=?3 AND (?4 IS NULL OR ifnull(c.workspace,'')=?4)
        AND typeof(i.content)='blob' AND length(i.content) BETWEEN 1 AND ?5)sql");
    snapshot.bind(1, runId);
    snapshot.bind(2, conversationId);
    snapshot.bind(3, qint64(archived));
    bindWorkspaceFilter(snapshot, 4, workspace);
    snapshot.bind(5, maxModelImageBytes);
    return readImageSnapshot(snapshot);
}

std::optional<HistoryImage> HistoryStore::imageForRetry(const QString& conversationId, const QString& taskId,
                                                        const QString& model, const QString& endpoint) const
{
    if (!localModelRouteValid({QStringLiteral("vllm"), model, endpoint})) return {};
    Statement snapshot(database_->handle, R"sql(SELECT i.name,i.content,i.mime_type,i.sha256
        FROM task_image_snapshots_v1 i JOIN tasks t ON t.id=i.task
        WHERE t.id=? AND t.conversation=? AND t.provider='vllm' AND t.mode='direct' AND t.model=? AND t.endpoint=?)sql");
    snapshot.bind(1, taskId);
    snapshot.bind(2, conversationId);
    snapshot.bind(3, model);
    snapshot.bind(4, endpoint);
    return readImageSnapshot(snapshot);
}

bool HistoryStore::requestCancel(const QString& runId)
{
    auto* db = database_->handle;
    Transaction transaction(db);
    if (!cancelRun(db, runId)) return false;
    transaction.commit();
    return true;
}

bool HistoryStore::recordWorkspaceSearchSkillDecision(const HistoryAdmission& admission, const ports::WorkspaceSearchScope& scope,
                                                       const QString& selectedPreset, const QString& action, bool allow,
                                                       const QString& displayedSummary)
{
    if (!ports::isWorkspaceSearchSkillPreset(selectedPreset) || !ports::goal_control_detail::validId(action) || displayedSummary.trimmed().isEmpty() ||
        displayedSummary.size() > 8192 || displayedSummary.contains(QChar::Null) || !displayedSummary.isValidUtf16()) return false;
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto run = searchSkillRun(db, admission.runId);
    if (!run || run->archived || run->status != "running" || admission.taskId != run->taskId || admission.attemptId != run->attemptId ||
        admission.conversationId != run->conversationId || selectedPreset != run->preset) return false;
    const auto currentScope = searchSkillScope(db, admission.runId, *run, reminderScope());
    const auto scopeDigest = ports::workspaceSearchScopeDigest(scope);
    if (!currentScope || ports::workspaceSearchScopeDigest(*currentScope) != scopeDigest ||
        ownedEventText(db, admission.runId, searchSkillDecisionKind)) return false;

    Statement visible(db, R"sql(INSERT INTO events(run,update_id,kind,text) VALUES(?,?,?,?)
        ON CONFLICT(run,update_id) DO NOTHING)sql");
    visible.bind(1, admission.runId);
    visible.bind(2, QStringLiteral("llm.decision/") + action);
    visible.bind(3, allow ? QStringLiteral("decision_allowed") : QStringLiteral("decision_denied"));
    visible.bind(4, displayedSummary);
    visible.next();
    if (sqlite3_changes(db) != 1) return false;
    const QJsonObject decision{{"version", 1}, {"allow", allow}, {"action_id", action}, {"scope_sha256", QString::fromLatin1(scopeDigest)}};
    storeEvent(db, admission.runId, searchSkillDecisionKind, QString::fromUtf8(QJsonDocument(decision).toJson(QJsonDocument::Compact)));
    transaction.commit();
    return true;
}

namespace {
bool validModelUsage(const ModelUsage& usage)
{
    return usage.completedCalls >= 0 && usage.reportedCalls >= 0 && usage.reportedCalls <= usage.completedCalls &&
           usage.inputTokens >= 0 && usage.outputTokens >= 0 && usage.totalTokens >= usage.inputTokens &&
           usage.totalTokens - usage.inputTokens == usage.outputTokens &&
           (usage.reportedCalls > 0 || usage.totalTokens == 0);
}

ModelUsage accumulatedUsage(sqlite3* db, const QString& run, const ModelUsage& additional = {})
{
    require(validModelUsage(additional), "Invalid model usage totals");
    Statement prior(db, "SELECT calls,reported,input_tokens,output_tokens,total_tokens FROM run_usage WHERE run=?");
    prior.bind(1, run);
    if (!prior.next()) return additional;
    const auto add = [&](int column, qint64 amount) {
        const auto saved = prior.number(column);
        require(saved >= 0 && saved <= std::numeric_limits<qint64>::max() - amount, "Invalid accumulated model usage");
        return saved + amount;
    };
    const ModelUsage usage{{add(2, additional.inputTokens), add(3, additional.outputTokens), add(4, additional.totalTokens)},
        add(0, additional.completedCalls), add(1, additional.reportedCalls)};
    require(validModelUsage(usage), "Invalid accumulated model usage");
    return usage;
}

void writeRunUsage(sqlite3* db, const QString& run, const ModelUsage& usage, bool publish)
{
    require(validModelUsage(usage), "Invalid model usage totals");
    if (!usage.completedCalls) return;
    Statement statement(db, R"sql(INSERT INTO run_usage(run,calls,reported,input_tokens,output_tokens,total_tokens)
        VALUES(?,?,?,?,?,?) ON CONFLICT(run) DO UPDATE SET calls=excluded.calls,reported=excluded.reported,
        input_tokens=excluded.input_tokens,output_tokens=excluded.output_tokens,total_tokens=excluded.total_tokens)sql");
    statement.bind(1, run);
    statement.bind(2, usage.completedCalls);
    statement.bind(3, usage.reportedCalls);
    statement.bind(4, usage.inputTokens);
    statement.bind(5, usage.outputTokens);
    statement.bind(6, usage.totalTokens);
    statement.next();
    if (publish) {
        const QJsonObject summary{{"completedCalls", usage.completedCalls}, {"reportedCalls", usage.reportedCalls},
                                  {"inputTokens", usage.inputTokens}, {"outputTokens", usage.outputTokens},
                                  {"totalTokens", usage.totalTokens}};
        storeEvent(db, run, QStringLiteral("model_usage"), QString::fromUtf8(QJsonDocument(summary).toJson(QJsonDocument::Compact)));
    }
}

using TeamRole = ports::TeamTextRole;
using TeamStatus = ports::TeamTextRoleStatus;
using TeamError = ports::TeamTextRoleError;

constexpr std::array<TeamRole, 2> teamRoles{TeamRole::Reviewer, TeamRole::Summarizer};

QString teamStopStatus(HistoryTeamStop stop)
{
    switch (stop) {
    case HistoryTeamStop::Cancelled: return QStringLiteral("cancelled");
    case HistoryTeamStop::Interrupted: return QStringLiteral("interrupted");
    }
    return {};
}

QString teamStatus(TeamStatus status)
{
    switch (status) {
    case TeamStatus::Completed: return QStringLiteral("completed");
    case TeamStatus::Failed: return QStringLiteral("failed");
    case TeamStatus::Cancelled: return QStringLiteral("cancelled");
    }
    return {};
}

QString teamError(TeamError error)
{
    switch (error) {
    case TeamError::None: return {};
    case TeamError::Refused: return QStringLiteral("refused");
    case TeamError::Unavailable: return QStringLiteral("unavailable");
    case TeamError::ModelFailed: return QStringLiteral("model_failed");
    case TeamError::InvalidReply: return QStringLiteral("invalid_reply");
    }
    return {};
}

bool validTeamOutcome(const ports::TeamTextRoleResult& outcome)
{
    if (!ports::validTeamTextChild(outcome.child)) return false;
    switch (outcome.status) {
    case TeamStatus::Completed:
        return outcome.error == TeamError::None &&
            ports::validTeamTextModelReply(outcome.child, {outcome.child, outcome.text});
    case TeamStatus::Failed: return !teamError(outcome.error).isEmpty() && outcome.text.isEmpty();
    case TeamStatus::Cancelled: return outcome.error == TeamError::None && outcome.text.isEmpty();
    }
    return false;
}

struct StoredTeamRun {
    ports::TeamTextIdentity identity;
    QString attempt, publicStatus, workspace, prompt, model;
    bool finalized, revoked, archived;
    std::optional<HistoryTeamStop> stop;
};

ports::TeamTextIdentity teamIdentityFromRow(const Statement& row)
{
    return {{row.string(0), row.string(1), row.string(2), row.string(3), row.string(4)},
        row.string(5), row.string(6), row.bytes(7), row.bytes(8)};
}

std::optional<StoredTeamRun> readTeamRun(sqlite3* db, const QString& run)
{
    Statement row(db, R"sql(SELECT x.history_id,r.conversation,x.workspace,r.task,r.id,x.definition,x.summary_token,
        x.input_digest,x.binding_digest,r.attempt,r.status,x.finalized,x.revoked,c.archived,ifnull(c.workspace,''),
        t.prompt,t.provider,t.model,t.endpoint,ifnull(s.reason,'')
        FROM team_text_runs_v1 x JOIN runs r ON r.id=x.run JOIN tasks t ON t.id=r.task AND t.conversation=r.conversation
        JOIN conversations c ON c.id=r.conversation LEFT JOIN team_text_stops_v1 s ON s.run=x.run
        WHERE x.run=? AND t.mode='agent' AND t.preset='team-text')sql");
    row.bind(1, run);
    if (!row.next()) return {};
    auto identity = teamIdentityFromRow(row);
    const auto prompt = row.string(15);
    const auto model = row.string(17);
    if (!ports::validTeamTextIdentity(identity) || ports::teamTextInputDigest(prompt) != identity.inputSha256 ||
        ports::teamTextModelBindingDigest(identity, row.string(16), model, row.string(18)) != identity.modelBindingSha256)
        return {};
    std::optional<HistoryTeamStop> stop;
    const auto reason = row.string(19);
    if (reason == "cancelled") stop = HistoryTeamStop::Cancelled;
    else if (reason == "interrupted") stop = HistoryTeamStop::Interrupted;
    else if (!reason.isEmpty()) return {};
    return StoredTeamRun{std::move(identity), row.string(9), row.string(10), row.string(14), prompt, model,
        row.number(11) != 0, row.number(12) != 0, row.number(13) != 0, stop};
}

bool ownsTeamRun(const StoredTeamRun& saved, const ports::TeamTextIdentity& expected, const QString& history)
{
    return !saved.finalized && expected.owner.historyId == history && ports::sameTeamTextIdentity(saved.identity, expected);
}

bool liveTeamScope(const StoredTeamRun& saved)
{
    return !saved.revoked && !saved.archived && saved.workspace == saved.identity.owner.workspaceId;
}

bool matchesTeamReadScope(const StoredTeamRun& saved, const QString& history, const QString& conversation,
                          bool archived, const QString& workspace)
{
    const auto& owner = saved.identity.owner;
    return owner.historyId == history && owner.conversationId == conversation && owner.workspaceId == workspace &&
        saved.workspace == workspace && saved.archived == archived;
}

bool sealedTeamRun(const StoredTeamRun& saved)
{
    return saved.finalized && (saved.publicStatus == "completed" || saved.publicStatus == "failed" ||
        saved.publicStatus == "cancelled" || saved.publicStatus == "interrupted");
}

struct StoredTeamRole {
    QString child, status, error, text;
};

using TeamRoles = std::array<StoredTeamRole, 2>;

bool settledTeamRole(const StoredTeamRole& role)
{
    return role.status != "pending" && role.status != "reserved";
}

QByteArray teamRoleOutcomeDigest(const StoredTeamRole& role)
{
    return digest(QJsonDocument(QJsonArray{QStringLiteral("loom.ai.team-text-role-outcome/v1"), role.child,
        role.status, role.error, role.text}).toJson(QJsonDocument::Compact));
}

std::optional<StoredTeamRole> readStoredTeamRole(const Statement& row, const ports::TeamTextIdentity& identity,
                                                 TeamRole expectedRole)
{
    if (row.string(0) != ports::teamTextRoleId(expectedRole) ||
        row.string(1) != ports::teamTextChildId(identity, expectedRole)) return {};
    StoredTeamRole role{row.string(1), row.string(2), row.string(3), row.string(4)};
    const auto savedDigest = row.bytes(5);
    if (settledTeamRole(role) ? savedDigest != teamRoleOutcomeDigest(role) : !savedDigest.isEmpty()) return {};
    return role;
}

std::optional<TeamRoles> readTeamRoles(sqlite3* db, const ports::TeamTextIdentity& identity)
{
    Statement list(db, R"sql(SELECT role,child,status,error,text,outcome_digest FROM team_text_roles_v1
        WHERE run=? ORDER BY CASE role WHEN 'reviewer' THEN 0 ELSE 1 END)sql");
    list.bind(1, identity.owner.runId);
    TeamRoles result;
    for (std::size_t i = 0; i < teamRoles.size(); ++i) {
        if (!list.next()) return {};
        auto role = readStoredTeamRole(list, identity, teamRoles[i]);
        if (!role) return {};
        result[i] = std::move(*role);
    }
    return result;
}

bool saveTeamRole(sqlite3* db, const QString& run, TeamRole role, const QString& previous, const StoredTeamRole& value)
{
    Statement save(db, R"sql(UPDATE team_text_roles_v1 SET status=?,error=?,text=?,outcome_digest=?
        WHERE run=? AND role=? AND child=? AND status=?)sql");
    save.bind(1, value.status);
    save.bind(2, value.error);
    save.bind(3, value.text);
    save.bind(4, teamRoleOutcomeDigest(value));
    save.bind(5, run);
    save.bind(6, ports::teamTextRoleId(role));
    save.bind(7, value.child);
    save.bind(8, previous);
    save.next();
    return sqlite3_changes(db) == 1;
}

QString teamRoleReport(const StoredTeamRole& role)
{
    if (role.status == "completed") return role.text;
    if (role.status == "cancelled") return QStringLiteral("已取消。");
    if (role.status == "interrupted") return QStringLiteral("已中断。");
    if (role.error == "refused") return QStringLiteral("模型拒绝了本次请求。");
    if (role.error == "unavailable") return QStringLiteral("模型服务不可用。");
    if (role.error == "invalid_reply") return QStringLiteral("模型回复未通过核验。");
    return QStringLiteral("模型调用失败。");
}

bool closeTeamRun(sqlite3* db, const StoredTeamRun& saved, const TeamRoles& roles, bool revoke)
{
    const bool completed = std::any_of(roles.cbegin(), roles.cend(), [](const auto& role) { return role.status == "completed"; });
    const bool cancelled = std::all_of(roles.cbegin(), roles.cend(), [](const auto& role) { return role.status == "cancelled"; });
    const bool interrupted = std::any_of(roles.cbegin(), roles.cend(), [](const auto& role) { return role.status == "interrupted"; });
    auto status = QStringLiteral("failed");
    if (completed) status = QStringLiteral("completed");
    else if (saved.stop) status = teamStopStatus(*saved.stop);
    else if (cancelled) status = QStringLiteral("cancelled");
    else if (interrupted) status = QStringLiteral("interrupted");
    const auto report = QStringLiteral("## 审阅\n\n%1\n\n## 摘要\n\n%2").arg(teamRoleReport(roles[0]), teamRoleReport(roles[1]));
    const auto& run = saved.identity.owner.runId;
    Statement finish(db, R"sql(UPDATE runs SET status=?,text=? WHERE id=? AND attempt=?
        AND status IN ('running','cancelling','interrupted'))sql");
    finish.bind(1, status);
    finish.bind(2, report);
    finish.bind(3, run);
    finish.bind(4, saved.attempt);
    finish.next();
    if (sqlite3_changes(db) != 1) return false;
    Statement seal(db, "UPDATE team_text_runs_v1 SET finalized=1, revoked=revoked OR ? WHERE run=? AND finalized=0");
    seal.bind(1, qint64(revoke));
    seal.bind(2, run);
    seal.next();
    if (sqlite3_changes(db) != 1) return false;
    writeRunUsage(db, run, accumulatedUsage(db, run), true);
    if (saved.publicStatus == "interrupted" && status == "interrupted") {
        Statement existing(db, "SELECT 1 FROM events WHERE run=? AND update_id IS NULL AND kind='interrupted' LIMIT 1");
        existing.bind(1, run);
        if (existing.next()) return true;
    }
    storeEvent(db, run, status, report);
    return true;
}

bool interruptStoredTeamRun(sqlite3* db, const StoredTeamRun& saved, TeamRoles roles)
{
    const auto stop = saved.stop.value_or(HistoryTeamStop::Interrupted);
    for (std::size_t i = 0; i < teamRoles.size(); ++i) {
        auto& role = roles[i];
        // A retiring provider can acknowledge worker cancellation before
        // Session records the parent stop. The first explicit reason wins.
        const bool retired = saved.stop == HistoryTeamStop::Interrupted && role.status == "cancelled";
        if (settledTeamRole(role) && !retired) continue;
        const auto previous = role.status;
        role.status = teamStopStatus(stop);
        if (!saveTeamRole(db, saved.identity.owner.runId, teamRoles[i], previous, role)) return false;
    }
    return closeTeamRun(db, saved, roles, true);
}

void sealInterruptedTeamRuns(sqlite3* db, bool startup)
{
    Statement pending(db, R"sql(SELECT x.run FROM team_text_runs_v1 x JOIN runs r ON r.id=x.run
        WHERE x.finalized=0 AND (? OR x.revoked=1) AND r.status IN ('running','cancelling','interrupted'))sql");
    pending.bind(1, qint64(startup));
    QStringList runs;
    while (pending.next()) runs.append(pending.string(0));
    for (const auto& run : runs) {
        const auto saved = readTeamRun(db, run);
        const auto roles = saved ? readTeamRoles(db, saved->identity) : std::nullopt;
        if (saved && roles) {
            require(interruptStoredTeamRun(db, *saved, *roles), "Could not seal interrupted team text Run");
        } else {
            // An incomplete or corrupt private ledger cannot publish a role result.
            Statement quarantine(db, "UPDATE team_text_runs_v1 SET finalized=1,revoked=1 WHERE run=?");
            quarantine.bind(1, run);
            quarantine.next();
            const auto status = teamStopStatus(saved && saved->stop ? *saved->stop : HistoryTeamStop::Interrupted);
            Statement interrupt(db, R"sql(UPDATE runs SET status=?1,text='' WHERE id=?2 AND status<>?1
                AND status IN ('running','cancelling','interrupted'))sql");
            interrupt.bind(1, status);
            interrupt.bind(2, run);
            interrupt.next();
            if (sqlite3_changes(db) == 1) storeEvent(db, run, status, {});
        }
    }
}

bool finishRun(sqlite3* db, bool goalRound, const QString& runId, const QString& attemptId, HistoryOutcome outcome,
               const QString& text, const QStringList& references, const ModelUsage& usage, const QString& reviewMetadata,
               const QString& searchMetadata = {}, bool planReviewPreparation = false, bool userQuestion = false)
{
    const bool cancelled = outcome == HistoryOutcome::Cancelled;
    const auto status = cancelled ? QStringLiteral("cancelled") :
                        outcome == HistoryOutcome::Completed ? QStringLiteral("completed") : QStringLiteral("failed");
    Statement update(db, "UPDATE runs SET status=?1,text=?2 WHERE id=?3 AND attempt=?4"
                         " AND (status='running' OR (status='cancelling' AND ?5))"
                         " AND ((SELECT mode FROM tasks WHERE id=runs.task)='goal')=?6"
                         " AND (SELECT preset FROM tasks WHERE id=runs.task) NOT IN ('workflow-template','team-text')"
                         " AND (?1<>'completed' OR ((SELECT preset FROM tasks WHERE id=runs.task)='plan-review')=?7)"
                         " AND (?8 OR (NOT EXISTS(SELECT 1 FROM user_question_runs_v1 q WHERE q.run=runs.id)"
                         " AND (?1<>'completed' OR (SELECT preset FROM tasks WHERE id=runs.task)<>'user-question')))");
    update.bind(1, status);
    update.bind(2, text);
    update.bind(3, runId);
    update.bind(4, attemptId);
    update.bind(5, qint64(cancelled));
    update.bind(6, qint64(goalRound));
    update.bind(7, qint64(planReviewPreparation));
    update.bind(8, qint64(userQuestion));
    update.next();
    if (sqlite3_changes(db) == 0) return false;
    Statement review(db, "SELECT 1 FROM events WHERE run=? AND update_id IS NULL AND kind='workspace_review_requested'");
    review.bind(1, runId);
    if (review.next()) {
        const auto unavailable = QStringLiteral(R"({"files":[],"state":"unavailable"})");
        const auto data = reviewMetadata.isEmpty() ? unavailable : compactWorkspaceReviewMetadata(reviewMetadata);
        require(!data.isEmpty(), "Invalid workspace review metadata");
        require(outcome == HistoryOutcome::Completed || data == unavailable,
                "An unfinished review cannot carry observed file changes");
        storeEvent(db, runId, QStringLiteral("workspace_review"), data);
    } else require(reviewMetadata.isEmpty(), "Workspace review was not requested for this attempt");
    if (!searchMetadata.isEmpty()) {
        Statement search(db, "SELECT t.preset FROM tasks t JOIN runs r ON r.task=t.id WHERE r.id=?");
        search.bind(1, runId);
        require(outcome == HistoryOutcome::Completed && search.next() &&
                (search.string(0) == ports::workspaceSearchPreset || ports::isWorkspaceSearchSkillPreset(search.string(0))) &&
                searchMetadata.toUtf8().size() <= 16384,
                "Workspace search metadata requires a completed search run");
        storeEvent(db, runId, QStringLiteral("workspace_search_result"), searchMetadata);
    }
    writeRunUsage(db, runId, usage, true);
    require(outcome == HistoryOutcome::Completed || references.isEmpty(), "Only a completed report carries references");
    QSet<QString> recorded;
    for (const auto& id : references) {
        if (recorded.contains(id)) continue;
        Statement allowed(db, "SELECT 1 FROM materials m JOIN runs r ON r.task=m.task WHERE r.id=? AND m.id=?");
        allowed.bind(1, runId);
        allowed.bind(2, id);
        require(allowed.next(), "Report references a material outside this task");
        storeEvent(db, runId, QStringLiteral("reference"), id);
        recorded.insert(id);
    }
    storeEvent(db, runId, status, text);
    return true;
}

void revokeWorkspaceGoals(sqlite3* db, const std::optional<QString>& conversationId, const QString& workspaceId, bool searchOnly)
{
    Statement runs(db, R"sql(SELECT r.id,r.attempt FROM runs r JOIN goal_rounds g ON g.run=r.id
        JOIN conversations c ON c.id=r.conversation
        WHERE (c.id=?1 OR (?1 IS NULL AND c.workspace=?2)) AND r.status IN ('running','cancelling')
            AND (NOT ?3 OR EXISTS(SELECT 1 FROM events authority WHERE authority.run=r.id
                AND authority.kind='goal_workspace_search_authority' AND authority.update_id IS NULL)))sql");
    if (conversationId) runs.bind(1, *conversationId);
    else runs.bindNull(1);
    runs.bind(2, workspaceId);
    runs.bind(3, qint64(searchOnly));
    QVector<std::pair<QString, QString>> activeRuns;
    while (runs.next()) activeRuns.push_back({runs.string(0), runs.string(1)});
    for (const auto& [runId, attemptId] : activeRuns) {
        cancelRun(db, runId);
        require(finishRun(db, true, runId, attemptId, HistoryOutcome::Cancelled, {}, {}, {}, {}),
                "Could not revoke a goal round when its workspace changed");
    }

    Statement pause(db, R"sql(UPDATE conversation_goals SET status='paused',detail='scope_changed',active_run=NULL
        WHERE status IN ('ready','running') AND conversation IN
        (SELECT id FROM conversations WHERE id=?1 OR (?1 IS NULL AND workspace=?2))
        AND (NOT ?3 OR EXISTS(SELECT 1 FROM goal_rounds g JOIN events authority ON authority.run=g.run
            WHERE g.goal=conversation_goals.id AND g.revision=conversation_goals.revision AND g.ordinal=conversation_goals.admitted_rounds
                AND authority.kind='goal_workspace_search_authority' AND authority.update_id IS NULL)))sql");
    if (conversationId) pause.bind(1, *conversationId);
    else pause.bindNull(1);
    pause.bind(2, workspaceId);
    pause.bind(3, qint64(searchOnly));
    pause.next();
}

void revokeWorkspaceSearchSkills(sqlite3* db, const std::optional<QString>& conversationId, const QString& workspaceId)
{
    Statement runs(db, R"sql(SELECT r.id,r.attempt FROM runs r JOIN conversations c ON c.id=r.conversation
        WHERE (c.id=?1 OR (?1 IS NULL AND c.workspace=?2)) AND r.status IN ('running','cancelling')
            AND EXISTS(SELECT 1 FROM events authority WHERE authority.run=r.id
                AND authority.kind='workspace_search_skill_authority' AND authority.update_id IS NULL))sql");
    if (conversationId) runs.bind(1, *conversationId);
    else runs.bindNull(1);
    runs.bind(2, workspaceId);
    QVector<std::pair<QString, QString>> active;
    while (runs.next()) active.push_back({runs.string(0), runs.string(1)});
    for (const auto& [runId, attemptId] : active) {
        cancelRun(db, runId);
        require(finishRun(db, false, runId, attemptId, HistoryOutcome::Cancelled, {}, {}, {}, {}),
                "Could not revoke a workspace search skill when its scope changed");
    }
}

std::optional<HistoryPlanReview> readPlanReview(sqlite3* db, const QString& history, const QString& conversation,
    bool archived, const QString& workspace, const std::optional<QString>& runId = {})
{
    if (history.isEmpty() || conversation.isEmpty()) return {};
    Statement query(db, R"sql(SELECT r.id,p.state,p.choice,p.digest,
        CASE WHEN length(p.draft) BETWEEN 1 AND 16384 THEN p.draft END
        FROM runs r JOIN tasks t ON t.id=r.task AND t.conversation=r.conversation
        JOIN conversations c ON c.id=r.conversation JOIN plan_reviews_v1 p ON p.run=r.id
        WHERE c.id=?1 AND c.archived=?2 AND ifnull(c.workspace,'')=?3 AND p.workspace=?3 AND p.history_id=?4
          AND (?5 IS NULL OR p.run=?5) AND r.status='completed' AND t.mode='agent' AND t.preset='plan-review'
          AND NOT EXISTS(SELECT 1 FROM events origin WHERE origin.run=r.id AND origin.kind='branch_origin' AND origin.update_id IS NULL)
        ORDER BY r.rowid DESC LIMIT 1)sql");
    query.bind(1, conversation);
    query.bind(2, qint64(archived));
    query.bind(3, workspace);
    query.bind(4, history);
    if (runId) query.bind(5, *runId);
    else query.bindNull(5);
    if (!query.next()) return {};

    using State = HistoryPlanReviewState;
    using Choice = ports::PlanReviewChoice;
    static const QHash<QString, State> states{{"pending", State::Pending}, {"decided", State::Decided},
        {"approved", State::Approved}, {"rejected", State::Rejected}, {"expired", State::Expired}};
    const auto state = states.constFind(query.string(1));
    if (state == states.cend()) return {};
    const auto choiceText = query.string(2);
    const auto choice = choiceText == "approve" ? Choice::Approve : choiceText == "reject" ? Choice::Reject : Choice::Unspecified;
    const auto encoded = query.bytes(4);
    const auto document = QJsonDocument::fromJson(encoded);
    if (!document.isArray() || document.toJson(QJsonDocument::Compact) != encoded) return {};

    HistoryPlanReview result{{{history, conversation, workspace, query.string(0)}, {}}, query.bytes(3), *state, choice};
    for (const auto& value : document.array()) result.draft.plan.steps.append({value.toString()});
    const auto expected = ports::planReviewDigest(result.draft);
    if (expected.isEmpty() || result.digest != expected) return {};
    return result;
}

constexpr int maxQuestionSequences = 15;
constexpr int maxQuestionBytes = 512 * 1024;
constexpr int maxQuestionBaselineBytes = 8 * 1024 * 1024;
using QuestionState = HistoryUserQuestionState;

bool validQuestionBaseline(const QJsonArray& baseline)
{
    if (baseline.isEmpty()) return false;
    for (const auto& entry : baseline) {
        const auto message = entry.toObject();
        const auto role = message.value("role").toString();
        const auto content = message.value("content");
        if (message.size() != 2 || (role != "user" && role != "assistant") ||
            !content.isString() || !content.toString().isValidUtf16()) return false;
    }
    return baseline.last().toObject().value("role").toString() == "user" &&
        !baseline.last().toObject().value("content").toString().trimmed().isEmpty();
}

QByteArray questionBaselineDigest(const ports::UserQuestionScope& scope, const QString& provider, const QString& model,
                                  const QString& endpoint, const QJsonArray& baseline)
{
    return digest(QJsonDocument(QJsonArray{QStringLiteral("loom.ai.question-baseline/v1"),
        scope.historyId, scope.conversationId, scope.workspaceId, scope.runId, provider, model, endpoint, baseline})
                      .toJson(QJsonDocument::Compact));
}

QByteArray encodeQuestionBatch(const ports::UserQuestionBatch& batch)
{
    QJsonArray questions;
    for (const auto& question : batch.questions) {
        QJsonArray options;
        for (const auto& option : question.options)
            options.append(QJsonArray{option.id, option.label, option.description, option.recommended});
        questions.append(QJsonArray{question.id, question.prompt, question.header, question.multiSelect, options});
    }
    return QJsonDocument(questions).toJson(QJsonDocument::Compact);
}

QByteArray encodeQuestionSubmission(const ports::UserQuestionSubmission& submission)
{
    QJsonArray answers;
    for (const auto& answer : submission.answers)
        answers.append(QJsonArray{answer.questionId, QJsonArray::fromStringList(answer.optionIds), answer.customText, answer.skipped});
    return QJsonDocument(answers).toJson(QJsonDocument::Compact);
}

bool validQuestionWire(const ports::UserQuestionBatch& batch, const HistoryUserQuestionWire& wire)
{
    const auto function = wire.toolCall.value("function").toObject();
    return wire.assistantText.isValidUtf16() && wire.assistantText.toUtf8().size() <= maxQuestionBytes &&
        wire.toolCall.value("id").toString() == batch.modelCallId && wire.toolCall.value("type").toString() == "function" &&
        function.value("name").toString() == QLatin1String(ports::userQuestionToolName) &&
        function.value("arguments").isString();
}

QByteArray questionWireDigest(const QByteArray& batchDigest, const HistoryUserQuestionWire& wire)
{
    return digest(QJsonDocument(QJsonArray{QStringLiteral("loom.ai.question-wire/v1"),
        QString::fromLatin1(batchDigest), wire.assistantText, wire.toolCall}).toJson(QJsonDocument::Compact));
}

std::optional<HistoryUserQuestionExchange> readQuestionExchange(const Statement& row, const ports::UserQuestionScope& scope)
{
    const auto sequence = row.number(0);
    if (sequence < 1 || sequence > maxQuestionSequences) return {};
    HistoryUserQuestionExchange result{{scope, int(sequence), row.string(1), {}},
        {row.string(4), QJsonDocument::fromJson(row.bytes(5)).object()}, {}};
    const auto encodedBatch = row.bytes(2);
    for (const auto& item : QJsonDocument::fromJson(encodedBatch).array()) {
        const auto fields = item.toArray();
        if (fields.size() != 5) return {};
        ports::UserQuestion question{fields.at(0).toString(), fields.at(1).toString(), fields.at(2).toString(),
            {}, fields.at(3).toBool()};
        for (const auto& entry : fields.at(4).toArray()) {
            const auto option = entry.toArray();
            if (option.size() != 4) return {};
            question.options.append({option.at(0).toString(), option.at(1).toString(), option.at(2).toString(),
                                    option.at(3).toBool()});
        }
        result.batch.questions.append(std::move(question));
    }
    const auto batchDigest = ports::userQuestionDigest(result.batch);
    if (batchDigest.isEmpty() || batchDigest != row.bytes(3) || encodeQuestionBatch(result.batch) != encodedBatch ||
        !validQuestionWire(result.batch, result.wire) ||
        QJsonDocument(result.wire.toolCall).toJson(QJsonDocument::Compact) != row.bytes(5) ||
        questionWireDigest(batchDigest, result.wire) != row.bytes(8)) return {};

    const auto encodedAnswer = row.bytes(6);
    if (!encodedAnswer.isEmpty()) {
        ports::UserQuestionSubmission submission{batchDigest, {}};
        for (const auto& item : QJsonDocument::fromJson(encodedAnswer).array()) {
            const auto fields = item.toArray();
            if (fields.size() != 4) return {};
            QStringList choices;
            for (const auto& id : fields.at(1).toArray()) choices.append(id.toString());
            submission.answers.append({fields.at(0).toString(), std::move(choices),
                                       fields.at(2).toString(), fields.at(3).toBool()});
        }
        const auto answerDigest = ports::userQuestionSubmissionDigest(result.batch, submission);
        if (answerDigest.isEmpty() || answerDigest != row.bytes(7) || encodeQuestionSubmission(submission) != encodedAnswer)
            return {};
        result.submission = std::move(submission);
    } else if (!row.bytes(7).isEmpty()) return {};
    return result;
}

std::optional<HistoryUserQuestion> readQuestionRecord(sqlite3* db, const Statement& row, const QString& history,
                                                     const QString& conversation, const QString& workspace)
{
    static const QHash<QString, QuestionState> states{{"pending", QuestionState::Pending}, {"answered", QuestionState::Answered},
        {"running", QuestionState::Running}, {"completed", QuestionState::Completed}, {"cancelled", QuestionState::Cancelled},
        {"failed", QuestionState::Failed}, {"interrupted", QuestionState::Interrupted}, {"expired", QuestionState::Expired}};
    const auto state = states.constFind(row.string(6));
    if (state == states.cend()) return {};
    const auto baseline = QJsonDocument::fromJson(row.bytes(7)).array();
    if (!validQuestionBaseline(baseline) || QJsonDocument(baseline).toJson(QJsonDocument::Compact) != row.bytes(7) ||
        baseline.last().toObject().value("content").toString() != row.string(8)) return {};
    const auto status = row.string(9);
    const bool waiting = *state == QuestionState::Pending || *state == QuestionState::Answered;
    if ((waiting && status != "awaiting_input") ||
        (*state == QuestionState::Running && status != "running" && status != "cancelling") ||
        ((*state == QuestionState::Expired || *state == QuestionState::Interrupted) && status != "interrupted") ||
        (*state == QuestionState::Completed && status != "completed") ||
        (*state == QuestionState::Cancelled && status != "cancelled") ||
        (*state == QuestionState::Failed && status != "failed")) return {};

    const auto run = row.string(0);
    HistoryUserQuestion result{{history, conversation, workspace, run},
        {row.string(1), run, row.string(2), false, conversation, row.string(10)}, row.string(3), row.string(4), row.string(5),
        baseline, {}, *state};
    if (!ports::validUserQuestionScope(result.scope) ||
        questionBaselineDigest(result.scope, result.provider, result.model, result.endpoint, baseline) != row.bytes(11)) return {};
    Statement exchanges(db, R"sql(SELECT sequence,call_id,questions,batch_digest,assistant_text,tool_call,submission,submission_digest,wire_digest
        FROM user_question_batches_v1 WHERE run=? ORDER BY sequence)sql");
    exchanges.bind(1, run);
    while (exchanges.next()) {
        if (exchanges.number(0) != result.exchanges.size() + 1 ||
            (!result.exchanges.isEmpty() && !result.exchanges.last().submission)) return {};
        auto entry = readQuestionExchange(exchanges, result.scope);
        if (!entry) return {};
        result.exchanges.append(std::move(*entry));
    }
    if (waiting && (result.exchanges.isEmpty() ||
        (result.exchanges.last().submission.has_value() != (*state == QuestionState::Answered)))) return {};
    if ((*state == QuestionState::Running || *state == QuestionState::Completed) &&
        !result.exchanges.isEmpty() && !result.exchanges.last().submission) return {};
    return result;
}

QVector<HistoryUserQuestion> readUserQuestions(sqlite3* db, const QString& history, const QString& conversation,
    bool archived, const QString& workspace, const QString& run = {}, bool latestOnly = false)
{
    if (history.isEmpty() || conversation.isEmpty()) return {};
    Statement row(db, R"sql(SELECT r.id,r.task,r.attempt,t.provider,t.model,t.endpoint,q.state,q.baseline,t.prompt,r.status,d.code,q.baseline_digest
        FROM user_question_runs_v1 q JOIN runs r ON r.id=q.run JOIN conversations c ON c.id=r.conversation
        JOIN tasks t ON t.id=r.task AND t.conversation=r.conversation
        LEFT JOIN run_diagnostic_codes_v1 d ON d.run=r.id
        WHERE c.id=?1 AND c.archived=?2 AND ifnull(c.workspace,'')=?3 AND q.workspace=?3 AND q.history_id=?4
          AND (?5='' OR r.id=?5) AND t.mode='agent' AND t.preset='user-question' ORDER BY r.rowid DESC)sql");
    row.bind(1, conversation);
    row.bind(2, qint64(archived));
    row.bind(3, workspace);
    row.bind(4, history);
    row.bind(5, run);
    QVector<HistoryUserQuestion> result;
    while (row.next()) {
        auto entry = readQuestionRecord(db, row, history, conversation, workspace);
        if (!entry) continue;
        result.append(std::move(*entry));
        if (latestOnly) break;
    }
    return result;
}

std::optional<HistoryUserQuestion> readActiveQuestion(sqlite3* db, const ports::UserQuestionScope& scope,
                                                     const QString& history)
{
    if (scope.historyId != history || !ports::validUserQuestionScope(scope)) return {};
    auto records = readUserQuestions(db, history, scope.conversationId, false, scope.workspaceId, scope.runId);
    if (records.isEmpty()) return {};
    return std::move(records.front());
}

bool moveQuestionState(sqlite3* db, const QString& run, const char* from, const char* to)
{
    Statement update(db, "UPDATE user_question_runs_v1 SET state=? WHERE run=? AND state=?");
    update.bind(1, QString::fromLatin1(to));
    update.bind(2, run);
    update.bind(3, QString::fromLatin1(from));
    update.next();
    return sqlite3_changes(db) == 1;
}

bool moveQuestionRun(sqlite3* db, const QString& run, const char* from, const char* to)
{
    const auto status = QString::fromLatin1(to);
    Statement update(db, "UPDATE runs SET status=? WHERE id=? AND status=?");
    update.bind(1, status);
    update.bind(2, run);
    update.bind(3, QString::fromLatin1(from));
    update.next();
    if (sqlite3_changes(db) != 1) return false;
    storeEvent(db, run, status, {});
    return true;
}

using WorkflowStatus = ports::WorkflowStatus;
constexpr auto extractionStage = "extract-requirements";
constexpr char templateScheduleRequestPrefix[] = "template-schedule/";
constexpr int maxWorkflowFieldsBytes = 8 * 1024 * 1024;
constexpr int maxWorkflowStageBytes = 1024 * 1024;
constexpr int maxWorkflowStagesBytes = 256 * 1024;
constexpr int maxWorkflowReportBytes = 4 * 1024 * 1024;

QString workflowStatusName(WorkflowStatus status)
{
    switch (status) {
    case WorkflowStatus::Pending: return QStringLiteral("pending");
    case WorkflowStatus::Running: return QStringLiteral("running");
    case WorkflowStatus::Completed: return QStringLiteral("completed");
    case WorkflowStatus::Failed: return QStringLiteral("failed");
    case WorkflowStatus::Cancelled: return QStringLiteral("cancelled");
    case WorkflowStatus::Interrupted: return QStringLiteral("interrupted");
    }
    return {};
}

std::optional<WorkflowStatus> readWorkflowStatus(const QString& name)
{
    static const QHash<QString, WorkflowStatus> statuses{{"pending", WorkflowStatus::Pending},
        {"running", WorkflowStatus::Running}, {"completed", WorkflowStatus::Completed}, {"failed", WorkflowStatus::Failed},
        {"cancelled", WorkflowStatus::Cancelled}, {"interrupted", WorkflowStatus::Interrupted}};
    const auto it = statuses.constFind(name);
    return it == statuses.cend() ? std::nullopt : std::optional<WorkflowStatus>{*it};
}

bool workflowExecuting(WorkflowStatus status)
{
    return status == WorkflowStatus::Pending || status == WorkflowStatus::Running;
}

bool workflowTerminal(WorkflowStatus status)
{
    return status == WorkflowStatus::Completed || status == WorkflowStatus::Cancelled || status == WorkflowStatus::Failed;
}

bool validWorkflowRoute(const QString& provider, const QString& model, const QString& endpoint)
{
    return (provider == "replay" && ports::validWorkflowId(model) && endpoint == "local:replay") ||
        localModelRouteValid({provider, model, endpoint});
}

QByteArray workflowRouteDigest(const ports::WorkflowRunIdentity& identity, const QString& provider,
                               const QString& model, const QString& endpoint)
{
    const auto& owner = identity.owner;
    return digest(QJsonDocument(QJsonArray{QStringLiteral("loom.ai.workflow-route/v1"), owner.historyId, owner.conversationId,
        owner.workspaceId, owner.taskId, owner.runId, identity.templateId, QString::fromLatin1(identity.inputSha256),
        provider, model, endpoint}).toJson(QJsonDocument::Compact));
}

QByteArray encodeWorkflowFields(const QVector<ports::WorkflowTextField>& fields)
{
    QJsonArray rows;
    for (const auto& field : fields) rows.append(QJsonArray{field.id, field.text});
    return QJsonDocument(rows).toJson(QJsonDocument::Compact);
}

std::optional<QVector<ports::WorkflowTextField>> readWorkflowFields(const QByteArray& bytes)
{
    const auto document = QJsonDocument::fromJson(bytes);
    if (!document.isArray() || bytes.size() > maxWorkflowFieldsBytes) return {};
    QVector<ports::WorkflowTextField> fields;
    for (const auto& field : document.array()) {
        const auto values = field.toArray();
        if (values.size() != 2 || !values.at(0).isString() || !values.at(1).isString()) return {};
        fields.append({values.at(0).toString(), values.at(1).toString()});
    }
    if (encodeWorkflowFields(fields) != bytes) return {};
    return fields;
}

QByteArray encodeWorkflowStages(const QVector<ports::WorkflowStageState>& stages)
{
    if (stages.size() > 64) return {};
    QJsonArray rows;
    QSet<QString> stageIds;
    for (const auto& stage : stages) {
        if (!ports::validWorkflowId(stage.id) || !ports::validWorkflowId(stage.label) ||
            stageIds.contains(stage.id) || workflowStatusName(stage.status).isEmpty() || stage.members.size() > 32) return {};
        stageIds.insert(stage.id);
        QJsonArray members;
        QSet<QString> memberIds;
        for (const auto& member : stage.members) {
            if (!ports::validWorkflowId(member.id) || !ports::validWorkflowId(member.label) ||
                memberIds.contains(member.id) || workflowStatusName(member.status).isEmpty()) return {};
            memberIds.insert(member.id);
            members.append(QJsonArray{member.id, member.label, workflowStatusName(member.status)});
        }
        rows.append(QJsonArray{stage.id, stage.label, workflowStatusName(stage.status), members});
    }
    return QJsonDocument(rows).toJson(QJsonDocument::Compact);
}

std::optional<QVector<ports::WorkflowStageState>> readWorkflowStages(const QByteArray& bytes)
{
    const auto document = QJsonDocument::fromJson(bytes);
    if (!document.isArray() || bytes.size() > maxWorkflowStagesBytes) return {};
    QVector<ports::WorkflowStageState> result;
    for (const auto& item : document.array()) {
        const auto values = item.toArray();
        if (values.size() != 4 || !values.at(3).isArray()) return {};
        const auto status = readWorkflowStatus(values.at(2).toString());
        if (!status) return {};
        ports::WorkflowStageState stage{values.at(0).toString(), values.at(1).toString(), *status, {}};
        for (const auto& item : values.at(3).toArray()) {
            const auto member = item.toArray();
            if (member.size() != 3) return {};
            const auto state = readWorkflowStatus(member.at(2).toString());
            if (!state) return {};
            stage.members.append({member.at(0).toString(), member.at(1).toString(), *state});
        }
        result.append(std::move(stage));
    }
    if (encodeWorkflowStages(result) != bytes) return {};
    return result;
}

std::optional<HistoryWorkflow> readWorkflowRecord(const Statement& row, const QString& history, const QString& conversation)
{
    const auto status = readWorkflowStatus(row.string(12));
    if (!status || !validWorkflowRoute(row.string(3), row.string(4), row.string(5))) return {};
    const auto run = row.string(0);
    const auto task = row.string(1);
    ports::WorkflowRunIdentity identity{{history, conversation, row.string(6), task, run}, row.string(7), row.bytes(8), row.bytes(9)};
    auto fields = readWorkflowFields(row.bytes(10));
    if (!fields) return {};
    ports::WorkflowRunRequest request{identity, std::move(*fields)};
    if (!ports::validWorkflowRequest(request) ||
        workflowRouteDigest(identity, row.string(3), row.string(4), row.string(5)) != identity.modelBindingSha256) return {};

    const auto publicStatus = row.string(14);
    const auto revoked = row.number(13) != 0;
    if (workflowExecuting(*status) ? (revoked || (publicStatus != "running" && publicStatus != "cancelling"))
                                  : publicStatus != workflowStatusName(*status)) return {};
    auto stages = readWorkflowStages(row.bytes(11));
    if (!stages) return {};
    if (*status == WorkflowStatus::Interrupted || *status == WorkflowStatus::Cancelled) {
        for (auto& stage : *stages) {
            if (stage.status == WorkflowStatus::Running) stage.status = *status;
            for (auto& member : stage.members)
                if (member.status == WorkflowStatus::Running) member.status = *status;
        }
    }
    auto report = *status == WorkflowStatus::Completed ? row.string(15) : QString{};
    if (*status == WorkflowStatus::Completed && report.trimmed().isEmpty()) return {};
    const auto timingScope = row.string(17);
    const bool hasSchedule = !timingScope.isEmpty();
    if (hasSchedule != (row.number(22) != 0)) return {};
    std::optional<HistoryWorkflowSchedule> schedule;
    if (hasSchedule) {
        if (row.string(18).isEmpty() || row.number(19) <= 0 || row.number(20) <= row.number(19)) return {};
        schedule = HistoryWorkflowSchedule{{timingScope, row.string(18), row.number(19)}, row.number(20), row.number(21) != 0};
    }
    return HistoryWorkflow{{task, run, row.string(2), false, conversation, row.string(16)}, std::move(request),
        {std::move(identity), *status, std::move(*stages), std::move(report)},
        row.string(3), row.string(4), row.string(5), revoked, std::move(schedule)};
}

QVector<HistoryWorkflow> readWorkflows(sqlite3* db, const QString& history, const QString& conversation,
                                       bool archived, const QString& workspace, const QString& run = {})
{
    if (history.isEmpty() || conversation.isEmpty()) return {};
    Statement row(db, R"sql(SELECT r.id,r.task,r.attempt,t.provider,t.model,t.endpoint,w.workspace,w.template,
        w.input_digest,w.binding_digest,w.fields,w.stages,w.status,w.revoked,r.status,r.text,d.code,
        o.scope,o.schedule,o.due_ms,g.expires_ms,o.dispatch_started,
        CASE WHEN o.scope IS NULL THEN EXISTS(SELECT 1 FROM admissions a WHERE a.conversation=r.conversation
            AND a.request_key GLOB 'template-schedule/*' AND a.run=r.id)
        ELSE EXISTS(SELECT 1 FROM admissions a WHERE a.conversation=r.conversation
            AND a.request_key='template-schedule/'||o.scope||'/'||o.schedule||'/'||o.due_ms AND a.run=r.id) END
        FROM workflow_template_runs_v1 w JOIN runs r ON r.id=w.run JOIN conversations c ON c.id=r.conversation
        JOIN tasks t ON t.id=r.task AND t.conversation=r.conversation LEFT JOIN run_diagnostic_codes_v1 d ON d.run=r.id
        LEFT JOIN template_schedule_occurrences_v1 o ON o.run=r.id
        LEFT JOIN template_schedule_grants_v1 g ON g.scope=o.scope AND g.id=o.schedule
        WHERE c.id=?1 AND c.archived=?2 AND ifnull(c.workspace,'')=?3 AND w.workspace=?3 AND w.history_id=?4
          AND (?5='' OR r.id=?5) AND t.mode='agent' AND t.preset='workflow-template' ORDER BY r.rowid DESC)sql");
    row.bind(1, conversation);
    row.bind(2, qint64(archived));
    row.bind(3, workspace);
    row.bind(4, history);
    row.bind(5, run);
    QVector<HistoryWorkflow> result;
    while (row.next()) {
        if (auto record = readWorkflowRecord(row, history, conversation)) result.append(std::move(*record));
    }
    return result;
}

std::optional<HistoryWorkflow> readAuthorizedWorkflow(sqlite3* db, const ports::WorkflowRunIdentity& identity,
                                                      const QString& history)
{
    const auto& owner = identity.owner;
    if (!ports::validWorkflowIdentity(identity) || owner.historyId != history) return {};
    auto entries = readWorkflows(db, history, owner.conversationId, false, owner.workspaceId, owner.runId);
    if (entries.isEmpty() || entries.front().revoked ||
        !ports::sameWorkflowIdentity(entries.front().request.identity, identity)) return {};
    return std::move(entries.front());
}

bool updateWorkflowPublicRun(sqlite3* db, const QString& run, WorkflowStatus previous, WorkflowStatus next,
                             const QString& report = {})
{
    const auto nextStatus = workflowExecuting(next) ? QStringLiteral("running") : workflowStatusName(next);
    Statement update(db, R"sql(UPDATE runs SET status=?1,text=?2 WHERE id=?3 AND
        ((?4 AND status IN ('running','cancelling')) OR (NOT ?4 AND status=?5)))sql");
    update.bind(1, nextStatus);
    update.bind(2, report);
    update.bind(3, run);
    update.bind(4, qint64(workflowExecuting(previous)));
    update.bind(5, workflowStatusName(previous));
    update.next();
    if (sqlite3_changes(db) != 1) return false;
    if (previous != next && (!workflowExecuting(previous) || !workflowExecuting(next)))
        storeEvent(db, run, nextStatus, report);
    return true;
}

bool claimInterruptedWorkflowRun(sqlite3* db, HistoryWorkflow& record)
{
    const auto& identity = record.request.identity;
    if (record.snapshot.status != WorkflowStatus::Interrupted ||
        !scheduledConversationIdle(db, identity.owner.conversationId)) return false;
    Statement claim(db, "UPDATE workflow_template_runs_v1 SET status='running' WHERE run=? AND status='interrupted' AND revoked=0");
    claim.bind(1, identity.owner.runId);
    claim.next();
    if (sqlite3_changes(db) != 1 ||
        !updateWorkflowPublicRun(db, identity.owner.runId, WorkflowStatus::Interrupted, WorkflowStatus::Running)) return false;
    record.snapshot.status = WorkflowStatus::Running;
    return true;
}

bool cancelWorkflowRun(sqlite3* db, const HistoryWorkflow& record)
{
    const auto before = record.snapshot.status;
    if (before == WorkflowStatus::Cancelled) return true;
    if (workflowTerminal(before)) return false;
    auto stages = record.snapshot.stages;
    for (auto& stage : stages) {
        if (stage.status == WorkflowStatus::Running || stage.status == WorkflowStatus::Interrupted)
            stage.status = WorkflowStatus::Cancelled;
        for (auto& member : stage.members)
            if (member.status == WorkflowStatus::Running || member.status == WorkflowStatus::Interrupted)
                member.status = WorkflowStatus::Cancelled;
    }
    const auto& run = record.request.identity.owner.runId;
    Statement cancel(db, "UPDATE workflow_template_runs_v1 SET status='cancelled',stages=? WHERE run=? AND status=? AND revoked=0");
    cancel.bind(1, encodeWorkflowStages(stages));
    cancel.bind(2, run);
    cancel.bind(3, workflowStatusName(before));
    cancel.next();
    if (sqlite3_changes(db) != 1 || !updateWorkflowPublicRun(db, run, before, WorkflowStatus::Cancelled)) return false;
    Statement close(db, "UPDATE workflow_stage_attempts_v1 SET closed=1 WHERE run=? AND response IS NULL AND closed=0");
    close.bind(1, run);
    close.next();
    writeRunUsage(db, run, accumulatedUsage(db, run), true);
    return true;
}

bool validWorkflowSubmission(const HistorySubmission& input)
{
    return !input.requestKey.isEmpty() && !input.prompt.trimmed().isEmpty() && input.prompt.isValidUtf16() &&
        input.mode == "agent" && input.presetId == "workflow-template" && input.materials.isEmpty() &&
        !input.image && !input.reviewFiles && validWorkflowRoute(input.provider, input.model, input.endpoint);
}

std::optional<HistoryWorkflow> submitWorkflowRun(sqlite3* db, const QString& history, const QString& conversation,
    const HistorySubmission& input, QString templateId, QVector<ports::WorkflowTextField> fields,
    const QByteArray& inputDigest, const QByteArray& fieldBytes)
{
    auto admission = submitInConversation(db, input, conversation, digest(fingerprint(input) + ':' + inputDigest));
    ports::WorkflowRunIdentity identity{{history, conversation, input.workspaceId, admission.taskId, admission.runId},
                                        std::move(templateId), inputDigest, {}};
    identity.modelBindingSha256 = workflowRouteDigest(identity, input.provider, input.model, input.endpoint);
    if (admission.replayed) {
        auto existing = readAuthorizedWorkflow(db, identity, history);
        if (existing) existing->admission.replayed = true;
        return existing;
    }
    if (!ports::validWorkflowIdentity(identity)) return {};
    Statement save(db, R"sql(INSERT INTO workflow_template_runs_v1(run,history_id,workspace,template,
        input_digest,binding_digest,fields,status) VALUES(?,?,?,?,?,?,?,'pending'))sql");
    save.bind(1, admission.runId);
    save.bind(2, history);
    save.bind(3, input.workspaceId);
    save.bind(4, identity.templateId);
    save.bind(5, identity.inputSha256);
    save.bind(6, identity.modelBindingSha256);
    save.bind(7, fieldBytes);
    save.next();
    return HistoryWorkflow{std::move(admission), {identity, std::move(fields)},
        {std::move(identity), WorkflowStatus::Pending, {}, {}}, input.provider, input.model, input.endpoint};
}

using TemplateScheduleState = HistoryTemplateScheduleState;
constexpr char scheduledTemplateId[] = "requirements-coverage/v1";

bool validScheduledTemplateFields(const QVector<ports::WorkflowTextField>& fields)
{
    return fields.size() == 2 && fields.at(0).id == "requirements" && fields.at(1).id == "proposal" &&
        std::all_of(fields.cbegin(), fields.cend(), [](const auto& field) {
            if (field.text.size() > maxWorkflowFieldsBytes || field.text.trimmed().isEmpty() || !field.text.isValidUtf16()) return false;
            for (int i = 0; i < field.text.size(); ++i) {
                const auto ch = field.text.at(i);
                if (ch == '\n' || ch == '\t' || (ch == '\r' && i + 1 < field.text.size() && field.text.at(i + 1) == '\n')) continue;
                if (ch.category() == QChar::Other_Control || ch.category() == QChar::Separator_Line ||
                    ch.category() == QChar::Separator_Paragraph) return false;
            }
            return true;
        });
}

QString templateTimingScope(const QString& history, bool recurring)
{
    if (history.isEmpty()) return {};
    const auto domain = recurring ? QByteArrayLiteral("loom.ai.template-schedule-calendar/v1:") :
                                    QByteArrayLiteral("loom.ai.template-schedule-once/v1:");
    return QString::fromLatin1(digest(domain + history.toLatin1()));
}

struct TemplateTiming {
    QString scope, id, conversation;
    qint64 dueAtUtcMs = 0;
    QByteArray calendar;
};

TemplateTiming templateTiming(const TemplateScheduleDefinition& definition)
{
    if (const auto* once = std::get_if<ScheduledDefinition>(&definition))
        return {once->scope, once->id, once->conversationId, once->dueAtUtcMs, {}};
    const auto& recurring = std::get<RecurringDefinition>(definition);
    return {recurring.scope, recurring.id, recurring.conversationId, 0, recurringRuleBytes(recurring.rule)};
}

bool templateDefinitionValid(const TemplateScheduleDefinition& definition, const QString& history)
{
    if (const auto* once = std::get_if<ScheduledDefinition>(&definition))
        return scheduledDefinitionValid(*once, templateTimingScope(history, false));
    return recurringDefinitionValid(std::get<RecurringDefinition>(definition), templateTimingScope(history, true));
}

QString templateScheduleStateName(TemplateScheduleState state)
{
    switch (state) {
    case TemplateScheduleState::Arming: return QStringLiteral("arming");
    case TemplateScheduleState::Armed: return QStringLiteral("armed");
    case TemplateScheduleState::Cancelled: return QStringLiteral("cancelled");
    case TemplateScheduleState::Expired: return QStringLiteral("expired");
    case TemplateScheduleState::Exhausted: return QStringLiteral("exhausted");
    case TemplateScheduleState::RouteChanged: return QStringLiteral("route_changed");
    case TemplateScheduleState::ScopeChanged: return QStringLiteral("scope_changed");
    case TemplateScheduleState::InvalidRule: return QStringLiteral("invalid_rule");
    case TemplateScheduleState::Missed: return QStringLiteral("missed");
    }
    return {};
}

TemplateScheduleState readTemplateScheduleState(const QString& name)
{
    static const QHash<QString, TemplateScheduleState> states{
        {"arming", TemplateScheduleState::Arming}, {"armed", TemplateScheduleState::Armed},
        {"cancelled", TemplateScheduleState::Cancelled}, {"expired", TemplateScheduleState::Expired},
        {"exhausted", TemplateScheduleState::Exhausted}, {"route_changed", TemplateScheduleState::RouteChanged},
        {"scope_changed", TemplateScheduleState::ScopeChanged}, {"invalid_rule", TemplateScheduleState::InvalidRule},
        {"missed", TemplateScheduleState::Missed}};
    const auto found = states.constFind(name);
    require(found != states.cend(), "Invalid template schedule state");
    return *found;
}

bool templateGrantMayAuthorize(TemplateScheduleState state)
{
    return state == TemplateScheduleState::Arming || state == TemplateScheduleState::Armed ||
        state == TemplateScheduleState::Exhausted;
}

constexpr char templateScheduleProjection[] = R"sql(
    SELECT g.scope,g.id,g.conversation,g.workspace,g.due_ms,g.calendar_rule,g.title,g.template,
        g.provider,g.model,g.endpoint,g.fields,g.input_digest,g.approved_ms,g.expires_ms,g.max_admitted,g.state,
        (SELECT count(*) FROM template_schedule_occurrences_v1 o WHERE o.scope=g.scope AND o.schedule=g.id
            AND o.disposition='admitted'),
        EXISTS(SELECT 1 FROM template_schedule_occurrences_v1 o JOIN workflow_template_runs_v1 w ON w.run=o.run
            WHERE o.scope=g.scope AND o.schedule=g.id AND o.disposition='admitted'
                AND w.status IN ('pending','running','interrupted') AND w.revoked=0)
    FROM template_schedule_grants_v1 g )sql";

struct StoredTemplateSchedule {
    HistoryTemplateSchedule view;
    QByteArray fields, digest;
    qint64 approvedAtUtcMs = 0;
};

StoredTemplateSchedule readTemplateSchedule(const Statement& row, bool includeFields = false)
{
    TemplateScheduleDefinition definition = row.number(4) > 0 ?
        TemplateScheduleDefinition{ScheduledDefinition{row.string(1), row.string(0), row.string(2), row.number(4)}} :
        TemplateScheduleDefinition{RecurringDefinition{row.string(1), row.string(0), row.string(2), recurringRule(row.bytes(5))}};
    return {{std::move(definition), row.string(3), row.string(6), row.string(7),
        {row.string(8), row.string(9), row.string(10)}, row.number(14),
        int(row.number(15)), int(row.number(17)), readTemplateScheduleState(row.string(16)), row.number(18) != 0},
        includeFields ? row.bytes(11) : QByteArray{}, row.bytes(12), row.number(13)};
}

std::optional<StoredTemplateSchedule> findTemplateSchedule(sqlite3* db, const QString& scope, const QString& id,
                                                           bool includeFields = false)
{
    const auto sql = QByteArray(templateScheduleProjection) + "WHERE g.scope=? AND g.id=?";
    Statement find(db, sql.constData());
    find.bind(1, scope);
    find.bind(2, id);
    return find.next() ? std::optional<StoredTemplateSchedule>{readTemplateSchedule(find, includeFields)} : std::nullopt;
}

bool sameTemplateTiming(const TemplateTiming& a, const TemplateTiming& b)
{
    return a.scope == b.scope && a.id == b.id && a.conversation == b.conversation &&
        a.dueAtUtcMs == b.dueAtUtcMs && a.calendar == b.calendar;
}

bool validTemplateOccurrence(const TemplateScheduleOccurrence& key, const QString& history)
{
    const auto scope = key.scope;
    return !scope.isEmpty() && (scope == templateTimingScope(history, false) || scope == templateTimingScope(history, true)) &&
        !key.scheduleId.isEmpty() && key.dueAtUtcMs > 0 && key.dueAtUtcMs <= lastScheduleUtcMs;
}

void bindTemplateOccurrence(Statement& statement, const TemplateScheduleOccurrence& key)
{
    statement.bind(1, key.scope);
    statement.bind(2, key.scheduleId);
    statement.bind(3, key.dueAtUtcMs);
}

void recordTemplateOccurrence(sqlite3* db, const TemplateScheduleOccurrence& key, const QString& run = {})
{
    Statement insert(db, R"sql(INSERT INTO template_schedule_occurrences_v1
        (scope,schedule,due_ms,disposition,run) VALUES(?,?,?,?,?))sql");
    bindTemplateOccurrence(insert, key);
    insert.bind(4, run.isEmpty() ? QStringLiteral("skipped") : QStringLiteral("admitted"));
    if (run.isEmpty()) insert.bindNull(5);
    else insert.bind(5, run);
    insert.next();
}

bool workflowExecutionAllowed(sqlite3* db, const HistoryWorkflow& record,
                              const std::optional<HistoryWorkflowExecution>& execution, bool requireDispatch = true)
{
    if (!record.schedule) return true;
    const auto& identity = record.request.identity;
    const auto& key = record.schedule->occurrence;
    if (!execution || (requireDispatch && !record.schedule->dispatchStarted) ||
        !validTemplateOccurrence(key, identity.owner.historyId) ||
        execution->nowUtcMs < key.dueAtUtcMs || execution->nowUtcMs >= record.schedule->expiresAtUtcMs ||
        !sameScheduledRoute({record.provider, record.model, record.endpoint}, execution->route)) return false;
    Statement live(db, R"sql(SELECT 1 FROM template_schedule_occurrences_v1 o
        JOIN template_schedule_grants_v1 g ON g.scope=o.scope AND g.id=o.schedule
        WHERE o.scope=?1 AND o.schedule=?2 AND o.due_ms=?3 AND o.run=?4 AND o.disposition='admitted'
            AND o.acknowledged=1 AND g.state IN ('armed','exhausted') AND g.conversation=?5 AND g.workspace=?6
            AND g.template=?7 AND g.input_digest=?8 AND g.provider=?9 AND g.model=?10 AND g.endpoint=?11)sql");
    bindTemplateOccurrence(live, key);
    live.bind(4, identity.owner.runId);
    live.bind(5, identity.owner.conversationId);
    live.bind(6, identity.owner.workspaceId);
    live.bind(7, identity.templateId);
    live.bind(8, identity.inputSha256);
    live.bind(9, record.provider);
    live.bind(10, record.model);
    live.bind(11, record.endpoint);
    return live.next();
}

void setTemplateScheduleState(sqlite3* db, const TemplateTiming& timing, TemplateScheduleState state, bool clearFields)
{
    Statement change(db, "UPDATE template_schedule_grants_v1 SET state=?,fields=CASE WHEN ? THEN X'' ELSE fields END WHERE scope=? AND id=?");
    change.bind(1, templateScheduleStateName(state));
    change.bind(2, qint64(clearFields));
    change.bind(3, timing.scope);
    change.bind(4, timing.id);
    change.next();
}

QVector<ports::WorkflowRunIdentity> terminateTemplateSchedule(sqlite3* db, const QString& history,
    const HistoryTemplateSchedule& grant, TemplateScheduleState state)
{
    const auto timing = templateTiming(grant.definition);
    setTemplateScheduleState(db, timing, state, true);
    Statement unfinished(db, R"sql(SELECT o.run FROM template_schedule_occurrences_v1 o
        JOIN workflow_template_runs_v1 w ON w.run=o.run
        WHERE o.scope=? AND o.schedule=? AND w.status IN ('pending','running','interrupted') AND w.revoked=0)sql");
    unfinished.bind(1, timing.scope);
    unfinished.bind(2, timing.id);
    QStringList runs;
    while (unfinished.next()) runs.append(unfinished.string(0));

    QVector<ports::WorkflowRunIdentity> stopped;
    for (const auto& run : runs) {
        const auto records = readWorkflows(db, history, timing.conversation, false, grant.workspaceId, run);
        if (!records.isEmpty() && cancelWorkflowRun(db, records.front())) stopped.append(records.front().request.identity);
    }
    return stopped;
}

QByteArray workflowStageReceiptDigest(const ports::WorkflowRunIdentity& identity, const QString& stage,
                                     const QByteArray& payloadDigest, const QJsonObject& output)
{
    return digest(QJsonDocument(QJsonArray{QStringLiteral("loom.ai.workflow-stage-receipt/v1"), identity.owner.runId,
        identity.templateId, QString::fromLatin1(identity.modelBindingSha256), stage, QString::fromLatin1(payloadDigest), output})
                      .toJson(QJsonDocument::Compact));
}

std::optional<QJsonObject> readWorkflowStageReceipt(const Statement& row, int first, const ports::WorkflowRunIdentity& identity,
                                                    const QString& stage, const QByteArray& payloadDigest)
{
    const auto raw = row.bytes(first);
    if (raw.isEmpty() || raw.size() > maxWorkflowStageBytes) return {};
    const auto output = QJsonDocument::fromJson(raw);
    if (!output.isObject() || output.object().isEmpty() || raw != output.toJson(QJsonDocument::Compact) ||
        row.bytes(first + 1) != workflowStageReceiptDigest(identity, stage, payloadDigest, output.object())) return {};
    return output.object();
}

struct WorkspaceReadHistorySource {
    QString conversation, workspace;
    bool archived;
    ports::WorkspaceRoot root;
    QByteArray searchMetadata;
};

std::optional<WorkspaceReadHistorySource> workspaceReadHistorySource(sqlite3* db, const QString& runId)
{
    Statement query(db, R"sql(SELECT c.id,w.id,c.archived,w.root_path,w.root_identity,compact.text
        FROM runs r JOIN tasks t ON t.id=r.task AND t.conversation=r.conversation
        JOIN conversations c ON c.id=r.conversation JOIN workspaces w ON w.id=c.workspace
        JOIN events compact ON compact.run=r.id AND compact.kind='workspace_search_result' AND compact.update_id IS NULL
        WHERE r.id=? AND r.status='completed' AND t.mode='agent' AND t.preset='workspace-search'
          AND length(CAST(compact.text AS BLOB)) BETWEEN 1 AND 16384
          AND EXISTS(SELECT 1 FROM admissions a WHERE a.run=r.id AND a.conversation=r.conversation)
          AND NOT EXISTS(SELECT 1 FROM events origin WHERE origin.run=r.id AND origin.kind='branch_origin' AND origin.update_id IS NULL))sql");
    query.bind(1, runId);
    if (!query.next()) return {};
    WorkspaceReadHistorySource source{query.string(0), query.string(1), query.number(2) != 0,
                                      {query.string(3), query.string(4)}, query.bytes(5)};
    if (query.next()) return {};
    return source;
}

bool workspaceReadReferenceMatches(const HistoryWorkspaceReadReference& reference, const WorkspaceReadHistorySource& source)
{
    const auto& key = reference.key;
    if (reference.workspaceId != source.workspace || key.workspaceId != source.workspace ||
        source.root.path.isEmpty() || source.root.identity.isEmpty() || !ports::validWorkspaceReadArtifactKey(key) ||
        !ports::validWorkspaceReadPath(reference.relativeFile)) return false;

    const auto document = QJsonDocument::fromJson(source.searchMetadata);
    if (!document.isObject() || document.toJson(QJsonDocument::Compact) != source.searchMetadata) return false;
    const auto metadata = document.object();
    const auto version = metadata.value("version").toInt();
    const auto kind = metadata.value("kind").toString();
    const bool glob = version == 2 && kind == "glob";
    if (version != 1 && !glob && !(version == 2 && kind == "regex")) return false;
    const auto directoryValue = metadata.value("directory");
    const auto directory = directoryValue.toString();
    if (!directoryValue.isString() || (!directory.isEmpty() && (!ports::validWorkspaceReadPath(directory) ||
        !reference.relativeFile.startsWith(directory + '/')))) return false;
    const ports::WorkspaceSearchScope scope{source.workspace, source.root, directory};
    if (metadata.value("workspace").toString() != source.workspace ||
        metadata.value("scope_sha256").toString().toLatin1() != reference.scopeSha256 ||
        ports::workspaceSearchScopeDigest(scope) != reference.scopeSha256) return false;

    // Rebuild the original file selection from the model-visible hits. A text
    // match binds the known file digest and the first matched line. A glob binds its path.
    const auto hits = metadata.value("hits").toArray();
    if (hits.isEmpty() || hits.size() > ports::maxWorkspaceToolMatches) return false;
    ports::WorkspaceReadSelection selection{scope, reference.relativeFile, {}, 1};
    bool discovered = false;
    for (const auto& item : hits) {
        const auto hit = item.toObject();
        if (hit.value("file").toString() != reference.relativeFile) continue;
        if (glob) { discovered = true; break; }
        const auto sha = hit.value("sha256").toString().toLatin1();
        const auto line = hit.value("line").toDouble();
        if (sha != key.fileSha256 || line < 1 || line > ports::maxWorkspaceReadArtifactBytes + 1 || line != qint64(line)) return false;
        if (!discovered || qint64(line) < selection.firstLine) selection.firstLine = qint64(line);
        selection.expectedSha256 = sha;
        discovered = true;
    }
    return discovered && ports::workspaceReadSelectionDigest(selection) == key.selectionSha256;
}
} // namespace

bool HistoryStore::finish(const QString& runId, const QString& attemptId, HistoryOutcome outcome, const QString& text,
                          const QStringList& references, const ModelUsage& usage, const QString& reviewMetadata,
                          const QString& searchMetadata, const std::optional<HistoryWorkspaceSearchReference>& artifact,
                          const std::optional<HistoryWorkspaceReadReference>& readArtifact)
{
    auto* db = database_->handle;
    Transaction transaction(db);
    if (const auto skill = searchSkillRun(db, runId)) {
        if (artifact || readArtifact) return false;
        if (outcome == HistoryOutcome::Completed) {
            const auto scope = searchSkillScope(db, runId, *skill, reminderScope());
            const auto decision = ownedEventText(db, runId, searchSkillDecisionKind);
            if (!scope || skill->archived || !decision || !approvedSearchSkillDecision(*decision, *scope) ||
                !validSearchSkillMetadata(searchMetadata, *scope)) return false;
        }
    }
    if (!finishRun(db, false, runId, attemptId, outcome, text, references, usage, reviewMetadata, searchMetadata)) return false;
    if (outcome != HistoryOutcome::Completed) {
        Statement discard(db, "DELETE FROM pending_first_turn_titles WHERE run=?");
        discard.bind(1, runId);
        discard.next();
    }
    const auto owner = artifact ? workspaceSearchOwner(reminderScope()) : QByteArray{};
    if (artifact && !owner.isEmpty()) {
        const auto& key = artifact->key;
        const auto scope = QJsonDocument::fromJson(searchMetadata.toUtf8()).object().value("scope_sha256").toString().toLatin1();
        require(outcome == HistoryOutcome::Completed && key.runId == runId &&
                scope == key.scopeSha256 && ports::validWorkspaceSearchArtifactKey(key) && hexDigest(artifact->sha256),
                "Workspace search artifact requires a matching completed search and history owner");
        const QJsonObject record{{"version", 1}, {"owner_sha256", QString::fromLatin1(owner)}, {"id", QString::fromLatin1(key.id)},
                                 {"action_id", key.actionId}, {"scope_sha256", QString::fromLatin1(key.scopeSha256)},
                                 {"projection_sha256", QString::fromLatin1(key.projectionSha256)},
                                 {"sha256", QString::fromLatin1(artifact->sha256)}};
        storeEvent(db, runId, QStringLiteral("workspace_search_artifact"),
                   QString::fromUtf8(QJsonDocument(record).toJson(QJsonDocument::Compact)));
    }
    if (readArtifact) {
        const auto historyIdentity = reminderScope();
        const auto owner = workspaceReadArtifactOwner(historyIdentity);
        const auto source = workspaceReadHistorySource(db, runId);
        const auto& key = readArtifact->key;
        require(outcome == HistoryOutcome::Completed && !owner.isEmpty() && readArtifact->historyOwner == historyIdentity &&
                key.runId == runId && source && !source->archived && workspaceReadReferenceMatches(*readArtifact, *source),
                "Workspace read artifact requires the original completed run and its authorized workspace");
        Statement save(db, R"sql(INSERT INTO workspace_read_artifact_refs_v1
            (run,owner_sha256,workspace,relative_file,scope_sha256,artifact_id,action_id,selection_sha256,projection_sha256,file_sha256)
            VALUES(?,?,?,?,?,?,?,?,?,?))sql");
        save.bind(1, runId);
        save.bind(2, owner);
        save.bind(3, readArtifact->workspaceId);
        save.bind(4, readArtifact->relativeFile);
        save.bind(5, readArtifact->scopeSha256);
        save.bind(6, key.id);
        save.bind(7, key.actionId);
        save.bind(8, key.selectionSha256);
        save.bind(9, key.projectionSha256);
        save.bind(10, key.fileSha256);
        save.next();
    }
    transaction.commit();
    return true;
}

std::optional<HistoryPlanReview> HistoryStore::planReview(const QString& conversationId, bool archived,
                                                          const QString& actualWorkspace) const
{
    return readPlanReview(database_->handle, reminderScope(), conversationId, archived, actualWorkspace);
}

bool HistoryStore::savePlanReviewDraft(const HistoryAdmission& admission, const ports::PlanReviewDraft& draft, const ModelUsage& usage)
{
    const auto& scope = draft.scope;
    const auto digest = ports::planReviewDigest(draft);
    if (admission.replayed || digest.isEmpty() || scope.historyId != reminderScope() ||
        scope.runId != admission.runId || scope.conversationId != admission.conversationId) return false;
    auto* db = database_->handle;
    Transaction transaction(db);
    Statement owner(db, R"sql(SELECT 1 FROM runs r JOIN tasks t ON t.id=r.task AND t.conversation=r.conversation
        JOIN conversations c ON c.id=r.conversation
        WHERE r.id=? AND r.attempt=? AND r.task=? AND c.id=? AND ifnull(c.workspace,'')=? AND c.archived=0
          AND r.status='running' AND t.mode='agent' AND t.preset='plan-review'
          AND EXISTS(SELECT 1 FROM admissions a WHERE a.run=r.id AND a.conversation=r.conversation))sql");
    owner.bind(1, admission.runId);
    owner.bind(2, admission.attemptId);
    owner.bind(3, admission.taskId);
    owner.bind(4, admission.conversationId);
    owner.bind(5, scope.workspaceId);
    if (!owner.next() || !finishRun(db, false, admission.runId, admission.attemptId, HistoryOutcome::Completed,
                                    {}, {}, usage, {}, {}, true)) return false;

    QJsonArray steps;
    for (const auto& item : draft.plan.steps) steps.append(item.text);
    Statement add(db, "INSERT INTO plan_reviews_v1(run,history_id,workspace,draft,digest,state) VALUES(?,?,?,?,?,'pending')");
    add.bind(1, admission.runId);
    add.bind(2, scope.historyId);
    add.bind(3, scope.workspaceId);
    add.bind(4, QJsonDocument(steps).toJson(QJsonDocument::Compact));
    add.bind(5, digest);
    add.next();
    transaction.commit();
    return true;
}

std::optional<HistoryPlanReview> HistoryStore::recordPlanReviewDecision(const ports::PlanReviewScope& scope,
                                                                        const ports::PlanReviewDecision& decision)
{
    using State = HistoryPlanReviewState;
    if (!ports::validPlanReviewScope(scope) || scope.historyId != reminderScope()) return {};
    auto* db = database_->handle;
    Transaction transaction(db);
    auto review = readPlanReview(db, scope.historyId, scope.conversationId, false, scope.workspaceId, scope.runId);
    if (!review || !ports::matchesPlanReviewDecision(review->draft, decision)) return {};
    if (review->state == State::Decided && review->choice == decision.choice) {
        transaction.commit();
        return review;
    }
    if (review->state != State::Pending) return {};

    Statement update(db, "UPDATE plan_reviews_v1 SET state='decided',choice=? WHERE run=? AND state='pending' AND digest=?");
    update.bind(1, decision.choice == ports::PlanReviewChoice::Approve ? QStringLiteral("approve") : QStringLiteral("reject"));
    update.bind(2, scope.runId);
    update.bind(3, decision.draftSha256);
    update.next();
    if (sqlite3_changes(db) != 1) return {};
    review->state = State::Decided;
    review->choice = decision.choice;
    transaction.commit();
    return review;
}

bool HistoryStore::finishPlanReviewDecision(const ports::PlanReviewScope& scope, const ports::PlanReviewDecision& decision)
{
    using State = HistoryPlanReviewState;
    if (!ports::validPlanReviewScope(scope) || scope.historyId != reminderScope()) return false;
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto review = readPlanReview(db, scope.historyId, scope.conversationId, false, scope.workspaceId, scope.runId);
    if (!review || review->state != State::Decided || review->choice != decision.choice ||
        !ports::matchesPlanReviewDecision(review->draft, decision)) return false;
    const bool approved = decision.choice == ports::PlanReviewChoice::Approve;

    Statement update(db, "UPDATE plan_reviews_v1 SET state=? WHERE run=? AND state='decided' AND digest=?");
    update.bind(1, approved ? QStringLiteral("approved") : QStringLiteral("rejected"));
    update.bind(2, scope.runId);
    update.bind(3, decision.draftSha256);
    update.next();
    if (sqlite3_changes(db) != 1) return false;
    if (approved) {
        QStringList lines;
        Statement step(db, "INSERT INTO events(run,update_id,kind,text) VALUES(?,?,'plan_step',?)");
        for (const auto& item : review->draft.plan.steps) {
            lines.append(QStringLiteral("- [ ] ") + item.text);
            step.bind(1, scope.runId);
            step.bind(2, QStringLiteral("plan.step.%1").arg(lines.size()));
            step.bind(3, item.text);
            step.next();
            step.reset();
        }
        Statement result(db, "UPDATE runs SET text=? WHERE id=? AND status='completed' AND text=''");
        result.bind(1, lines.join('\n'));
        result.bind(2, scope.runId);
        result.next();
        if (sqlite3_changes(db) != 1) return false;
    }
    transaction.commit();
    return true;
}

bool HistoryStore::openUserQuestion(const HistoryAdmission& admission, const ports::UserQuestionScope& scope,
                                    const QJsonArray& baseline)
{
    if (admission.replayed || !ports::validUserQuestionScope(scope) || scope.historyId != reminderScope() ||
        scope.runId != admission.runId || scope.conversationId != admission.conversationId ||
        !validQuestionBaseline(baseline)) return false;
    const auto encoded = QJsonDocument(baseline).toJson(QJsonDocument::Compact);
    if (encoded.size() > maxQuestionBaselineBytes) return false;
    auto* db = database_->handle;
    Transaction transaction(db);
    Statement owner(db, R"sql(SELECT t.prompt,t.provider,t.model,t.endpoint FROM runs r JOIN tasks t ON t.id=r.task AND t.conversation=r.conversation
        JOIN conversations c ON c.id=r.conversation
        WHERE r.id=?1 AND r.attempt=?2 AND r.task=?3 AND c.id=?4 AND ifnull(c.workspace,'')=?5 AND c.archived=0
          AND r.status='running' AND t.mode='agent' AND t.preset='user-question'
          AND EXISTS(SELECT 1 FROM admissions a WHERE a.run=r.id AND a.conversation=r.conversation)
          AND NOT EXISTS(SELECT 1 FROM materials m WHERE m.task=t.id)
          AND NOT EXISTS(SELECT 1 FROM task_image_snapshots_v1 i WHERE i.task=t.id)
          AND NOT EXISTS(SELECT 1 FROM events e WHERE e.run=r.id AND e.kind='workspace_review_requested'))sql");
    owner.bind(1, admission.runId);
    owner.bind(2, admission.attemptId);
    owner.bind(3, admission.taskId);
    owner.bind(4, admission.conversationId);
    owner.bind(5, scope.workspaceId);
    if (!owner.next() || owner.string(0) != baseline.last().toObject().value("content").toString()) return false;

    Statement add(db, R"sql(INSERT INTO user_question_runs_v1(run,history_id,workspace,baseline,baseline_digest,state)
        VALUES(?,?,?,?,?,'running') ON CONFLICT(run) DO NOTHING)sql");
    add.bind(1, scope.runId);
    add.bind(2, scope.historyId);
    add.bind(3, scope.workspaceId);
    add.bind(4, encoded);
    add.bind(5, questionBaselineDigest(scope, owner.string(1), owner.string(2), owner.string(3), baseline));
    add.next();
    if (sqlite3_changes(db) != 1) return false;
    transaction.commit();
    return true;
}

std::optional<HistoryUserQuestion> HistoryStore::userQuestion(const QString& conversation, bool archived,
                                                              const QString& actualWorkspace) const
{
    auto questions = readUserQuestions(database_->handle, reminderScope(), conversation, archived, actualWorkspace, {}, true);
    if (questions.isEmpty()) return {};
    return std::move(questions.front());
}

QVector<HistoryUserQuestion> HistoryStore::userQuestions(const QString& conversation, bool archived,
                                                        const QString& actualWorkspace) const
{
    return readUserQuestions(database_->handle, reminderScope(), conversation, archived, actualWorkspace);
}

bool HistoryStore::saveUserQuestionBatch(const ports::UserQuestionScope& scope, const ports::UserQuestionBatch& batch,
                                         const HistoryUserQuestionWire& wire, const ModelUsage& usage)
{
    if (!ports::sameUserQuestionScope(scope, batch.scope) || !validQuestionWire(batch, wire)) return false;
    const auto digest = ports::userQuestionDigest(batch);
    if (digest.isEmpty() || batch.sequence > maxQuestionSequences) return false;
    const auto questions = encodeQuestionBatch(batch);
    const auto raw = QJsonDocument(wire.toolCall).toJson(QJsonDocument::Compact);
    if (questions.size() > maxQuestionBytes || raw.size() > maxQuestionBytes) return false;

    auto* db = database_->handle;
    Transaction transaction(db);
    const auto owner = readActiveQuestion(db, scope, reminderScope());
    if (!owner || owner->state != QuestionState::Running || batch.sequence != owner->exchanges.size() + 1 ||
        std::any_of(owner->exchanges.cbegin(), owner->exchanges.cend(), [&](const auto& prior) {
            return prior.batch.modelCallId == batch.modelCallId;
        })) return false;
    if (!moveQuestionRun(db, scope.runId, "running", "awaiting_input") ||
        !moveQuestionState(db, scope.runId, "running", "pending")) return false;

    Statement add(db, R"sql(INSERT INTO user_question_batches_v1
        (run,sequence,call_id,questions,batch_digest,assistant_text,tool_call,wire_digest) VALUES(?,?,?,?,?,?,?,?))sql");
    add.bind(1, scope.runId);
    add.bind(2, qint64(batch.sequence));
    add.bind(3, batch.modelCallId);
    add.bind(4, questions);
    add.bind(5, digest);
    add.bind(6, wire.assistantText);
    add.bind(7, raw);
    add.bind(8, questionWireDigest(digest, wire));
    add.next();
    writeRunUsage(db, scope.runId, accumulatedUsage(db, scope.runId, usage), false);
    transaction.commit();
    return true;
}

std::optional<HistoryUserQuestion> HistoryStore::answerUserQuestion(const ports::UserQuestionScope& scope,
                                                                    const ports::UserQuestionSubmission& submission)
{
    auto* db = database_->handle;
    Transaction transaction(db);
    auto owner = readActiveQuestion(db, scope, reminderScope());
    if (!owner || (owner->state != QuestionState::Pending && owner->state != QuestionState::Answered)) return {};
    auto& current = owner->exchanges.last();
    const auto digest = ports::userQuestionSubmissionDigest(current.batch, submission);
    if (digest.isEmpty()) return {};
    if (owner->state == QuestionState::Answered) {
        if (!current.submission || ports::userQuestionSubmissionDigest(current.batch, *current.submission) != digest) return {};
        transaction.commit();
        return owner;
    }

    const auto answer = encodeQuestionSubmission(submission);
    if (answer.size() > maxQuestionBytes) return {};
    Statement update(db, R"sql(UPDATE user_question_batches_v1 SET submission=?,submission_digest=?
        WHERE run=? AND sequence=? AND batch_digest=? AND submission IS NULL)sql");
    update.bind(1, answer);
    update.bind(2, digest);
    update.bind(3, scope.runId);
    update.bind(4, qint64(current.batch.sequence));
    update.bind(5, submission.batchSha256);
    update.next();
    if (sqlite3_changes(db) != 1 || !moveQuestionState(db, scope.runId, "pending", "answered")) return {};
    owner->state = QuestionState::Answered;
    current.submission = submission;
    transaction.commit();
    return owner;
}

std::optional<HistoryUserQuestion> HistoryStore::claimUserQuestion(const ports::UserQuestionScope& scope,
                                                                   const QByteArray& batchDigest)
{
    auto* db = database_->handle;
    Transaction transaction(db);
    auto owner = readActiveQuestion(db, scope, reminderScope());
    if (!owner || owner->state != QuestionState::Answered || batchDigest.isEmpty() ||
        batchDigest != owner->exchanges.last().submission->batchSha256) return {};
    if (!moveQuestionState(db, scope.runId, "answered", "running") ||
        !moveQuestionRun(db, scope.runId, "awaiting_input", "running")) return {};
    owner->state = QuestionState::Running;
    transaction.commit();
    return owner;
}

bool HistoryStore::cancelUserQuestion(const ports::UserQuestionScope& scope, const QByteArray& batchDigest)
{
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto owner = readActiveQuestion(db, scope, reminderScope());
    if (!owner || owner->exchanges.isEmpty() || batchDigest.isEmpty() ||
        ports::userQuestionDigest(owner->exchanges.last().batch) != batchDigest) return false;
    if (owner->state == QuestionState::Cancelled) {
        transaction.commit();
        return true;
    }
    if (owner->state != QuestionState::Pending && owner->state != QuestionState::Answered) return false;
    const auto from = owner->state == QuestionState::Pending ? "pending" : "answered";
    if (!moveQuestionState(db, scope.runId, from, "cancelled") ||
        !moveQuestionRun(db, scope.runId, "awaiting_input", "cancelled")) return false;
    writeRunUsage(db, scope.runId, accumulatedUsage(db, scope.runId), true);
    transaction.commit();
    return true;
}

bool HistoryStore::finishUserQuestion(const ports::UserQuestionScope& scope, HistoryOutcome outcome,
                                      const QString& text, const ModelUsage& usage)
{
    if (outcome == HistoryOutcome::Completed && (text.trimmed().isEmpty() || !text.isValidUtf16())) return false;
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto owner = readActiveQuestion(db, scope, reminderScope());
    if (!owner || owner->state != QuestionState::Running) return false;
    const auto total = accumulatedUsage(db, scope.runId, usage);
    const auto next = outcome == HistoryOutcome::Completed ? "completed" :
        outcome == HistoryOutcome::Cancelled ? "cancelled" : "failed";
    if (!finishRun(db, false, scope.runId, owner->admission.attemptId, outcome, text, {}, total, {}, {}, false, true) ||
        !moveQuestionState(db, scope.runId, "running", next)) return false;
    transaction.commit();
    return true;
}

std::optional<HistoryWorkflow> HistoryStore::startWorkflow(HistorySubmission input, QString templateId,
                                                            QVector<ports::WorkflowTextField> fields)
{
    if (!validWorkflowSubmission(input) || input.requestKey.startsWith(QLatin1String(templateScheduleRequestPrefix)) ||
        std::any_of(fields.cbegin(), fields.cend(), [](const auto& field) { return !field.text.isValidUtf16(); })) return {};
    const auto inputDigest = ports::workflowInputDigest(templateId, fields);
    const auto fieldBytes = encodeWorkflowFields(fields);
    const auto history = reminderScope();
    if (history.isEmpty() || inputDigest.isEmpty() || fieldBytes.size() > maxWorkflowFieldsBytes) return {};
    auto* db = database_->handle;
    Transaction transaction(db);
    auto conversation = input.conversationId;
    if (conversation.isEmpty()) {
        Statement prior(db, "SELECT conversation,initial_workspace FROM first_submissions WHERE request_key=?");
        prior.bind(1, input.requestKey);
        if (prior.next()) {
            if (prior.string(1) != input.workspaceId) return {};
            conversation = prior.string(0);
        } else {
            conversation = createConversation(conversationTitle(input.prompt), input.workspaceId);
            Statement link(db, "INSERT INTO first_submissions(request_key,conversation,initial_workspace) VALUES(?,?,?)");
            link.bind(1, input.requestKey);
            link.bind(2, conversation);
            link.bind(3, input.workspaceId);
            link.next();
        }
    }
    const auto current = this->conversation(conversation);
    if (!current || current->archived || current->workspaceId != input.workspaceId) return {};
    auto admitted = submitWorkflowRun(db, history, conversation, input, std::move(templateId),
                                      std::move(fields), inputDigest, fieldBytes);
    if (!admitted) return {};
    transaction.commit();
    return admitted;
}

HistoryAdmission HistoryStore::submitTeamText(const QString& conversationId, const QString& requestKey, const QString& text,
    const QString& summarySkillToken, const QString& provider, const QString& model, const QString& endpoint,
    ports::TeamTextIdentity* output, const QString& workspaceId)
{
    const auto definition = QString::fromLatin1(ports::teamTextDefinitionId);
    const auto textDigest = ports::teamTextInputDigest(text);
    const auto history = reminderScope();
    require(output && !history.isEmpty() && !requestKey.isEmpty() && !textDigest.isEmpty() &&
            validWorkflowRoute(provider, model, endpoint) &&
            ports::validTeamTextDefinition({definition, QStringLiteral("审阅与摘要"), summarySkillToken}),
            "Invalid team text admission");
    const HistorySubmission input{conversationId, requestKey, text, provider, model, endpoint, {}, "agent",
                                  QString::fromLatin1(teamTextPreset), workspaceId};
    const auto hash = digest(fingerprint(input) + ':' + summarySkillToken.toUtf8());
    auto* db = database_->handle;
    Transaction transaction(db);

    auto conversation = conversationId;
    if (conversation.isEmpty()) {
        Statement prior(db, "SELECT conversation,initial_workspace FROM first_submissions WHERE request_key=?");
        prior.bind(1, requestKey);
        if (prior.next()) {
            require(prior.string(1) == workspaceId, "Team text request refers to another workspace");
            conversation = prior.string(0);
        } else {
            conversation = createConversation(conversationTitle(text), workspaceId);
            Statement link(db, "INSERT INTO first_submissions(request_key,conversation,initial_workspace) VALUES(?,?,?)");
            link.bind(1, requestKey);
            link.bind(2, conversation);
            link.bind(3, workspaceId);
            link.next();
        }
    }
    const auto owner = this->conversation(conversation);
    require(owner && !owner->archived && owner->workspaceId == workspaceId, "Team text conversation scope changed");

    auto admitted = submitInConversation(db, input, conversation, hash);
    ports::TeamTextIdentity identity{{history, conversation, workspaceId, admitted.taskId, admitted.runId},
        definition, summarySkillToken, textDigest, {}};
    identity.modelBindingSha256 = ports::teamTextModelBindingDigest(identity, provider, model, endpoint);
    require(ports::validTeamTextIdentity(identity), "Could not bind team text admission");
    if (admitted.replayed) {
        const auto saved = readTeamRun(db, admitted.runId);
        require(saved && ports::sameTeamTextIdentity(saved->identity, identity) &&
                readTeamRoles(db, identity).has_value(), "Missing original team text admission");
    } else {
        Statement parent(db, R"sql(INSERT INTO team_text_runs_v1
            (run,history_id,workspace,definition,summary_token,input_digest,binding_digest) VALUES(?,?,?,?,?,?,?))sql");
        parent.bind(1, admitted.runId);
        parent.bind(2, history);
        parent.bind(3, workspaceId);
        parent.bind(4, definition);
        parent.bind(5, summarySkillToken);
        parent.bind(6, identity.inputSha256);
        parent.bind(7, identity.modelBindingSha256);
        parent.next();
        Statement child(db, "INSERT INTO team_text_roles_v1(run,role,child,status) VALUES(?,?,?,'pending')");
        for (const auto role : teamRoles) {
            child.bind(1, admitted.runId);
            child.bind(2, ports::teamTextRoleId(role));
            child.bind(3, ports::teamTextChildId(identity, role));
            child.next();
            child.reset();
        }
    }
    transaction.commit();
    *output = std::move(identity);
    return admitted;
}

bool HistoryStore::teamTextCurrent(const ports::TeamTextIdentity& identity) const
{
    if (!ports::validTeamTextIdentity(identity)) return false;
    auto* db = database_->handle;
    const auto saved = readTeamRun(db, identity.owner.runId);
    return saved && ownsTeamRun(*saved, identity, reminderScope()) && liveTeamScope(*saved) &&
        !saved->stop && saved->publicStatus == "running" && readTeamRoles(db, identity).has_value();
}

bool HistoryStore::claimTeamTextRole(const ports::TeamTextChild& child)
{
    if (!ports::validTeamTextChild(child)) return false;
    auto* db = database_->handle;
    Transaction transaction(db);
    if (!teamTextCurrent(child.parent)) return false;
    Statement claim(db, "UPDATE team_text_roles_v1 SET status='reserved' WHERE run=? AND role=? AND child=? AND status='pending'");
    claim.bind(1, child.parent.owner.runId);
    claim.bind(2, ports::teamTextRoleId(child.role));
    claim.bind(3, child.childId);
    claim.next();
    if (sqlite3_changes(db) != 1) return false;
    transaction.commit();
    return true;
}

bool HistoryStore::settleTeamTextRole(const ports::TeamTextRoleResult& result, const ModelUsage& usage)
{
    if (!validTeamOutcome(result) || !validModelUsage(usage) || usage.completedCalls > 1) return false;
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto& identity = result.child.parent;
    const auto& run = identity.owner.runId;
    const auto saved = readTeamRun(db, run);
    if (!saved || !ownsTeamRun(*saved, identity, reminderScope()) || !liveTeamScope(*saved) || saved->stop ||
        (saved->publicStatus != "running" && (saved->publicStatus != "cancelling" || result.status == TeamStatus::Completed)) ||
        !readTeamRoles(db, identity).has_value()) return false;
    if (!saveTeamRole(db, run, result.child.role, "reserved",
                     {result.child.childId, teamStatus(result.status), teamError(result.error), result.text})) return false;
    writeRunUsage(db, run, accumulatedUsage(db, run, usage), false);
    transaction.commit();
    return true;
}

bool HistoryStore::finishTeamText(const ports::TeamTextIdentity& identity, const ports::TeamTextResult& result)
{
    if (!ports::validTeamTextResult(identity, result)) return false;
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto& run = identity.owner.runId;
    const auto saved = readTeamRun(db, run);
    if (!saved || !ownsTeamRun(*saved, identity, reminderScope()) || !liveTeamScope(*saved) || saved->stop ||
        (saved->publicStatus != "running" && saved->publicStatus != "cancelling")) return false;
    auto roles = readTeamRoles(db, identity);
    if (!roles) return false;
    for (std::size_t i = 0; i < teamRoles.size(); ++i) {
        auto& role = (*roles)[i];
        const auto& terminal = result.roles.at(static_cast<int>(i));
        const auto status = teamStatus(terminal.status);
        const auto error = teamError(terminal.error);
        if (settledTeamRole(role)) {
            if (role.status != status || role.error != error || role.text != terminal.text) return false;
            continue;
        }
        if (role.status != "pending" || terminal.status == TeamStatus::Completed) return false;
        const StoredTeamRole settled{role.child, status, error, {}};
        if (!saveTeamRole(db, run, teamRoles[i], role.status, settled)) return false;
        role = settled;
    }
    if (!closeTeamRun(db, *saved, *roles, false)) return false;
    transaction.commit();
    return true;
}

bool HistoryStore::requestTeamTextStop(const ports::TeamTextIdentity& identity, HistoryTeamStop stop)
{
    const auto reason = teamStopStatus(stop);
    if (reason.isEmpty() || !ports::validTeamTextIdentity(identity)) return false;
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto& run = identity.owner.runId;
    const auto saved = readTeamRun(db, run);
    if (!saved || !ownsTeamRun(*saved, identity, reminderScope()) || !liveTeamScope(*saved) ||
        (saved->publicStatus != "running" && saved->publicStatus != "cancelling") ||
        !readTeamRoles(db, identity).has_value()) return false;
    if (!saved->stop) {
        Statement record(db, "INSERT INTO team_text_stops_v1(run,reason) VALUES(?,?)");
        record.bind(1, run);
        record.bind(2, reason);
        record.next();
    }
    if (saved->publicStatus == "running" && !cancelRun(db, run)) return false;
    transaction.commit();
    return true;
}

bool HistoryStore::interruptTeamText(const ports::TeamTextIdentity& identity)
{
    if (!ports::validTeamTextIdentity(identity)) return false;
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto saved = readTeamRun(db, identity.owner.runId);
    if (!saved || identity.owner.historyId != reminderScope() || !ports::sameTeamTextIdentity(saved->identity, identity)) return false;
    if (saved->finalized) {
        transaction.commit();
        return true;
    }
    const auto roles = readTeamRoles(db, identity);
    if (!roles || !interruptStoredTeamRun(db, *saved, *roles)) return false;
    transaction.commit();
    return true;
}

QVector<HistoryWorkflow> HistoryStore::workflows(const QString& conversation, bool archived, const QString& actualWorkspace) const
{
    return readWorkflows(database_->handle, reminderScope(), conversation, archived, actualWorkspace);
}

std::optional<HistoryWorkflow> HistoryStore::claimWorkflow(const ports::WorkflowRunIdentity& identity,
                                                            const std::optional<HistoryWorkflowExecution>& execution)
{
    auto* db = database_->handle;
    Transaction transaction(db);
    auto record = readAuthorizedWorkflow(db, identity, reminderScope());
    if (!record || !workflowExecutionAllowed(db, *record, execution) || !claimInterruptedWorkflowRun(db, *record)) return {};
    transaction.commit();
    return record;
}

bool HistoryStore::canExecuteWorkflow(const ports::WorkflowRunIdentity& identity, const HistoryWorkflowExecution& execution) const
{
    auto* db = database_->handle;
    const auto record = readAuthorizedWorkflow(db, identity, reminderScope());
    return record && workflowExecutionAllowed(db, *record, execution);
}

bool HistoryStore::saveWorkflowSnapshot(const ports::WorkflowRunSnapshot& snapshot, bool inspectedTerminal)
{
    const auto status = workflowStatusName(snapshot.status);
    if (status.isEmpty() || !snapshot.report.isValidUtf16() || snapshot.report.toUtf8().size() > maxWorkflowReportBytes ||
        (snapshot.status == WorkflowStatus::Completed ? snapshot.report.trimmed().isEmpty() : !snapshot.report.isEmpty())) return false;
    if (snapshot.status == WorkflowStatus::Completed && (snapshot.stages.isEmpty() ||
        std::any_of(snapshot.stages.cbegin(), snapshot.stages.cend(), [](const auto& stage) {
            return stage.status != WorkflowStatus::Completed ||
                std::any_of(stage.members.cbegin(), stage.members.cend(), [](const auto& member) {
                    return member.status != WorkflowStatus::Completed;
                });
        }))) return false;

    auto* db = database_->handle;
    Transaction transaction(db);
    const auto& identity = snapshot.identity;
    const auto record = readAuthorizedWorkflow(db, identity, reminderScope());
    if (!record) return false;
    const auto before = record->snapshot.status;
    const auto& previous = record->snapshot.stages;
    const auto& stages = snapshot.stages.isEmpty() && snapshot.status != WorkflowStatus::Completed ? previous : snapshot.stages;
    const auto encoded = encodeWorkflowStages(stages);
    if (encoded.isEmpty() || encoded.size() > maxWorkflowStagesBytes) return false;

    if (workflowTerminal(before)) {
        return before == snapshot.status && record->snapshot.report == snapshot.report && encodeWorkflowStages(previous) == encoded;
    }
    if (before == WorkflowStatus::Interrupted && (!inspectedTerminal || !workflowTerminal(snapshot.status))) return false;
    if (before == WorkflowStatus::Running && snapshot.status == WorkflowStatus::Pending) return false;
    if (!previous.isEmpty()) {
        if (stages.size() != previous.size()) return false;
        for (int i = 0; i < stages.size(); ++i) {
            const auto& saved = previous.at(i);
            const auto& incoming = stages.at(i);
            if (saved.id != incoming.id || saved.label != incoming.label || saved.members.size() != incoming.members.size() ||
                (saved.status == WorkflowStatus::Completed && incoming.status != WorkflowStatus::Completed)) return false;
            for (int member = 0; member < saved.members.size(); ++member) {
                const auto& oldMember = saved.members.at(member);
                const auto& newMember = incoming.members.at(member);
                if (oldMember.id != newMember.id || oldMember.label != newMember.label ||
                    (oldMember.status == WorkflowStatus::Completed && newMember.status != WorkflowStatus::Completed)) return false;
            }
        }
    }
    // A cancelling public run can only be completed by the explicit scoped cancellation path.
    if (workflowExecuting(before) && snapshot.status != WorkflowStatus::Cancelled) {
        Statement live(db, "SELECT 1 FROM runs WHERE id=? AND status='running'");
        live.bind(1, identity.owner.runId);
        if (!live.next()) return false;
    }
    Statement update(db, R"sql(UPDATE workflow_template_runs_v1 SET status=?,stages=? WHERE run=? AND status=? AND revoked=0)sql");
    update.bind(1, status);
    update.bind(2, encoded);
    update.bind(3, identity.owner.runId);
    update.bind(4, workflowStatusName(before));
    update.next();
    if (sqlite3_changes(db) != 1 ||
        !updateWorkflowPublicRun(db, identity.owner.runId, before, snapshot.status, snapshot.report)) return false;
    if (snapshot.status == WorkflowStatus::Interrupted || workflowTerminal(snapshot.status)) {
        Statement close(db, "UPDATE workflow_stage_attempts_v1 SET closed=1 WHERE run=? AND response IS NULL AND closed=0");
        close.bind(1, identity.owner.runId);
        close.next();
    }
    if (workflowTerminal(snapshot.status)) writeRunUsage(db, identity.owner.runId, accumulatedUsage(db, identity.owner.runId), true);
    transaction.commit();
    return true;
}

bool HistoryStore::cancelWorkflow(const ports::WorkflowRunIdentity& identity)
{
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto record = readAuthorizedWorkflow(db, identity, reminderScope());
    if (!record || !cancelWorkflowRun(db, *record)) return false;
    transaction.commit();
    return true;
}

std::optional<QJsonObject> HistoryStore::workflowExtraction(const ports::WorkflowRunIdentity& identity) const
{
    auto* db = database_->handle;
    if (!readAuthorizedWorkflow(db, identity, reminderScope())) return {};
    Statement result(db, R"sql(SELECT response,response_digest,payload_digest FROM workflow_stage_attempts_v1
        WHERE run=? AND stage=? AND response IS NOT NULL ORDER BY attempt DESC LIMIT 1)sql");
    result.bind(1, identity.owner.runId);
    result.bind(2, QString::fromLatin1(extractionStage));
    if (!result.next()) return {};
    return readWorkflowStageReceipt(result, 0, identity, QString::fromLatin1(extractionStage), result.bytes(2));
}

bool HistoryStore::workflowHasAttempts(const ports::WorkflowRunIdentity& identity) const
{
    auto* db = database_->handle;
    if (!readAuthorizedWorkflow(db, identity, reminderScope())) return false;
    Statement query(db, "SELECT 1 FROM workflow_stage_attempts_v1 WHERE run=? LIMIT 1");
    query.bind(1, identity.owner.runId);
    return query.next();
}

std::optional<HistoryWorkflowStageAdmission> HistoryStore::reserveWorkflowStage(
    const ports::WorkflowRunIdentity& identity, const QString& stageId, int attempt, const QByteArray& payloadDigest,
    const std::optional<HistoryWorkflowExecution>& execution)
{
    if (!ports::validWorkflowId(stageId) || attempt < 1 || !hexDigest(payloadDigest)) return {};
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto record = readAuthorizedWorkflow(db, identity, reminderScope());
    if (!record || !workflowExecuting(record->snapshot.status) || !workflowExecutionAllowed(db, *record, execution)) return {};
    Statement live(db, "SELECT 1 FROM runs WHERE id=? AND status='running'");
    live.bind(1, identity.owner.runId);
    if (!live.next()) return {};
    Statement latest(db, R"sql(SELECT attempt,payload_digest,(response IS NULL AND closed=0) FROM workflow_stage_attempts_v1
        WHERE run=? AND stage=? ORDER BY attempt DESC LIMIT 1)sql");
    latest.bind(1, identity.owner.runId);
    latest.bind(2, stageId);
    if (latest.next() && (latest.number(0) >= attempt || latest.bytes(1) != payloadDigest || latest.number(2) != 0)) return {};

    Statement prior(db, R"sql(SELECT response,response_digest FROM workflow_stage_attempts_v1
        WHERE run=? AND stage=? AND payload_digest=? AND response IS NOT NULL ORDER BY attempt DESC LIMIT 1)sql");
    prior.bind(1, identity.owner.runId);
    prior.bind(2, stageId);
    prior.bind(3, payloadDigest);
    std::optional<QJsonObject> cached;
    if (prior.next()) {
        cached = readWorkflowStageReceipt(prior, 0, identity, stageId, payloadDigest);
        if (!cached) return {};
    }
    Statement add(db, R"sql(INSERT INTO workflow_stage_attempts_v1
        (run,stage,attempt,payload_digest,response,response_digest) VALUES(?,?,?,?,?,?))sql");
    add.bind(1, identity.owner.runId);
    add.bind(2, stageId);
    add.bind(3, qint64(attempt));
    add.bind(4, payloadDigest);
    if (cached) {
        add.bind(5, prior.bytes(0));
        add.bind(6, prior.bytes(1));
    } else {
        add.bindNull(5);
        add.bindNull(6);
    }
    add.next();
    transaction.commit();
    return HistoryWorkflowStageAdmission{std::move(cached)};
}

bool HistoryStore::finishWorkflowStage(const ports::WorkflowRunIdentity& identity, const QString& stageId, int attempt,
                                        const QByteArray& payloadDigest, QJsonObject output, const ModelUsage& usage,
                                        const std::optional<HistoryWorkflowExecution>& execution)
{
    if (!ports::validWorkflowId(stageId) || attempt < 1 || !hexDigest(payloadDigest) || output.isEmpty()) return false;
    const auto encoded = QJsonDocument(output).toJson(QJsonDocument::Compact);
    if (encoded.size() > maxWorkflowStageBytes || QJsonDocument::fromJson(encoded).object() != output) return false;
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto record = readAuthorizedWorkflow(db, identity, reminderScope());
    if (!record || !workflowExecuting(record->snapshot.status) || !workflowExecutionAllowed(db, *record, execution)) return false;
    Statement save(db, R"sql(UPDATE workflow_stage_attempts_v1 SET response=?1,response_digest=?2
        WHERE run=?3 AND stage=?4 AND attempt=?5 AND payload_digest=?6 AND response IS NULL AND closed=0
          AND EXISTS(SELECT 1 FROM runs WHERE id=?3 AND status='running')
          AND NOT EXISTS(SELECT 1 FROM workflow_stage_attempts_v1 newer WHERE newer.run=?3 AND newer.stage=?4 AND newer.attempt>?5))sql");
    save.bind(1, encoded);
    save.bind(2, workflowStageReceiptDigest(identity, stageId, payloadDigest, output));
    save.bind(3, identity.owner.runId);
    save.bind(4, stageId);
    save.bind(5, qint64(attempt));
    save.bind(6, payloadDigest);
    save.next();
    if (sqlite3_changes(db) != 1) return false;
    writeRunUsage(db, identity.owner.runId, accumulatedUsage(db, identity.owner.runId, usage), false);
    transaction.commit();
    return true;
}

QString HistoryStore::templateScheduleScope(bool recurring) const
{
    return templateTimingScope(reminderScope(), recurring);
}

std::optional<HistoryTemplateSchedule> HistoryStore::saveTemplateSchedule(const HistoryTemplateScheduleGrant& grant,
                                                                         qint64 nowUtcMs)
{
    const auto history = reminderScope();
    if (!templateDefinitionValid(grant.definition, history) || grant.templateId != QLatin1String(scheduledTemplateId) ||
        !scheduledText(grant.title, 160) || !localModelRouteValid(grant.route) || !validScheduledTemplateFields(grant.fields) ||
        grant.expiresAtUtcMs > lastScheduleUtcMs || grant.maxAdmitted <= 0 || nowUtcMs <= 0 || nowUtcMs > lastScheduleUtcMs) return {};
    const auto fieldBytes = encodeWorkflowFields(grant.fields);
    const auto inputDigest = ports::workflowInputDigest(grant.templateId, grant.fields);
    const auto timing = templateTiming(grant.definition);
    if (inputDigest.isEmpty() || fieldBytes.size() > maxWorkflowFieldsBytes ||
        (timing.dueAtUtcMs && (grant.maxAdmitted != 1 || timing.dueAtUtcMs >= grant.expiresAtUtcMs))) return {};

    auto* db = database_->handle;
    Transaction transaction(db);
    const auto target = conversation(timing.conversation);
    if (!target || target->archived || target->workspaceId != grant.workspaceId) return {};
    if (const auto existing = findTemplateSchedule(db, timing.scope, timing.id)) {
        const auto& saved = existing->view;
        if (!sameTemplateTiming(timing, templateTiming(saved.definition)) || saved.workspaceId != grant.workspaceId ||
            saved.title != grant.title || saved.templateId != grant.templateId || existing->digest != inputDigest ||
            !sameScheduledRoute(saved.route, grant.route) || saved.expiresAtUtcMs != grant.expiresAtUtcMs ||
            saved.maxAdmitted != grant.maxAdmitted) return {};
        transaction.commit();
        return saved;
    }
    if (findTemplateSchedule(db, templateTimingScope(history, timing.dueAtUtcMs > 0), timing.id)) return {};
    if (nowUtcMs >= grant.expiresAtUtcMs || (timing.dueAtUtcMs && timing.dueAtUtcMs <= nowUtcMs)) return {};
    Statement insert(db, R"sql(INSERT INTO template_schedule_grants_v1(scope,id,conversation,workspace,due_ms,calendar_rule,
        title,template,provider,model,endpoint,fields,input_digest,approved_ms,expires_ms,max_admitted,state)
        VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,'arming'))sql");
    insert.bind(1, timing.scope);
    insert.bind(2, timing.id);
    insert.bind(3, timing.conversation);
    insert.bind(4, grant.workspaceId);
    insert.bind(5, timing.dueAtUtcMs);
    insert.bind(6, timing.calendar);
    insert.bind(7, grant.title);
    insert.bind(8, grant.templateId);
    insert.bind(9, grant.route.provider);
    insert.bind(10, grant.route.model);
    insert.bind(11, grant.route.endpoint);
    insert.bind(12, fieldBytes);
    insert.bind(13, inputDigest);
    insert.bind(14, nowUtcMs);
    insert.bind(15, grant.expiresAtUtcMs);
    insert.bind(16, qint64(grant.maxAdmitted));
    insert.next();
    // Earlier LLM builds can read manual workflows but cannot enforce this grant.
    // Fence downgrade when the first template schedule is approved.
    execute(db, "PRAGMA user_version=11");
    transaction.commit();
    return HistoryTemplateSchedule{grant.definition, grant.workspaceId, grant.title, grant.templateId,
                                   grant.route, grant.expiresAtUtcMs, grant.maxAdmitted};
}

QVector<HistoryTemplateSchedule> HistoryStore::templateSchedules(const QString& conversation) const
{
    const auto sql = QByteArray(templateScheduleProjection) +
        "WHERE g.scope IN (?1,?2) AND (?3='' OR g.conversation=?3) ORDER BY g.approved_ms DESC,g.id";
    Statement rows(database_->handle, sql.constData());
    rows.bind(1, templateScheduleScope());
    rows.bind(2, templateScheduleScope(true));
    rows.bind(3, conversation);
    QVector<HistoryTemplateSchedule> result;
    while (rows.next()) result.append(readTemplateSchedule(rows).view);
    return result;
}

bool HistoryStore::markTemplateScheduleArmed(const TemplateScheduleDefinition& definition)
{
    if (!templateDefinitionValid(definition, reminderScope())) return false;
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto timing = templateTiming(definition);
    const auto saved = findTemplateSchedule(db, timing.scope, timing.id);
    if (!saved || !sameTemplateTiming(timing, templateTiming(saved->view.definition)) ||
        (saved->view.state != TemplateScheduleState::Arming && saved->view.state != TemplateScheduleState::Armed)) return false;
    setTemplateScheduleState(db, timing, TemplateScheduleState::Armed, false);
    transaction.commit();
    return true;
}

bool HistoryStore::markTemplateScheduleUnavailable(const TemplateScheduleDefinition& definition, TemplateScheduleState state)
{
    if ((state != TemplateScheduleState::InvalidRule && state != TemplateScheduleState::Missed) ||
        !templateDefinitionValid(definition, reminderScope())) return false;
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto timing = templateTiming(definition);
    const auto saved = findTemplateSchedule(db, timing.scope, timing.id);
    if (!saved || !sameTemplateTiming(timing, templateTiming(saved->view.definition)) || saved->view.admittedCount ||
        (saved->view.state != state && saved->view.state != TemplateScheduleState::Arming &&
         saved->view.state != TemplateScheduleState::Armed)) return false;
    setTemplateScheduleState(db, timing, state, true);
    transaction.commit();
    return true;
}

TemplateScheduleResolution HistoryStore::resolveTemplateSchedule(const TemplateScheduleEntry& entry, const HistoryScheduledRoute& route,
                                                                 bool mayAdmit, qint64 nowUtcMs)
{
    using Decision = TemplateScheduleResolution::Decision;
    const auto history = reminderScope();
    const auto* recurring = std::get_if<RecurringEntry>(&entry);
    if (recurring ? !recurringPending(*recurring, templateTimingScope(history, true), nowUtcMs) :
                    !scheduledPending(std::get<ScheduledEntry>(entry), templateTimingScope(history, false), nowUtcMs)) return {};
    const auto definition = std::visit([](const auto& value) -> TemplateScheduleDefinition { return value.definition; }, entry);
    const auto timing = templateTiming(definition);
    const auto due = std::visit([](const auto& value) { return value.pendingAtUtcMs; }, entry);
    const TemplateScheduleOccurrence key{timing.scope, timing.id, due};
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto saved = findTemplateSchedule(db, timing.scope, timing.id, true);
    if (!saved || !sameTemplateTiming(timing, templateTiming(saved->view.definition)) ||
        due <= saved->approvedAtUtcMs || (recurring && recurring->firstAtUtcMs <= saved->approvedAtUtcMs)) return {};
    const auto& grant = saved->view;

    Statement known(db, "SELECT 1 FROM template_schedule_occurrences_v1 WHERE scope=? AND schedule=? AND due_ms=?");
    bindTemplateOccurrence(known, key);
    if (known.next()) {
        transaction.commit();
        return {Decision::AckExisting, key};
    }
    const auto skip = [&] {
        recordTemplateOccurrence(db, key);
        transaction.commit();
        return TemplateScheduleResolution{Decision::AckSkipped, key};
    };
    if (grant.state != TemplateScheduleState::Arming && grant.state != TemplateScheduleState::Armed) return skip();
    const auto owner = conversation(timing.conversation);
    if (!owner || owner->archived || owner->workspaceId != grant.workspaceId) {
        terminateTemplateSchedule(db, history, grant, TemplateScheduleState::ScopeChanged);
        return skip();
    }
    if (nowUtcMs >= grant.expiresAtUtcMs) {
        terminateTemplateSchedule(db, history, grant, TemplateScheduleState::Expired);
        return skip();
    }
    if (!sameScheduledRoute(grant.route, route)) {
        terminateTemplateSchedule(db, history, grant, TemplateScheduleState::RouteChanged);
        return skip();
    }
    if (grant.admittedCount >= grant.maxAdmitted) {
        setTemplateScheduleState(db, timing, TemplateScheduleState::Exhausted, true);
        return skip();
    }
    if (recurring) {
        Statement newer(db, "SELECT 1 FROM template_schedule_occurrences_v1 WHERE scope=? AND schedule=? AND due_ms>?");
        bindTemplateOccurrence(newer, key);
        if ((recurring->nextAtUtcMs && recurring->nextAtUtcMs <= nowUtcMs) || newer.next()) return skip();
    }
    if (!mayAdmit || !scheduledConversationIdle(db, timing.conversation)) return {};
    auto fields = readWorkflowFields(saved->fields);
    require(fields && ports::workflowInputDigest(grant.templateId, *fields) == saved->digest,
            "Template schedule input no longer matches its approval");
    const auto requestKey = QLatin1String(templateScheduleRequestPrefix) +
        QStringLiteral("%1/%2/%3").arg(timing.scope, timing.id).arg(due);
    HistorySubmission submission{timing.conversation, requestKey, grant.title, route.provider, route.model, route.endpoint,
                                 {}, "agent", "workflow-template"};
    submission.workspaceId = grant.workspaceId;
    const auto admitted = submitWorkflowRun(db, history, timing.conversation, submission, grant.templateId, std::move(*fields),
                                            saved->digest, saved->fields);
    require(admitted && !admitted->admission.replayed, "Template Run admission is missing its occurrence");
    recordTemplateOccurrence(db, key, admitted->admission.runId);
    const bool exhausted = grant.admittedCount + 1 == grant.maxAdmitted;
    setTemplateScheduleState(db, timing, exhausted ? TemplateScheduleState::Exhausted : TemplateScheduleState::Armed, exhausted);
    transaction.commit();
    return {Decision::AckAdmitted, key};
}

QVector<PendingTemplateScheduleDispatch> HistoryStore::pendingTemplateScheduleDispatches() const
{
    Statement rows(database_->handle, R"sql(SELECT o.scope,o.schedule,o.due_ms,o.acknowledged
        FROM template_schedule_occurrences_v1 o JOIN template_schedule_grants_v1 g ON g.scope=o.scope AND g.id=o.schedule
        JOIN workflow_template_runs_v1 w ON w.run=o.run JOIN conversations c ON c.id=g.conversation
        WHERE o.scope IN (?,?) AND o.dispatch_started=0 AND g.state IN ('armed','exhausted')
            AND w.status IN ('pending','running','interrupted') AND w.revoked=0
            AND c.archived=0 AND ifnull(c.workspace,'')=g.workspace ORDER BY o.due_ms)sql");
    rows.bind(1, templateScheduleScope());
    rows.bind(2, templateScheduleScope(true));
    QVector<PendingTemplateScheduleDispatch> result;
    while (rows.next()) result.append({{rows.string(0), rows.string(1), rows.number(2)}, rows.number(3) != 0});
    return result;
}

bool HistoryStore::confirmTemplateScheduleAck(const TemplateScheduleOccurrence& key)
{
    if (!validTemplateOccurrence(key, reminderScope())) return false;
    auto* db = database_->handle;
    Statement confirm(db, "UPDATE template_schedule_occurrences_v1 SET acknowledged=1 "
                          "WHERE scope=? AND schedule=? AND due_ms=? AND disposition='admitted'");
    bindTemplateOccurrence(confirm, key);
    confirm.next();
    return sqlite3_changes(db) == 1;
}

std::optional<HistoryWorkflow> HistoryStore::claimTemplateScheduleDispatch(const TemplateScheduleOccurrence& key,
    const HistoryScheduledRoute& route, qint64 nowUtcMs)
{
    const auto history = reminderScope();
    if (!validTemplateOccurrence(key, history)) return {};
    auto* db = database_->handle;
    Transaction transaction(db);
    Statement due(db, R"sql(SELECT o.run,g.conversation,g.workspace FROM template_schedule_occurrences_v1 o
        JOIN template_schedule_grants_v1 g ON g.scope=o.scope AND g.id=o.schedule
        WHERE o.scope=? AND o.schedule=? AND o.due_ms=? AND o.acknowledged=1 AND o.dispatch_started=0 AND o.run IS NOT NULL)sql");
    bindTemplateOccurrence(due, key);
    if (!due.next()) return {};
    auto records = readWorkflows(db, history, due.string(1), false, due.string(2), due.string(0));
    if (records.isEmpty()) return {};
    auto& record = records.front();
    if (record.revoked || !record.schedule || !workflowExecutionAllowed(db, record, HistoryWorkflowExecution{route, nowUtcMs}, false)) return {};
    if (record.snapshot.status == WorkflowStatus::Interrupted) {
        if (!claimInterruptedWorkflowRun(db, record)) return {};
    } else {
        if (record.snapshot.status != WorkflowStatus::Pending) return {};
        Statement start(db, R"sql(UPDATE workflow_template_runs_v1 SET status='running' WHERE run=?1 AND status='pending' AND revoked=0
            AND EXISTS(SELECT 1 FROM runs own WHERE own.id=?1 AND own.status='running' AND NOT EXISTS(
                SELECT 1 FROM runs other WHERE other.conversation=own.conversation AND other.id<>own.id
                    AND other.status IN ('running','cancelling','awaiting_input'))))sql");
        start.bind(1, record.admission.runId);
        start.next();
        if (sqlite3_changes(db) != 1) return {};
        record.snapshot.status = WorkflowStatus::Running;
    }
    Statement claim(db, "UPDATE template_schedule_occurrences_v1 SET dispatch_started=1 "
                        "WHERE scope=? AND schedule=? AND due_ms=? AND acknowledged=1 AND dispatch_started=0");
    bindTemplateOccurrence(claim, key);
    claim.next();
    if (sqlite3_changes(db) != 1) return {};
    record.schedule->dispatchStarted = true;
    transaction.commit();
    return std::move(record);
}

std::optional<QVector<ports::WorkflowRunIdentity>> HistoryStore::revokeTemplateSchedule(
    const QString& conversationId, const QString& actualWorkspace, const QString& id)
{
    if (conversationId.isEmpty() || id.isEmpty()) return {};
    const auto history = reminderScope();
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto owner = conversation(conversationId);
    if (!owner || owner->archived || owner->workspaceId != actualWorkspace) return {};
    for (bool recurring : {false, true}) {
        const auto saved = findTemplateSchedule(db, templateTimingScope(history, recurring), id);
        if (!saved || saved->view.workspaceId != actualWorkspace ||
            templateTiming(saved->view.definition).conversation != conversationId) continue;
        const auto state = saved->view.state;
        if (state != TemplateScheduleState::Cancelled && !templateGrantMayAuthorize(state)) return {};
        auto stopped = terminateTemplateSchedule(db, history, saved->view, TemplateScheduleState::Cancelled);
        transaction.commit();
        return stopped;
    }
    return {};
}

QVector<ports::WorkflowRunIdentity> HistoryStore::expireTemplateSchedules(qint64 nowUtcMs)
{
    if (nowUtcMs <= 0 || nowUtcMs > lastScheduleUtcMs) return {};
    const auto history = reminderScope();
    auto* db = database_->handle;
    Transaction transaction(db);
    QVector<ports::WorkflowRunIdentity> stopped;
    for (const auto& grant : templateSchedules()) {
        if (nowUtcMs >= grant.expiresAtUtcMs && templateGrantMayAuthorize(grant.state))
            stopped += terminateTemplateSchedule(db, history, grant, TemplateScheduleState::Expired);
    }
    transaction.commit();
    return stopped;
}

QVector<ports::WorkflowRunIdentity> HistoryStore::invalidateTemplateScheduleRoutes(const std::optional<HistoryScheduledRoute>& current)
{
    const auto history = reminderScope();
    auto* db = database_->handle;
    Transaction transaction(db);
    QVector<ports::WorkflowRunIdentity> stopped;
    for (const auto& grant : templateSchedules()) {
        if ((!current || !sameScheduledRoute(*current, grant.route)) && templateGrantMayAuthorize(grant.state))
            stopped += terminateTemplateSchedule(db, history, grant, TemplateScheduleState::RouteChanged);
    }
    transaction.commit();
    return stopped;
}

std::optional<QString> HistoryStore::firstTurnTitlePrompt(const HistoryAdmission& admission, const QString& model,
                                                          const QString& endpoint) const
{
    if (admission.replayed) return {};
    Statement candidate(database_->handle, R"sql(SELECT substr(t.prompt,1,1024)
        FROM pending_first_turn_titles p
        JOIN conversations c ON c.id=p.conversation
        JOIN runs r ON r.id=p.run AND r.conversation=c.id
        JOIN tasks t ON t.id=r.task
        WHERE c.id=? AND r.id=? AND r.task=? AND r.attempt=? AND t.model=? AND t.endpoint=?
            AND c.archived=0 AND c.title=p.fallback AND r.status='completed'
            AND t.mode='direct' AND t.provider='vllm')sql");
    candidate.bind(1, admission.conversationId);
    candidate.bind(2, admission.runId);
    candidate.bind(3, admission.taskId);
    candidate.bind(4, admission.attemptId);
    candidate.bind(5, model);
    candidate.bind(6, endpoint);
    if (!candidate.next()) return {};
    auto prompt = candidate.string(0).left(1024);
    if (!prompt.isEmpty() && prompt.at(prompt.size() - 1).isHighSurrogate()) prompt.chop(1);
    if (prompt.trimmed().isEmpty()) return {};
    return prompt;
}

bool HistoryStore::applyFirstTurnTitle(const HistoryAdmission& admission, const QString& model, const QString& endpoint,
                                       const QString& title, const std::function<bool()>& cancelled)
{
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto normalized = title.trimmed();
    const bool validTitle = !normalized.isEmpty() && normalized.size() <= 64 && title.isValidUtf16() &&
        std::none_of(title.cbegin(), title.cend(), [](QChar ch) {
            return ch.category() == QChar::Other_Control || ch.category() == QChar::Separator_Line ||
                   ch.category() == QChar::Separator_Paragraph;
        });
    const bool eligible = validTitle && firstTurnTitlePrompt(admission, model, endpoint).has_value() && !(cancelled && cancelled());
    if (eligible) {
        Statement update(db, "UPDATE conversations SET title=? WHERE id=?");
        update.bind(1, normalized);
        update.bind(2, admission.conversationId);
        update.next();
        require(sqlite3_changes(db) == 1, "Unknown conversation");
    }
    if (!admission.replayed) {
        Statement discard(db, R"sql(DELETE FROM pending_first_turn_titles WHERE conversation=? AND run=?
            AND EXISTS(SELECT 1 FROM runs r WHERE r.id=pending_first_turn_titles.run AND r.task=? AND r.attempt=?))sql");
        discard.bind(1, admission.conversationId);
        discard.bind(2, admission.runId);
        discard.bind(3, admission.taskId);
        discard.bind(4, admission.attemptId);
        discard.next();
    }
    transaction.commit();
    return eligible;
}

namespace {

const QByteArray completedDelegatedReviewRuns = R"sql(SELECT r.id,t.prompt,r.text,t.model,t.provider,t.endpoint,
        anchor.conversation,anchor.rowid
    FROM runs r JOIN tasks t ON t.id=r.task AND t.conversation=r.conversation
    JOIN conversations c ON c.id=r.conversation
    LEFT JOIN runs anchor ON anchor.id=c.source_run AND anchor.status='completed'
        AND anchor.conversation<>r.conversation AND anchor.rowid<r.rowid
    WHERE r.status='completed' AND t.mode='agent' AND t.preset='delegated-review')sql";

struct DelegatedReviewRun {
    QString id, prompt, report, model, provider, endpoint, sourceConversation;
    qint64 sourceThrough;
};

DelegatedReviewRun delegatedReviewRun(const Statement& row)
{
    return {row.string(0), row.string(1), row.string(2), row.string(3),
            row.string(4), row.string(5), row.string(6), row.number(7)};
}

struct DelegatedReviewEvents {
    QString childId, sourceRun;
};

std::optional<DelegatedReviewEvents> delegatedReviewEvents(sqlite3* db, const DelegatedReviewRun& run)
{
    Statement event(db, R"sql(SELECT kind,update_id,update_id IS NULL,text FROM events WHERE run=?
        AND (kind IN ('branch_origin','delegation_started','delegation_completed','completed')
             OR update_id IN ('delegation.started','delegation.completed')) ORDER BY seq)sql");
    event.bind(1, run.id);
    DelegatedReviewEvents result;
    bool childCompleted = false;
    bool runCompleted = false;
    while (event.next()) {
        if (runCompleted) return {};
        const auto kind = event.string(0);
        const auto updateId = event.string(1);
        const bool storeOwned = event.number(2) != 0;
        const auto text = event.string(3);
        if (kind == "branch_origin" && storeOwned && result.sourceRun.isEmpty() &&
            result.childId.isEmpty() && !text.isEmpty()) {
            result.sourceRun = text;
        } else if (kind == "delegation_started" && updateId == "delegation.started" &&
                   result.childId.isEmpty() && hexDigest(text.toLatin1())) {
            result.childId = text;
        } else if (kind == "delegation_completed" && updateId == "delegation.completed" &&
                   !result.childId.isEmpty() && text == result.childId && !childCompleted) {
            childCompleted = true;
        } else if (kind == "completed" && storeOwned && childCompleted && text == run.report &&
                   !text.trimmed().isEmpty()) {
            runCompleted = true;
        } else {
            return {};
        }
    }
    if (!runCompleted) return {};
    return result;
}

bool hasDelegatedReviewOrigin(sqlite3* db, const DelegatedReviewRun& selected, const DelegatedReviewEvents& selectedEvents)
{
    if (selectedEvents.sourceRun.isEmpty()) return selectedEvents.childId == ports::delegatedReviewChildId(selected.id);
    auto run = selected;
    auto events = selectedEvents;
    const QByteArray sourceQuery = completedDelegatedReviewRuns + " AND r.id=? AND r.conversation=? AND r.rowid<=?";
    while (!events.sourceRun.isEmpty()) {
        if (run.sourceConversation.isEmpty()) return false;
        // Each hop stays within the immediate parent and at or before its completed branch point.
        // The join requires that point to precede this run, so the lineage strictly descends.
        Statement source(db, sourceQuery.constData());
        source.bind(1, events.sourceRun);
        source.bind(2, run.sourceConversation);
        source.bind(3, run.sourceThrough);
        if (!source.next()) return false;
        run = delegatedReviewRun(source);
        if (run.prompt != selected.prompt || run.report != selected.report || run.model != selected.model ||
            run.provider != selected.provider || run.endpoint != selected.endpoint) return false;
        const auto sourceEvents = delegatedReviewEvents(db, run);
        if (!sourceEvents || sourceEvents->childId != selectedEvents.childId) return false;
        events = *sourceEvents;
    }
    return events.childId == ports::delegatedReviewChildId(run.id);
}

} // namespace

QVector<HistoryDelegatedReview> HistoryStore::delegatedReviews(const QString& conversationId) const
{
    auto* db = database_->handle;
    const QByteArray query = completedDelegatedReviewRuns + " AND r.conversation=? ORDER BY r.rowid";
    Statement runs(db, query.constData());
    runs.bind(1, conversationId);
    QVector<HistoryDelegatedReview> result;
    while (runs.next()) {
        const auto run = delegatedReviewRun(runs);
        const auto events = delegatedReviewEvents(db, run);
        if (events && hasDelegatedReviewOrigin(db, run, *events)) {
            result.append({run.id, events->childId, run.prompt, run.report, run.model, !events->sourceRun.isEmpty()});
        }
    }
    return result;
}

QVector<HistoryTeamResultLink> HistoryStore::teamResultLinks(const QString& conversationId, bool archived,
                                                           const QString& workspaceId) const
{
    const auto history = reminderScope();
    if (history.isEmpty()) return {};

    // The catalog needs only stable identity and terminal state. Validate the route and body when a role is opened.
    Statement links(database_->handle, R"sql(SELECT x.history_id,r.conversation,x.workspace,r.task,r.id,x.definition,
        x.summary_token,x.input_digest,x.binding_digest,role.role,role.child
        FROM runs r JOIN conversations c ON c.id=r.conversation
        JOIN tasks t ON t.id=r.task AND t.conversation=r.conversation
        JOIN team_text_runs_v1 x ON x.run=r.id JOIN team_text_roles_v1 role ON role.run=r.id
        WHERE r.conversation=? AND c.archived=? AND ifnull(c.workspace,'')=? AND x.workspace=? AND x.history_id=?
            AND t.mode='agent' AND t.preset='team-text' AND x.finalized=1
            AND r.status IN ('completed','failed','cancelled','interrupted')
            AND role.status IN ('completed','failed','cancelled','interrupted') AND length(role.outcome_digest)=64
            AND role.role IN ('reviewer','summarizer')
        ORDER BY r.rowid,CASE role.role WHEN 'reviewer' THEN 0 ELSE 1 END)sql");
    links.bind(1, conversationId);
    links.bind(2, qint64(archived));
    links.bind(3, workspaceId);
    links.bind(4, workspaceId);
    links.bind(5, history);
    QVector<HistoryTeamResultLink> result;
    while (links.next()) {
        const auto identity = teamIdentityFromRow(links);
        const auto role = links.string(9) == "reviewer" ? TeamRole::Reviewer : TeamRole::Summarizer;
        const auto child = links.string(10);
        if (!child.isEmpty() && child == ports::teamTextChildId(identity, role))
            result.append({identity.owner.runId, child, role});
    }
    return result;
}

std::optional<HistoryTeamBoardRun> HistoryStore::teamBoardRun(const QString& conversationId, const QString& runId,
                                                             bool archived, const QString& workspaceId) const
{
    if (runId.isEmpty() || conversationId.isEmpty()) return {};
    const auto saved = readTeamRun(database_->handle, runId);
    if (!saved || !matchesTeamReadScope(*saved, reminderScope(), conversationId, archived, workspaceId)) return {};
    const bool live = !saved->finalized && liveTeamScope(*saved) &&
        (saved->publicStatus == "running" || saved->publicStatus == "cancelling");
    if (!live && !sealedTeamRun(*saved)) return {};
    return HistoryTeamBoardRun{saved->identity, saved->prompt, saved->model, live};
}

std::optional<HistoryTeamRoleResult> HistoryStore::teamRoleResult(const QString& conversationId, const QString& runId,
                                                                const QString& childId, bool archived,
                                                                const QString& workspaceId) const
{
    auto* db = database_->handle;
    const auto saved = readTeamRun(db, runId);
    if (!saved || !sealedTeamRun(*saved) ||
        !matchesTeamReadScope(*saved, reminderScope(), conversationId, archived, workspaceId)) return {};
    const auto& identity = saved->identity;

    Statement result(db, R"sql(SELECT role,child,status,error,text,outcome_digest FROM team_text_roles_v1
        WHERE run=? AND child=? AND role IN ('reviewer','summarizer')
            AND status IN ('completed','failed','cancelled','interrupted'))sql");
    result.bind(1, runId);
    result.bind(2, childId);
    if (!result.next()) return {};
    const auto role = result.string(0) == "reviewer" ? TeamRole::Reviewer : TeamRole::Summarizer;
    const auto outcome = readStoredTeamRole(result, identity, role);
    if (!outcome) return {};
    return HistoryTeamRoleResult{saved->prompt, outcome->text, saved->model, outcome->status, outcome->error, role};
}

std::optional<HistoryWorkspaceSearchRecord> HistoryStore::workspaceSearchRecord(
    const QString& conversationId, const QString& runId) const
{
    if (const auto skill = searchSkillRun(database_->handle, runId)) {
        if (skill->status != "completed" || skill->conversationId != conversationId) return {};
        const auto scope = searchSkillScope(database_->handle, runId, *skill, reminderScope());
        const auto metadata = ownedEventText(database_->handle, runId, QStringLiteral("workspace_search_result"));
        const auto decision = ownedEventText(database_->handle, runId, searchSkillDecisionKind);
        if (!scope || !metadata || !decision || !approvedSearchSkillDecision(*decision, *scope) || !validSearchSkillMetadata(*metadata, *scope))
            return {};
        return HistoryWorkspaceSearchRecord{*metadata, {}};
    }

    Statement goalRecord(database_->handle, R"sql(SELECT compact.text,w.id,w.root_path,w.root_identity
        FROM goal_rounds g JOIN runs r ON r.id=g.run JOIN tasks t ON t.id=r.task AND t.conversation=r.conversation
        JOIN conversations c ON c.id=r.conversation JOIN workspaces w ON w.id=c.workspace
        JOIN events compact ON compact.run=r.id AND compact.kind='goal_workspace_search_result' AND compact.update_id IS NULL
        WHERE r.id=? AND r.conversation=? AND r.status='completed' AND t.mode='goal'
            AND length(CAST(compact.text AS BLOB)) BETWEEN 1 AND 16384
            AND NOT EXISTS(SELECT 1 FROM events origin WHERE origin.run=r.id AND origin.kind='branch_origin'))sql");
    goalRecord.bind(1, runId);
    goalRecord.bind(2, conversationId);
    if (goalRecord.next()) {
        const auto metadata = goalRecord.string(0);
        const auto document = QJsonDocument::fromJson(metadata.toUtf8());
        const auto compact = document.object();
        const ports::WorkspaceSearchScope scope{goalRecord.string(1), {goalRecord.string(2), goalRecord.string(3)},
                                                compact.value("directory").toString()};
        if (goalRecord.next() || !compact.value("directory").isString() || compact.value("workspace").toString() != scope.workspaceId ||
            scope.root.path.isEmpty() || scope.root.identity.isEmpty() ||
            compact.value("scope_sha256").toString().toLatin1() != ports::workspaceSearchScopeDigest(scope)) return {};
        return HistoryWorkspaceSearchRecord{metadata, {}};
    }

    Statement record(database_->handle, R"sql(SELECT compact.text,artifact.text,w.id,w.root_path,w.root_identity
        FROM runs r JOIN tasks t ON t.id=r.task JOIN conversations c ON c.id=r.conversation
        JOIN events compact ON compact.run=r.id AND compact.kind='workspace_search_result' AND compact.update_id IS NULL
        LEFT JOIN events artifact ON artifact.run=r.id AND artifact.kind='workspace_search_artifact' AND artifact.update_id IS NULL
        LEFT JOIN workspaces w ON w.id=c.workspace
        WHERE r.id=? AND r.conversation=? AND r.status='completed' AND t.preset='workspace-search')sql");
    record.bind(1, runId);
    record.bind(2, conversationId);
    if (!record.next()) return {};
    HistoryWorkspaceSearchRecord result{record.string(0), {}};
    const auto serialized = record.string(1).toUtf8();
    if (serialized.isEmpty() || serialized.size() > 4096 || result.metadata.toUtf8().size() > 16384) return result;
    const auto document = QJsonDocument::fromJson(serialized);
    if (!document.isObject() || document.toJson(QJsonDocument::Compact) != serialized) return result;
    const auto artifact = document.object();
    const auto owner = workspaceSearchOwner(reminderScope());
    if (artifact.size() != 7 || artifact.value("version").toInt() != 1 || owner.isEmpty() ||
        artifact.value("owner_sha256").toString().toLatin1() != owner) return result;

    const auto compact = QJsonDocument::fromJson(result.metadata.toUtf8()).object();
    const ports::WorkspaceSearchScope scope{record.string(2), {record.string(3), record.string(4)},
                                            compact.value("directory").toString()};
    ports::WorkspaceSearchArtifactKey key{artifact.value("id").toString().toLatin1(), runId,
        artifact.value("action_id").toString(), artifact.value("scope_sha256").toString().toLatin1(),
        artifact.value("projection_sha256").toString().toLatin1()};
    const auto sha256 = artifact.value("sha256").toString().toLatin1();
    if (scope.workspaceId.isEmpty() || scope.root.path.isEmpty() || scope.root.identity.isEmpty() ||
        compact.value("workspace").toString() != scope.workspaceId ||
        compact.value("scope_sha256").toString().toLatin1() != key.scopeSha256 ||
        ports::workspaceSearchScopeDigest(scope) != key.scopeSha256 ||
        !ports::validWorkspaceSearchArtifactKey(key) || !hexDigest(sha256)) return result;
    result.artifact = HistoryWorkspaceSearchReference{std::move(key), sha256};
    return result;
}

std::optional<HistoryWorkspaceReadReference> HistoryStore::workspaceReadArtifact(
    const QString& conversationId, const QString& runId, bool archived, const QString& workspaceId) const
{
    if (conversationId.isEmpty() || runId.isEmpty() || workspaceId.isEmpty()) return {};
    const auto historyIdentity = reminderScope();
    const auto owner = workspaceReadArtifactOwner(historyIdentity);
    if (owner.isEmpty()) return {};
    auto* db = database_->handle;
    Statement stored(db, R"sql(SELECT relative_file,scope_sha256,artifact_id,action_id,selection_sha256,projection_sha256,file_sha256
        FROM workspace_read_artifact_refs_v1 WHERE run=? AND owner_sha256=? AND workspace=?)sql");
    stored.bind(1, runId);
    stored.bind(2, owner);
    stored.bind(3, workspaceId);
    if (!stored.next()) return {};

    HistoryWorkspaceReadReference reference{historyIdentity, workspaceId, stored.string(0), stored.bytes(1),
        {stored.bytes(2), workspaceId, runId, stored.string(3), stored.bytes(4), stored.bytes(5), stored.bytes(6)}};
    const auto source = workspaceReadHistorySource(db, runId);
    if (!source || source->conversation != conversationId || source->archived != archived ||
        !workspaceReadReferenceMatches(reference, *source)) return {};
    return reference;
}

namespace {
constexpr int goalTextLimit = 8192;
constexpr int goalReportHistoryLimit = 2 * goalTextLimit;
constexpr auto goalSearchAuthorityKind = "goal_workspace_search_authority";
constexpr auto goalSearchDecisionKind = "goal_workspace_search_decision";
constexpr auto goalSearchResultKind = "goal_workspace_search_result";
constexpr int goalSearchMetadataLimit = 16384;

bool validGoalText(const QString& text)
{
    return text.size() <= goalTextLimit && !text.trimmed().isEmpty() && !text.contains(QChar::Null);
}

HistoryGoalStatus goalStatus(const QString& status)
{
    if (status == "ready") return HistoryGoalStatus::Ready;
    if (status == "running") return HistoryGoalStatus::Running;
    if (status == "completed") return HistoryGoalStatus::Completed;
    if (status == "blocked") return HistoryGoalStatus::Blocked;
    return HistoryGoalStatus::Paused;
}

bool sameGoal(const std::optional<HistoryGoal>& current, const HistoryGoal& expected)
{
    return current && current->id == expected.id && current->revision == expected.revision;
}

QString goalSearchAuthority(const ports::WorkspaceSearchScope& scope, const QString& generation)
{
    const QJsonObject authority{{"version", 1}, {"workspace", scope.workspaceId}, {"directory", scope.relativeDirectory},
        {"scope_sha256", QString::fromLatin1(ports::workspaceSearchScopeDigest(scope))}, {"generation", generation}};
    return QString::fromUtf8(QJsonDocument(authority).toJson(QJsonDocument::Compact));
}

QString goalSearchDecision(const ports::GoalWorkspaceSearchRequest& request,
                           const ports::GoalWorkspaceSearchInvocation& invocation, bool allow)
{
    const auto& call = invocation.call;
    const QJsonObject decision{{"version", 1}, {"allow", allow}, {"action_id", invocation.actionId}, {"call_id", call.modelCallId},
        {"step", call.step}, {"generation", request.generation}, {"scope_sha256", QString::fromLatin1(request.scopeSha256)},
        {"query_sha256", QString::fromLatin1(digest(call.query.toUtf8()))}};
    return QString::fromUtf8(QJsonDocument(decision).toJson(QJsonDocument::Compact));
}

QString goalSearchMetadata(const HistoryGoalSearchResult& search)
{
    const auto& selection = search.scope;
    const auto& matches = search.matches;
    const auto& receipt = search.receipt;
    const auto& invocation = receipt.invocation;
    const auto& call = invocation.call;
    if (matches.matches.size() > ports::maxWorkspaceToolMatches || matches.skippedFiles < 0 || matches.skippedFiles > 5000) return {};
    const auto prefix = selection.relativeDirectory.isEmpty() ? QString{} : selection.relativeDirectory + '/';
    QJsonArray hits;
    for (const auto& match : matches.matches) {
        if (!ports::validWorkspaceReadPath(match.relativeFile) || !match.relativeFile.startsWith(prefix) ||
            !match.relativeFile.isValidUtf16() || match.line < 1 || match.line > std::numeric_limits<int>::max() || !hexDigest(match.sha256) ||
            match.excerpt.size() > ports::maxWorkspaceToolResultBytes || !match.excerpt.isValidUtf16() || match.excerpt.contains(QChar::Null) ||
            !match.excerpt.contains(call.query, Qt::CaseInsensitive)) return {};
        hits.append(QJsonObject{{"file", match.relativeFile}, {"line", double(match.line)}, {"sha256", QString::fromLatin1(match.sha256)}});
    }
    const auto body = ports::workspaceSearchToolBody(matches);
    if (body.size() > ports::maxWorkspaceToolResultBytes || digest(body) != receipt.receipt.resultSha256) return {};
    const QJsonObject record{{"version", 1}, {"query", call.query}, {"workspace", selection.workspaceId},
        {"directory", selection.relativeDirectory}, {"scope_sha256", QString::fromLatin1(search.request.scopeSha256)},
        {"hits", hits}, {"truncated", matches.truncated}, {"skipped_files", matches.skippedFiles},
        {"action_id", invocation.actionId}, {"call_id", call.modelCallId}, {"step", call.step},
        {"generation", search.request.generation}, {"result_sha256", QString::fromLatin1(receipt.receipt.resultSha256)}};
    const auto bytes = QJsonDocument(record).toJson(QJsonDocument::Compact);
    return bytes.size() <= goalSearchMetadataLimit ? QString::fromUtf8(bytes) : QString{};
}

struct GoalControlOwner {
    std::optional<ports::GoalControlSnapshot> activeGoal;
    bool cancelling = false;
};

std::optional<GoalControlOwner> readGoalControlOwner(sqlite3* db, const ports::GoalControlScope& scope)
{
    const auto& round = scope.round;
    Statement row(db, R"sql(SELECT r.status,owned.objective,owned.round_limit
        FROM goal_rounds g JOIN runs r ON r.id=g.run JOIN conversations c ON c.id=r.conversation
        JOIN tasks t ON t.id=r.task AND t.conversation=c.id AND t.mode='goal'
        LEFT JOIN conversation_goals owned ON owned.conversation=c.id AND owned.id=g.goal AND owned.revision=g.revision
            AND owned.admitted_rounds=g.ordinal AND owned.active_run=r.id AND owned.status='running'
        WHERE g.run=? AND g.goal=? AND g.revision=? AND g.ordinal=? AND r.attempt=? AND r.status IN ('running','cancelling')
            AND c.id=? AND ifnull(c.workspace,'')=? AND c.archived=0)sql");
    row.bind(1, round.runId);
    row.bind(2, round.goalId);
    row.bind(3, qint64(round.revision));
    row.bind(4, round.number);
    row.bind(5, scope.attemptId);
    row.bind(6, scope.conversationId);
    row.bind(7, scope.workspaceId);
    if (!row.next()) return std::nullopt;
    GoalControlOwner owner;
    owner.cancelling = row.string(0) == "cancelling";
    if (const auto limit = int(row.number(2)); limit > 0) owner.activeGoal = ports::GoalControlSnapshot{row.string(1), limit};
    return owner;
}
} // namespace

std::optional<HistoryGoal> HistoryStore::goal(const QString& conversationId) const
{
    Statement row(database_->handle, R"sql(SELECT id,objective,active_run,revision,round_limit,admitted_rounds,status,detail
        FROM conversation_goals WHERE conversation=?)sql");
    row.bind(1, conversationId);
    if (!row.next()) return std::nullopt;
    return HistoryGoal{conversationId, row.string(0), row.string(1), row.string(2), quint64(row.number(3)),
                       int(row.number(4)), int(row.number(5)), goalStatus(row.string(6)), row.string(7)};
}

HistoryGoal HistoryStore::createGoal(const QString& conversationId, const QString& objective, int roundLimit,
                                     const QString& workspaceId)
{
    require(validGoalText(objective) && roundLimit >= 1 && roundLimit <= ports::maxGoalRounds, "Invalid goal or round limit");
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto prompt = objective.trimmed();
    const auto sessionId = conversationId.isEmpty() ? createConversation(conversationTitle(prompt), workspaceId) : conversationId;
    const auto id = newId();
    Statement insert(db, R"sql(INSERT INTO conversation_goals(conversation,id,revision,objective,round_limit,admitted_rounds,status,detail)
        SELECT id,?,1,?,?,0,'paused','pending' FROM conversations WHERE id=? AND archived=0)sql");
    insert.bind(1, id);
    insert.bind(2, prompt);
    insert.bind(3, roundLimit);
    insert.bind(4, sessionId);
    insert.next();
    require(sqlite3_changes(db) == 1, "Select an active conversation before creating a goal");
    transaction.commit();
    return {sessionId, id, prompt, {}, 1, roundLimit, 0, HistoryGoalStatus::Paused, QStringLiteral("pending")};
}

HistoryGoal HistoryStore::editGoal(const HistoryGoal& expected, const QString& objective, int roundLimit)
{
    require(validGoalText(objective) && roundLimit >= 1 && roundLimit <= ports::maxGoalRounds, "Invalid goal or round limit");
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto current = goal(expected.conversationId);
    require(sameGoal(current, expected), "The selected conversation goal changed");
    require(current->revision < quint64(std::numeric_limits<qint64>::max()), "Goal revision limit reached");
    const auto prompt = objective.trimmed();
    Statement update(db, R"sql(UPDATE conversation_goals SET revision=revision+1,objective=?,round_limit=?,admitted_rounds=0,
        status='paused',detail='pending',active_run=NULL WHERE id=?)sql");
    update.bind(1, prompt);
    update.bind(2, roundLimit);
    update.bind(3, current->id);
    update.next();
    if (!current->activeRunId.isEmpty()) cancelRun(db, current->activeRunId);
    transaction.commit();
    return {expected.conversationId, expected.id, prompt, {}, expected.revision + 1, roundLimit, 0,
            HistoryGoalStatus::Paused, QStringLiteral("pending")};
}

bool HistoryStore::pauseGoal(const HistoryGoal& expected)
{
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto current = goal(expected.conversationId);
    if (!sameGoal(current, expected) || current->status == HistoryGoalStatus::Completed) return false;
    Statement update(db, "UPDATE conversation_goals SET status='paused',detail='paused',active_run=NULL WHERE id=?");
    update.bind(1, current->id);
    update.next();
    if (!current->activeRunId.isEmpty()) cancelRun(db, current->activeRunId);
    transaction.commit();
    return true;
}

bool HistoryStore::clearGoal(const HistoryGoal& expected)
{
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto current = goal(expected.conversationId);
    if (!sameGoal(current, expected)) return false;
    Statement remove(db, "DELETE FROM conversation_goals WHERE id=?");
    remove.bind(1, current->id);
    remove.next();
    if (!current->activeRunId.isEmpty()) cancelRun(db, current->activeRunId);
    transaction.commit();
    return true;
}

HistoryGoalAdmission HistoryStore::submitGoalRound(const HistoryGoal& expected, const QString& provider, const QString& model,
                                                   const QString& endpoint, bool resume,
                                                   const std::optional<HistoryGoalSearchSelection>& search)
{
    require(!provider.isEmpty() && !model.isEmpty() && !endpoint.isEmpty(), "Goal rounds require an approved model and endpoint");
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto current = goal(expected.conversationId);
    require(sameGoal(current, expected) && current->admittedRounds == expected.admittedRounds &&
            current->objective == expected.objective, "The selected goal advanced or changed");
    require(current->admittedRounds < current->roundLimit, "The conversation goal reached its round limit");
    const auto status = current->status;
    require(resume ? (status == HistoryGoalStatus::Paused || status == HistoryGoalStatus::Blocked)
                   : status == HistoryGoalStatus::Ready, "The conversation goal is not ready for this round");
    Statement session(db, "SELECT ifnull(workspace,'') FROM conversations WHERE id=? AND archived=0");
    session.bind(1, current->conversationId);
    require(session.next(), "Select an active conversation before starting a goal round");
    const auto actualWorkspace = session.string(0);
    QString searchAuthority;
    if (search) {
        const auto& scope = search->scope;
        require(validWorkspaceSearchSelection(actualWorkspace, scope) &&
                workspaceRootMatches(scope.workspaceId, scope.root.path, scope.root.identity),
                "The selected goal search directory has changed");
        searchAuthority = goalSearchAuthority(scope, search->generation);
    }
    if (!resume) {
        Statement prior(db, R"sql(SELECT t.provider,t.model,t.endpoint,g.run FROM goal_rounds g
            JOIN runs r ON r.id=g.run JOIN tasks t ON t.id=r.task
            WHERE g.goal=? AND g.revision=? AND g.ordinal=?)sql");
        prior.bind(1, current->id);
        prior.bind(2, qint64(current->revision));
        prior.bind(3, current->admittedRounds);
        require(prior.next() && prior.string(0) == provider && prior.string(1) == model && prior.string(2) == endpoint,
                "Confirm the new model and endpoint before resuming the goal");
        require(ownedEventText(db, prior.string(3), goalSearchAuthorityKind).value_or(QString{}) == searchAuthority,
                "Confirm the new goal search scope before resuming the goal");
    }

    Statement priorReports(db, R"sql(SELECT r.text FROM goal_rounds g
        JOIN runs r ON r.id=g.run JOIN tasks t ON t.id=r.task
        WHERE g.goal=? AND g.revision=? AND r.status='completed' AND t.provider=? AND t.model=? AND t.endpoint=?
        ORDER BY g.ordinal DESC)sql");
    priorReports.bind(1, current->id);
    priorReports.bind(2, qint64(current->revision));
    priorReports.bind(3, provider);
    priorReports.bind(4, model);
    priorReports.bind(5, endpoint);
    QStringList reports;
    int budget = goalReportHistoryLimit;
    while (priorReports.next()) {
        const auto report = priorReports.string(0);
        if (report.size() > budget) break;
        budget -= report.size();
        reports.prepend(report);
    }

    HistorySubmission submission;
    submission.prompt = current->objective;
    submission.provider = provider;
    submission.model = model;
    submission.endpoint = endpoint;
    submission.mode = QStringLiteral("goal");
    const auto taskId = createTask(db, current->conversationId, submission);
    const auto admission = createRun(db, current->conversationId, taskId, newId(), fingerprint(submission));
    const ports::GoalRoundId round{admission.runId, current->id, current->revision, current->admittedRounds + 1};
    const ports::GoalControlScope controlScope{reminderScope(), admission.conversationId, actualWorkspace, admission.attemptId, round};
    require(ports::validGoalControlScope(controlScope), "Could not establish the scope of this goal round");
    std::optional<ports::GoalWorkspaceSearchRequest> searchRequest;
    if (search) {
        searchRequest = ports::GoalWorkspaceSearchRequest{controlScope, search->generation, ports::workspaceSearchScopeDigest(search->scope)};
        require(ports::validGoalWorkspaceSearchRequest(*searchRequest), "Could not establish the authority of this goal search");
        storeEvent(db, round.runId, goalSearchAuthorityKind, searchAuthority);
    }
    Statement link(db, "INSERT INTO goal_rounds(run,goal,revision,ordinal) VALUES(?,?,?,?)");
    link.bind(1, round.runId);
    link.bind(2, round.goalId);
    link.bind(3, qint64(round.revision));
    link.bind(4, round.number);
    link.next();
    Statement start(db, R"sql(UPDATE conversation_goals SET status='running',detail='running',active_run=?,admitted_rounds=?
        WHERE id=?)sql");
    start.bind(1, round.runId);
    start.bind(2, round.number);
    start.bind(3, round.goalId);
    start.next();
    transaction.commit();
    return {admission, round, std::move(reports), controlScope, std::move(searchRequest)};
}

std::optional<ports::GoalControlSnapshot> HistoryStore::goalControlSnapshot(const ports::GoalControlScope& scope) const
{
    if (!ports::validGoalControlScope(scope) || scope.historyId != reminderScope()) return std::nullopt;
    const auto owner = readGoalControlOwner(database_->handle, scope);
    return owner && !owner->cancelling ? owner->activeGoal : std::nullopt;
}

std::optional<ports::GoalControlSnapshot> HistoryStore::goalWorkspaceSearchSnapshot(const ports::GoalWorkspaceSearchRequest& request,
                                                                                  const ports::WorkspaceSearchScope& scope) const
{
    if (!ports::validGoalWorkspaceSearchRequest(request) || !validWorkspaceSearchSelection(request.scope.workspaceId, scope) ||
        ports::workspaceSearchScopeDigest(scope) != request.scopeSha256 ||
        !workspaceRootMatches(scope.workspaceId, scope.root.path, scope.root.identity)) return std::nullopt;
    const auto goal = goalControlSnapshot(request.scope);
    if (!goal) return std::nullopt;
    const auto authority = ownedEventText(database_->handle, request.scope.round.runId, goalSearchAuthorityKind);
    return authority && *authority == goalSearchAuthority(scope, request.generation) ? goal : std::nullopt;
}

bool HistoryStore::decideGoalWorkspaceSearch(const ports::GoalWorkspaceSearchRequest& request, const ports::WorkspaceSearchScope& scope,
                                             const ports::GoalWorkspaceSearchInvocation& invocation, bool allow)
{
    if (!ports::goalWorkspaceSearchAction(request, invocation)) return false;
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto& id = request.scope.round.runId;
    if (!goalWorkspaceSearchSnapshot(request, scope) || ownedEventText(db, id, goalSearchDecisionKind)) return false;
    storeEvent(db, id, goalSearchDecisionKind, goalSearchDecision(request, invocation, allow));
    transaction.commit();
    return true;
}

bool HistoryStore::finishGoalControlRound(const ports::GoalControlScope& scope, HistoryOutcome outcome, const QString& text,
                                          ports::GoalDisposition disposition, const ModelUsage& usage,
                                          const std::optional<ports::GoalControlCall>& pause,
                                          const std::optional<HistoryGoalSearchResult>& search)
{
    if (!ports::validGoalControlScope(scope) || scope.historyId != reminderScope()) return false;
    auto* db = database_->handle;
    Transaction transaction(db);
    const auto owner = readGoalControlOwner(db, scope);
    if (!owner || (!owner->activeGoal && !owner->cancelling)) return false;
    const bool revoked = owner->cancelling;
    if (revoked) outcome = HistoryOutcome::Cancelled;
    require(outcome != HistoryOutcome::Completed || (validGoalText(text) && (disposition == ports::GoalDisposition::Continue ||
            disposition == ports::GoalDisposition::Complete || disposition == ports::GoalDisposition::Blocked)),
            "Invalid conversation goal report");
    const bool modelPaused = outcome == HistoryOutcome::Completed && pause.has_value();
    if (modelPaused && !ports::validGoalControlRoundResult(scope, {{text, disposition}, pause})) return false;
    const auto& round = scope.round;
    QString searchMetadata;
    if (outcome == HistoryOutcome::Completed) {
        const auto decision = ownedEventText(db, round.runId, goalSearchDecisionKind);
        if (search) {
            if (!decision || !ports::sameGoalControlScope(scope, search->request.scope) ||
                !goalWorkspaceSearchSnapshot(search->request, search->scope) ||
                !ports::validGoalWorkspaceSearchRoundResult(search->request, {{{text, disposition}, pause}, search->receipt}) ||
                *decision != goalSearchDecision(search->request, search->receipt.invocation, true)) return false;
            searchMetadata = goalSearchMetadata(*search);
            if (searchMetadata.isEmpty()) return false;
        } else if (decision) return false;
    }
    if (!finishRun(db, true, round.runId, scope.attemptId, outcome, revoked ? QString{} : text, {}, revoked ? ModelUsage{} : usage, {}))
        return false;
    if (!searchMetadata.isEmpty()) storeEvent(db, round.runId, goalSearchResultKind, searchMetadata);
    if (owner->activeGoal) {
        QString status = QStringLiteral("paused"), detail = QStringLiteral("paused");
        if (outcome == HistoryOutcome::Failed) {
            status = QStringLiteral("blocked");
            detail = QStringLiteral("model_failed");
        } else if (outcome == HistoryOutcome::Completed) {
            if (modelPaused) {
                detail = QStringLiteral("model_paused");
                const QJsonObject audit{{QStringLiteral("action"), QString::fromLatin1(ports::proposeGoalPauseToolName)},
                    {QStringLiteral("call_id"), pause->modelCallId}, {QStringLiteral("step"), pause->step}};
                storeEvent(db, round.runId, QStringLiteral("goal_control_paused"),
                           QString::fromUtf8(QJsonDocument(audit).toJson(QJsonDocument::Compact)));
            } else if (disposition == ports::GoalDisposition::Complete) {
                status = detail = QStringLiteral("completed");
            } else if (disposition == ports::GoalDisposition::Blocked) {
                status = QStringLiteral("blocked");
                detail = QStringLiteral("model_blocked");
            } else if (round.number >= owner->activeGoal->roundLimit) {
                status = QStringLiteral("blocked");
                detail = QStringLiteral("round_limit");
            } else {
                status = QStringLiteral("ready");
                detail.clear();
            }
        }
        Statement update(db, "UPDATE conversation_goals SET status=?,detail=?,active_run=NULL WHERE id=?");
        update.bind(1, status);
        update.bind(2, detail);
        update.bind(3, round.goalId);
        update.next();
    }
    transaction.commit();
    return true;
}

bool HistoryStore::appendPublicEvent(const QString& runId, const QString& updateId, const QString& kind, const QString& text)
{
    require(!updateId.isEmpty() && !kind.isEmpty(), "Public event requires kind and update identity");
    static const QSet<QString> ownedKinds{"running", "cancelling", "cancelled", "completed",
                                         "failed", "interrupted", "reference", "branch_origin", "model_usage", "plan_progress",
                                         "workspace_review_requested", "workspace_review", "workspace_search_result",
                                         "workspace_search_artifact", "workspace_read_artifact", "goal_control_paused",
                                         goalSearchAuthorityKind, goalSearchDecisionKind, goalSearchResultKind,
                                         searchSkillAuthorityKind, searchSkillDecisionKind};
    require(!ownedKinds.contains(kind), "Run transitions and report references must be committed by the history owner");
    auto* db = database_->handle;
    Transaction transaction(db);
    if ((kind.startsWith("decision_") || updateId.startsWith("llm.decision/")) && searchSkillRun(db, runId)) return false;
    Statement existing(db, "SELECT kind,text FROM events WHERE run=? AND update_id=?");
    existing.bind(1, runId);
    existing.bind(2, updateId);
    if (existing.next()) {
        require(existing.string(0) == kind && existing.string(1) == text, "Conflicting public event identity");
        return false;
    }
    Statement add(db, "INSERT INTO events(run,update_id,kind,text) SELECT id,?1,?2,?3 FROM runs"
                      " WHERE id=?4 AND status IN ('running','cancelling')"
                      " AND (?2<>'plan_step' OR (SELECT preset FROM tasks WHERE id=runs.task)<>'plan-review')");
    add.bind(1, updateId);
    add.bind(2, kind);
    add.bind(3, text);
    add.bind(4, runId);
    add.next();
    const bool inserted = sqlite3_changes(db) == 1;
    transaction.commit();
    return inserted;
}

void HistoryStore::setPlanStepChecked(const QString& conversationId, const QString& runId, const QString& stepId, bool checked)
{
    auto* db = database_->handle;
    Transaction transaction(db);
    Statement source(db, R"sql(SELECT 1 FROM events e JOIN runs r ON r.id=e.run
        WHERE r.conversation=? AND r.id=? AND r.status='completed' AND e.update_id=? AND e.kind='plan_step')sql");
    source.bind(1, conversationId);
    source.bind(2, runId);
    source.bind(3, stepId);
    require(source.next(), "Checklist update requires an existing step in a completed turn of this conversation");
    Statement update(db, checked ? "INSERT INTO checked_plan_steps(run,step) VALUES(?,?) ON CONFLICT(run,step) DO NOTHING"
                                 : "DELETE FROM checked_plan_steps WHERE run=? AND step=?");
    update.bind(1, runId);
    update.bind(2, stepId);
    update.next();
    if (sqlite3_changes(db)) {
        const QJsonObject annotation{{"stepId", stepId}, {"checked", checked}};
        storeEvent(db, runId, QStringLiteral("plan_progress"), QString::fromUtf8(QJsonDocument(annotation).toJson(QJsonDocument::Compact)));
    }
    transaction.commit();
}

qint64 HistoryStore::diagnosticCursor() const
{
    return scalar(database_->handle, "SELECT coalesce(max(seq),0) FROM events");
}

QVector<RunDiagnostic> HistoryStore::runDiagnosticsAfter(qint64 cursor) const
{
    // A provider can name a public update 'completed'. Only events without
    // update IDs belong to the history writer. Never select a text payload.
    Statement query(database_->handle, R"sql(
        SELECT d.code,e.kind FROM events e JOIN run_diagnostic_codes_v1 d ON d.run=e.run
        WHERE e.seq>? AND e.update_id IS NULL
          AND e.kind IN ('running','completed','cancelled','failed','interrupted')
          AND NOT EXISTS(SELECT 1 FROM events b WHERE b.run=e.run AND b.kind='branch_origin' AND b.update_id IS NULL)
          AND (e.kind!='running' OR NOT EXISTS(
            SELECT 1 FROM events p WHERE p.run=e.run AND p.seq<e.seq AND p.kind='running' AND p.update_id IS NULL))
          AND (e.kind!='interrupted' OR NOT EXISTS(SELECT 1 FROM workflow_template_runs_v1 w WHERE w.run=e.run))
        ORDER BY e.seq)sql");
    query.bind(1, cursor);
    using State = RunDiagnostic::State;
    QVector<RunDiagnostic> notices;
    while (query.next()) {
        const auto code = query.string(0);
        const QUuid uuid(code);
        if (uuid.version() != QUuid::Random || uuid.toString(QUuid::WithoutBraces) != code) continue;
        const auto kind = query.string(1);
        if (kind == "running") notices.append({code, State::Started});
        else if (kind == "completed") notices.append({code, State::Completed});
        else if (kind == "failed") notices.append({code, State::Failed});
        else if (kind == "cancelled") notices.append({code, State::Cancelled});
        else if (kind == "interrupted") notices.append({code, State::Interrupted});
    }
    return notices;
}

ConversationStatistics HistoryStore::statistics(const QString& conversationId) const
{
    Statement query(database_->handle, R"sql(
        SELECT count(DISTINCT r.task), count(*), SUM(r.status='completed'),
               SUM(u.calls),SUM(u.reported),SUM(u.input_tokens),SUM(u.output_tokens),SUM(u.total_tokens)
        FROM runs r LEFT JOIN run_usage u ON r.id=u.run WHERE r.conversation=?)sql");
    query.bind(1, conversationId);
    require(query.next(), "Missing statistics row");
    ConversationStatistics result;
    result.tasks = query.number(0);
    result.runs = query.number(1);
    result.completedRuns = query.number(2);
    result.usage.completedCalls = query.number(3);
    result.usage.reportedCalls = query.number(4);
    result.usage.inputTokens = query.number(5);
    result.usage.outputTokens = query.number(6);
    result.usage.totalTokens = query.number(7);
    return result;
}

std::optional<ConversationDiagnostics> HistoryStore::diagnostics(const QString& conversationId, bool archived,
                                                                const std::optional<QString>& workspace) const
{
    // Keep user data out of the result, even when an event has an expected kind.
    Statement query(database_->handle, R"sql(
        WITH scope AS (
            SELECT id FROM conversations WHERE id=?1 AND archived=?2 AND (?3 IS NULL OR ifnull(workspace,'')=?3)
        ), recent_runs AS (
            SELECT id,task,rowid AS run_order,status FROM runs
            WHERE conversation=(SELECT id FROM scope) ORDER BY rowid DESC LIMIT ?4
        ), first_attempts AS (
            SELECT task,min(rowid) AS run_order FROM runs
            WHERE conversation=(SELECT id FROM scope) AND task IN (SELECT task FROM recent_runs) GROUP BY task
        )
        SELECT r.id IS NOT NULL,
               CASE WHEN r.status IN ('running','cancelling','completed','cancelled','failed','interrupted','awaiting_input')
                    THEN r.status ELSE 'unknown' END,
               CASE WHEN t.mode IN ('direct','agent','goal') THEN t.mode ELSE 'unknown' END,
               EXISTS(SELECT 1 FROM events WHERE run=r.id AND kind='branch_origin' AND update_id IS NULL),
               f.run_order<r.run_order,
               EXISTS(SELECT 1 FROM events WHERE run=r.id AND kind='approval_requested'),
               EXISTS(SELECT 1 FROM events WHERE run=r.id AND kind IN ('decision_denied','tool_denied')),
               EXISTS(SELECT 1 FROM events WHERE run=r.id AND kind IN ('tool_failed','tool_unavailable')),
               u.calls,u.reported,u.input_tokens,u.output_tokens,u.total_tokens,d.code
        FROM scope c LEFT JOIN recent_runs r ON 1
        LEFT JOIN first_attempts f ON f.task=r.task
        LEFT JOIN tasks t ON t.id=r.task AND t.conversation=c.id
        LEFT JOIN run_usage u ON u.run=r.id
        LEFT JOIN run_diagnostic_codes_v1 d ON d.run=r.id
        ORDER BY r.run_order DESC)sql");
    query.bind(1, conversationId);
    query.bind(2, qint64(archived));
    bindWorkspaceFilter(query, 3, workspace);
    query.bind(4, qint64(ConversationDiagnostics::maximumRuns + 1));
    if (!query.next()) return std::nullopt;

    ConversationDiagnostics result;
    do {
        if (!query.number(0)) break;
        if (result.runs_.size() == ConversationDiagnostics::maximumRuns) {
            result.truncated_ = true;
            break;
        }
        ModelUsage usage;
        usage.completedCalls = query.number(8);
        usage.reportedCalls = query.number(9);
        usage.inputTokens = query.number(10);
        usage.outputTokens = query.number(11);
        usage.totalTokens = query.number(12);
        const bool inherited = query.number(3) != 0;
        const auto code = query.string(13);
        const QUuid uuid(code);
        const bool localCode = !inherited && uuid.version() == QUuid::Random && uuid.toString(QUuid::WithoutBraces) == code;
        result.runs_.append({query.string(1), query.string(2), inherited, query.number(4) != 0,
                             query.number(5) != 0, query.number(6) != 0, query.number(7) != 0,
                             usage.completedCalls > 0 && validModelUsage(usage) ? std::optional<ModelUsage>{usage}
                                                                               : std::nullopt,
                             localCode ? code : QString{}});
    } while (query.next());
    return result;
}

QVector<QString> ConversationDiagnostics::correlationCodes() const
{
    QVector<QString> result;
    result.reserve(runs_.size());
    for (const auto& run : runs_) result.append(run.diagnosticCode);
    return result;
}

QJsonDocument ConversationDiagnostics::toJson() const
{
    QJsonArray runs;
    for (int index = 0; index < runs_.size(); ++index) {
        const auto& run = runs_.at(index);
        QJsonValue usage(QJsonValue::Null);
        if (run.usage) {
            // Qt 5 stores JSON numbers as doubles. Decimal strings preserve exact counters.
            usage = QJsonObject{{"completedCalls", QString::number(run.usage->completedCalls)},
                                {"reportedCalls", QString::number(run.usage->reportedCalls)},
                                {"inputTokens", QString::number(run.usage->inputTokens)},
                                {"outputTokens", QString::number(run.usage->outputTokens)},
                                {"totalTokens", QString::number(run.usage->totalTokens)}};
        }
        runs.append(QJsonObject{{"index", index + 1}, {"status", run.status}, {"mode", run.mode},
                                {"inherited", run.inherited}, {"retry", run.retry},
                                {"approvalRequested", run.approvalRequested}, {"approvalDenied", run.approvalDenied},
                                {"toolFailure", run.toolFailure}, {"modelUsage", usage}});
    }
    return QJsonDocument(QJsonObject{{"schemaVersion", 1}, {"truncated", truncated_}, {"runs", runs}});
}

std::optional<HistorySummary> HistoryStore::activeSummary(const QString& conversationId) const
{
    Statement row(database_->handle, "SELECT end_run,text,endpoint,model,digest FROM conversation_summaries WHERE conversation=?");
    row.bind(1, conversationId);
    if (!row.next()) return std::nullopt;
    return HistorySummary{conversationId, row.string(0), row.string(1), row.string(2), row.string(3), row.bytes(4)};
}

void HistoryStore::applySummary(const HistorySummary& summary)
{
    Transaction transaction(database_->handle);
    writeSummary(summary);
    transaction.commit();
}

void HistoryStore::writeSummary(const HistorySummary& summary)
{
    require(!summary.digest.isEmpty() && !summary.text.trimmed().isEmpty() && !summary.endpoint.trimmed().isEmpty()
            && !summary.model.trimmed().isEmpty(), "Incomplete conversation summary");
    auto* db = database_->handle;
    Statement rows(db, R"sql(SELECT r.id,t.prompt,r.text FROM runs r JOIN tasks t ON t.id=r.task
        WHERE r.conversation=? AND r.status='completed' AND t.mode<>'goal' AND t.preset NOT IN ('workflow-template','team-text')
        AND (t.preset NOT IN ('plan-review','user-question') OR r.text<>'')
        ORDER BY r.rowid)sql");
    rows.bind(1, summary.conversationId);
    QVector<ContextSummaryTurn> prefix;
    while (rows.next()) {
        prefix.append({rows.string(0), rows.string(1), rows.string(2)});
        if (prefix.last().runId == summary.endRunId) break;
    }
    require(!prefix.isEmpty() && prefix.last().runId == summary.endRunId
            && contextSummaryDigest(summary.conversationId, prefix) == summary.digest,
            "The selected conversation prefix changed");
    Statement save(db, R"sql(INSERT INTO conversation_summaries(conversation,end_run,text,endpoint,model,digest)
        VALUES(?,?,?,?,?,?) ON CONFLICT(conversation) DO UPDATE SET end_run=excluded.end_run,text=excluded.text,
        endpoint=excluded.endpoint,model=excluded.model,digest=excluded.digest)sql");
    save.bind(1, summary.conversationId);
    save.bind(2, summary.endRunId);
    save.bind(3, summary.text);
    save.bind(4, summary.endpoint);
    save.bind(5, summary.model);
    save.bind(6, summary.digest);
    save.next();
}

void HistoryStore::restoreFullHistory(const QString& conversationId)
{
    Statement remove(database_->handle, "DELETE FROM conversation_summaries WHERE conversation=?");
    remove.bind(1, conversationId);
    remove.next();
}

QVector<HistoryTurn> HistoryStore::turns(const QString& conversationId, HistoryTurnScope scope) const
{
    auto* db = database_->handle;
    Statement query(db, R"sql(SELECT t.id,r.id,r.attempt,t.prompt,t.provider,t.model,t.endpoint,
        r.status,r.text,t.mode,t.preset,i.name,i.mime_type,i.sha256,
        (?1 AND EXISTS(SELECT 1 FROM workspace_read_artifact_refs_v1 artifact WHERE artifact.run=r.id)),c.archived,c.workspace,
        CASE WHEN ?1 AND t.preset='material-workflow' AND t.mode='agent'
            AND NOT EXISTS(SELECT 1 FROM scheduled_workflow_run_authority_v1 s WHERE s.run=r.id)
            AND NOT EXISTS(SELECT 1 FROM events b WHERE b.run=r.id AND b.kind='branch_origin' AND b.update_id IS NULL)
            THEN COALESCE((SELECT CASE WHEN e.kind='decision_allowed' AND EXISTS(
                SELECT 1 FROM events a WHERE a.run=r.id AND a.kind='approval_requested'
                  AND a.update_id='workflow-read' AND a.seq<e.seq) THEN 2 ELSE 3 END
                FROM events e WHERE e.run=r.id AND e.update_id='session.decision/workflow-read'),1)
            ELSE 0 END
        FROM runs r JOIN tasks t ON r.task=t.id JOIN conversations c ON c.id=r.conversation
        LEFT JOIN task_image_snapshots_v1 i ON i.task=t.id AND ?1
        WHERE r.conversation=?2 AND (?1 OR (t.mode<>'goal' AND t.preset NOT IN ('workflow-template','team-text') AND
            (t.preset NOT IN ('plan-review','user-question') OR (r.status='completed' AND r.text<>''))))
        ORDER BY r.rowid)sql");
    const auto transcript = qint64(scope == HistoryTurnScope::Transcript);
    query.bind(1, transcript);
    query.bind(2, conversationId);
    QVector<HistoryTurn> result;
    while (query.next()) {
        HistoryTurn turn{query.string(0), query.string(1), query.string(2), query.string(3), query.string(4),
                         query.string(5), query.string(6), query.string(7), query.string(8), {}, query.string(9), query.string(10)};
        Statement materials(db, "SELECT name,content,allow_send,approved_endpoint,id,sha256 FROM materials"
                                " WHERE task=? ORDER BY rowid");
        materials.bind(1, turn.taskId);
        while (materials.next()) {
            turn.materials.push_back({materials.string(0), materials.bytes(1), materials.number(2) != 0,
                                      materials.string(3), materials.string(4), materials.bytes(5)});
        }
        const HistoryImage image{query.string(11), {}, query.string(12), query.bytes(13)};
        if (validImageMetadata(image) && hexDigest(image.sha256)) turn.image = image;
        turn.workflowDecision = static_cast<HistoryTurn::ReadDecision>(query.number(17));
        if (query.number(14))
            turn.hasWorkspaceReadArtifact = workspaceReadArtifact(conversationId, turn.runId, query.number(15) != 0,
                                                                 query.string(16)).has_value();
        result.push_back(std::move(turn));
    }
    return result;
}

QVector<HistoryEvent> HistoryStore::eventsAfter(const QString& conversationId, qint64 cursor) const
{
    Statement query(database_->handle, R"sql(SELECT e.seq,r.task,r.id,e.kind,e.text,e.update_id,p.step IS NOT NULL
        FROM events e JOIN runs r ON r.id=e.run LEFT JOIN checked_plan_steps p ON p.run=e.run AND p.step=e.update_id
        WHERE r.conversation=? AND e.seq>? AND (e.update_id IS NULL OR e.kind NOT IN ('workspace_review_requested','workspace_review'))
        AND e.kind NOT IN ('workspace_search_skill_authority','workspace_search_skill_decision')
        ORDER BY e.seq)sql");
    query.bind(1, conversationId);
    query.bind(2, cursor);
    QVector<HistoryEvent> result;
    while (query.next()) {
        result.push_back({query.number(0), query.string(1), query.string(2), query.string(3), query.string(4),
                          query.string(5), query.number(6) != 0});
    }
    return result;
}

} // namespace loom_ai
