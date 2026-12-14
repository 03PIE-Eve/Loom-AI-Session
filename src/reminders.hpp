#pragma once
#include <plugin_runtime/instance.hpp>
#include <memory>

namespace loom_ai {
class SessionService;
plugin_runtime::Result<void> attachReminders(plugin_runtime::Context, std::shared_ptr<SessionService>);
}
