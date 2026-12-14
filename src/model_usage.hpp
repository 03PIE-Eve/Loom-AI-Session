#pragma once
#include <QtGlobal>

namespace loom_ai {
struct TokenCounts {
    qint64 inputTokens = 0, outputTokens = 0, totalTokens = 0;
};

struct ModelUsage : TokenCounts {
    qint64 completedCalls = 0, reportedCalls = 0;
};
} // namespace loom_ai
