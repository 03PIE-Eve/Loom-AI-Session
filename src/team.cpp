#include "session_service.hpp"
#include <stdexcept>

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;
namespace {
QString reviewInstructions()
{
    return QStringLiteral("Review only the text in the next user message. In the user's language, "
        "give a concise assessment, identify issues supported by the text, and suggest specific improvements. "
        "If the text is insufficient, say what is missing.");
}

TeamTextRoleError roleError(pr::ErrorCode code)
{
    switch (code) {
    case pr::ErrorCode::InvalidArgument:
    case pr::ErrorCode::ConfigConflict: return TeamTextRoleError::Refused;
    case pr::ErrorCode::ServiceRetiring:
    case pr::ErrorCode::SchedulerClosed:
    case pr::ErrorCode::DependencyMissing: return TeamTextRoleError::Unavailable;
    case pr::ErrorCode::AbiProtocol: return TeamTextRoleError::InvalidReply;
    default: return TeamTextRoleError::ModelFailed;
    }
}
}

Task SessionService::review(QString id, QString child, pr::CancellationToken cancel, Delta delta,
                            std::shared_ptr<AgentReply> output)
{
    const auto run = runs_.value(id);
    if (!output || !activeAgent(run) || run->agent->preset != "delegated-review" ||
        run->agent->textConsumed || child != delegatedReviewChildId(id))
        return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, "Delegated reviewer scope changed"));
    run->agent->textConsumed = true;
    auto request = run->agent->baseline;
    request.messages = {{"system", reviewInstructions()}, request.messages.last()};
    request.cancel = cancel;
    return featureCall(run, std::move(request), std::move(delta), [run, output](const GatewayReply& response) {
        if (response.text.trimmed().isEmpty() || !response.toolCalls.isEmpty()) return false;
        run->agent->featureFinal = response.text;
        *output = {response.text, {}};
        return true;
    });
}

void SessionService::team(Binding<TeamTextPort> provider)
{
    team_ = std::move(provider);
    if (!team_) for (const auto& run : runs_) if (run->team) run->stop.requestCancel();
    refreshPresets();
}

void SessionService::teamBoard(TeamProgress::Binding service)
{
    teamProgress_.bind(std::move(service));
    projectTeamProgress();
}

void SessionService::projectTeamProgress()
{
    if (retiring()) return;
    auto next = details_.value;
    if (teamProgress_.project(next)) details_.publish(std::move(next));
}

std::optional<TeamTextDefinition> SessionService::teamDefinition() const
{
    if (!team_ || retiring()) return {};
    std::optional<TeamTextDefinition> definition;
    const auto found = team_->withService([&](TeamTextPort& port) { definition = port.definition(); });
    if (!found.hasValue() || !definition || !validTeamTextDefinition(*definition)) return {};
    return definition;
}

void SessionService::startTeam(const std::shared_ptr<Run>& run, GatewayRequest request)
{
    run->agent->baseline = std::move(request);
    const auto identity = *run->team;
    const auto definition = teamDefinition();
    const auto output = std::make_shared<TeamTextResult>();
    auto task = activeAgent(run) && definition && definition->summarySkillToken == identity.summarySkillToken
        ? team_->invoke([identity, output, token = run->stop.token()](TeamTextPort& port) {
            return port.start(identity, token, output);
        })
        : pr::failedTask(pr::makeError(pr::ErrorCode::OperationCancelled, "Team service retired"));
    task.thenOn(scheduler_, [this, run, identity, output](const pr::Result<void>& status) {
        const bool interrupted = !activeAgent(run) || !status.hasValue() || !validTeamTextResult(identity, *output);
        run->finishing = true;
        const auto failure = [this, run](const QString& reason) {
            runs_.remove(run->admission.runId);
            snapshot_.error = reason;
            publish();
        };
        onDisk([this, identity, output, interrupted, user = run->userCancelled](HistoryLane::Storage& db) {
            if (interrupted) db->requestTeamTextStop(identity, user ? HistoryTeamStop::Cancelled : HistoryTeamStop::Interrupted);
            if ((interrupted || !db->finishTeamText(identity, *output)) && !db->interruptTeamText(identity))
                throw std::runtime_error("Unable to commit team result");
            return [this, identity, state = catalog_.read(*db)] {
                runs_.remove(identity.owner.runId);
                replace(state);
            };
        }, failure);
    });
}

