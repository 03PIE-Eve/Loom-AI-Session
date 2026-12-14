#include "session_service.hpp"
#include "workspace_review_metadata.hpp"
#include <QCryptographicHash>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUuid>
#include <algorithm>

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;

namespace {
constexpr int maxFiles = 512;
constexpr int maxBytes = 8 * 1024 * 1024;
constexpr int maxActive = 4;

bool validSnapshot(const WorkspaceReviewSnapshot& value, const WorkspaceRoot& root)
{
    if (value.root.path != root.path || value.root.identity != root.identity ||
        !value.relativeDirectory.isEmpty() || value.files.size() > maxFiles) return false;
    qint64 bytes = 0;
    QSet<QString> seen;
    for (const auto& file : value.files) {
        const auto& path = file.relativeFile;
        if (!validWorkspaceReviewPath(path) || seen.contains(path) ||
            path.split('/').contains(".git", Qt::CaseInsensitive) || file.utf8.size() > 256 * 1024 ||
            (bytes += file.utf8.size()) > maxBytes) return false;
        seen.insert(path);
        if (file.sha256.isEmpty()) {
            if (!file.utf8.isEmpty()) return false;
        } else if (file.sha256 != QCryptographicHash::hash(file.utf8, QCryptographicHash::Sha256).toHex()) return false;
    }
    return true;
}

using Kind = WorkspaceReviewKind;
const char* name(Kind kind)
{
    switch (kind) {
    case Kind::Added: return "added";
    case Kind::Removed: return "removed";
    case Kind::Modified: return "modified";
    case Kind::Unavailable: return "unavailable";
    }
    return nullptr;
}

qint64 cost(const WorkspaceReviewChange& change)
{
    qint64 bytes = sizeof(change) + 2LL * change.relativeFile.size();
    for (const auto& line : change.lines) bytes += sizeof(line) + 2LL * line.text.size();
    return bytes;
}

struct CapturedFiles {
    QSet<QString> before, after;
    bool partial = false;
};

QString metadata(WorkspaceReviewReport& report, const CapturedFiles& paths, qint64 start, qint64 end)
{
    if (report.changes.size() > maxFiles) return {};
    qint64 bytes = 0;
    QSet<QString> seen;
    report.incomplete |= paths.partial;
    for (const auto& file : std::as_const(report.changes)) {
        const auto& path = file.relativeFile;
        const bool before = paths.before.contains(path), after = paths.after.contains(path);
        if ((!before && !after) || seen.contains(path) || !name(file.kind) ||
            file.added < 0 || file.removed < 0 || file.lines.size() > 65536 || (bytes += cost(file)) > maxBytes)
            return {};
        if (file.kind == Kind::Unavailable) {
            if (!file.lines.isEmpty() || file.added || file.removed) return {};
            report.incomplete = true;
        } else if (file.kind != (before ? (after ? Kind::Modified : Kind::Removed) : Kind::Added) ||
                   (!before && file.removed) || (!after && file.added)) return {};
        seen.insert(path);
        for (const auto& line : file.lines)
            if (line.before < 0 || line.after < 0 || (!line.before && !line.after) ||
                (!before && line.before) || (!after && line.after) || !line.text.isValidUtf16()) return {};
    }

    // The owner event schema allows only these fields. Leave room for the
    // envelope, commas and timestamps; truncate preview and metadata together.
    QJsonArray files;
    int remaining = 512 * 1024 - 256;
    for (int i = 0; i < report.changes.size(); ++i) {
        const auto& file = report.changes.at(i);
        const QJsonObject row{{"path", file.relativeFile}, {"kind", name(file.kind)}, {"added", file.added},
                              {"removed", file.removed}, {"truncated", file.previewTruncated}};
        remaining -= QJsonDocument(row).toJson(QJsonDocument::Compact).size() + 1;
        if (remaining < 0) {
            report.changes.resize(i);
            report.incomplete = true;
            break;
        }
        files.append(row);
    }
    QJsonObject summary{{"state", report.incomplete ? "partial" : "complete"}, {"files", files}};
    if (start > 0 && end >= start) {
        summary.insert("startedAtUtcMs", start);
        summary.insert("endedAtUtcMs", end);
    }
    return compactWorkspaceReviewMetadata(QString::fromUtf8(QJsonDocument(summary).toJson(QJsonDocument::Compact)));
}
}

void SessionService::bindWorkspaceReviews(Binding<WorkspaceReviewPort> value)
{
    fileReviewBinding_.requestCancel();
    for (const auto& run : std::as_const(runs_))
        if (run->fileReview) run->fileReview->cancel();
    fileReviewBinding_ = pr::CancellationSource{};
    fileReviewService_ = std::move(value);
    fileReviewGeneration_ = fileReviewService_ ? QUuid::createUuid().toString(QUuid::WithoutBraces) : QString{};
    publish();
}

QString SessionService::reviewGeneration() const
{
    if (retiring() || !fileReviewService_ || !fileReviewService_->withService([](WorkspaceReviewPort&) {}).hasValue())
        return {};
    return fileReviewGeneration_;
}

