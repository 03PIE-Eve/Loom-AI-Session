#include "workflow_wire.hpp"
#include <QSet>

namespace loom_ai {
using namespace ports;
namespace {
enum class WorkflowPhase { Extract, Review };

std::optional<WorkflowPhase> workflowPhase(const QString& instruction)
{
    // Bind to the template text shipped in Agent 0.13.0 (783d5be). A service
    // cannot add private data to the system message of an approved request.
    const auto digest = QCryptographicHash::hash(instruction.toUtf8(), QCryptographicHash::Sha256).toHex();
    if (digest == "bd70f43e2694a0c8b09cf4bf6887e56158b760dbca24d600f3953936a2ca7a36") return WorkflowPhase::Extract;
    if (digest == "1d6575442d8d0642484459398f5c9d89a92fa3d12cc3caee74a1484cb3db188d") return WorkflowPhase::Review;
    return {};
}

bool approvedWorkflowText(const QString& value)
{
    if (value.trimmed().isEmpty() || !value.isValidUtf16()) return false;
    for (int index = 0; index < value.size(); ++index) {
        const auto ch = value.at(index);
        if (ch == '\n' || ch == '\t' || (ch == '\r' && index + 1 < value.size() && value.at(index + 1) == '\n'))
            continue;
        if (ch.category() == QChar::Other_Control || ch.category() == QChar::Separator_Line ||
            ch.category() == QChar::Separator_Paragraph) return false;
    }
    return true;
}

std::optional<QJsonArray> workflowRequirements(const QJsonArray& rows, bool canonical, const QString* source = nullptr)
{
    if (rows.isEmpty()) return {};
    QJsonArray accepted;
    QSet<QString> criteria;
    for (const auto& row : rows) {
        const auto item = row.toObject();
        const auto id = QStringLiteral("R%1").arg(accepted.size() + 1);
        const auto rawCriterion = item.value("criterion").toString();
        const auto criterion = rawCriterion.trimmed();
        const auto quote = item.value("quote").toString();
        if (item.size() != (canonical ? 3 : 2) ||
            (canonical && (item.value("id").toString() != id || rawCriterion != criterion)) ||
            !approvedWorkflowText(rawCriterion) || !approvedWorkflowText(quote) ||
            (source && !source->contains(quote, Qt::CaseSensitive))) return {};
        const auto key = criterion.simplified();
        if (criteria.contains(key)) return {};
        criteria.insert(key);
        accepted.append(QJsonObject{{"id", id}, {"criterion", criterion}, {"quote", quote}});
    }
    return accepted;
}

struct WorkflowInput {
    WorkflowPhase phase;
    QString text;
    QJsonArray criteria;
};

std::optional<WorkflowInput> workflowInput(const GatewayRequest& request)
{
    if (request.output != GatewayOutput::WorkflowStage || !request.continuation.isEmpty() ||
        request.messages.size() != 2 ||
        request.messages.first().role != "system" || request.messages.last().role != "user" ||
        request.image || !request.materials.isEmpty() || !request.materialIds.isEmpty() || !request.tools.isEmpty()) return {};
    for (const auto& message : request.messages)
        if (!message.text.isValidUtf16()) return {};
    const auto phase = workflowPhase(request.messages.first().text);
    if (!phase) return {};
    const auto input = QJsonDocument::fromJson(request.messages.last().text.toUtf8()).object();
    if (*phase == WorkflowPhase::Extract) {
        const auto requirements = input.value("requirements").toString();
        if (input.size() != 1 || !approvedWorkflowText(requirements)) return {};
        return WorkflowInput{*phase, requirements, {}};
    }
    const auto proposal = input.value("proposal").toString();
    const auto criteria = workflowRequirements(input.value("requirements").toArray(), true);
    if (input.size() != 2 || !approvedWorkflowText(proposal) || !criteria) return {};
    return WorkflowInput{*phase, proposal, *criteria};
}

bool validWorkflowCoverage(const QJsonArray& rows, const WorkflowInput& input)
{
    if (rows.size() != input.criteria.size()) return false;
    QSet<QString> ids;
    for (const auto& criterion : input.criteria) ids.insert(criterion.toObject().value("id").toString());
    for (const auto& row : rows) {
        const auto item = row.toObject();
        const auto status = item.value("status").toString();
        const auto quoteField = item.value("quote");
        const auto quote = quoteField.toString();
        const bool needsQuote = status == "covered" || status == "partial";
        if (item.size() != 4 || !ids.remove(item.value("id").toString()) ||
            (!needsQuote && status != "missing" && status != "uncertain") ||
            !approvedWorkflowText(item.value("reason").toString()) || !quoteField.isString() ||
            (needsQuote && quote.isEmpty()) || (status == "missing" && !quote.isEmpty()) ||
            (!quote.isEmpty() && (!approvedWorkflowText(quote) || !input.text.contains(quote, Qt::CaseSensitive)))) return false;
    }
    return true;
}
}
std::optional<GatewayRequest> workflowStageRequest(const ModelRoute& config, const ports::WorkflowRunRequest& frozen,
                                                const ports::WorkflowStagePrompt& stage,
                                                const std::optional<QJsonObject>& savedExtraction)
{
    if (!ports::validWorkflowRequest(frozen) ||
        !ports::sameWorkflowIdentity(stage.identity, frozen.identity) ||
        frozen.identity.templateId != "requirements-coverage/v1" || stage.attempt < 1 || frozen.fields.size() != 2 ||
        frozen.fields.at(0).id != "requirements" || frozen.fields.at(1).id != "proposal") return {};
    const auto& requirements = frozen.fields.at(0).text;
    const auto& proposal = frozen.fields.at(1).text;
    if (!approvedWorkflowText(requirements) || !approvedWorkflowText(proposal)) return {};
    const auto phase = workflowPhase(stage.instruction);
    if (!phase) return {};

    QJsonObject input;
    if (*phase == WorkflowPhase::Extract && stage.stageId == "extract-requirements") {
        input = {{"requirements", requirements}};
    } else if (*phase == WorkflowPhase::Review && stage.stageId == "review-coverage") {
        if (!savedExtraction || savedExtraction->size() != 1) return {};
        const auto accepted = workflowRequirements(savedExtraction->value("requirements").toArray(), false, &requirements);
        if (!accepted) return {};
        input = {{"requirements", *accepted}, {"proposal", proposal}};
    } else {
        return {};
    }
    if (stage.input != input) return {};
    GatewayRequest request;
    request.route = config;
    request.output = GatewayOutput::WorkflowStage;
    request.messages = {{"system", stage.instruction}, {"user", QString::fromUtf8(QJsonDocument(input).toJson(QJsonDocument::Compact))}};
    return request;
}

QByteArray workflowStageDigest(const GatewayRequest& request)
{
    if (!workflowInput(request)) return {};
    const QJsonArray wire{"loom.ai.workflow-model-request/v2", request.route.endpoint, request.route.model,
                          request.messages.first().text, request.messages.last().text};
    return QCryptographicHash::hash(QJsonDocument(wire).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256).toHex();
}

std::optional<QJsonObject> decodeWorkflowStageReply(const GatewayRequest& request, const GatewayReply& result)
{
    const auto input = workflowInput(request);
    if (!input || result.cancelled || !result.toolCalls.isEmpty() || !result.text.isValidUtf16()) return {};
    const auto reply = QJsonDocument::fromJson(result.text.toUtf8()).object();
    if (reply.size() != 1) return {};
    if (input->phase == WorkflowPhase::Extract) {
        if (!workflowRequirements(reply.value("requirements").toArray(), false, &input->text)) return {};
    } else if (!validWorkflowCoverage(reply.value("coverage").toArray(), *input)) {
        return {};
    }
    return reply;
}
}
