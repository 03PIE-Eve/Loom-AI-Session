#pragma once
#include "agent_scope.hpp"

namespace loom_ai {
namespace workspace {
namespace pr = plugin_runtime;
using namespace ports;

// All three Harness routes implement the same prepare / checkout / receipt /
// discard lifecycle. Each operation must re-enter the current live run.
template<class Port, class Action, class Ticket, class Selection, class Receipt, class Data>
class Authorization final : public Port {
public:
    using Lookup = std::function<std::shared_ptr<AgentScope>(const QString&)>;
    explicit Authorization(Lookup lookup) : lookup_(std::move(lookup)) {}

    pr::Result<Ticket> prepare(const Action& action) override
    {
        const auto scope = lookup_(action.runId);
        return scope ? scope->search->prepare(action, scope->issuedCalls()) : expired<Ticket>();
    }
    pr::Result<Selection> checkout(const Action& action, const QString& ticket) override
    {
        const auto scope = lookup_(action.runId);
        return scope ? scope->search->checkout(action, ticket) : expired<Selection>();
    }
    pr::Result<void> complete(const Receipt& receipt, const QString& ticket, const Data& result) override
    {
        const auto scope = lookup_(receipt.action.runId);
        return scope ? scope->search->complete(receipt, ticket, result) : expired<void>();
    }
    void discard(const Action& action, const QString& ticket) override
    {
        if (auto scope = lookup_(action.runId)) scope->search->discard(action, ticket);
    }
private:
    template<class T> static pr::Result<T> expired()
    {
        return pr::Result<T>::failure(pr::makeError(pr::ErrorCode::InvalidArgument, "Workspace authorization expired"));
    }
    Lookup lookup_;
};

using Literal = Authorization<WorkspaceSearchAuthorizationPort, WorkspaceSearchAction, WorkspaceSearchTicket,
                              WorkspaceSearchScope, WorkspaceSearchReceipt, WorkspaceMatches>;
using Pattern = Authorization<WorkspaceQueryAuthorizationPort, WorkspaceQueryAction, WorkspaceSearchTicket,
                              WorkspaceSearchScope, WorkspaceQueryReceipt, WorkspaceQueryResult>;
using Read = Authorization<WorkspaceReadAuthorizationPort, WorkspaceReadAction, WorkspaceReadTicket,
                           WorkspaceReadSelection, WorkspaceReadReceipt, WorkspaceText>;
}
}
