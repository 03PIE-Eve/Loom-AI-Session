#pragma once
#include <QString>

namespace loom_ai {
bool validWorkspaceReviewPath(const QString& path);
bool validWorkspaceReviewMetadata(const QString& metadata);
// Returns compact, sanitized JSON, or an empty string for invalid metadata.
QString compactWorkspaceReviewMetadata(const QString& metadata);
}
