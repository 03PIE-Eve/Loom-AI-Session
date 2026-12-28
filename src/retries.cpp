/** @file retries.cpp
 * @brief 从原任务快照和当前可用服务推导重试资格，并复核受理范围。
 */
#include "session_service.hpp"
#include "skill_route.hpp"
#include <loom_ai/workspace_search_skill.hpp>
#include <QCryptographicHash>
#include <QSet>
#include <QUuid>
#include <algorithm>
#include <stdexcept>

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;

namespace {
/** @brief 只有走原任务重试入口的模式参与确认。工作区检索需要独立的目录授权。 */
bool retryPreset(const QString& id)
{
    return id.isEmpty() || id == "analysis" || id == "plan" || id == "material-workflow" ||
           id == "plan-review" || id == "user-question" || id == "delegated-review" || id == "skill-routing" ||
           (isSkillPreset(id) && !isWorkspaceSearchSkillPreset(id));
}

/** @brief 校验上次运行的类型、结果和可重用的原始附件快照。 */
bool canRetry(const HistoryTurn& turn)
{
    if (turn.provider != "vllm" || turn.taskId.isEmpty() || turn.runId.isEmpty() || turn.prompt.trimmed().isEmpty() ||
        turn.model.isEmpty() || turn.endpoint.isEmpty() ||
        (turn.status != "failed" && turn.status != "cancelled" && turn.status != "interrupted")) return false;
    if (turn.image && (turn.mode != "direct" || !turn.materials.isEmpty() || turn.image->sha256.size() != 64 ||
                       !localModelRouteValid({turn.provider, turn.model, turn.endpoint}))) return false;
    if (!turn.materials.isEmpty()) {
        if (turn.materials.size() != 1 || (!turn.presetId.isEmpty() && turn.presetId != "material-workflow")) return false;
        const auto& file = turn.materials.first();
        if (file.materialId.isEmpty() || file.name.isEmpty() || file.content.isEmpty() ||
            file.content.size() > 4 * 1024 * 1024 || !file.allowModelSend ||
            file.approvedEndpoint != turn.endpoint || file.sha256.size() != 64) return false;
    }
    const auto& id = turn.presetId;
    if (turn.mode == "direct") return id.isEmpty();
    if (turn.mode != "agent" || !retryPreset(id)) return false;
    return id != "material-workflow" || (turn.materials.size() == 1 &&
        (turn.workflowDecision == HistoryTurn::ReadDecision::None ||
         turn.workflowDecision == HistoryTurn::ReadDecision::Allowed));
}

template<class Port>
bool bound(const std::optional<pr::ServiceRef<Port>>& service)
{
    return service && service->withService([](Port&) {}).hasValue();
}

bool contains(const QVector<AgentPreset>& presets, const QString& id)
{
    return std::any_of(presets.cbegin(), presets.cend(), [&](const auto& entry) { return entry.id == id; });
}

Task expired()
{
    return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, "原任务、模型或重试许可已变化，请重新确认。"));
}
} // namespace

/** @brief 只在目录变动时比较重试可见的标识、名称和次序，保留技能选择的显示顺序。 */
bool sameRetryPresets(const QVector<AgentPreset>& previous, const QVector<AgentPreset>& next)
{
    const auto choices = [](const QVector<AgentPreset>& presets) {
        QVector<QPair<QString, QString>> result;
        for (const auto& preset : presets)
            if (retryPreset(preset.id)) result.append(qMakePair(preset.id, preset.label));
        return result;
    };
    return choices(previous) == choices(next);
}

QVector<RetryRecord> retryRecordsFor(const QString& history, const QString& session, const QString& workspace,
                                    const QVector<HistoryTurn>& turns)
{
    QSet<QString> seen;
    QVector<RetryRecord> result;
    for (auto it = turns.crbegin(); it != turns.crend(); ++it) {
        if (seen.contains(it->taskId)) continue;
        seen.insert(it->taskId);
        if (!canRetry(*it)) continue;
        RetryRecord record;
        record.offer = {session, it->runId, it->model, it->endpoint, it->presetId, it->mode == "agent", bool(it->image)};
        record.historyId = history;
        record.workspaceId = workspace;
        record.taskId = it->taskId;
        record.prompt = it->prompt;
        record.status = it->status;
        if (it->image) {
            record.offer.attachmentNames.append(it->image->name);
            record.mimeType = it->image->mimeType;
            record.attachmentDigest = it->image->sha256;
        } else if (!it->materials.isEmpty()) {
            const auto& item = it->materials.first();
            record.offer.attachmentNames.append(item.name);
            record.materialId = item.materialId;
            record.attachmentDigest = item.sha256;
        }
        result.append(std::move(record));
    }
    return result;
}

