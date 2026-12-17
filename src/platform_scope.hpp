/** @file platform_scope.hpp
 * @brief 会话只信任已冻结的工具、真实模型返回的调用和 Harness 持久化的回执。
 */
#pragma once
#include <loom_ai/platform_tools.hpp>

namespace loom_ai {
/** @brief 仅在应用线程使用，由对应 Agent 运行持有。 */
class PlatformScope final {
public:
    /** @brief 以会话分配的运行编号打开范围，工具为空时不启动。 */
    static std::shared_ptr<PlatformScope> open(plugin_runtime::ServiceRef<ports::RunToolsPort>, const QString& id,
                                               plugin_runtime::CancellationToken);
    /** @brief 计量、实际生成和模型回复时核对同一组工具及代次。 */
    bool accepts(const ports::ModelStep&, bool followup) const;
    /** @brief 只从已结算的模型回复登记原始参数，不替模型生成动作。 */
    bool admit(const QJsonArray& calls, bool followup) const;
    /** @brief 仅接受本轮被允许披露的结果投影，不生成材料引用。 */
    bool verifies(const QJsonObject& call, const QString& content) const;
    /** @brief 会话完成时撤回该运行的调用资格。 */
    void close();

private:
    PlatformScope(plugin_runtime::ServiceRef<ports::RunToolsPort>, QString, QVector<ports::ToolDescription>);
    plugin_runtime::ServiceRef<ports::RunToolsPort> service_;
    QString runId_;
    QVector<ports::ToolDescription> frozen_;
};
} // namespace loom_ai
