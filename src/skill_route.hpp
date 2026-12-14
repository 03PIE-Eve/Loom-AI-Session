#pragma once
#include <loom_ai/skill_routing.hpp>
#include <loom_ai/agent_presets.hpp>
#include <loom_ai/gateway.hpp>

namespace loom_ai {

QVector<ports::SkillRouteChoice> routeDirectory(const QVector<ports::AgentPreset>& presets);
bool sameRouteDirectory(const QVector<ports::SkillRouteChoice>& left, const QVector<ports::SkillRouteChoice>& right);
void setRouteDirectory(ports::GatewayRequest& request, const QVector<ports::SkillRouteChoice>& choices);
// Nullopt is a protocol failure. An empty token is the direct-answer branch.
std::optional<QString> selectedSkill(const ports::GatewayReply& reply, const QVector<ports::SkillRouteChoice>& choices);
}
