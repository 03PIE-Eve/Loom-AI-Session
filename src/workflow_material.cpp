#include "session_service.hpp"
#include <QTextCodec>
#include <utility>

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;

namespace {
pr::ErrorInfo refused()
{
    return pr::makeError(pr::ErrorCode::ConfigConflict, "Workflow material is not authorized");
}
}

void SessionService::receipts(Binding<ActionReceiptPort> binding)
{
    receipts_ = std::move(binding);
    if (!receipts_) for (const auto& run : runs_)
        if (run->agent && run->agent->preset == "material-workflow") run->stop.requestCancel();
    refreshPresets();
}

pr::Result<WorkflowScope> SessionService::scope(const QString& id) const
{
    using Result = pr::Result<WorkflowScope>;
    const auto run = runs_.value(id);
    if (!receipts_ || !activeAgent(run) || run->agent->preset != "material-workflow" ||
        run->agent->materials.size() != 1 || run->admission.taskId.isEmpty()) return Result::failure(refused());
    const auto& material = run->agent->materials.first();
    const auto& request = run->agent->baseline;
    if (request.materialIds != QStringList{material.id} || request.image || !request.materials.isEmpty() ||
        !request.tools.isEmpty() || request.messages.size() != 1 || request.messages.first().role != "user")
        return Result::failure(refused());
    return Result::success({run->admission.taskId, {material.id, material.name, {}, material.sha256}});
}

pr::Result<void> SessionService::proposeRead(const QString& id, const QString& action)
{
    const auto current = scope(id);
    const auto run = runs_.value(id);
    if (!current.hasValue() || action != "workflow-read" || run->agent->workflowRead ||
        run->agent->calling || run->agent->textConsumed) return pr::Result<void>::failure(refused());
    // A missing checkpoint must not turn a prior read into a new approval.
    // Only launch a first read when every previous attempt is provably vacant.
    if (!run->agent->approvedWorkflowRun.isEmpty()) return pr::Result<void>::failure(refused());
    for (const auto& prior : std::as_const(run->agent->earlierWorkflowRuns)) {
        if (!receipts_) return pr::Result<void>::failure(refused());
        ActionReceipt receipt;
        const auto read = receipts_->withService([&](ActionReceiptPort& port) { receipt = port.lookup(prior, action); });
        if (!read.hasValue() || receipt.status != ActionReceiptStatus::Absent ||
            receipt.runId != prior || receipt.actionId != action || !activeAgent(run))
            return pr::Result<void>::failure(refused());
    }
    if (run->agent->workflowRead || run->agent->calling || run->agent->textConsumed)
        return pr::Result<void>::failure(refused());
    run->agent->workflowRead = true;
    return pr::Result<void>::success();
}

Task SessionService::summarize(const QString& id, const QString& receiptRun, const QString& action,
                               Delta delta, std::shared_ptr<AgentReply> output)
{
    const auto current = scope(id);
    const auto run = runs_.value(id);
    if (!current.hasValue() || !output || receiptRun.isEmpty() || action != "workflow-read" ||
        run->agent->calling || run->agent->textConsumed) return pr::failedTask(refused());
    const bool previous = receiptRun != id;
    const auto& scope = *run->agent;
    if (previous ? (scope.workflowRead || scope.approvedWorkflowRun != receiptRun ||
                    !scope.earlierWorkflowRuns.contains(receiptRun)) : !scope.workflowChecked())
        return pr::failedTask(refused());
    ActionReceipt receipt;
    auto status = receipts_->withService([&](ActionReceiptPort& port) { receipt = port.lookup(receiptRun, action); });
    if (!status.hasValue() || !activeAgent(run) || run->agent->textConsumed || run->agent->tools.size() != 1)
        return pr::failedTask(refused());
    const auto& material = run->agent->materials.first();
    const auto refs = QStringList{material.id};
    QTextCodec::ConverterState decoder;
    const auto text = QTextCodec::codecForName("UTF-8")->toUnicode(material.bytes.constData(), material.bytes.size(), &decoder);
    if (decoder.invalidChars || decoder.remainingChars || text.contains(QChar::Null) ||
        receipt.status != ActionReceiptStatus::Completed || receipt.runId != receiptRun || receipt.actionId != action ||
        receipt.toolName != "read_material" || receipt.generation.isEmpty() ||
        (!previous && receipt.generation != run->agent->tools.first().generation) ||
        !receipt.harnessApproved || !receipt.ownerCheckout || receipt.materialId != material.id ||
        receipt.snapshotSha256 != material.sha256 || receipt.references != refs ||
        receipt.resultSha256 != QCryptographicHash::hash(text.toUtf8(), QCryptographicHash::Sha256).toHex())
        return pr::failedTask(refused());
    auto wire = run->agent->baseline;
    wire.materialIds.clear();
    wire.materials.append({material.name, text, wire.route.endpoint});
    wire.messages.prepend({"system", QStringLiteral("Summarize the selected material for the user's request. "
        "Use the attached snapshot as source material. Respond in the user's language.")});
    run->agent->textConsumed = true;
    return featureCall(run, std::move(wire), std::move(delta), [run, output, refs](const GatewayReply& reply) {
        if (!reply.toolCalls.isEmpty() || reply.text.trimmed().isEmpty()) return false;
        run->agent->featureFinal = reply.text;
        *output = {reply.text, refs};
        return true;
    });
}
}
