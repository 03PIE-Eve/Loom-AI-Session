#include "session_service.hpp"

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;

template<class Port, class Setter>
static auto bindOptional(pr::Context owner, const char* key, std::shared_ptr<SessionService> session, Setter set)
{
    pr::Runtime watcher([session, set, key](pr::Context context) {
        const auto found = context.consume<Port>({key});
        if (!found.hasValue()) return pr::failedTask(found.error());
        auto effect = context.effect([session, set, ref = found.value()](pr::EffectSetupContext setup) {
            auto cleanup = setup.addCleanup([session, set] {
                (session.get()->*set)(std::nullopt);
                return pr::completedTask();
            });
            if (!cleanup.hasValue()) return pr::failedTask(cleanup.error());
            (session.get()->*set)(ref);
            return pr::completedTask();
        }, key);
        return effect.hasValue() ? effect.value().ready() : pr::failedTask(effect.error());
    }, {pr::ServiceRequirement::of<Port>({key})});
    return owner.inject(watcher);
}

pr::Task<void> activateSession(pr::Context root, HistoryLocation location, QString profile)
{
    // A missing model leaves only the publisher waiting. Rebinding creates
    // a new session generation after the previous SQLite writer has drained.
    pr::Runtime publisher([location = std::move(location), profile = std::move(profile)](pr::Context context) {
        const auto gateway = context.consume<GatewayPort>({gatewayKey});
        if (!gateway.hasValue()) return pr::failedTask(gateway.error());
        auto session = std::make_shared<SessionService>(gateway.value(), location, profile);
        auto effect = context.effect([session](pr::EffectSetupContext setup) {
            auto cleanup = setup.addCleanup([session] { return session->stop(); });
            if (!cleanup.hasValue()) return pr::failedTask(cleanup.error());
            return session->open(setup.cancellation());
        }, "loom.ai.session.storage");
        if (!effect.hasValue()) return pr::failedTask(effect.error());
        auto provided = context.provide<SessionPort>({sessionKey}, session);
        if (!provided.hasValue()) return pr::failedTask(provided.error());
        auto summary = context.provide<SessionSummaryPort>({sessionSummaryKey}, session);
        if (!summary.hasValue()) return pr::failedTask(summary.error());
        auto model = context.provide<ModelPort>({modelKey}, session);
        if (!model.hasValue()) return pr::failedTask(model.error());
        auto source = context.provide<MaterialSourcePort>({materialSourceKey}, session);
        if (!source.hasValue()) return pr::failedTask(source.error());
        const auto agent = bindOptional<AgentPort>(context, agentKey, session, &SessionService::agent);
        if (!agent.hasValue()) return pr::failedTask(agent.error());
        const auto harness = bindOptional<HarnessPort>(context, harnessKey, session, &SessionService::harness);
        if (!harness.hasValue()) return pr::failedTask(harness.error());
        const auto strategy = bindOptional<CompactionPort>(context, compactionKey, session, &SessionService::strategy);
        if (!strategy.hasValue()) return pr::failedTask(strategy.error());
        const auto files = bindOptional<WorkspaceFilesPort>(context, workspaceFilesKey, session, &SessionService::files);
        if (!files.hasValue()) return pr::failedTask(files.error());
        return effect.value().ready();
    }, {pr::ServiceRequirement::of<GatewayPort>({gatewayKey})},
       {pr::ServiceOutput::of<SessionPort>({sessionKey}), pr::ServiceOutput::of<SessionSummaryPort>({sessionSummaryKey}),
        pr::ServiceOutput::of<ModelPort>({modelKey}), pr::ServiceOutput::of<MaterialSourcePort>({materialSourceKey})});
    const auto child = root.inject(publisher);
    return child.hasValue() ? pr::completedTask() : pr::failedTask(child.error());
}
}
