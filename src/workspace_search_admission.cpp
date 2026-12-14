#include "workspace_search_admission.hpp"
#include "tool_arguments.hpp"
#include <QDir>
#include <QObject>
#include <QSet>
#include <QUuid>
#include <algorithm>
#include <limits>
#include <tuple>

namespace loom_ai {
namespace {
namespace pr = plugin_runtime;
using namespace ports;

template<class T> pr::Result<T> rejected()
{
    return pr::Result<T>::failure(pr::makeError(pr::ErrorCode::InvalidArgument, "Workspace search is outside the approved action"));
}

template<class T> pr::Result<T> rejectedRead()
{
    return pr::Result<T>::failure(pr::makeError(pr::ErrorCode::InvalidArgument, "Workspace read is outside the approved action"));
}

QString issuedQuery(const QJsonObject& call)
{
    const auto function = call.value("function").toObject();
    if (call.value("type") != "function" || call.value("id").toString().isEmpty() ||
        function.value("name") != workspaceSearchToolName) return {};
    return singleToolArgument(function.value("arguments").toString(), "query", 160);
}

struct WireSearch {
    QString id, tool, pattern, include;
};

std::optional<WireSearch> wireSearch(const QJsonObject& call)
{
    const auto id = call.value("id").toString();
    const auto fn = call.value("function").toObject();
    const auto tool = fn.value("name").toString();
    if (id.isEmpty() || call.value("type") != "function") return {};
    if (tool == workspaceSearchToolName) {
        const auto query = issuedQuery(call);
        if (query.isEmpty()) return {};
        return WireSearch{id, tool, query, {}};
    }
    const auto query = workspaceQueryToolArguments(tool, fn.value("arguments").toString());
    if (!query) return {};
    return WireSearch{id, tool, query->pattern, query->include};
}

struct WireRead {
    QString id, file;
};

std::optional<WireRead> wireRead(const QJsonObject& call)
{
    const auto function = call.value("function").toObject();
    const auto id = call.value("id").toString();
    if (call.value("type") != "function" || function.value("name") != workspaceReadToolName || id.isEmpty()) return {};
    const auto file = workspaceReadToolArguments(function.value("arguments").toString());
    return file ? std::optional<WireRead>{WireRead{id, *file}} : std::nullopt;
}

bool relativePath(const QString& path)
{
    if (path.isEmpty() || path.size() > maxWorkspaceToolResultBytes || path.contains('\\') || path.contains(':')) return false;
    if (std::any_of(path.cbegin(), path.cend(), [](QChar c) { return c.category() == QChar::Other_Control; })) return false;
    for (const auto& part : path.split('/'))
        if (part.isEmpty() || part == "." || part == "..") return false;
    return true;
}

bool digest(const QByteArray& value)
{
    return value.size() == 64 && std::all_of(value.cbegin(), value.cend(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

QByteArray sha(const QByteArray& value)
{
    return QCryptographicHash::hash(value, QCryptographicHash::Sha256).toHex();
}

bool validMatch(const WorkspaceMatch& match, const QString& prefix)
{
    return relativePath(match.relativeFile) && match.relativeFile.startsWith(prefix) && digest(match.sha256) &&
        match.line > 0 && match.line <= std::numeric_limits<int>::max() && match.excerpt.size() <= maxWorkspaceToolResultBytes &&
        !match.excerpt.contains(QChar::Null);
}

QString scopePrefix(const WorkspaceSearchScope& scope)
{
    return scope.relativeDirectory.isEmpty() ? QString{} : scope.relativeDirectory + '/';
}
}

WorkspaceSearchAdmission::WorkspaceSearchAdmission(WorkspaceSearchScope scope, std::function<bool()> current,
                                                   std::function<bool()> patternsCurrent, std::function<bool()> readCurrent)
    : scope_(std::move(scope)), current_(std::move(current)), patternsCurrent_(std::move(patternsCurrent)),
      readCurrent_(std::move(readCurrent)) {}

bool WorkspaceSearchAdmission::Action::operator==(const Action& other) const
{
    return std::tie(run, local, wire, tool, generation, pattern, include) ==
           std::tie(other.run, other.local, other.wire, other.tool, other.generation, other.pattern, other.include);
}

WorkspaceSearchAdmission::Action WorkspaceSearchAdmission::Action::from(const WorkspaceSearchAction& action)
{
    return {action.runId, action.actionId, action.wireCallId, workspaceSearchToolName, action.generation, action.query, {}};
}

WorkspaceSearchAdmission::Action WorkspaceSearchAdmission::Action::from(const WorkspaceQueryAction& action)
{
    const auto tool = validWorkspaceQuerySpec(action.query) ? workspaceQueryToolName(action.query.kind) : QString{};
    return {action.runId, action.actionId, action.wireCallId, tool, action.generation, action.query.pattern, action.query.include};
}

bool WorkspaceSearchAdmission::validScope(const WorkspaceSearchScope& scope)
{
    return !scope.workspaceId.isEmpty() && QDir::isAbsolutePath(scope.root.path) && !scope.root.identity.isEmpty() &&
        (scope.relativeDirectory.isEmpty() || relativePath(scope.relativeDirectory));
}

bool WorkspaceSearchAdmission::patternsAvailable() const { return patternsCurrent_ && patternsCurrent_(); }

bool WorkspaceSearchAdmission::current() const
{
    return current_ && current_() && (action_.tool.isEmpty() || action_.tool == workspaceSearchToolName || patternsAvailable()) &&
        (!read_ || readAvailable());
}

bool WorkspaceSearchAdmission::omitOptionalReadOffer() const
{
    return stage_ == Stage::Receipted && (!readAvailable() || !hasDiscoveredFiles());
}

bool WorkspaceSearchAdmission::canBeginModelCall(const QVector<ToolDescription>& tools, bool followup) const
{
    if (!current()) return false;
    if (followup) {
        if (stage_ == Stage::ReadReceipted) return tools.isEmpty();
        if (stage_ != Stage::Receipted || tools.size() > 1) return false;
        if (!tools.isEmpty()) {
            const auto& readTool = tools.front();
            if (!readAvailable() || !hasDiscoveredFiles() || readTool.name != workspaceReadToolName ||
                readTool.function.value("name") != workspaceReadToolName || readTool.generation.isEmpty()) return false;
        }
        return true;
    }
    if (!generations_.isEmpty() || tools.isEmpty() || tools.size() > 3) return false;
    QSet<QString> names;
    for (const auto& tool : tools) {
        const bool pattern = tool.name == workspaceGlobToolName || tool.name == workspaceRegexToolName;
        if ((tool.name != workspaceSearchToolName && (!pattern || !patternsAvailable())) ||
            tool.generation.isEmpty() || tool.function.value("name") != tool.name || names.contains(tool.name)) return false;
        names.insert(tool.name);
    }
    return true;
}

bool WorkspaceSearchAdmission::beginModelCall(const QVector<ToolDescription>& tools, bool followup)
{
    if (!canBeginModelCall(tools, followup)) return false;
    if (followup) {
        if (!tools.isEmpty()) readGeneration_ = tools.front().generation;
        stage_ = stage_ == Stage::ReadReceipted ? Stage::FinishingRead : Stage::FollowingUp;
    } else {
        for (const auto& tool : tools) generations_.insert(tool.name, tool.generation);
    }
    return true;
}

void WorkspaceSearchAdmission::finishModelCall(const QJsonArray& calls)
{
    if (stage_ == Stage::FollowingUp) stage_ = calls.isEmpty() ? Stage::Replied : Stage::ReadOffered;
    if (stage_ == Stage::FinishingRead) stage_ = Stage::Replied;
}

bool WorkspaceSearchAdmission::validResponse(const QJsonArray& calls) const
{
    if (calls.isEmpty()) return true;
    if (calls.size() != 1) return false;
    if (stage_ == Stage::FollowingUp) {
        if (readGeneration_.isEmpty() || !readAvailable()) return false;
        const auto read = wireRead(calls.first().toObject());
        return read && selectFile(read->file).has_value();
    }
    if (stage_ != Stage::Offered) return false;
    const auto query = wireSearch(calls.first().toObject());
    return query && generations_.contains(query->tool) && (query->tool == workspaceSearchToolName || patternsAvailable());
}

bool WorkspaceSearchAdmission::verifyContinuation(const QString& tool, const QString& wireId, const QString& body) const
{
    if (!current() || body.size() > maxWorkspaceToolResultBytes) return false;
    if (stage_ == Stage::ReadReceipted && read_)
        return tool == workspaceReadToolName && wireId == read_->action.wireCallId && sha(body.toUtf8()) == read_->resultDigest;
    return stage_ == Stage::Receipted && tool == action_.tool && wireId == action_.wire && sha(body.toUtf8()) == resultDigest_;
}

std::optional<WorkspaceSearchResult> WorkspaceSearchAdmission::result() const
{
    return literalResult(Stage::Replied);
}

std::optional<WorkspaceSearchResult> WorkspaceSearchAdmission::receiptedLiteral() const
{
    return literalResult(Stage::Receipted);
}

std::optional<WorkspaceSearchResult> WorkspaceSearchAdmission::literalResult(Stage required) const
{
    const auto matches = std::get_if<WorkspaceMatches>(&matches_);
    if (!current() || stage_ != required || !matches) return {};
    return WorkspaceSearchResult{{action_.run, action_.local, action_.wire, action_.generation, action_.pattern}, scope_, *matches};
}

std::optional<WorkspaceQuerySearchResult> WorkspaceSearchAdmission::queryResult() const
{
    const auto matches = std::get_if<WorkspaceQueryResult>(&matches_);
    if (!current() || stage_ != Stage::Replied || !matches) return {};
    const auto kind = action_.tool == workspaceGlobToolName ? WorkspaceQueryKind::Glob : WorkspaceQueryKind::Regex;
    return WorkspaceQuerySearchResult{{action_.run, action_.local, action_.wire, action_.generation,
                                       {kind, action_.pattern, action_.include}}, scope_, *matches};
}

std::optional<WorkspaceSearchArtifactKey> WorkspaceSearchAdmission::artifactKey() const
{
    if (!current() || stage_ != Stage::Replied) return {};
    return verifiedArtifactKey();
}

bool WorkspaceSearchAdmission::allowExtendedMatches(const WorkspaceSearchArtifactKey& key, const QString& generation) const
{
    if (stage_ != Stage::Receipted || action_.tool != workspaceSearchToolName || ticket_.isEmpty() ||
        generation.isEmpty() || generation != action_.generation || !std::holds_alternative<WorkspaceMatches>(matches_) ||
        !current()) return false;
    const auto expected = verifiedArtifactKey();
    return expected && key.id == expected->id && key.runId == expected->runId && key.actionId == expected->actionId &&
           key.scopeSha256 == expected->scopeSha256 && key.projectionSha256 == expected->projectionSha256;
}

std::optional<WorkspaceSearchArtifactKey> WorkspaceSearchAdmission::verifiedArtifactKey() const
{
    const auto* literal = std::get_if<WorkspaceMatches>(&matches_);
    const auto* query = std::get_if<WorkspaceQueryResult>(&matches_);
    if ((!literal || !literal->truncated) && (!query || !query->truncated)) return {};
    WorkspaceSearchArtifactKey key{{}, action_.run, action_.local, workspaceSearchScopeDigest(scope_), resultDigest_};
    key.id = workspaceSearchArtifactId(ticket_, key);
    return validWorkspaceSearchArtifactKey(key) ? std::optional<WorkspaceSearchArtifactKey>{std::move(key)} : std::nullopt;
}

bool sameWorkspaceReadArtifact(const WorkspaceReadArtifactKey& left, const WorkspaceReadArtifactKey& right)
{
    return std::tie(left.id, left.workspaceId, left.runId, left.actionId, left.selectionSha256, left.projectionSha256, left.fileSha256) ==
        std::tie(right.id, right.workspaceId, right.runId, right.actionId, right.selectionSha256, right.projectionSha256, right.fileSha256);
}

std::optional<RetainedWorkspaceRead> WorkspaceSearchAdmission::retainedRead() const
{
    if (!current() || stage_ != Stage::Replied || !read_ || !read_->artifact) return {};
    return RetainedWorkspaceRead{read_->selection, *read_->artifact};
}

pr::Result<WorkspaceSearchTicket> WorkspaceSearchAdmission::prepare(const WorkspaceSearchAction& action, const QJsonArray& modelCalls)
{
    return prepare(Action::from(action), modelCalls);
}

pr::Result<WorkspaceSearchTicket> WorkspaceSearchAdmission::prepare(const WorkspaceQueryAction& action, const QJsonArray& modelCalls)
{
    return prepare(Action::from(action), modelCalls);
}

pr::Result<WorkspaceSearchTicket> WorkspaceSearchAdmission::prepare(Action action, const QJsonArray& calls)
{
    if (!current() || stage_ != Stage::Offered || action.local.isEmpty() || action.generation.isEmpty() ||
        generations_.value(action.tool) != action.generation || calls.size() != 1) return rejected<WorkspaceSearchTicket>();
    const auto query = wireSearch(calls.first().toObject());
    if (!query || query->id != action.wire || query->tool != action.tool || query->pattern != action.pattern ||
        query->include != action.include || (action.tool != workspaceSearchToolName && !patternsAvailable()))
        return rejected<WorkspaceSearchTicket>();
    action_ = std::move(action);
    stage_ = Stage::Prepared;
    ticket_ = QUuid::createUuid().toString(QUuid::WithoutBraces);
    return pr::Result<WorkspaceSearchTicket>::success({ticket_, workspaceSearchScopeDigest(scope_)});
}

bool WorkspaceSearchAdmission::matches(const Action& action, const QString& ticket) const
{
    return !ticket_.isEmpty() && ticket == ticket_ && action == action_;
}

bool WorkspaceSearchAdmission::revocable() const
{
    return stage_ == Stage::Prepared || stage_ == Stage::Approved || stage_ == Stage::CheckedOut;
}

bool WorkspaceSearchAdmission::readApproval(const QString& actionId) const
{
    return current() && read_ && stage_ == Stage::ReadPrepared && read_->action.actionId == actionId;
}

bool WorkspaceSearchAdmission::approve(const QString& actionId, bool allow, bool retainOriginal)
{
    if (!current()) return false;
    if (read_) {
        if (actionId != read_->action.actionId) return false;
        if (allow && stage_ == Stage::ReadPrepared) {
            read_->retainOriginal = retainOriginal;
            stage_ = Stage::ReadApproved;
            return true;
        }
        if (!allow && readRevocable()) { stage_ = Stage::Revoked; return true; }
        return false;
    }
    if (ticket_.isEmpty() || actionId != action_.local || retainOriginal) return false;
    if (allow && stage_ == Stage::Prepared) { stage_ = Stage::Approved; return true; }
    if (!allow && revocable()) { stage_ = Stage::Revoked; return true; }
    return false;
}

QString WorkspaceSearchAdmission::approvalLabel(const QString& actionId, const QString& model, const QString& endpoint) const
{
    if (!current()) return {};
    if (stage_ == Stage::ReadPrepared && read_ && actionId == read_->action.actionId) {
        const auto& selection = read_->selection;
        const auto content = selection.expectedSha256.isEmpty() ? QObject::tr("将此路径当前的 UTF-8 文本节录发送给此模型。") :
            QObject::tr("将与搜索命中时的文件摘要一致的 UTF-8 文本节录发送给此模型。");
        return QObject::tr("文件：%1\n起始行：%2\n模型：%3\n端点：%4\n%5")
            .arg(selection.relativeFile, QString::number(selection.firstLine), model, endpoint, content);
    }
    if (stage_ != Stage::Prepared || actionId != action_.local) return {};
    const auto directory = scope_.relativeDirectory.isEmpty() ? QObject::tr("工作区根目录") : scope_.relativeDirectory;
    if (action_.tool == workspaceSearchToolName)
        return QObject::tr("目录：%1\n查询：%2\n模型：%3\n端点：%4\n将有界的匹配节录发送给此模型。")
            .arg(directory, action_.pattern, model, endpoint);
    const bool glob = action_.tool == workspaceGlobToolName;
    const auto pattern = glob ? QObject::tr("路径通配：%1").arg(action_.pattern) : QObject::tr("正文正则：%1").arg(action_.pattern);
    const auto filter = action_.include.isEmpty() ? QString{} : QObject::tr("\n路径筛选：%1").arg(action_.include);
    const auto output = glob ? QObject::tr("将有界的相对文件路径发送给此模型。") : QObject::tr("将有界的匹配节录发送给此模型。");
    return QObject::tr("目录：%1\n%2%3\n模型：%4\n端点：%5\n%6").arg(directory, pattern, filter, model, endpoint, output);
}

pr::Result<WorkspaceSearchScope> WorkspaceSearchAdmission::checkout(const WorkspaceSearchAction& action, const QString& ticket)
{
    return checkout(Action::from(action), ticket);
}

pr::Result<WorkspaceSearchScope> WorkspaceSearchAdmission::checkout(const WorkspaceQueryAction& action, const QString& ticket)
{
    return checkout(Action::from(action), ticket);
}

pr::Result<WorkspaceSearchScope> WorkspaceSearchAdmission::checkout(const Action& action, const QString& ticket)
{
    if (!current() || stage_ != Stage::Approved || !matches(action, ticket)) return rejected<WorkspaceSearchScope>();
    stage_ = Stage::CheckedOut;
    return pr::Result<WorkspaceSearchScope>::success(scope_);
}

pr::Result<void> WorkspaceSearchAdmission::complete(const WorkspaceSearchReceipt& receipt, const QString& ticket,
                                                      const WorkspaceMatches& result)
{
    if (!receiptMatches(Action::from(receipt.action), ticket, receipt.scopeSha256) ||
        result.matches.size() > maxWorkspaceToolMatches || result.skippedFiles < 0) return rejected<void>();
    const auto prefix = scopePrefix(scope_);
    for (const auto& match : result.matches) if (!validMatch(match, prefix)) return rejected<void>();
    if (!acceptBody(workspaceSearchToolBody(result), receipt.resultSha256)) return rejected<void>();
    matches_ = result;
    return pr::Result<void>::success();
}

pr::Result<void> WorkspaceSearchAdmission::complete(const WorkspaceQueryReceipt& receipt, const QString& ticket,
                                                      const WorkspaceQueryResult& result)
{
    if (!receiptMatches(Action::from(receipt.action), ticket, receipt.scopeSha256) || result.skippedFiles < 0)
        return rejected<void>();
    const auto prefix = scopePrefix(scope_);
    if (receipt.action.query.kind == WorkspaceQueryKind::Glob) {
        if (!result.matches.isEmpty() || result.paths.size() > maxWorkspaceToolMatches) return rejected<void>();
        for (const auto& hit : result.paths)
            if (!relativePath(hit.relativeFile) || !hit.relativeFile.startsWith(prefix)) return rejected<void>();
    } else {
        if (!result.paths.isEmpty() || result.matches.size() > maxWorkspaceToolMatches) return rejected<void>();
        for (const auto& hit : result.matches)
            if (!validMatch(hit.match, prefix) || hit.column < 0 || hit.length < 0 ||
                hit.column > std::numeric_limits<int>::max() - hit.length) return rejected<void>();
    }
    if (!acceptBody(workspaceQueryToolBody(receipt.action.query.kind, result), receipt.resultSha256)) return rejected<void>();
    matches_ = result;
    return pr::Result<void>::success();
}

bool WorkspaceSearchAdmission::receiptMatches(const Action& action, const QString& ticket, const QByteArray& scope) const
{
    return current() && stage_ == Stage::CheckedOut && matches(action, ticket) && scope == workspaceSearchScopeDigest(scope_);
}

bool WorkspaceSearchAdmission::acceptBody(const QByteArray& body, const QByteArray& expected)
{
    if (body.size() > maxWorkspaceToolResultBytes || sha(body) != expected) return false;
    resultDigest_ = expected;
    stage_ = Stage::Receipted;
    return true;
}

void WorkspaceSearchAdmission::discard(const WorkspaceSearchAction& action, const QString& ticket)
{
    discard(Action::from(action), ticket);
}

void WorkspaceSearchAdmission::discard(const WorkspaceQueryAction& action, const QString& ticket)
{
    discard(Action::from(action), ticket);
}

void WorkspaceSearchAdmission::discard(const Action& action, const QString& ticket)
{
    if (revocable() && matches(action, ticket)) stage_ = Stage::Revoked;
}

bool WorkspaceSearchAdmission::readAvailable() const { return readCurrent_ && readCurrent_(); }

bool WorkspaceSearchAdmission::readRevocable() const
{
    return stage_ == Stage::ReadPrepared || stage_ == Stage::ReadApproved || stage_ == Stage::ReadCheckedOut;
}

bool WorkspaceSearchAdmission::hasDiscoveredFiles() const
{
    if (const auto literal = std::get_if<WorkspaceMatches>(&matches_)) return !literal->matches.isEmpty();
    if (const auto query = std::get_if<WorkspaceQueryResult>(&matches_)) return !query->paths.isEmpty() || !query->matches.isEmpty();
    return false;
}

std::optional<WorkspaceReadSelection> WorkspaceSearchAdmission::selectFile(const QString& file) const
{
    if (!validWorkspaceReadPath(file) || !file.startsWith(scopePrefix(scope_))) return {};
    WorkspaceReadSelection selection{scope_, file, {}, 1};
    auto accept = [&](const WorkspaceMatch& hit) {
        if (hit.relativeFile != file) return true;
        if (!selection.expectedSha256.isEmpty() && selection.expectedSha256 != hit.sha256) return false;
        if (selection.expectedSha256.isEmpty() || hit.line < selection.firstLine) selection.firstLine = hit.line;
        selection.expectedSha256 = hit.sha256;
        return true;
    };
    if (const auto literal = std::get_if<WorkspaceMatches>(&matches_)) {
        for (const auto& match : literal->matches) if (!accept(match)) return {};
    } else if (const auto query = std::get_if<WorkspaceQueryResult>(&matches_)) {
        for (const auto& path : query->paths) if (path.relativeFile == file) return selection;
        for (const auto& hit : query->matches) if (!accept(hit.match)) return {};
    }
    return selection.expectedSha256.isEmpty() ? std::nullopt : std::optional<WorkspaceReadSelection>{selection};
}

pr::Result<WorkspaceReadTicket> WorkspaceSearchAdmission::prepare(const WorkspaceReadAction& action, const QJsonArray& calls)
{
    if (!current() || !readAvailable() || stage_ != Stage::ReadOffered || calls.size() != 1 || action.runId != action_.run ||
        action.actionId.isEmpty() || action.actionId == action_.local || action.generation != readGeneration_)
        return rejectedRead<WorkspaceReadTicket>();
    const auto call = wireRead(calls.first().toObject());
    auto selection = selectFile(action.relativeFile);
    if (!call || call->id != action.wireCallId || call->file != action.relativeFile || !selection)
        return rejectedRead<WorkspaceReadTicket>();
    WorkspaceReadTicket ticket{QUuid::createUuid().toString(QUuid::WithoutBraces), workspaceReadSelectionDigest(*selection)};
    read_ = Read{action, std::move(*selection), ticket};
    stage_ = Stage::ReadPrepared;
    return pr::Result<WorkspaceReadTicket>::success(std::move(ticket));
}

pr::Result<WorkspaceReadSelection> WorkspaceSearchAdmission::checkout(const WorkspaceReadAction& action, const QString& ticket)
{
    if (!current() || stage_ != Stage::ReadApproved || !read_ || !(read_->action == action) || ticket != read_->ticket.id)
        return rejectedRead<WorkspaceReadSelection>();
    stage_ = Stage::ReadCheckedOut;
    return pr::Result<WorkspaceReadSelection>::success(read_->selection);
}

pr::Result<void> WorkspaceSearchAdmission::complete(const WorkspaceReadReceipt& receipt, const QString& ticket,
                                                     const WorkspaceText& snapshot)
{
    if (!current() || stage_ != Stage::ReadCheckedOut || !read_ || !(read_->action == receipt.action) ||
        ticket != read_->ticket.id || receipt.selectionSha256 != read_->ticket.selectionSha256 || receipt.fileSha256 != snapshot.sha256)
        return rejectedRead<void>();
    const auto body = workspaceReadToolBody(read_->selection, snapshot);
    if (!body || sha(*body) != receipt.resultSha256) return rejectedRead<void>();
    read_->resultDigest = receipt.resultSha256;
    read_->fileDigest = receipt.fileSha256;
    read_->oversized = snapshot.utf8.size() > maxWorkspaceToolResultBytes;
    stage_ = Stage::ReadReceipted;
    return pr::Result<void>::success();
}

void WorkspaceSearchAdmission::discard(const WorkspaceReadAction& action, const QString& ticket)
{
    if (readRevocable() && read_ && read_->action == action && ticket == read_->ticket.id) stage_ = Stage::Revoked;
}

pr::Result<bool> WorkspaceSearchAdmission::retain(const WorkspaceReadAction& action, const WorkspaceReadTicket& ticket,
                                                   const WorkspaceReadSelection& selection) const
{
    if (!current() || stage_ != Stage::ReadCheckedOut || !read_ || !(read_->action == action) ||
        ticket.id != read_->ticket.id || ticket.selectionSha256 != read_->ticket.selectionSha256 ||
        workspaceReadSelectionDigest(selection) != ticket.selectionSha256) return rejectedRead<bool>();
    return pr::Result<bool>::success(read_->retainOriginal);
}

pr::Result<void> WorkspaceSearchAdmission::publish(const WorkspaceReadReceipt& receipt, const QString& ticket,
                                                    const WorkspaceReadArtifactKey& artifact)
{
    if (!current() || stage_ != Stage::ReadReceipted || !read_ || !read_->retainOriginal || !read_->oversized || read_->artifact ||
        !(read_->action == receipt.action) || ticket != read_->ticket.id ||
        receipt.selectionSha256 != read_->ticket.selectionSha256 || receipt.fileSha256 != read_->fileDigest ||
        receipt.resultSha256 != read_->resultDigest || !validWorkspaceReadArtifactKey(artifact)) return rejectedRead<void>();
    WorkspaceReadArtifactKey expected{{}, scope_.workspaceId, receipt.action.runId, receipt.action.actionId,
                                      receipt.selectionSha256, receipt.resultSha256, receipt.fileSha256};
    expected.id = workspaceReadArtifactId(ticket, expected);
    if (!sameWorkspaceReadArtifact(artifact, expected)) return rejectedRead<void>();
    read_->artifact = artifact;
    return pr::Result<void>::success();
}

} // namespace loom_ai
