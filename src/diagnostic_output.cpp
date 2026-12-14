#include "run_diagnostics.hpp"
#include <plugin_runtime/ui/output.hpp>

namespace loom_ai {
namespace pr = plugin_runtime;

std::shared_ptr<RunDiagnostics> attachDiagnosticOutput(const pr::Context& owner)
{
    auto log = std::make_shared<RunDiagnostics>();
    using Output = pr::ui::OutputService;
    pr::Runtime child([owner, log](pr::Context context) {
        auto service = context.consume<Output>({"ui.output"});
        if (!service.hasValue()) return pr::failedTask(service.error());
        auto effect = context.effect([owner, log, ref = service.value()](pr::EffectSetupContext setup) {
            auto cleanup = setup.addCleanup([log] {
                log->bind({});
                return pr::completedTask();
            });
            if (!cleanup.hasValue()) return pr::failedTask(cleanup.error());
            log->bind([owner, ref, stop = setup.cancellation()](std::string line) {
                if (stop.isCancellationRequested()) return;
                (void)ref.withService([&](Output& service) {
                    (void)service.write(owner, "ai-diagnostics", std::move(line));
                });
            });
            return pr::completedTask();
        }, "loom.ai.session.diagnostic-output");
        return effect.hasValue() ? effect.value().ready() : pr::failedTask(effect.error());
    }, {pr::ServiceRequirement::of<Output>({"ui.output"})});
    (void)owner.inject(child);
    return log;
}
} // namespace loom_ai
