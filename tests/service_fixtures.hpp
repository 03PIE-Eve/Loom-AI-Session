#pragma once
#include "session_service.hpp"
#include <plugin_runtime/kernel.hpp>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QTemporaryDir>
#include <iostream>
#include <stdexcept>

namespace fixtures {
namespace pr = plugin_runtime;
using namespace loom_ai;
using namespace loom_ai::ports;

void require(bool check, const char* reason)
{
    if (!check) throw std::runtime_error(reason);
}

template<typename F> void until(F ready, const char* reason)
{
    QElapsedTimer time;
    time.start();
    while (!ready() && time.elapsed() < 6000) QCoreApplication::processEvents();
    require(ready(), reason);
}

template<typename T> auto wait(const pr::Task<T>& task, bool expectSuccess = true)
{
    until([&] { return task.isReady(); }, "Task timed out");
    auto result = task.tryResult();
    if (!result->hasValue() && expectSuccess) throw std::runtime_error(result->error().message);
    require(result->hasValue() == expectSuccess, "Unexpected success");
    return result;
}

class Gateway final : public GatewayPort {
public:
    ModelRoute route{QStringLiteral("fixture"), QStringLiteral("http://127.0.0.1:8000/v1/chat/completions"), false, false, 1};
    QVector<GatewayRequest> requests;
    QVector<GatewayRequest> measurements;
    bool holdMeasure = false;
    pr::Promise<TokenBudget> measured;
    std::function<void(QString)> stream;
    pr::Promise<GatewayReply> reply;

    mutable int routeReads = 0;
    ModelRoute current() const override { ++routeReads; return route; }
    pr::Task<GatewayReply> generate(GatewayRequest request, std::function<void(QString)> delta) override
    {
        requests.append(std::move(request));
        stream = std::move(delta);
        reply = pr::Promise<GatewayReply>();
        return reply.task();
    }
    pr::Task<TokenBudget> measure(GatewayRequest input) override
    {
        measurements.append(std::move(input));
        measured = pr::Promise<TokenBudget>();
        if (!holdMeasure) measured.resolve(TokenBudget{20, 8192});
        return measured.task();
    }
    void respond(QString text)
    {
        stream = {};
        reply.resolve(GatewayReply{std::move(text), 11, 6});
    }
};

class Files final : public WorkspaceFilesPort {
public:
    QString path;
    QByteArray data = "File contents", digest = QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex();
    int reads = 0;
    pr::Task<void> identify(QString directory, pr::CancellationToken, std::shared_ptr<WorkspaceRoot> output) override
    {
        path = directory;
        *output = {path, "verified-identity"};
        return pr::completedTask();
    }
    pr::Task<void> list(WorkspaceRoot, QString, pr::CancellationToken, std::shared_ptr<WorkspaceListing>) override
    {
        return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, "Unexpected directory listing"));
    }
    pr::Task<void> readText(WorkspaceRoot root, QString file, QByteArray expected, pr::CancellationToken,
                            std::shared_ptr<WorkspaceText> output) override
    {
        require(root.path == path && root.identity == "verified-identity" && file == "nested/file.txt" &&
                expected == digest, "Wrong file authorization");
        ++reads;
        *output = {data, digest};
        return pr::completedTask();
    }
};

class Strategy final : public CompactionPort {
public:
    bool hold = false;
    QVector<CompactionInput> requests;
    pr::Promise<void> done;
    pr::Task<void> prepare(CompactionInput input, std::shared_ptr<CompactionResult> output) override
    {
        requests.append(input);
        *output = {input.automatic ? "automatic" : "manual", input.turns.size() - (input.automatic ? 1 : 0), 20, 3, 1, 1};
        if (!hold) return pr::completedTask();
        done = pr::Promise<void>();
        return done.task();
    }
};

class Harness final : public HarnessPort {
public:
    QString materialGeneration = "generation";
    QVector<ToolDescription> tools() const override
    {
        return {{"read_material", materialGeneration, {{"name", "read_material"}}}};
    }
    pr::Task<void> execute(const RunInput&, ToolAction, Update, std::shared_ptr<ToolReply>) override
    {
        return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, "Unexpected dispatch"));
    }
    bool answer(const QString&, const QString&, bool) override { return false; }
};

class Literal final : public WorkspaceSearchToolPort {
public:
    QString generation = "literal";
    ToolDescription describe() const override { return {workspaceSearchToolName, generation, {{"name", workspaceSearchToolName}}}; }
    pr::Task<void> execute(WorkspaceSearchAction, pr::CancellationToken, Update, std::shared_ptr<ToolReply>) override
    { return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, "Unexpected literal call")); }
    bool answer(const QString&, const QString&, bool) override { return false; }
};
class Read final : public WorkspaceReadToolPort {
public:
    ToolDescription describe() const override { return workspaceReadToolDescription("read"); }
    pr::Task<void> execute(WorkspaceReadAction, pr::CancellationToken, Update, std::shared_ptr<ToolReply>) override
    { return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, "Unexpected read call")); }
    bool answer(const QString&, const QString&, bool) override { return false; }
};
class Artifacts final : public WorkspaceSearchArtifactPort {
public:
    WorkspaceSearchArtifactKey key;
    QByteArray bytes = "{\"hits\":[]}";
    pr::Result<WorkspaceSearchArtifact> open(const WorkspaceSearchArtifactKey& requested) override
    {
        using Result = pr::Result<WorkspaceSearchArtifact>;
        if (requested.id != key.id) return Result::failure(pr::makeError(pr::ErrorCode::InvalidArgument, "Wrong artifact"));
        return Result::success({bytes, workspaceSearchArtifactDigest(bytes)});
    }
};
class Agent final : public AgentPort, public AgentPresetPort {
public:
    RunInput input;
    Delta stream;
    Update update;
    std::shared_ptr<AgentReply> reply;
    pr::Promise<void> done;
    std::optional<bool> decision;
    QVector<AgentPreset> catalog{{workspaceSearchPreset, "Search"}};
    QVector<AgentPreset> presets() const override { return catalog; }
    pr::Task<void> start(PresetRunInput input, Delta delta, Update sink, std::shared_ptr<AgentReply> output) override
    {
        bool available = false;
        for (const auto& entry : catalog) available |= input.presetId == entry.id;
        require(available, "Unexpected preset");
        return start(input.run, delta, sink, output);
    }
    pr::Task<void> start(RunInput current, Delta delta, Update sink, std::shared_ptr<AgentReply> output) override
    {
        input = std::move(current);
        stream = std::move(delta);
        update = std::move(sink);
        reply = std::move(output);
        decision.reset();
        done = pr::Promise<void>();
        update({"agent.model.1", "progress", "Starting"});
        return done.task();
    }
    bool answer(const QString& run, const QString& action, bool allow) override
    {
        if (input.runId != run || (action != "action" && action != "read" && action != "workflow-read") || decision) return false;
        decision = allow;
        return true;
    }
    void finish(AgentReply final)
    {
        *reply = final;
        stream = {};
        update = {};
        done.resolve();
    }
};

}