void restoreRetry(HistoryStore& db, const RetryRecord& source, HistorySubmission& input, GatewayRequest& request,
                  AgentScope* agent)
{
    const auto& offer = source.offer;
    const auto owner = db.conversation(offer.sessionId);
    if (!owner || owner->archived || owner->workspaceId != source.workspaceId ||
        db.reminderScope() != source.historyId || input.conversationId != offer.sessionId)
        throw std::runtime_error("原任务所在的历史库、会话或工作区已变化。");
    const auto turns = db.turns(offer.sessionId);
    const auto last = std::find_if(turns.crbegin(), turns.crend(), [&](const auto& turn) {
        return turn.taskId == source.taskId;
    });
    if (last == turns.crend() || !canRetry(*last) || last->runId != offer.runId ||
        last->status != source.status || last->prompt != input.prompt || last->mode != input.mode ||
        last->model != input.model || last->endpoint != input.endpoint || last->presetId != input.presetId ||
        last->image.has_value() != offer.image || last->materials.isEmpty() != source.materialId.isEmpty())
        throw std::runtime_error("原任务已变化，请重新选择。");
    if (offer.image) {
        auto image = db.imageForRetry(offer.sessionId, source.taskId, input.model, input.endpoint);
        if (!image || image->name != offer.attachmentNames.value(0) || image->mimeType != source.mimeType ||
            image->sha256 != source.attachmentDigest || !request.route.imageInputEnabled)
            throw std::runtime_error("原图片快照已失效。");
        request.image = GatewayImage{image->content, image->mimeType, input.model, input.endpoint};
        input.image = std::move(image);
    }
    if (!last->materials.isEmpty()) {
        const auto& item = last->materials.first();
        const auto text = QString::fromUtf8(item.content);
        if (item.materialId != source.materialId || item.name != offer.attachmentNames.value(0) ||
            item.sha256 != source.attachmentDigest || item.content.contains('\0') || text.toUtf8() != item.content ||
            QCryptographicHash::hash(item.content, QCryptographicHash::Sha256).toHex() != item.sha256)
            throw std::runtime_error("原资料快照已失效。");
        if (input.presetId == "material-workflow") {
            if (!agent) throw std::runtime_error("缺少资料工作流服务。");
            for (const auto& attempt : turns) {
                if (attempt.taskId != source.taskId) continue;
                if (!canRetry(attempt) || attempt.runId.isEmpty() || attempt.presetId != input.presetId ||
                    attempt.materials.first().materialId != item.materialId || attempt.materials.first().sha256 != item.sha256)
                    throw std::runtime_error("不能沿用原任务的读取范围。");
                agent->earlierWorkflowRuns.insert(attempt.runId);
                if (attempt.workflowDecision == HistoryTurn::ReadDecision::Allowed) {
                    if (!agent->approvedWorkflowRun.isEmpty()) throw std::runtime_error("原任务存在多个读取许可。");
                    agent->approvedWorkflowRun = attempt.runId;
                }
            }
        }
        input.materials = last->materials;
        if (!offer.agent) request.materials.append({item.name, text, item.approvedEndpoint});
    }
}

void SessionService::refreshRetries(bool agentChanged)
{
    if (agentChanged) {
        retryAgentLifetime_.requestCancel();
        retryAgentLifetime_ = pr::CancellationSource{};
    }
    retryOffers_.clear();
    retryTools_.reset();
    if (retiring() || snapshot_.busy || archived_ || retryRecords_.isEmpty()) return;
    for (auto& source : retryRecords_) {
        auto& offer = source.offer;
        if (offer.agent) {
            offer.token.clear();
            offer.skillChoices.clear();
            if (!agent_ || !harness_) continue;
            const auto& preset = offer.presetId;
            if (!preset.isEmpty() && (preset == "user-question" ? !questions_ : !contains(snapshot_.presets, preset))) continue;
            if (preset == "skill-routing") {
                source.choices = routeDirectory(snapshot_.presets);
                if (source.choices.isEmpty()) continue;
                for (const auto& entry : source.choices) offer.skillChoices.append(entry.name + " · " + entry.label);
            }
            if (!source.materialId.isEmpty()) {
                if (!retryTools_) retryTools_ = materialTools();
                source.tools = *retryTools_;
                if (source.tools.isEmpty()) continue;
            }
        }
        if (offer.token.isEmpty()) offer.token = QUuid::createUuid().toRfc4122();
        retryOffers_.append(offer);
    }
}

QVector<RetryOffer> SessionService::retries() const
{
    // This is called from UI refreshes, including token-by-token streaming.
    // Do not touch the database, model settings, credential store or attachments.
    if (retiring() || switching_ || admission_ || rootChange_ || summaries_.busy || snapshot_.busy || archived_) return {};
    return retryOffers_;
}

bool SessionService::retryServicesCurrent(const RetryRecord& source) const
{
    const auto& offer = source.offer;
    if (!offer.agent) return true;
    if (!bound(agent_) || !bound(harness_)) return false;
    if (!source.materialId.isEmpty() && (source.tools.isEmpty() || !sameTools(source.tools, materialTools()))) return false;
    if (offer.presetId.isEmpty()) return true;
    if (offer.presetId == "user-question") return bound(questions_);
    if (offer.presetId == "plan-review") return reviewAvailable();
    const auto current = presets();
    return contains(current, offer.presetId) && (offer.presetId != "skill-routing" ||
        sameRouteDirectory(source.choices, routeDirectory(current)));
}

Task SessionService::retry(QByteArray token, QString requestId, ModelRoute route)
{
    if (token.isEmpty() || requestId.trimmed().isEmpty() || requestId.size() > 256 || requestId.contains(QChar::Null) ||
        !requestId.isValidUtf16() || retries().isEmpty()) return expired();
    const auto found = std::find_if(retryRecords_.cbegin(), retryRecords_.cend(), [&](const RetryRecord& source) {
        return source.offer.token == token;
    });
    if (found == retryRecords_.cend()) return expired();
    const auto source = *found;
    const auto& offer = source.offer;
    if (offer.sessionId != snapshot_.selectedId || source.workspaceId != snapshot_.selectedWorkspaceId ||
        offer.model != route.model || offer.endpoint != route.endpoint || (offer.image && !route.imageInputEnabled))
        return expired();
    SubmitIntent intent{offer.sessionId, std::move(requestId), source.prompt, std::move(route), source.workspaceId};
    intent.agent = offer.agent;
    intent.presetId = offer.presetId;
    intent.currentOnly = true;
    return submitChecked(std::move(intent), {}, source);
}
} // namespace loom_ai
