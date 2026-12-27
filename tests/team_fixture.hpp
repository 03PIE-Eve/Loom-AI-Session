/** @file team_fixture.hpp
 * @brief 模拟工作台启动时按需接入的团队文字服务。
 */
#pragma once
#include "service_fixtures.hpp"

namespace fixtures {
/** @brief 团队模式的最小服务替身，供工作流与重试测试按真实生命周期装卸。 */
class Team final : public TeamTextPort {
public:
    QString instructions = "Summarize";
    TeamTextIdentity identity;
    std::shared_ptr<TeamTextResult> output;
    pr::Promise<void> done;
    /** @brief 模式目录读取当前团队定义。 */
    std::optional<TeamTextDefinition> definition() const override
    {
        return TeamTextDefinition{teamTextDefinitionId, "Review",
                                  skillPresetId("loom.summary", "1.0.0", QString(64, 'a'), instructions)};
    }
    /** @brief 记录本次身份，完成时机由工作流测试驱动。 */
    Task start(TeamTextIdentity scope, pr::CancellationToken, std::shared_ptr<TeamTextResult> out) override
    {
        identity = scope;
        output = out;
        output->identity = scope;
        done = pr::Promise<void>();
        return done.task();
    }
};
} // namespace fixtures
