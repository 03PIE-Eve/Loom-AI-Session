#pragma once

#include <loom_ai/user_question.hpp>
#include <algorithm>
#include <initializer_list>
#include <optional>

namespace loom_ai::question_wire {

inline constexpr int maxModelCalls = 16;
inline constexpr int maxWireBytes = 512 * 1024;

inline const ports::ToolDescription& offer()
{
    static const auto definition = QJsonDocument::fromJson(R"({
      "name":"ask_user_question",
      "description":"Pause the current turn to ask the user a batch of questions before continuing.",
      "parameters":{"type":"object","required":["questions"],"additionalProperties":false,"properties":{
        "questions":{"type":"array","minItems":1,"maxItems":8,"items":{
          "type":"object","required":["id","question"],"additionalProperties":false,"properties":{
            "id":{"type":"string","maxLength":256,"description":"Stable ID echoed by the answer."},
            "question":{"type":"string","maxLength":2048},
            "header":{"type":"string","maxLength":120},
            "multi_select":{"type":"boolean"},
            "options":{"type":"array","maxItems":16,"items":{
              "type":"object","required":["label"],"additionalProperties":false,"properties":{
                "label":{"type":"string","maxLength":180},"description":{"type":"string","maxLength":600},
                "recommended":{"type":"boolean"}
              }
            }}
          }
        }}
      }}
    })").object();
    static const ports::ToolDescription tool{QString::fromLatin1(ports::userQuestionToolName),
                                              QStringLiteral("user-question/v1"), definition};
    return tool;
}

inline bool onlyFields(const QJsonObject& object, std::initializer_list<const char*> allowed)
{
    for (auto field = object.constBegin(); field != object.constEnd(); ++field) {
        if (std::none_of(allowed.begin(), allowed.end(), [&](const char* key) { return field.key() == QLatin1String(key); }))
            return false;
    }
    return true;
}

inline bool optionalString(const QJsonValue& value)
{
    return value.isUndefined() || value.isString();
}

// Reconstruct the immutable batch independently of the Agent. Keep the original wire object for the next provider call.
inline std::optional<ports::UserQuestionBatch> batch(const ports::UserQuestionScope& scope, int sequence, const QJsonObject& wire)
{
    using namespace ports;
    const auto function = wire.value("function").toObject();
    if (wire.size() != 3 || wire.value("type") != "function" || function.size() != 2 ||
        function.value("name") != QString::fromLatin1(userQuestionToolName) || !function.value("arguments").isString()) return {};
    const auto raw = function.value("arguments").toString().toUtf8();
    if (raw.size() > maxWireBytes || QJsonDocument(wire).toJson(QJsonDocument::Compact).size() > maxWireBytes) return {};
    const auto request = QJsonDocument::fromJson(raw).object();
    const auto questions = request.value("questions").toArray();
    if (request.size() != 1 || questions.isEmpty() || questions.size() > maxUserQuestions) return {};

    UserQuestionBatch result{scope, sequence, wire.value("id").toString(), {}};
    for (const auto& entry : questions) {
        const auto item = entry.toObject();
        const auto multi = item.value("multi_select");
        const auto options = item.value("options");
        if (!onlyFields(item, {"id", "question", "header", "multi_select", "options"}) ||
            !optionalString(item.value("header")) || (!multi.isUndefined() && !multi.isBool()) ||
            (!options.isUndefined() && !options.isArray())) return {};
        const auto choices = options.toArray();
        if (choices.size() > maxUserQuestionOptions) return {};
        UserQuestion offered{item.value("id").toString(), item.value("question").toString(), item.value("header").toString(), {}, multi.toBool()};
        for (const auto& choice : choices) {
            const auto option = choice.toObject();
            const auto suggested = option.value("recommended");
            if (!onlyFields(option, {"label", "description", "recommended"}) || !optionalString(option.value("description")) ||
                (!suggested.isUndefined() && !suggested.isBool())) return {};
            const auto label = option.value("label").toString();
            offered.options.append({QString::number(offered.options.size() + 1), label, option.value("description").toString(),
                                    suggested.toBool(label.endsWith(QStringLiteral("(Recommended)")))});
        }
        result.questions.append(std::move(offered));
    }
    if (userQuestionDigest(result).isEmpty()) return {};
    return result;
}

inline bool validReceipt(const ports::UserQuestionBatch& batch, const QString& content)
{
    using namespace ports;
    const auto bytes = content.toUtf8();
    if (bytes.size() > maxWireBytes) return false;
    const auto receipt = QJsonDocument::fromJson(bytes).object();
    const auto answers = receipt.value("answers").toArray();
    if (receipt.size() != 1 || answers.size() != batch.questions.size()) return false;
    UserQuestionSubmission submission{userQuestionDigest(batch), {}};
    for (int i = 0; i < answers.size(); ++i) {
        const auto item = answers.at(i).toObject();
        if (!onlyFields(item, {"id", "selected", "custom"}) || !item.value("selected").isArray() ||
            !optionalString(item.value("custom"))) return false;
        const auto selected = item.value("selected").toArray();
        const auto custom = item.value("custom").toString();
        const auto& options = batch.questions.at(i).options;
        if (selected.size() > options.size()) return false;
        UserQuestionAnswer answer{item.value("id").toString(), {}, custom, selected.isEmpty() && custom.isEmpty()};
        for (const auto& label : selected) {
            const auto found = std::find_if(options.cbegin(), options.cend(), [&](const auto& option) { return label == option.label; });
            if (found == options.cend()) return false;
            answer.optionIds.append(found->id);
        }
        submission.answers.append(std::move(answer));
    }
    return QJsonDocument(userQuestionToolReply(batch, submission)).toJson(QJsonDocument::Compact) == bytes;
}

// The owner supplies only durably authorized pairs. Recheck their shape, ordering and original tool identities here.
inline bool validContinuation(const ports::UserQuestionScope& scope, const QJsonArray& continuation, QSet<QString>& callIds)
{
    if (continuation.size() % 2 != 0 || continuation.size() / 2 >= maxModelCalls) return false;
    for (int i = 0; i < continuation.size(); i += 2) {
        const auto assistant = continuation.at(i).toObject();
        const auto tool = continuation.at(i + 1).toObject();
        const auto calls = assistant.value("tool_calls").toArray();
        if (assistant.size() != 3 || assistant.value("role") != "assistant" || !assistant.value("content").isString() || calls.size() != 1 ||
            tool.size() != 3 || tool.value("role") != "tool" || !tool.value("content").isString()) return false;
        const auto asked = batch(scope, i / 2 + 1, calls.first().toObject());
        if (!asked || callIds.contains(asked->modelCallId) || tool.value("tool_call_id") != asked->modelCallId ||
            !validReceipt(*asked, tool.value("content").toString())) return false;
        callIds.insert(asked->modelCallId);
    }
    return true;
}

} // namespace loom_ai::question_wire
