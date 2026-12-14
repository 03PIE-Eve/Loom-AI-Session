#include "skill_route.hpp"
#include <loom_ai/workspace_search_skill.hpp>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>

namespace loom_ai {
namespace {
bool publicLabel(const QString& label)
{
    if (label.trimmed().isEmpty() || label.toUtf8().size() > 512 || QString::fromUtf8(label.toUtf8()) != label) return false;
    for (const auto c : label.toUcs4()) {
        const auto category = QChar::category(c);
        if (category == QChar::Other_Control || category == QChar::Other_Format || category == QChar::Separator_Line ||
            category == QChar::Separator_Paragraph) return false;
    }
    static const QRegularExpression path(QStringLiteral(R"re((^|[\s="'(])/\S|[A-Za-z]:[/\\]|\\\\)re"));
    return !label.contains("file://", Qt::CaseInsensitive) && !path.match(label).hasMatch();
}
}
QVector<ports::SkillRouteChoice> routeDirectory(const QVector<ports::AgentPreset>& presets)
{
    QVector<ports::SkillRouteChoice> result;
    QSet<QString> names;
    for (const auto& preset : presets) {
        if (!ports::isSkillPreset(preset.id) || ports::isWorkspaceSearchSkillPreset(preset.id)) continue;
        const auto name = ports::skillRouteName(preset.id);
        if (name.isEmpty() || names.contains(name) || !publicLabel(preset.label) || result.size() >= ports::maxSkillRouteChoices)
            return {};
        names.insert(name);
        result.append({name, preset.id, preset.label});
    }
    return result;
}

bool sameRouteDirectory(const QVector<ports::SkillRouteChoice>& left, const QVector<ports::SkillRouteChoice>& right)
{
    if (left.isEmpty() || left.size() > ports::maxSkillRouteChoices || left.size() != right.size()) return false;
    for (int i = 0; i < left.size(); ++i)
        if (left[i].name != right[i].name || left[i].presetId != right[i].presetId || left[i].label != right[i].label) return false;
    return true;
}

void setRouteDirectory(ports::GatewayRequest& request, const QVector<ports::SkillRouteChoice>& choices)
{
    QJsonArray directory, names;
    for (const auto& choice : choices) {
        directory.append(QJsonObject{{"name",choice.name},{"label",choice.label}});
        names.append(choice.name);
    }
    request.messages[0].text += QString::fromUtf8(QJsonDocument(directory).toJson(QJsonDocument::Compact));
    const QJsonObject name{{"type","string"},{"enum",names}};
    const QJsonObject parameters{{"type","object"},{"properties",QJsonObject{{"name",name}}},
                                 {"required",QJsonArray{"name"}},{"additionalProperties",false}};
    const QJsonObject function{{"name","skill"},{"description","Select one listed text skill for the current user message."},
                               {"parameters",parameters}};
    request.tools = {{"skill", "skill-routing/v1", function}};
}

std::optional<QString> selectedSkill(const ports::GatewayReply& reply, const QVector<ports::SkillRouteChoice>& choices)
{
    if (reply.toolCalls.isEmpty()) {
        if (reply.text.trimmed().isEmpty()) return std::nullopt;
        return QString{};
    }
    if (reply.toolCalls.size() != 1) return std::nullopt;
    const auto call = reply.toolCalls.first().toObject();
    const auto function = call.value("function").toObject();
    const auto raw = function.value("arguments").toString();
    if (call.size() != 3 || call.value("id").toString().trimmed().isEmpty() || call.value("type") != "function" ||
        function.size() != 2 || function.value("name") != "skill" || raw.size() > 1024) return std::nullopt;
    const auto args = QJsonDocument::fromJson(raw.toUtf8()).object();
    const auto name = args.value("name").toString();
    // The allowed names are ASCII and contain no colon. Counting all delimiters rejects duplicate keys
    // that Qt's object parser collapses, while accepting JSON whitespace and escaped characters.
    if (args.size() != 1 || name.isEmpty() || raw.count(':') != 1) return std::nullopt;
    for (const auto& choice : choices) if (choice.name == name) return choice.presetId;
    return std::nullopt;
}
}
