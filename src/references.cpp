#include "session_service.hpp"
#include <algorithm>
#include <stdexcept>

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;

namespace {
bool mentioned(const QString& prompt, const QString& mark)
{
    int offset = 0;
    while ((offset = prompt.indexOf(mark, offset)) != -1) {
        const auto end = offset + mark.size();
        if ((!offset || prompt[offset - 1].isSpace()) && (end == prompt.size() || prompt[end].isSpace())) return true;
        ++offset;
    }
    return false;
}

bool validMention(const QString& prompt, const QString& path)
{
    if (path.isEmpty() || !path.isValidUtf16()) return false;
    bool quoted = false;
    for (const auto& segment : path.split('/')) {
        if (segment.isEmpty() || segment == "." || segment == "..") return false;
        for (const auto c : segment) {
            if (c.category() == QChar::Other_Control || c.category() == QChar::Separator_Line ||
                c.category() == QChar::Separator_Paragraph || QStringView(u"\\\":*?<>|").contains(c)) return false;
            quoted |= c.isSpace();
        }
    }
    return mentioned(prompt, "@\"" + path + "/\"") || (!quoted && mentioned(prompt, "@" + path + '/'));
}

Task expired()
{
    return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument,
        "目录引用已失效。草稿已保留，请重新选择目录，或移除引用后发送。"));
}
}

Task SessionService::submitWithDirectories(SubmitIntent input, QVector<DirectoryReference> references,
                                           pr::CancellationToken revoked)
{
    return submitReferenced(std::move(input), std::move(references), revoked, {});
}

Task SessionService::submitReferenced(SubmitIntent input, QVector<DirectoryReference> references,
                                     pr::CancellationToken revoked, std::optional<WorkspaceReviewGrant> review)
{
    if (retiring() || switching_ || revoked.isCancellationRequested() ||
        (references.isEmpty() ? !review : !files_) ||
        input.search || isWorkspaceSearchSkillPreset(input.presetId) || input.presetId == "plan-review" ||
        input.presetId == "user-question" || input.presetId == teamTextPreset || input.presetId == "material-workflow" ||
        archived_ || snapshot_.busy || snapshot_.selectedId != input.sessionId ||
        snapshot_.selectedWorkspaceId.isEmpty() ||
        (!input.workspaceId.isEmpty() && input.workspaceId != snapshot_.selectedWorkspaceId)) return expired();
    DirectoryGrant grant{snapshot_.selectedWorkspaceId, {}, {}, revoked};
    for (const auto& workspace : std::as_const(snapshot_.workspaces))
        if (workspace.id == grant.workspace) grant.root = {workspace.rootPath, workspace.rootIdentity};
    if (grant.root.path.isEmpty() || grant.root.identity.isEmpty()) return expired();
    if (review) {
        if (review->workspaceId != grant.workspace || review->rootIdentity != grant.root.identity ||
            review->generation.isEmpty() || review->generation != reviewGeneration() || !input.presetId.isEmpty())
            return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, "差异审阅已失效，请重新选择。"));
        grant.review = std::make_shared<FileReview>();
        grant.review->workspace = grant.workspace;
        grant.review->root = grant.root;
        grant.review->binding = fileReviewBinding_.token();
    }
    QSet<QString> seen;
    for (const auto& reference : std::as_const(references)) {
        if (reference.workspaceId != grant.workspace || reference.rootIdentity != grant.root.identity ||
            !validMention(input.text, reference.relativeDirectory)) return expired();
        if (!seen.contains(reference.relativeDirectory)) grant.paths.append(reference.relativeDirectory);
        seen.insert(reference.relativeDirectory);
    }
    return submitChecked(std::move(input), {}, {}, {}, std::move(grant));
}

QVector<MaterialReference> SessionService::materials(QString sessionId) const
{
    if (retiring() || switching_ || sessionId.isEmpty() || snapshot_.selectedId != sessionId) return {};
    return materialReferences_;
}

bool SessionService::currentMaterial(const MaterialReference& reference) const
{
    if (retiring() || switching_ || reference.historyId != historyId_ ||
        reference.sessionId != snapshot_.selectedId || reference.sessionId.isEmpty()) return false;
    return std::any_of(materialReferences_.cbegin(), materialReferences_.cend(), [&](const auto& item) {
        return item.historyId == reference.historyId && item.sessionId == reference.sessionId &&
               item.runId == reference.runId && item.materialId == reference.materialId && item.name == reference.name &&
               item.sha256 == reference.sha256 && item.cited == reference.cited;
    });
}

void SessionService::cancelMaterialPreviews()
{
    previewLifetime_.requestCancel();
    previewLifetime_ = pr::CancellationSource{};
}

Task SessionService::preview(MaterialReference reference, std::shared_ptr<QByteArray> output)
{
    if (!output || !currentMaterial(reference))
        return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, "请在当前会话重新选择历史资料。"));
    pr::Promise<void> done;
    onDisk([this, reference, output, done, token = previewLifetime_.token(), workspace = snapshot_.selectedWorkspaceId,
            archived = archived_](HistoryLane::Storage& db) {
        if (!db || token.isCancellationRequested() || catalog_.selection != reference.sessionId)
            throw std::runtime_error("资料所属会话已变化。");
        const auto bytes = db->materialForPreview(reference, archived, workspace);
        if (!bytes) throw std::runtime_error("保存的资料不可用，或内容校验失败。");
        return [this, reference, output, done, token, bytes] {
            if (token.isCancellationRequested() || !currentMaterial(reference))
                done.reject(pr::makeError(pr::ErrorCode::OperationCancelled, "资料所属会话已变化。"));
            else {
                *output = *bytes;
                done.resolve();
            }
        };
    }, [done](const QString& reason) {
        done.reject(pr::makeError(pr::ErrorCode::InvalidArgument, reason.toStdString()));
    });
    return done.task();
}
} // namespace loom_ai
