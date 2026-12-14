#pragma once
#include <QJsonDocument>
#include <QJsonObject>

namespace loom_ai {
// A repeated JSON key is silently collapsed by QJsonObject. Only accept a
// single unambiguous string for the arguments used to authorize a tool.
inline QString singleToolArgument(const QString& json, const QString& key, int maxChars)
{
    if (json.size() > maxChars * 6 + 256 || !json.isValidUtf16()) return {};
    bool quoted = false;
    int separators = 0;
    for (int i = 0; i < json.size(); ++i) {
        const auto ch = json.at(i);
        if (quoted && ch == '\\') ++i;
        else if (ch == '"') quoted = !quoted;
        else if (!quoted && ch == ':' && ++separators > 1) return {};
    }
    if (separators != 1) return {};
    const auto args = QJsonDocument::fromJson(json.toUtf8()).object();
    const auto value = args.value(key).toString();
    if (args.size() != 1 || value.trimmed().isEmpty() || value.size() > maxChars || !value.isValidUtf16() ||
        value.contains(QChar::Null) || value.contains('\r') || value.contains('\n') ||
        value.contains(QChar::LineSeparator) || value.contains(QChar::ParagraphSeparator)) return {};
    return value;
}
}