Task SessionService::submitWithReview(SubmitIntent input, WorkspaceReviewGrant grant, QVector<DirectoryReference> refs,
                                      pr::CancellationToken revoked)
{
    return submitReferenced(std::move(input), std::move(refs), revoked, std::move(grant));
}

bool SessionService::currentReview(const FileReview& review) const
{
    return !review.binding.isCancellationRequested() && !review.stop.token().isCancellationRequested() &&
           !reviewGeneration().isEmpty() &&
           std::any_of(snapshot_.workspaces.cbegin(), snapshot_.workspaces.cend(), [&](const auto& workspace) {
               return workspace.id == review.workspace && workspace.rootPath == review.root.path &&
                      workspace.rootIdentity == review.root.identity;
           });
}

void SessionService::captureReview(std::shared_ptr<FileReview> review,
                                   std::function<void(std::shared_ptr<WorkspaceReviewSnapshot>)> ready)
{
    if (!currentReview(*review)) return ready({});
    auto out = std::make_shared<WorkspaceReviewSnapshot>();
    auto pending = fileReviewService_->invoke([root = review->root, token = review->stop.token(), out]
                                              (WorkspaceReviewPort& provider) {
        return provider.capture(root, {}, token, out);
    });
    pending.thenOn(scheduler_, [this, review, out, ready = std::move(ready)](const pr::Result<void>& status) {
        if (!status.hasValue() || !currentReview(*review) || !validSnapshot(*out, review->root)) return ready({});
        ready(std::make_shared<WorkspaceReviewSnapshot>(std::move(*out)));
    });
}

void SessionService::beginReview(std::shared_ptr<Run> run, GatewayRequest request)
{
    const auto& review = run->fileReview;
    const auto active = std::count_if(runs_.cbegin(), runs_.cend(), [](const auto& item) {
        return item->fileReview && !item->fileReview->stop.token().isCancellationRequested();
    });
    if (active > maxActive || run->stop.token().isCancellationRequested()) review->cancel();
    review->started = QDateTime::currentMSecsSinceEpoch();
    captureReview(review, [this, run, request = std::move(request)](auto before) mutable {
        if (!before) run->fileReview->cancel();
        run->fileReview->before = std::move(before);
        // Files may fail or retire without revoking the ordinary question.
        // dispatch() checks the run cancellation before either model path.
        dispatch(run, std::move(request));
    });
}

void SessionService::endReview(std::shared_ptr<FileReview> review, std::function<void()> done)
{
    if (!review->before || !currentReview(*review)) return done();
    captureReview(review, [this, review, done = std::move(done)](auto after) {
        auto before = std::move(review->before);
        if (!before || !after) return done();
        const auto end = QDateTime::currentMSecsSinceEpoch();
        CapturedFiles paths;
        paths.partial = before->incomplete || after->incomplete;
        for (const auto& file : std::as_const(before->files)) paths.before.insert(file.relativeFile);
        for (const auto& file : std::as_const(after->files)) paths.after.insert(file.relativeFile);
        auto out = std::make_shared<WorkspaceReviewReport>();
        auto pending = fileReviewService_->invoke([before, after, token = review->stop.token(), out]
                                                  (WorkspaceReviewPort& provider) {
            return provider.compare(std::move(*before), std::move(*after), token, out);
        });
        pending.thenOn(scheduler_, [this, review, paths, end, out, done](const pr::Result<void>& status) {
            if (status.hasValue() && currentReview(*review)) {
                review->metadata = metadata(*out, paths, review->started, end);
                if (!review->metadata.isEmpty())
                    review->report = std::make_shared<WorkspaceReviewReport>(std::move(*out));
            }
            done();
        });
    });
}

void SessionService::rememberReview(const QString& id)
{
    auto run = runs_.value(id);
    if (!run || !run->fileReview || !run->fileReview->report || !currentReview(*run->fileReview)) return;
    auto& report = *run->fileReview->report;
    int bytes = 0;
    for (const auto& file : std::as_const(report.changes)) bytes += int(cost(file));
    fileReviewCache_.insert(id, new WorkspaceReviewReport(std::move(report)), qMax(64, (bytes + 1023) / 1024));
}

QVector<WorkspaceReviewInfo> SessionService::reviews(QString sessionId) const
{
    if (retiring() || switching_ || sessionId.isEmpty() || snapshot_.selectedId != sessionId) return {};
    auto result = fileReviews_;
    for (auto& item : result) item.previewAvailable = fileReviewCache_.contains(item.runId);
    return result;
}

Task SessionService::previewReview(WorkspaceReviewInfo selected, std::shared_ptr<WorkspaceReviewReport> output)
{
    if (output && !retiring() && !switching_ && selected.previewAvailable && !selected.sessionId.isEmpty() &&
        selected.historyId == historyId_ && selected.sessionId == snapshot_.selectedId &&
        std::any_of(fileReviews_.cbegin(), fileReviews_.cend(), [&](const auto& item) {
            return item.runId == selected.runId && item.metadata == selected.metadata;
        })) {
        if (const auto* report = fileReviewCache_.object(selected.runId)) {
            *output = *report;
            return pr::completedTask();
        }
    }
    return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, "本次差异预览已释放，请查看历史概要。"));
}
} // namespace loom_ai