Task SessionService::generate(TeamTextModelRequest request, pr::CancellationToken caller, std::shared_ptr<TeamTextModelReply> output)
{
    const auto child = request.child;
    const auto parent = runs_.value(child.parent.owner.runId);
    if (!output || !validTeamTextModelRequest(request) || !activeAgent(parent) || !parent->team || !team_ ||
        !sameTeamTextIdentity(*parent->team, child.parent) || caller.isCancellationRequested())
        return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, "Invalid team role"));
    pr::Promise<void> done;
    onDisk([this, request, child, caller, output, parent, done](HistoryLane::Storage& db) {
        if (caller.isCancellationRequested() || parent->stop.token().isCancellationRequested() || !db->claimTeamTextRole(child))
            throw std::runtime_error("Team role already claimed or cancelled");
        return [this, request, child, caller, output, parent, done] {
            // Role calls can overlap. Each has its own gateway admission and
            // usage counters while sharing the immutable parent grant.
            auto role = std::make_shared<Run>();
            role->agent = std::make_shared<AgentScope>();
            role->agent->baseline = parent->agent->baseline;
            auto wire = role->agent->baseline;
            wire.cancel = caller;
            const auto system = child.role == TeamTextRole::Reviewer ? reviewInstructions()
                : QStringLiteral("Apply this summary skill to the current message:\n\n") + request.instructions;
            wire.messages.prepend({"system", system});
            auto verified = std::make_shared<TeamTextModelReply>();
            auto pending = !activeAgent(parent) ? pr::failedTask(pr::makeError(pr::ErrorCode::OperationCancelled, "Team cancelled"))
                : featureCall(role, std::move(wire), {}, [verified, child](const GatewayReply& response) {
                    *verified = {child, response.text};
                    return response.toolCalls.isEmpty() && validTeamTextModelReply(child, *verified);
                });
            pending.thenOn(scheduler_, [this, child, parent, role, caller, output, verified, done](const pr::Result<void>& status) {
                std::optional<pr::ErrorInfo> error;
                if (!activeAgent(parent) || caller.isCancellationRequested())
                    error = pr::makeError(pr::ErrorCode::OperationCancelled, "Team cancelled");
                else if (!status.hasValue()) error = status.error();
                TeamTextRoleResult result{child, TeamTextRoleStatus::Completed, TeamTextRoleError::None, verified->text};
                if (error) {
                    const auto cancelled = error->code == pr::ErrorCode::OperationCancelled;
                    result = {child, cancelled ? TeamTextRoleStatus::Cancelled : TeamTextRoleStatus::Failed,
                              cancelled ? TeamTextRoleError::None : roleError(error->code), {}};
                }
                onDisk([this, result, error, verified, output, done, usage = role->agent->usage](HistoryLane::Storage& db) {
                    if (!db->settleTeamTextRole(result, usage)) throw std::runtime_error("Team role expired");
                    return [this, verified, output, error, done, state = catalog_.read(*db)] {
                        replace(state);
                        if (error) done.reject(*error);
                        else { *output = *verified; done.resolve(); }
                    };
                }, [done](const QString& reason) { done.reject(pr::makeError(pr::ErrorCode::ConfigIo, reason.toStdString())); });
            });
        };
    }, [done](const QString& reason) { done.reject(pr::makeError(pr::ErrorCode::ConfigConflict, reason.toStdString())); });
    return done.task();
}
}
