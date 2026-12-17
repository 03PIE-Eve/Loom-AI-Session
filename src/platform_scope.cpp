/** @file platform_scope.cpp
 * @brief 本轮工具与真实调用一一对应，第二次推理只能使用授权结果进行总结。
 */
#include "agent_scope.hpp"
#include <QCryptographicHash>
#include <algorithm>

namespace loom_ai {
using namespace ports;
namespace pr = plugin_runtime;

PlatformScope::PlatformScope(pr::ServiceRef<RunToolsPort> service, QString id, QVector<ToolDescription> tools)
    : service_(service), runId_(std::move(id)), frozen_(std::move(tools)) {}

std::shared_ptr<PlatformScope> PlatformScope::open(pr::ServiceRef<RunToolsPort> service, const QString& id,
                                                   pr::CancellationToken cancel)
{
    QVector<ToolDescription> frozen;
    const auto status = service.withService([&](RunToolsPort& port) { frozen = port.open(id, cancel); });
    if (!status.hasValue() || frozen.isEmpty()) return {};
    return std::shared_ptr<PlatformScope>(new PlatformScope(service, id, std::move(frozen)));
}

bool PlatformScope::accepts(const ModelStep& step, bool followup) const
{
    if (frozen_.isEmpty() || step.runId != runId_ || !step.referencedMaterials.isEmpty() ||
        (followup ? !step.tools.isEmpty() : !sameTools(frozen_, step.tools))) return false;
    bool current = false;
    const auto status = service_.withService([&](RunToolsPort& port) {
        current = sameTools(frozen_, port.tools(runId_));
    });
    return status.hasValue() && current;
}

bool PlatformScope::admit(const QJsonArray& calls, bool followup) const
{
    if (frozen_.isEmpty()) return false;
    if (calls.isEmpty()) return true;
    if (followup || calls.size() != 1) return false;
    const auto call = calls.first().toObject();
    const auto function = call.value("function").toObject();
    const auto name = function.value("name").toString();
    const auto args = function.value("arguments").toString();
    if (call.size() != 3 || call.value("type") != "function" || function.size() != 2 || args.isEmpty() ||
        !args.isValidUtf16() || args.contains(QChar::Null) ||
        std::none_of(frozen_.cbegin(), frozen_.cend(), [&](const auto& tool) { return tool.name == name; })) return false;
    bool accepted = false;
    const auto status = service_.withService([&](RunToolsPort& port) {
        accepted = port.admit({runId_, call.value("id").toString(), name, args.toUtf8()});
    });
    return status.hasValue() && accepted;
}

bool PlatformScope::verifies(const QJsonObject& call, const QString& content) const
{
    if (frozen_.isEmpty()) return false;
    const auto wire = call.value("id").toString();
    const auto name = call.value("function").toObject().value("name").toString();
    PlatformReceipt receipt;
    const auto status = service_.withService([&](RunToolsPort& port) { receipt = port.receipt(runId_, wire); });
    if (!status.hasValue() || receipt.state != PlatformState::Completed || !receipt.operation ||
        receipt.runId != runId_ || receipt.wireCallId != wire || receipt.name != name || receipt.actionId.isEmpty() ||
        content.isEmpty() || !content.isValidUtf16() ||
        receipt.resultSha256 != QCryptographicHash::hash(content.toUtf8(), QCryptographicHash::Sha256).toHex()) return false;
    return std::any_of(frozen_.cbegin(), frozen_.cend(), [&](const auto& tool) {
        return tool.name == name && tool.generation == receipt.generation;
    });
}

void PlatformScope::close()
{
    if (frozen_.isEmpty()) return;
    (void)service_.withService([&](RunToolsPort& port) { port.close(runId_); });
    frozen_.clear();
}
} // namespace loom_ai
