#include "workspace_review_metadata.hpp"
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <cmath>

namespace loom_ai {
namespace {
constexpr int maxBytes = 512 * 1024;
constexpr int maxFiles = 512;

}

bool validWorkspaceReviewPath(const QString& path)
{
    if (path.isEmpty() || path.size() > 4096 || QString::fromUtf8(path.toUtf8()) != path) return false;
    const QString forbidden = QStringLiteral("\\:\"<>|?*");
    for (const auto c : path.toUcs4()) {
        const auto category = QChar::category(c);
        if (category == QChar::Other_Control || category == QChar::Other_Format || category == QChar::Separator_Line ||
            category == QChar::Separator_Paragraph || (c < 128 && forbidden.contains(QChar(ushort(c))))) return false;
    }
    static const QSet<QString> devices{"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$",
        "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9", "COM¹", "COM²", "COM³",
        "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9", "LPT¹", "LPT²", "LPT³"};
    for (const auto& part : path.split('/')) {
        if (part.isEmpty() || part.size() > 255 || part.endsWith('.') || part.endsWith(' ') ||
            devices.contains(part.section('.', 0, 0).trimmed().toUpper())) return false;
    }
    return true;
}

namespace {
bool timestamp(const QJsonValue& value)
{
    const auto ms = value.toDouble();
    return ms >= 1 && ms <= 253402300799999.0 && std::floor(ms) == ms;
}

// QJsonDocument folds duplicate members. In a valid JSON document each
// unquoted colon introduces exactly one member, independent of key order.
int memberCount(const QByteArray& json)
{
    int count = 0;
    bool quoted = false;
    for (int i = 0; i < json.size(); ++i) {
        const auto c = json.at(i);
        if (quoted && c == '\\') ++i;
        else if (c == '"') quoted = !quoted;
        else if (!quoted && c == ':') ++count;
    }
    return count;
}
}

QString compactWorkspaceReviewMetadata(const QString& metadata)
{
    if (metadata.isEmpty() || metadata.size() > maxBytes) return {};
    const auto bytes = metadata.toUtf8();
    if (bytes.size() > maxBytes || QString::fromUtf8(bytes) != metadata) return {};
    const auto document = QJsonDocument::fromJson(bytes);
    if (!document.isObject()) return {};
    const auto object = document.object();
    const bool timed = object.contains("startedAtUtcMs");
    if (!object.value("files").isArray() || object.size() != (timed ? 4 : 2)) return {};
    const auto state = object.value("state").toString();
    const auto files = object.value("files").toArray();
    if ((state != "complete" && state != "partial" && state != "unavailable") || files.size() > maxFiles ||
        (state == "unavailable" && (!files.isEmpty() || timed))) return {};
    if (timed && (!timestamp(object.value("startedAtUtcMs")) || !timestamp(object.value("endedAtUtcMs")) ||
        object.value("endedAtUtcMs").toDouble() < object.value("startedAtUtcMs").toDouble())) return {};
    if (memberCount(bytes) != object.size() + files.size() * 5) return {};
    QSet<QString> paths;
    for (const auto& item : files) {
        const auto file = item.toObject();
        const auto path = file.value("path").toString();
        const auto kind = file.value("kind").toString();
        if (file.size() != 5 || !validWorkspaceReviewPath(path) || paths.contains(path) ||
            (kind != "added" && kind != "removed" && kind != "modified" && kind != "unavailable") ||
            (state == "complete" && kind == "unavailable") || file.value("added").toInt(-1) < 0 ||
            file.value("removed").toInt(-1) < 0 || !file.value("truncated").isBool()) return {};
        paths.insert(path);
    }
    return QString::fromUtf8(document.toJson(QJsonDocument::Compact));
}

bool validWorkspaceReviewMetadata(const QString& metadata)
{
    return !compactWorkspaceReviewMetadata(metadata).isEmpty();
}
}
