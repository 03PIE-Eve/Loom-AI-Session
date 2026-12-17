#include "agent_scope.hpp"
#include "tool_arguments.hpp"
#include <loom_ai/goal_control.hpp>
#include <QCryptographicHash>
#include <QTextCodec>
#include <QUuid>
#include <algorithm>
#include <limits>

namespace loom_ai {
using namespace ports;

namespace {
QString materialId(const QJsonObject& call)
{
    const auto function = call.value("function").toObject();
    if (call.value("type") != "function" || function.value("name") != "read_material") return {};
    return singleToolArgument(function.value("arguments").toString(), "materialId", 256);
}

bool matches(const QStringList& ids, const QSet<QString>& expected)
{
    return ids.size() == expected.size() && QSet<QString>(ids.cbegin(), ids.cend()) == expected;
}

bool matches(const Material& snapshot, const QString& text)
{
    QTextCodec::ConverterState decoder;
    const auto content = QTextCodec::codecForName("UTF-8")->toUnicode(snapshot.bytes.constData(), snapshot.bytes.size(), &decoder);
    return !decoder.invalidChars && !decoder.remainingChars && !content.contains(QChar::Null) && content == text;
}
}

bool sameTools(const QVector<ToolDescription>& expected, const QVector<ToolDescription>& offered)
{
    return expected.size() == offered.size() &&
           std::equal(expected.cbegin(), expected.cend(), offered.cbegin(), [](const auto& a, const auto& b) {
               return a.name == b.name && a.generation == b.generation && a.function == b.function;
           });
}

const Material* AgentScope::material(const QString& id) const
{
    for (const auto& item : materials) if (!id.isEmpty() && item.id == id) return &item;
    return nullptr;
}

bool AgentScope::accepts(const ModelStep& step) const
{
    if (calling || completed_ || step.cancel.isCancellationRequested() ||
        step.continuation.size() != prefix_.size() + calls_.size()) return false;
    if (platform) {
        if (search || !materials.isEmpty() || !tools.isEmpty() || !platform->accepts(step, followup())) return false;
    } else if (search) {
        if (!tools.isEmpty() || !search->canBeginModelCall(step.tools, followup())) return false;
    } else if (!sameTools(tools, step.tools)) return false;
    for (int i = 0; i < prefix_.size(); ++i)
        if (step.continuation.at(i) != prefix_.at(i)) return false;
    auto refs = references_;
    for (int i = 0; i < calls_.size(); ++i) {
        const auto call = calls_.at(i).toObject();
        const auto wire = call.value("id").toString();
        const auto item = material(materialId(call));
        const auto reply = step.continuation.at(prefix_.size() + i).toObject();
        if (reply.size() != 3 || reply.value("role") != "tool" || reply.value("tool_call_id") != wire ||
            !reply.value("content").isString()) return false;
        if (platform) {
            if (!platform->verifies(call, reply.value("content").toString())) return false;
            continue;
        }
        if (search) {
            const auto name = call.value("function").toObject().value("name").toString();
            if (!search->verifyContinuation(name, wire, reply.value("content").toString())) return false;
            continue;
        }
        if (!item || !checked_.contains(wire) || !matches(*item, reply.value("content").toString())) return false;
        refs.insert(item->id);
    }
    return matches(step.referencedMaterials, refs);
}

bool AgentScope::meter(qint64 inputTokens, qint64 outputTokens)
{
    if (inputTokens < 0 || outputTokens < 0 ||
        inputTokens > std::numeric_limits<qint64>::max() - usage.totalTokens ||
        outputTokens > std::numeric_limits<qint64>::max() - usage.totalTokens - inputTokens) return false;
    ++usage.completedCalls;
    if (inputTokens || outputTokens) ++usage.reportedCalls;
    usage.inputTokens += inputTokens;
    usage.outputTokens += outputTokens;
    usage.totalTokens += inputTokens + outputTokens;
    return true;
}

bool AgentScope::record(const ModelStep& step, const ModelReply& reply, qint64 inputTokens, qint64 outputTokens)
{
    if (step.cancel.isCancellationRequested()) return false;
    if (searchSkill) {
        if (!searchSkill->activated || searchSkill->lifetime.isCancellationRequested() || !search ||
            !reply.text.isValidUtf16() || reply.text.contains(QChar::Null)) return false;
        if (followup()) {
            if (!reply.toolCalls.isEmpty()) return false;
        } else {
            if (reply.toolCalls.size() != 1) return false;
            const auto wire = reply.toolCalls.first().toObject();
            const auto function = wire.value("function").toObject();
            if (wire.size() != 3 || !goal_control_detail::validId(wire.value("id").toString()) ||
                function.size() != 2 || function.value("name") != workspaceSearchToolName) return false;
        }
    }
    QSet<QString> wires;
    if (search && (!search->current() || !search->validResponse(reply.toolCalls) ||
        (reply.toolCalls.isEmpty() && reply.text.trimmed().isEmpty()))) return false;
    for (const auto& entry : reply.toolCalls) {
        const auto call = entry.toObject();
        const auto wire = call.value("id").toString();
        if (wire.trimmed().isEmpty() || !wire.isValidUtf16() || wire.contains(QChar::Null) || wires.contains(wire) ||
            issued_.contains(wire) || (!platform && !search && (tools.isEmpty() || !material(materialId(call))))) return false;
        wires.insert(wire);
    }
    if (platform && (!platform->accepts(step, followup()) ||
        (reply.toolCalls.isEmpty() && reply.text.trimmed().isEmpty()) ||
        !platform->admit(reply.toolCalls, followup()))) return false;
    if (!meter(inputTokens, outputTokens)) return false;
    issued_.unite(wires);
    reads_.clear();
    reserved_.clear();
    checked_.clear();
    references_ = QSet<QString>(step.referencedMaterials.cbegin(), step.referencedMaterials.cend());
    prefix_ = step.continuation;
    calls_ = reply.toolCalls;
    if (search) search->finishModelCall(calls_);
    completed_ = calls_.isEmpty();
    if (completed_) finalText_ = reply.text;
    else prefix_.append(QJsonObject{{"role", "assistant"}, {"content", reply.text}, {"tool_calls", calls_}});
    return true;
}

bool AgentScope::finalReply(const AgentReply& reply) const
{
    if (searchSkill && (!searchSkill->activated || !search || !search->result() || !reply.references.isEmpty()))
        return false;
    if (featureFinal) return !calling && reply.text == *featureFinal &&
        (preset == "material-workflow" ? reply.references == baseline.materialIds : reply.references.isEmpty());
    return completed_ && !calling && reply.text == finalText_ && matches(reply.references, references_);
}

QString AgentScope::reserve(const QString& action, const Material& metadata)
{
    const auto snapshot = material(metadata.id);
    if (!snapshot || calling || used_.contains(action) || action.isEmpty() || !metadata.bytes.isEmpty() ||
        snapshot->name != metadata.name || snapshot->sha256 != metadata.sha256 ||
        QCryptographicHash::hash(snapshot->bytes, QCryptographicHash::Sha256).toHex() != metadata.sha256) return {};
    if (preset == "material-workflow") {
        if (!workflowRead || action != "workflow-read") return {};
        const auto ticket = QUuid::createUuid().toString(QUuid::WithoutBraces);
        used_.insert(action);
        reads_.insert(action, {metadata.id, action, ticket});
        return ticket;
    }
    for (const auto& entry : calls_) {
        const auto call = entry.toObject();
        const auto wire = call.value("id").toString();
        if (reserved_.contains(wire) || materialId(call) != metadata.id) continue;
        const auto ticket = QUuid::createUuid().toString(QUuid::WithoutBraces);
        used_.insert(action);
        reserved_.insert(wire);
        reads_.insert(action, {metadata.id, wire, ticket});
        return ticket;
    }
    return {};
}

QString AgentScope::approval(const QString& action) const
{
    if (search) {
        auto label = search->approvalLabel(action, baseline.route.model, baseline.route.endpoint);
        if (searchSkill && !label.isEmpty())
            label.prepend(QStringLiteral("技能版本：%1\n").arg(ports::skillRouteName(preset)));
        return label;
    }
    const auto read = reads_.constFind(action);
    if (read == reads_.cend() || read->approved) return {};
    const auto file = material(read->id);
    if (!file) return {};
    return QStringLiteral("%1（%2）\nSHA-256 %3\n%4 · %5").arg(file->name, file->id,
                        QString::fromLatin1(file->sha256), baseline.route.model, baseline.route.endpoint);
}

bool AgentScope::decide(const QString& action, bool allow, bool retainOriginal)
{
    if (retainOriginal && (!allow || !search || !search->readApproval(action))) return false;
    if (search) return search->approve(action, allow, retainOriginal);
    const auto read = reads_.find(action);
    if (read == reads_.end() || read->approved) return false;
    if (allow) read->approved = true;
    else reads_.erase(read);
    return true;
}

std::optional<Material> AgentScope::checkout(const QString& action, const QString& ticket)
{
    const auto read = reads_.find(action);
    if (read == reads_.end() || !read->approved || read->ticket != ticket) return {};
    const auto file = material(read->id);
    if (!file) return {};
    checked_.insert(read->wire);
    reads_.erase(read);
    return *file;
}

void AgentScope::discard(const QString& action, const QString& ticket)
{
    const auto read = reads_.find(action);
    if (read != reads_.end() && read->ticket == ticket) reads_.erase(read);
}
}
