#pragma once

#include <loom_ai/workspace_query_tool.hpp>
#include <loom_ai/workspace_read_tool.hpp>
#include <loom_ai/workspace_read_artifact.hpp>
#include <loom_ai/workspace_search_artifact.hpp>
#include <QHash>
#include <optional>
#include <variant>

namespace loom_ai {

struct WorkspaceSearchResult {
    ports::WorkspaceSearchAction action;
    ports::WorkspaceSearchScope scope;
    ports::WorkspaceMatches matches;
};

struct WorkspaceQuerySearchResult {
    ports::WorkspaceQueryAction action;
    ports::WorkspaceSearchScope scope;
    ports::WorkspaceQueryResult matches;
};

struct RetainedWorkspaceRead {
    ports::WorkspaceReadSelection selection;
    ports::WorkspaceReadArtifactKey key;
};

bool sameWorkspaceReadArtifact(const ports::WorkspaceReadArtifactKey&, const ports::WorkspaceReadArtifactKey&);

class WorkspaceSearchAdmission {
public:
    WorkspaceSearchAdmission(ports::WorkspaceSearchScope, std::function<bool()> current,
                             std::function<bool()> patternsCurrent = {}, std::function<bool()> readCurrent = {});

    bool current() const;
    bool omitOptionalReadOffer() const;
    bool canBeginModelCall(const QVector<ports::ToolDescription>&, bool followup) const;
    bool beginModelCall(const QVector<ports::ToolDescription>&, bool followup);
    void finishModelCall(const QJsonArray& calls);
    bool validResponse(const QJsonArray& calls) const;
    bool verifyContinuation(const QString& tool, const QString& wireId, const QString& body) const;
    std::optional<WorkspaceSearchResult> result() const;
    std::optional<WorkspaceSearchResult> receiptedLiteral() const;
    std::optional<WorkspaceQuerySearchResult> queryResult() const;
    std::optional<ports::WorkspaceSearchArtifactKey> artifactKey() const;
    bool allowExtendedMatches(const ports::WorkspaceSearchArtifactKey&, const QString& generation) const;
    std::optional<RetainedWorkspaceRead> retainedRead() const;

    plugin_runtime::Result<ports::WorkspaceSearchTicket> prepare(const ports::WorkspaceSearchAction&, const QJsonArray& modelCalls);
    plugin_runtime::Result<ports::WorkspaceSearchScope> checkout(const ports::WorkspaceSearchAction&, const QString& ticket);
    plugin_runtime::Result<void> complete(const ports::WorkspaceSearchReceipt&, const QString& ticket, const ports::WorkspaceMatches&);
    void discard(const ports::WorkspaceSearchAction&, const QString& ticket);
    plugin_runtime::Result<ports::WorkspaceSearchTicket> prepare(const ports::WorkspaceQueryAction&, const QJsonArray& modelCalls);
    plugin_runtime::Result<ports::WorkspaceSearchScope> checkout(const ports::WorkspaceQueryAction&, const QString& ticket);
    plugin_runtime::Result<void> complete(const ports::WorkspaceQueryReceipt&, const QString& ticket, const ports::WorkspaceQueryResult&);
    void discard(const ports::WorkspaceQueryAction&, const QString& ticket);
    plugin_runtime::Result<ports::WorkspaceReadTicket> prepare(const ports::WorkspaceReadAction&, const QJsonArray& modelCalls);
    plugin_runtime::Result<ports::WorkspaceReadSelection> checkout(const ports::WorkspaceReadAction&, const QString& ticket);
    plugin_runtime::Result<void> complete(const ports::WorkspaceReadReceipt&, const QString& ticket, const ports::WorkspaceText&);
    void discard(const ports::WorkspaceReadAction&, const QString& ticket);
    bool readApproval(const QString& actionId) const;
    bool approve(const QString& actionId, bool allow, bool retainOriginal = false);
    plugin_runtime::Result<bool> retain(const ports::WorkspaceReadAction&, const ports::WorkspaceReadTicket&,
                                        const ports::WorkspaceReadSelection&) const;
    plugin_runtime::Result<void> publish(const ports::WorkspaceReadReceipt&, const QString& ticket,
                                         const ports::WorkspaceReadArtifactKey&);
    QString approvalLabel(const QString& actionId, const QString& model, const QString& endpoint) const;

    static bool validScope(const ports::WorkspaceSearchScope&);

private:
    enum class Stage {
        Offered, Prepared, Approved, CheckedOut, Receipted, FollowingUp,
        ReadOffered, ReadPrepared, ReadApproved, ReadCheckedOut, ReadReceipted, FinishingRead, Replied, Revoked
    };
    struct Read {
        ports::WorkspaceReadAction action;
        ports::WorkspaceReadSelection selection;
        ports::WorkspaceReadTicket ticket;
        QByteArray resultDigest, fileDigest;
        bool retainOriginal = false;
        bool oversized = false;
        std::optional<ports::WorkspaceReadArtifactKey> artifact;
    };
    struct Action {
        QString run, local, wire, tool, generation, pattern, include;
        bool operator==(const Action&) const;
        static Action from(const ports::WorkspaceSearchAction&);
        static Action from(const ports::WorkspaceQueryAction&);
    };
    bool patternsAvailable() const;
    bool revocable() const;
    bool readAvailable() const;
    bool readRevocable() const;
    bool hasDiscoveredFiles() const;
    std::optional<ports::WorkspaceReadSelection> selectFile(const QString& file) const;
    bool matches(const Action&, const QString& ticket) const;
    plugin_runtime::Result<ports::WorkspaceSearchTicket> prepare(Action, const QJsonArray& calls);
    plugin_runtime::Result<ports::WorkspaceSearchScope> checkout(const Action&, const QString& ticket);
    void discard(const Action&, const QString& ticket);
    bool receiptMatches(const Action&, const QString& ticket, const QByteArray& scope) const;
    bool acceptBody(const QByteArray& body, const QByteArray& digest);
    std::optional<ports::WorkspaceSearchArtifactKey> verifiedArtifactKey() const;
    std::optional<WorkspaceSearchResult> literalResult(Stage required) const;

    ports::WorkspaceSearchScope scope_;
    std::function<bool()> current_, patternsCurrent_, readCurrent_;
    Stage stage_ = Stage::Offered;
    QHash<QString, QString> generations_;
    QString ticket_;
    Action action_;
    std::variant<std::monostate, ports::WorkspaceMatches, ports::WorkspaceQueryResult> matches_;
    QByteArray resultDigest_;
    QString readGeneration_;
    std::optional<Read> read_;
};

} // namespace loom_ai
