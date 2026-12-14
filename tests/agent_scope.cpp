#include "agent_scope.hpp"
#include <QCryptographicHash>
#include <QDir>
#include <QJsonDocument>
#include <iostream>
#include <stdexcept>

namespace {
using namespace loom_ai;
using namespace loom_ai::ports;

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

void verify()
{
    AgentScope scope;
    scope.baseline.route = {"test", "http://127.0.0.1:8000/v1/chat/completions"};
    const auto bytes = QByteArrayLiteral("authorized text");
    const auto digest = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
    scope.materials = {{"sample", "file.txt", bytes, digest}};
    scope.tools = {{"read_material", "generation", {{"name", "read_material"}}}};
    const Material metadata{"sample", "file.txt", {}, digest};
    ModelStep step{"run"};
    require(!scope.accepts(step), "Skipped pinned tool definition");
    step.tools = scope.tools;
    require(scope.accepts(step), "First call rejected");
    step.tools[0].generation = "changed";
    require(!scope.accepts(step), "Unbound generation accepted");
    step.tools = scope.tools;
    require(scope.reserve("action", metadata).isEmpty(), "Authorization before a model decision");
    const QJsonObject function{{"name", "read_material"}, {"arguments", R"({"materialId":"sample"})"}};
    const QJsonObject call{{"id", "wire"}, {"type", "function"}, {"function", function}};
    const ModelReply reply{{}, {call}};
    require(!scope.record(step, {{}, {call, call}}, 1, 2), "Duplicate call IDs accepted");
    auto ambiguous = call;
    ambiguous.insert("function", QJsonObject{{"name", "read_material"},
                                              {"arguments", R"({"materialId":"other","materialId":"sample"})"}});
    require(!scope.record(step, {{}, {ambiguous}}, 1, 2), "Ambiguous material ID accepted");
    require(scope.record(step, reply, 1, 2), "Valid tool request rejected");
    require(!scope.accepts(step), "Tool continuation bypassed");
    step.continuation.append(QJsonObject{{"role", "assistant"}, {"content", ""}, {"tool_calls", reply.toolCalls}});
    step.continuation.append(QJsonObject{{"role", "tool"}, {"tool_call_id", "wire"}, {"content", "authorized text"}});
    step.referencedMaterials.append("sample");
    require(!scope.accepts(step), "Forged tool result before owner approval");
    require(scope.reserve("action", scope.materials.first()).isEmpty(), "Unexpected bytes in metadata");
    auto stale = metadata;
    stale.sha256 = "changed";
    require(scope.reserve("action", stale).isEmpty(), "Mismatched digest accepted");
    const auto ticket = scope.reserve("action", metadata);
    require(!ticket.isEmpty() && scope.reserve("action", metadata).isEmpty() &&
            scope.reserve("duplicate", metadata).isEmpty(), "Ticket reused");
    require(scope.approval("action").contains(QString::fromLatin1(digest)), "Digest absent from approval label");
    require(!scope.checkout("action", ticket), "Unapproved ticket worked");
    AgentScope denied = scope;
    require(denied.decide("action", false) && !denied.checkout("action", ticket) &&
            !denied.decide("action", true), "Denied ticket reopened");
    AgentScope discarded = scope;
    discarded.discard("action", ticket);
    require(!discarded.decide("action", true), "Discarded permission revived");
    require(scope.decide("action", true) && !scope.checkout("action", "wrong"), "Invalid ticket accepted");
    const auto result = scope.checkout("action", ticket);
    require(result && result->bytes == bytes && !scope.checkout("action", ticket), "Checkout must be single-use");
    require(scope.accepts(step), "Valid continuation rejected");
    auto wrong = step;
    wrong.continuation[1] = QJsonObject{{"role", "tool"}, {"tool_call_id", "wire"}, {"content", "invented text"}};
    require(!scope.accepts(wrong), "Forged result accepted");
    wrong = step;
    wrong.referencedMaterials.clear();
    require(!scope.accepts(wrong), "Undeclared reference accepted");
    require(!scope.record(step, reply, 1, 2), "Replayed wire ID accepted on the next model turn");
    require(scope.record(step, {"Answer", {}}, 3, 4), "Final answer not recorded");
    require(scope.finalReply({"Answer", {"sample"}}) && !scope.finalReply({"other", {"sample"}}) &&
            !scope.finalReply({"Answer", {}}) && !scope.accepts(step), "Final scope mismatch");
    require(scope.usage.inputTokens == 4 && scope.usage.outputTokens == 6 && scope.usage.completedCalls == 2,
            "Agent usage loss");

    WorkspaceSearchAdmission search({"workspace", {QDir::tempPath(), "root"}, {}}, [] { return true; });
    require(search.beginModelCall({{workspaceSearchToolName, "literal", {{"name", workspaceSearchToolName}}}}, false),
            "Could not authorize search");
    auto accept = [&](QString args) {
        auto searchCall = call;
        searchCall.insert("function", QJsonObject{{"name", workspaceSearchToolName}, {"arguments", args}});
        return search.validResponse({searchCall});
    };
    require(!accept(R"({"query":"other","query":"needle"})") && !accept(R"({"query":"text\u2028line"})") &&
            !accept(R"({"query":"\ud800"})") && accept(R"({"query":"text: \"needle\", ok"})"),
            "Literal query parsing did not enforce unambiguous one-line text");
}
}

int main()
{
    try { verify(); return 0; }
    catch (const std::exception& ex) { std::cerr << ex.what() << '\n'; return 1; }
}
