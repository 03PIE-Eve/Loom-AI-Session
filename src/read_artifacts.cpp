#include "session_service.hpp"
#include <QCryptographicHash>
#include <QScopedValueRollback>
#include <QTextCodec>
#include <QUuid>
#include <stdexcept>

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;

namespace {
auto expired()
{
    return pr::makeError(pr::ErrorCode::InvalidArgument, "工具原文或本轮选区授权已失效，请重新打开原文。");
}

QByteArray digest(const QByteArray& bytes)
{
    return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
}
}

bool SessionService::readAvailable() const
{
    return !retiring() && !switching_ && !rootChange_ && readStore_ &&
           readStore_->withService([](WorkspaceReadArtifactPort&) {}).hasValue();
}

void SessionService::revokeReadGrant()
{
    ++readEpoch_;
    readGrant_.reset();
}

void SessionService::bindReadArtifacts(Binding<WorkspaceReadArtifactPort> binding)
{
    revokeReadGrant();
    readLifetime_.requestCancel();
    readLifetime_ = pr::CancellationSource{};
    readStore_ = std::move(binding);
    if (admittingExcerpt_ && admission_) admission_->requestCancel();
    for (const auto& run : runs_)
        if (run->retainPermission && run->retainPermission->isCancellationRequested()) run->stop.requestCancel();
    publish();
}

ReadArtifactSnapshot SessionService::readArtifacts() const
{
    ReadArtifactSnapshot result{snapshot_.selectedId, snapshot_.selectedWorkspaceId, readAvailable()};
    if (!result.available || result.sessionId.isEmpty() || result.workspaceId.isEmpty()) return result;
    result.artifacts = readArtifacts_;
    if (archived_) return result;
    for (const auto& turn : snapshot_.turns) {
        if (turn.pendingActionId.isEmpty()) continue;
        const auto run = runs_.value(turn.runId);
        if (activeAgent(run) && !run->goal && run->agent->preset == workspaceSearchPreset &&
            run->admission.conversationId == result.sessionId && run->agent->directory.workspaceId == result.workspaceId &&
            run->pendingAction == turn.pendingActionId && run->agent->search &&
            run->agent->search->readApproval(turn.pendingActionId))
            result.pendingReads.insert(turn.runId, turn.pendingActionId);
    }
    return result;
}

Task SessionService::approveAndRetain(QString id, QString action)
{
    return answerChecked(std::move(id), std::move(action), true, true);
}

pr::Result<bool> SessionService::retain(const WorkspaceReadAction& action, const WorkspaceReadTicket& ticket,
                                         const WorkspaceReadSelection& selection)
{
    const auto scope = searchScope(action.runId);
    if (!scope) return pr::Result<bool>::failure(expired());
    const auto result = scope->search->retain(action, ticket, selection);
    if (!result.hasValue() || !result.value()) return result;
    const auto run = runs_.value(action.runId);
    if (!run || !run->retainPermission || run->retainPermission->isCancellationRequested() || !readAvailable())
        return pr::Result<bool>::failure(expired());
    return result;
}

pr::Result<void> SessionService::publish(const WorkspaceReadReceipt& receipt, const QString& ticket,
                                         const WorkspaceReadArtifactKey& key)
{
    const auto run = runs_.value(receipt.action.runId);
    const auto scope = searchScope(receipt.action.runId);
    if (!scope || !run->retainPermission || run->retainPermission->isCancellationRequested() || !readAvailable())
        return pr::Result<void>::failure(expired());
    return scope->search->publish(receipt, ticket, key);
}

// Harness must call back during this exact local open. A persisted artifact key
// is not a capability on its own, even in the selected conversation.
pr::Result<void> SessionService::authorizeOpen(const WorkspaceReadArtifactKey& key)
{
    if (retiring() || !openingRead_ || !openPermission_ || !sameWorkspaceReadArtifact(key, *openPermission_))
        return pr::Result<void>::failure(expired());
    openPermission_.reset();
    return pr::Result<void>::success();
}

QString SessionService::readOriginal(const WorkspaceReadArtifactKey& key)
{
    if (!readAvailable() || openingRead_ || !validWorkspaceReadArtifactKey(key)) return {};
    QScopedValueRollback<bool> guard(openingRead_, true);
    QScopedValueRollback<std::optional<WorkspaceReadArtifactKey>> permission(openPermission_, key);
    std::optional<pr::Result<WorkspaceReadArtifact>> result;
    const auto access = readStore_->withService([&](WorkspaceReadArtifactPort& service) { result.emplace(service.open(key)); });
    if (!access.hasValue() || openPermission_ || !result || !result->hasValue()) return {};
    const auto& bytes = result->value().utf8;
    if (bytes.size() <= maxWorkspaceToolResultBytes || bytes.size() > maxWorkspaceReadArtifactBytes ||
        digest(bytes) != key.fileSha256) return {};
    QTextCodec::ConverterState state;
    auto text = QTextCodec::codecForName("UTF-8")->toUnicode(bytes.constData(), bytes.size(), &state);
    if (state.invalidChars || state.remainingChars || text.contains(QChar::Null)) return {};
    return text.replace("\r\n", "\n").replace('\r', '\n').replace(QChar::LineSeparator, '\n')
               .replace(QChar::ParagraphSeparator, '\n');
}

