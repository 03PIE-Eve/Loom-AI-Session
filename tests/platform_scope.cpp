/** @file platform_scope.cpp
 * @brief 对抗工具快照替换、跨运行续写、冒用调用编号和伪造回复。
 */
#include "agent_scope.hpp"
#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/qt/scheduler.hpp>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <iostream>

namespace {
namespace pr = plugin_runtime;
using namespace loom_ai;
using namespace loom_ai::ports;
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)

/** @brief 在同一所有者线程等待测试服务。 */
template<class Predicate>
void waitFor(Predicate ready)
{
    QElapsedTimer elapsed;
    elapsed.start();
    while (!ready()) {
        CHECK(elapsed.elapsed() < 5000);
        QCoreApplication::processEvents();
    }
}

/** @brief 可控制的回执提供者，模拟额外返回错误运行和错误代次。 */
struct Runs final : RunToolsPort {
    QVector<ToolDescription> set{{"loom_8", "instance/8", {{"name", "loom_8"}}}};
    PlatformReceipt item;
    std::optional<PlatformCall> call;
    QString closed;

    /** @brief 同一冻结目录供计量和生成。 */
    bool available() const override { return true; }
    QVector<ToolDescription> open(const QString&, pr::CancellationToken) override { return set; }
    QVector<ToolDescription> tools(const QString&) const override { return set; }
    /** @brief 检查 Session 传递的原始字节。 */
    bool admit(PlatformCall value) override
    {
        call = std::move(value);
        return true;
    }
    /** @brief Session 不得直接执行动作。 */
    Task execute(PlatformAction, Update, std::shared_ptr<PlatformResult>) override
    {
        throw std::logic_error("unexpected execution");
    }
    /** @brief 故意不验证调用者，消费者必须自行复核回执。 */
    PlatformReceipt receipt(const QString&, const QString&) const override { return item; }
    /** @brief 记录关闭的具体运行。 */
    void close(const QString& run) override { closed = run; }
};

/** @brief 只有真实回执的逐字投影可以进入下一次生成。 */
void verify()
{
    auto scheduler = std::make_shared<pr::qt::QtScheduler>();
    pr::Kernel kernel(scheduler);
    auto runs = std::make_shared<Runs>();
    auto source = kernel.registerPlugin("runs", [runs](pr::Context ctx) {
        ctx.provide<RunToolsPort>({runToolsKey}, runs).value();
        return pr::completedTask();
    }, {}, {pr::ServiceOutput::of<RunToolsPort>({runToolsKey})}).value();
    auto owner = kernel.mount(source).value();
    auto lookup = [&] { return kernel.services().find<RunToolsPort>({runToolsKey}); };
    waitFor([&] { return lookup().hasValue(); });
    AgentScope scope;
    scope.preset = platformPreset;
    scope.platform = PlatformScope::open(lookup().value(), "one", {});
    ModelStep initial{"one", {}, runs->set};
    CHECK(scope.platform && scope.accepts(initial));
    runs->set.first().function["description"] = "changed";
    CHECK(!scope.accepts(initial));
    runs->set = initial.tools;
    const QString raw = R"({ "count": 9007199254740993 })";
    const QJsonObject function{{"name", "loom_8"}, {"arguments", raw}};
    const QJsonObject call{{"id", "wire"}, {"type", "function"}, {"function", function}};
    CHECK(!scope.record(initial, {"", {call, call}}, 1, 1) && !runs->call);
    CHECK(scope.record(initial, {"", {call}}, 1, 1));
    CHECK(runs->call && runs->call->arguments == raw.toUtf8() && runs->call->wireCallId == "wire");
    const QString content = R"({"words":5})";
    const QJsonObject answer{{"role", "tool"}, {"tool_call_id", "wire"}, {"content", content}};
    const QJsonObject previous{{"role", "assistant"}, {"content", ""}, {"tool_calls", QJsonArray{call}}};
    ModelStep final{"one", {previous, answer}};
    CHECK(!scope.accepts(final));
    auto& r = runs->item;
    r = {PlatformState::Completed, "one", "step-1-action-1", "wire", "loom_8", "instance/8",
         "document.stats", "1.0.0", 8, 34, QByteArray(64, 'a'),
         QCryptographicHash::hash(content.toUtf8(), QCryptographicHash::Sha256).toHex()};
    CHECK(scope.accepts(final));
    for (auto* field : {&r.name, &r.runId, &r.generation, &r.wireCallId}) {
        const auto original = *field;
        *field = "other";
        CHECK(!scope.accepts(final));
        *field = original;
    }
    for (auto state : {PlatformState::Cancelled, PlatformState::Withheld, PlatformState::Reconcile, PlatformState::Dispatching}) {
        r.state = state;
        CHECK(!scope.accepts(final));
    }
    r.state = PlatformState::Completed;
    auto wrong = final;
    wrong.tools = initial.tools;
    CHECK(!scope.accepts(wrong));
    wrong = final;
    wrong.runId = "two";
    CHECK(!scope.accepts(wrong));
    wrong = final;
    wrong.referencedMaterials.append("reference");
    CHECK(!scope.accepts(wrong));
    auto fake = answer;
    fake["content"] = "forged";
    wrong = final;
    wrong.continuation[1] = fake;
    CHECK(!scope.accepts(wrong));
    fake = previous;
    fake["content"] = "changed";
    wrong = final;
    wrong.continuation[0] = fake;
    CHECK(!scope.accepts(wrong));
    CHECK(!scope.record(final, {"", {call}}, 2, 1));
    CHECK(scope.record(final, {"five", {}}, 2, 1) && scope.finalReply({"five", {}}));
    CHECK(!scope.finalReply({"fifty", {}}) && !scope.finalReply({"five", {"unexpected"}}));
    scope.platform->close();
    CHECK(runs->closed == "one");
    runs->set.clear();
    CHECK(!scope.platform->accepts(final, true));
    CHECK(!scope.platform->admit({}, true));
    CHECK(!scope.platform->verifies(call, answer.value("content").toString()));
    auto closed = kernel.close();
    waitFor([&] { return closed.isReady(); });
    CHECK(closed.tryResult()->value().quiescent);
}
} // namespace

/** @brief 使用 SDK 的真实服务引用和独立调度器。 */
int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { verify(); }
    catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
