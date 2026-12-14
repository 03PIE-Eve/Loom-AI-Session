#include "session_service.hpp"
#include <QUuid>
#include <stdexcept>
#include <utility>

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;

namespace {
pr::ErrorInfo cancelledSearch()
{
    return pr::makeError(pr::ErrorCode::OperationCancelled, "会话搜索已取消。");
}

pr::ErrorInfo staleHit()
{
    return pr::makeError(pr::ErrorCode::InvalidArgument, "会话或搜索结果已变化，请重新搜索。");
}
}

void SessionService::invalidateSearch()
{
    searchLifetime_.requestCancel();
    searchPage_.reset();
}

Task SessionService::search(HistoryQuery query, pr::CancellationToken cancel, std::shared_ptr<HistoryResults> output)
{
    if (retiring() || switching_ || cancel.isCancellationRequested()) return pr::failedTask(cancelledSearch());
    if (!output || query.historyId.isEmpty() || query.historyId != details_.value.historyId ||
        query.text.size() > 128 || !query.text.isValidUtf16() || query.text.contains(QChar::Null) ||
        query.text.trimmed().isEmpty() || (query.workspaceId && (query.workspaceId->size() > 128 ||
        !query.workspaceId->isValidUtf16() || query.workspaceId->contains(QChar::Null))))
        return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, "请检查搜索范围并输入有效的搜索词。"));

    invalidateSearch();
    searchLifetime_ = pr::CancellationSource{};
    const auto stopped = [cancel, request = searchLifetime_.token(), lifetime = lifetime_] {
        return cancel.isCancellationRequested() || request.isCancellationRequested() || lifetime.isCancellationRequested();
    };
    pr::Promise<void> done;
    onDisk([this, query, cancel, stopped, output, done](HistoryLane::Storage& db) {
        if (stopped() || !db || db->reminderScope() != query.historyId)
            throw std::runtime_error("History search scope changed");
        HistoryIndexedSearchResult found;
        if (query.indexed) found = db->searchIndexedMessages(query.text, query.archived, query.workspaceId, stopped);
        else found.hits = db->searchMessages(query.text, query.archived, query.workspaceId, stopped);
        return [this, query, cancel, stopped, output, done, found = std::move(found)]() mutable {
            if (stopped() || retiring() || switching_ || query.historyId != details_.value.historyId)
                return done.reject(cancelledSearch());
            HistoryResults result{QUuid::createUuid().toString(QUuid::WithoutBraces), found.ranked};
            for (const auto& hit : std::as_const(found.hits))
                result.hits.append({hit.conversationId, hit.runId, hit.title, hit.snippet,
                                    hit.kind == HistorySearchKind::Answer});
            searchPage_ = SearchPage{result.resultId, query, std::move(found.hits), cancel};
            *output = std::move(result);
            return done.resolve();
        };
    }, [stopped, done](const QString& reason) {
        done.reject(stopped() ? cancelledSearch() : pr::makeError(pr::ErrorCode::ConfigIo, reason.toStdString()));
    });
    return done.task();
}

Task SessionService::openHit(QString historyId, QString resultId, int index)
{
    if (retiring() || switching_ || admission_ || !searchPage_ || historyId != details_.value.historyId ||
        historyId != searchPage_->query.historyId || resultId != searchPage_->id || index < 0 ||
        index >= searchPage_->hits.size() || searchPage_->caller.isCancellationRequested())
        return pr::failedTask(staleHit());

    const auto stopped = [caller = searchPage_->caller, request = searchLifetime_.token(), lifetime = lifetime_] {
        return caller.isCancellationRequested() || request.isCancellationRequested() || lifetime.isCancellationRequested();
    };
    pr::Promise<void> done;
    onDisk([this, query = searchPage_->query, hit = searchPage_->hits.at(index), done, stopped](HistoryLane::Storage& db) {
        if (stopped() || !db || db->reminderScope() != query.historyId ||
            !db->matchesSearchHit(hit, query.text, query.archived))
            throw std::runtime_error("History search hit changed");
        auto next = catalog_;
        next.filter.clear();
        next.apply(*db, {SessionAction::Select, hit.conversationId});
        auto view = next.read(*db);
        if (stopped()) throw std::runtime_error("History search cancelled");
        // This assignment commits the selection just like a regular Select.
        // HistoryLane delivers it before any later directory switch. Dropping
        // the update while a switch is pending would leave the old snapshot
        // out of sync with the worker if the replacement directory fails.
        catalog_ = std::move(next);
        return [this, view = std::move(view), done]() mutable {
            if (retiring()) return done.reject(cancelledSearch());
            revokeReadGrant();
            replace(std::move(view));
            return done.resolve();
        };
    }, [stopped, done](const QString&) { done.reject(stopped() ? cancelledSearch() : staleHit()); });
    return done.task();
}

Task SessionService::releaseIndex()
{
    if (retiring() || switching_) return pr::failedTask(cancelledSearch());
    invalidateSearch();
    pr::Promise<void> done;
    onDisk([done](HistoryLane::Storage& db) {
        if (db) db->releaseSearchIndex();
        return [done] { done.resolve(); };
    }, [done](const QString& reason) { done.reject(pr::makeError(pr::ErrorCode::ConfigIo, reason.toStdString())); });
    return done.task();
}
}