Task SessionService::resolveRead(QString id, QString runId, ReadDelivery deliver)
{
    if (!readAvailable() || openingRead_ || id.isEmpty() || id != snapshot_.selectedId ||
        snapshot_.selectedWorkspaceId.isEmpty() || !readArtifacts_.contains(runId))
        return pr::failedTask(expired());
    const auto workspace = snapshot_.selectedWorkspaceId;
    const auto archived = archived_;
    const auto current = [this, id, runId, workspace, archived, epoch = readEpoch_] {
        return epoch == readEpoch_ && readAvailable() && id == snapshot_.selectedId &&
               workspace == snapshot_.selectedWorkspaceId && archived == archived_ && readArtifacts_.contains(runId);
    };
    pr::Promise<void> done;
    onDisk([this, id, runId, workspace, archived, current, done, deliver = std::move(deliver)](HistoryLane::Storage& db) {
        const auto reference = db && catalog_.selection == id
            ? db->workspaceReadArtifact(id, runId, archived, workspace) : std::nullopt;
        if (!reference) throw std::runtime_error("Workspace read history is no longer current");
        return [this, reference = *reference, current, done, deliver] {
            const auto text = current() ? readOriginal(reference.key) : QString{};
            if (text.isEmpty() || !current()) { done.reject(expired()); return; }
            deliver(reference, text).thenOn(scheduler_, [done](const pr::Result<void>& status) {
                if (status.hasValue()) done.resolve();
                else done.reject(status.error());
            });
        };
    }, [done](const QString&) { done.reject(expired()); });
    return done.task();
}

Task SessionService::openReadArtifact(QString id, QString runId, std::shared_ptr<ReadArtifactPreview> output)
{
    if (!output) return pr::failedTask(expired());
    *output = {};
    revokeReadGrant();
    return resolveRead(id, runId, [this, id, runId, output](HistoryWorkspaceReadReference reference, QString text) {
        ReadArtifactPreview preview{id, reference.workspaceId, runId, reference.relativeFile, std::move(text),
                                    reference.key.fileSha256, {}, archived_};
        const auto route = gateway_.withService([&](GatewayPort& gateway) { preview.route = gateway.current(); });
        if (route.hasValue() && !archived_ && localModelRouteValid({"vllm", preview.route.model, preview.route.endpoint})) {
            preview.permit = QUuid::createUuid().toRfc4122().toHex();
            readGrant_ = ReadGrant{id, std::move(reference), preview.permit, preview.route};
        }
        *output = std::move(preview);
        return pr::completedTask();
    });
}

Task SessionService::submitReadExcerpt(SubmitIntent input, ReadArtifactExcerpt excerpt)
{
    if (!readGrant_ || excerpt.permit.isEmpty() || readGrant_->permit != excerpt.permit ||
        readGrant_->sessionId != input.sessionId || readGrant_->reference.key.runId != excerpt.runId)
        return pr::failedTask(expired());
    const auto grant = std::move(*readGrant_);
    revokeReadGrant();
    if (archived_ || snapshot_.busy || !input.currentOnly || input.agent || !input.presetId.isEmpty() ||
        input.file || input.search || input.image || input.document || !input.historyApproval.isEmpty() ||
        (!input.workspaceId.isEmpty() && input.workspaceId != grant.reference.workspaceId) ||
        !authorized(grant.route) || !authorized(input.route) || excerpt.start < 0 ||
        excerpt.length < 1 || excerpt.length > maxWorkspaceToolResultBytes)
        return pr::failedTask(expired());
    return resolveRead(grant.sessionId, excerpt.runId,
        [this, grant, input, excerpt](HistoryWorkspaceReadReference source, QString text) mutable {
            if (source.historyOwner != grant.reference.historyOwner || source.relativeFile != grant.reference.relativeFile ||
                source.scopeSha256 != grant.reference.scopeSha256 || !sameWorkspaceReadArtifact(source.key, grant.reference.key) ||
                excerpt.start > text.size() - excerpt.length || !authorized(grant.route))
                return pr::failedTask(expired());
            const auto section = text.mid(excerpt.start, excerpt.length);
            const auto utf8 = section.toUtf8();
            if (!section.isValidUtf16() || utf8.size() > maxWorkspaceToolResultBytes || digest(utf8) != excerpt.selectionSha256)
                return pr::failedTask(expired());
            input.document = SessionDocument{tr("工作区读取结果片段"), utf8, input.route.model, input.route.endpoint};
            return submitChecked(std::move(input), std::move(source));
        });
}
}
