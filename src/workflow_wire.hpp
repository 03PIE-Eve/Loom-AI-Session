#pragma once
#include <loom_ai/workflow_session.hpp>

namespace loom_ai {
std::optional<ports::GatewayRequest> workflowStageRequest(const ports::ModelRoute&,
    const ports::WorkflowRunRequest&, const ports::WorkflowStagePrompt&, const std::optional<QJsonObject>&);
QByteArray workflowStageDigest(const ports::GatewayRequest&);
std::optional<QJsonObject> decodeWorkflowStageReply(const ports::GatewayRequest&, const ports::GatewayReply&);
}
