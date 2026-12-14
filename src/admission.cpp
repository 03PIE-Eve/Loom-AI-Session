#include "session_service.hpp"
#include "history_scope.hpp"
#include "skill_route.hpp"
#include <loom_ai/workspace_read_tool.hpp>
#include <QCryptographicHash>
#include <QFileInfo>
#include <QThread>
#include <algorithm>
#include <stdexcept>

namespace loom_ai {
namespace pr = plugin_runtime;
using namespace ports;

namespace {
pr::Task<void> invalid(const QString& text)
{
    return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, text.toStdString()));
}

QByteArray digest(const QString& id, const QVector<CompactionTurn>& history, int count)
{
    QVector<ContextSummaryTurn> prefix;
    for (int i = 0; i < count; ++i) {
        const auto& turn = history[i];
        prefix.append({turn.runId, turn.prompt, turn.answer});
    }
    return contextSummaryDigest(id, prefix);
}
}

// A scope lives until SQLite admits the run or preparation fails. No transaction
// stays open while a second plugin reads a file or invokes a model.
struct SessionService::Admission final : std::enable_shared_from_this<Admission> {
    SessionService& owner;
    pr::Promise<void> done;
    const std::shared_ptr<Run> run = std::make_shared<Run>();
    HistorySubmission submission;
    GatewayRequest request;
    std::optional<SessionFile> file;
    std::optional<DirectoryGrant> directories;
    std::optional<RetryRecord> retry;
    pr::CancellationToken retryBinding;
    std::optional<HistoryWorkspaceReadReference> readSource;
    QString reviewWorkspace;
    WorkspaceRoot root;
    CompactionInput context;
    std::optional<HistorySummary> expected;
    std::optional<HistorySummaryUpdate> update;
    std::optional<TeamTextDefinition> team;
    const bool currentOnly;
    const QByteArray historyApproval;
    bool measured = false, allowsHistoryText = false;
    bool measuring = false, acceptingMeasures = false;
    int measuredPrefix = -1;
    QString measuredSummary;

    Admission(SessionService& owner, const SubmitIntent& intent)
        : owner(owner), submission{intent.sessionId, intent.submissionId, intent.text,
                                 "vllm", intent.route.model, intent.route.endpoint},
          request{intent.route, {}, run->stop.token()}, file(intent.file),
          currentOnly(intent.currentOnly), historyApproval(intent.historyApproval)
    {
        context.route = intent.route;
        context.automatic = true;
        context.question = intent.text;
        context.cancel = owner.admission_->token();
        measured = owner.admittingAutomatic_ && owner.measured_.has_value();
        if (intent.sessionId.isEmpty() && !intent.agent && owner.autoTitle_) {
            submission.allowAutomaticTitle = true;
            run->titleRoute = intent.route;
            run->titlePermission = owner.titlePermission_.token();
        }
        if (intent.agent) {
            submission.mode = "agent";
            run->agent = std::make_shared<AgentScope>();
            submission.presetId = intent.presetId;
            run->agent->preset = intent.presetId;
            if (intent.presetId == "plan-review") {
                run->reviewLifetime = owner.reviewLifetime_.token();
                reviewWorkspace = owner.snapshot_.selectedWorkspaceId;
            }
            if (intent.presetId == "skill-routing") run->agent->choices = routeDirectory(owner.presets());
            if (intent.presetId == teamTextPreset) team = owner.teamDefinition();
        }
        if (intent.sessionId.isEmpty())
            submission.workspaceId = intent.workspaceId.isEmpty() && owner.snapshot_.selectedId.isEmpty()
                ? owner.snapshot_.selectedWorkspaceId : intent.workspaceId;
        else if (team) submission.workspaceId = owner.snapshot_.selectedWorkspaceId;
        if (intent.search) {
            if (submission.presetId.isEmpty()) submission.presetId = workspaceSearchPreset;
            run->agent->preset = submission.presetId;
            const auto& grant = *intent.search;
            for (const auto& item : owner.snapshot_.workspaces) {
                if (item.id == grant.workspaceId && item.rootIdentity == grant.rootIdentity) {
                    run->agent->directory = {item.id, {item.rootPath, item.rootIdentity}, grant.relativeDirectory};
                    submission.searchScopeSha256 = workspaceSearchScopeDigest(run->agent->directory);
                    break;
                }
            }
        }
        if (intent.image) {
            const auto& image = *intent.image;
            submission.image = HistoryImage{image.name, image.bytes, image.mime};
            request.image = GatewayImage{image.bytes, image.mime, image.approvedModel, image.approvedEndpoint};
        }
        if (intent.document) {
            const auto& document = *intent.document;
            submission.materials.append({document.name, document.utf8, true, document.approvedEndpoint});
            if (!run->agent) request.materials.append({document.name, QString::fromUtf8(document.utf8), document.approvedEndpoint});
        }
    }

    void release()
    {
        owner.admission_.reset();
        owner.admittingAgent_ = false;
        owner.admittingAutomatic_ = false;
        owner.admittingSearch_ = false;
        owner.admittingExcerpt_ = false;
        owner.reading_ = false;
        owner.directoryLifetime_ = {};
        if (owner.preparingSummary_) {
            owner.preparingSummary_ = false;
            owner.summaries_.busy = false;
        }
    }

    void fail(const QString& reason)
    {
        const bool cancelled = context.cancel.isCancellationRequested();
        release();
        owner.publishSummary();
        if (retry) owner.publish();
        done.reject(pr::makeError(cancelled ? pr::ErrorCode::OperationCancelled : pr::ErrorCode::InvalidArgument,
                                  reason.toStdString()));
        owner.closeWhenIdle();
    }

    bool directoriesCurrent() const
    {
        if (!directories) return true;
        const auto& scope = *directories;
        const auto& view = owner.snapshot_;
        return !owner.retiring() && !scope.revoked.isCancellationRequested() && !context.cancel.isCancellationRequested() &&
               !owner.switching_ && !owner.archived_ && view.selectedId == submission.conversationId &&
               view.selectedWorkspaceId == scope.workspace &&
               (scope.paths.isEmpty() || (owner.files_ && owner.files_->withService([](WorkspaceFilesPort&) {}).hasValue())) &&
               std::any_of(view.workspaces.cbegin(), view.workspaces.cend(), [&](const auto& workspace) {
                   return workspace.id == scope.workspace && workspace.rootPath == scope.root.path &&
                          workspace.rootIdentity == scope.root.identity;
               });
    }

    void checkDirectoryOwner(HistoryStore& db) const
    {
        if (!directories) return;
        const auto& scope = *directories;
        const auto& id = submission.conversationId;
        const auto row = id.isEmpty() ? std::optional<HistoryConversation>{} : db.conversation(id);
        const bool matches = id.isEmpty()
            ? submission.workspaceId == scope.workspace && owner.catalog_.pendingWorkspace == scope.workspace
            : row && !row->archived && row->workspaceId == scope.workspace;
        if (!matches || owner.catalog_.selection != id || context.cancel.isCancellationRequested() ||
            scope.revoked.isCancellationRequested() ||
            (scope.review && scope.review->binding.isCancellationRequested()) ||
            !db.workspaceRootMatches(scope.workspace, scope.root.path, scope.root.identity))
            throw std::runtime_error("目录引用已失效，请重新确认工作区。");
    }

    void verifyDirectory(int index)
    {
        if (!directoriesCurrent()) return fail(tr("目录引用已失效，请重新选择目录。"));
        if (index == directories->paths.size()) {
            if (!owner.authorized(request.route)) return fail(tr("请重新确认当前模型和端点。"));
            return file ? read() : load();
        }
        owner.reading_ = true;
        auto task = owner.files_->invoke([folder = directories->paths.at(index), root = directories->root,
                                          token = context.cancel](WorkspaceFilesPort& files) {
            return files.list(root, folder, token, std::make_shared<WorkspaceListing>());
        });
        task.thenOn(owner.scheduler_, [self = shared_from_this(), index](const pr::Result<void>& status) {
            // Never copy a provider error containing the private root or any
            // discovered names into the prompt or the public transcript.
            if (!status.hasValue()) return self->fail(tr("目录引用已失效。草稿已保留，请重新选择目录。"));
            self->verifyDirectory(index + 1);
        });
    }

    void read()
    {
        const auto& grant = *file;
        const auto& workspaces = owner.snapshot_.workspaces;
        const auto scope = std::find_if(workspaces.cbegin(), workspaces.cend(), [&](const auto& workspace) {
            return !workspace.rootPath.isEmpty() && workspace.id == grant.workspaceId &&
                   workspace.rootIdentity == grant.rootIdentity;
        });
        const auto workspace = submission.conversationId.isEmpty() ? submission.workspaceId : owner.snapshot_.selectedWorkspaceId;
        if (workspace != grant.workspaceId || workspace.isEmpty() || scope == workspaces.cend() ||
            (!submission.conversationId.isEmpty() && submission.conversationId != owner.snapshot_.selectedId))
            return fail(tr("资料所在工作区已变更，请重新选择文件。"));
        root = {scope->rootPath, scope->rootIdentity};
        owner.reading_ = true;
        const auto text = std::make_shared<WorkspaceText>();
        const auto task = owner.files_->invoke([grant, root = root, token = context.cancel, text](WorkspaceFilesPort& files) {
            return files.readText(root, grant.relativeFile, grant.digest, token, text);
        });
        task.thenOn(owner.scheduler_, [self = shared_from_this(), text](const pr::Result<void>& status) {
            if (!status.hasValue()) return self->fail(QString::fromStdString(status.error().message));
            const auto& grant = *self->file;
            if (text->utf8.size() > 4 * 1024 * 1024 || text->sha256 != grant.digest ||
                QCryptographicHash::hash(text->utf8, QCryptographicHash::Sha256).toHex() != grant.digest)
                return self->fail(tr("文件内容已变更，请重新确认。"));
            const auto content = QString::fromUtf8(text->utf8);
            if (content.toUtf8() != text->utf8) return self->fail(tr("资料需要使用 UTF-8 编码。"));
            const auto name = QFileInfo(grant.relativeFile).fileName();
            self->submission.materials.append({name, text->utf8, true, grant.approvedEndpoint});
            if (!self->run->agent) self->request.materials.append({name, content, grant.approvedEndpoint});
            self->load();
        });
    }

    void load()
    {
        if (!directoriesCurrent()) return fail(tr("目录引用已失效，请重新选择目录。"));
        if (owner.retiring() || context.cancel.isCancellationRequested() || !owner.authorized(request.route))
            return fail(tr("本次发送已失效。"));
        const bool automatic = owner.admittingAutomatic_;
        owner.onDisk([self = shared_from_this(), automatic](HistoryLane::Storage& db) -> HistoryLane::Delivered {
            if (!db) throw std::runtime_error("History is not open");
            auto& input = self->submission;
            self->checkDirectoryOwner(*db);
            if (self->retry) {
                if (self->owner.catalog_.selection != input.conversationId)
                    throw std::runtime_error("请在原会话中重试。");
                restoreRetry(*db, *self->retry, input, self->request, self->run->agent.get());
                // Only the original task is authorized. Never prepare fresh
                // context, run automatic compaction or re-read a source file.
                return self->commit(*db);
            }
            if (input.presetId == teamTextPreset) {
                if (!self->team || self->context.cancel.isCancellationRequested())
                    throw std::runtime_error("Review team retired");
                TeamTextIdentity identity;
                self->run->admission = db->submitTeamText(input.conversationId, input.requestKey, input.prompt,
                    self->team->summarySkillToken, input.provider, input.model, input.endpoint, &identity, input.workspaceId);
                self->run->team = identity;
                self->request.messages.append({"user", input.prompt});
                return self->accepted(*db);
            }
            if (input.conversationId.isEmpty() && self->measured) {
                // A repeat delivery of the first turn must not remeasure an attachment.
                if (const auto known = db->priorSubmission(input)) {
                    self->run->admission = *known;
                    return self->accepted(*db);
                }
                return [self] { self->prepare(); };
            }
            if (!input.conversationId.isEmpty()) {
                const auto row = db->conversation(input.conversationId);
                if (!row || row->archived) throw std::runtime_error("Select an active conversation");
                if (input.presetId == "plan-review" && (self->owner.catalog_.selection != input.conversationId ||
                    row->workspaceId != self->reviewWorkspace)) throw std::runtime_error("Plan workspace changed");
                if (self->file && self->file->workspaceId != row->workspaceId)
                    throw std::runtime_error("The workspace scope changed");
                if (const auto known = db->priorSubmission(input)) {
                    self->run->admission = *known;
                    return self->accepted(*db);
                }
                if (input.presetId == workspaceSearchPreset || input.workspaceSearchSkill) {
                    if (row->workspaceId != self->run->agent->directory.workspaceId)
                        throw std::runtime_error("The search workspace changed");
                    return self->commit(*db);
                }
                if (self->currentOnly && self->measured) return [self] { self->prepare(); };
                if (self->currentOnly || input.presetId == "skill-routing" || input.presetId == "delegated-review" ||
                    input.presetId == "material-workflow" ||
                    isSkillPreset(input.presetId)) return self->commit(*db);
                const auto eligible = self->history(*db);
                if (automatic && eligible && (self->measured || self->context.turns.size() - self->context.covered >= 2))
                    return [self] { self->prepare(); };
            }
            return self->commit(*db);
        }, [self = shared_from_this()](const QString& reason) { self->fail(reason); });
    }

    // Only completed public text is eligible. Old attachment bytes never
    // accompany a follow-up, including after a summary or a branch.
    bool history(HistoryStore& store)
    {
        const auto& id = submission.conversationId;
        const auto turns = store.turns(id);
        expected = store.activeSummary(id);
        const auto scope = historyApprovalFor(id, turns, expected);
        if (!historyApproval.isEmpty() && historyApproval != scope)
            throw std::runtime_error("历史问答已变化，请重新确认本轮范围。");
        if (!scope.isEmpty() && historyApproval.isEmpty()) return measured; // Current prompt only.
        if (expected && (expected->model != submission.model || expected->endpoint != submission.endpoint))
            throw std::runtime_error("现有摘要属于另一模型，请恢复原文或切回原模型。");
        for (const auto& turn : turns) {
            if (turn.status == "running" || turn.status == "cancelling")
                throw std::runtime_error("请先等待当前回答完成。");
            if (turn.status != "completed" || (turn.mode != "direct" && turn.mode != "agent")) continue;
            if (turn.presetId == teamTextPreset || turn.presetId == "workflow-template") continue;
            if (turn.presetId == "plan-review" && turn.text.isEmpty()) continue;
            if (turn.endpoint != submission.endpoint || turn.provider != submission.provider)
                throw std::runtime_error("模型端点已更改，请新建会话，原历史不会发送到新端点。");
            context.turns.append({turn.runId, turn.prompt, turn.text});
            if (expected && expected->endRunId == turn.runId && expected->model == submission.model &&
                expected->endpoint == submission.endpoint) {
                context.covered = context.turns.size();
                if (expected->digest != digest(id, context.turns, context.covered))
                    throw std::runtime_error("摘要范围已变更，请恢复原文。");
                context.activeText = expected->text;
            }
        }
        if (expected && !context.covered) throw std::runtime_error("摘要对应的问答已失效，请恢复原文。");
        allowsHistoryText = measured && !historyApproval.isEmpty();
        const auto text = contextTextTurns(turns, submission, allowsHistoryText, measured);
        return text && text->size() == context.turns.size();
    }

    bool automaticCurrent() const
    {
        if (owner.retiring() || !owner.admittingAutomatic_ || !owner.autoRoute_ || !directoriesCurrent()) return false;
        // Reading the live route can revoke this admission, even when the
        // requested model and endpoint have returned to their initial values.
        return owner.authorized(request.route) && owner.automaticAvailable() &&
               measured == owner.measured_.has_value() && !context.cancel.isCancellationRequested();
    }

    Task measure(int covered, const QString& summary, bool minimum, pr::CancellationToken cancel,
                 std::shared_ptr<TokenBudget> output)
    {
        if (!acceptingMeasures || measuring || !output || cancel.isCancellationRequested() || !automaticCurrent())
            return invalid(tr("本次计量已失效。"));
        const bool original = covered == context.covered && summary == context.activeText;
        const bool candidate = covered > context.covered && covered < context.turns.size() &&
            !summary.trimmed().isEmpty() && summary.size() <= 8192 && summary.isValidUtf16();
        if (minimum ? (covered != 0 || !summary.isEmpty()) : (!original && !candidate))
            return invalid(tr("计量范围无效。"));

        // Copy the frozen request, including only the current approved input.
        // Neither the policy plugin nor its callback gets the request bytes.
        auto probe = request;
        probe.cancel = cancel;
        if (minimum) {
            if (!context.turns.isEmpty()) probe.messages = summaryMessages({context.turns.last()}, 0, {});
        } else probe.messages = summaryMessages(context.turns, covered, summary);
        probe.messages.append({"user", context.question});
        measuring = true;
        measuredPrefix = -1;
        auto response = std::make_shared<std::optional<pr::Result<TokenBudget>>>();
        ++owner.pending_; // Drain even if a provider returns before its measurement.
        auto task = owner.gateway_.invoke([probe = std::move(probe), response, scheduler = owner.scheduler_]
                                         (GatewayPort& gateway) mutable {
            return gateway.measure(std::move(probe)).thenOn(scheduler, [response](const pr::Result<TokenBudget>& result) {
                response->emplace(result);
            });
        });
        pr::Promise<void> done;
        task.thenOn(owner.scheduler_, [self = shared_from_this(), response, cancel, output, done, minimum,
                                       covered, summary](const pr::Result<void>& status) {
            self->measuring = false;
            if (!self->acceptingMeasures || cancel.isCancellationRequested() || !self->automaticCurrent())
                done.reject(pr::makeError(pr::ErrorCode::OperationCancelled, "计量许可已撤销。"));
            else if (!status.hasValue()) done.reject(status.error());
            else if (!*response || !(*response)->hasValue() || (*response)->value().promptTokens <= 0 ||
                     (*response)->value().contextLimit <= 0)
                done.reject(pr::makeError(pr::ErrorCode::InvalidArgument, "无法统计本次完整输入，草稿已保留。"));
            else {
                if (!minimum) {
                    self->measuredPrefix = covered;
                    self->measuredSummary = summary;
                }
                *output = (*response)->value();
                done.resolve();
            }
            --self->owner.pending_;
            self->owner.closeWhenIdle();
        });
        return done.task();
    }

    void prepare()
    {
        if (!automaticCurrent())
            return fail(tr("压缩服务或模型已变更，请重新发送。"));
        owner.preparingSummary_ = true;
        owner.summaries_.busy = true;
        auto result = std::make_shared<CompactionResult>();
        acceptingMeasures = measured;
        auto task = measured ? owner.measured_->invoke([input = context, result, weak = weak_from_this()]
                                    (MeasuredCompactionPort& strategy) {
            return strategy.prepareMeasured(input, [weak](int covered, QString summary, bool minimum,
                                                pr::CancellationToken cancel, std::shared_ptr<TokenBudget> output) {
                const auto self = weak.lock();
                if (!self || QThread::currentThread() != self->owner.thread())
                    return invalid(tr("本次计量已失效。"));
                return self->measure(covered, summary, minimum, cancel, std::move(output));
            }, result);
        }) : owner.strategy_->invoke([input = context, result](CompactionPort& strategy) {
            return strategy.prepare(input, result);
        });
        owner.publishSummary();
        task.thenOn(owner.scheduler_, [self = shared_from_this(), result](const pr::Result<void>& status) {
            self->acceptingMeasures = false;
            if (!status.hasValue()) return self->fail(QString::fromStdString(status.error().message));
            self->prepared(*result);
        });
    }

    void prepared(const CompactionResult& result)
    {
        if (!automaticCurrent())
            return fail(tr("正在准备的会话已失效。"));
        if (measured && (measuring || measuredPrefix != (result.text.isEmpty() ? context.covered : result.covered) ||
            measuredSummary != (result.text.isEmpty() ? context.activeText : result.text)))
            return fail(tr("待提交的上下文尚未完整计量。"));
        if (!result.text.isEmpty()) {
            const int count = result.covered;
            if (count <= context.covered || count >= context.turns.size() || result.text.trimmed().isEmpty() ||
                result.text.size() > 8192 || !result.text.isValidUtf16() || result.calls < 1 || result.calls > 3 ||
                result.reportedCalls < 0 || result.reportedCalls > result.calls || result.inputTokens < 0 ||
                result.outputTokens < 0 || result.inputTokens > 3LL * INT_MAX || result.outputTokens > 3LL * INT_MAX)
                return fail(tr("压缩结果无效，原会话未变更。"));
            const auto& id = submission.conversationId;
            HistorySummary replacement{id, context.turns[count - 1].runId, result.text, submission.endpoint,
                                       submission.model, digest(id, context.turns, count)};
            update = HistorySummaryUpdate{replacement, expected, digest(id, context.turns, context.turns.size()),
                                          allowsHistoryText, contextCompactionInputDigest(submission)};
            context.covered = count;
            context.activeText = result.text;
            run->preparation = ModelUsage{{result.inputTokens, result.outputTokens, result.inputTokens + result.outputTokens},
                                          result.calls, result.reportedCalls};
        } else if (result.covered || result.calls) return fail(tr("压缩服务没有返回有效摘要。"));
        owner.onDisk([self = shared_from_this()](HistoryLane::Storage& db) { return self->commit(*db); },
                     [self = shared_from_this()](const QString& reason) { self->fail(reason); });
    }

    HistoryLane::Delivered commit(HistoryStore& db)
    {
        checkDirectoryOwner(db);
        if (submission.presetId == workspaceSearchPreset || submission.workspaceSearchSkill) {
            const auto& scope = run->agent->directory;
            if (!WorkspaceSearchAdmission::validScope(scope) ||
                (submission.conversationId.isEmpty() && submission.workspaceId != scope.workspaceId) ||
                !db.workspaceRootMatches(scope.workspaceId, scope.root.path, scope.root.identity))
                throw std::runtime_error("The selected search directory changed");
        }
        if (file && !db.workspaceRootMatches(file->workspaceId, root.path, root.identity))
            throw std::runtime_error("The workspace root changed");
        if (readSource) {
            const auto& source = *readSource;
            const auto current = db.workspaceReadArtifact(submission.conversationId, source.key.runId, false, source.workspaceId);
            if (!current || owner.catalog_.selection != submission.conversationId ||
                current->historyOwner != source.historyOwner || current->scopeSha256 != source.scopeSha256 ||
                current->relativeFile != source.relativeFile || !sameWorkspaceReadArtifact(current->key, source.key))
                throw std::runtime_error("The source of this excerpt has changed");
        }
        request.messages = summaryMessages(context.turns, context.covered, context.activeText);
        request.messages.append({"user", submission.prompt});
        const auto cancelled = [this] {
            return context.cancel.isCancellationRequested() || owner.lifetime_.isCancellationRequested() ||
                   (directories && directories->revoked.isCancellationRequested()) ||
                   (run->fileReview && run->fileReview->binding.isCancellationRequested()) ||
                   run->reviewLifetime.isCancellationRequested() || retryBinding.isCancellationRequested();
        };
        if (retry) {
            if (cancelled()) throw std::runtime_error("本次重试已失效。");
            run->admission = db.retry(retry->taskId, submission.requestKey, submission.image ? submission.image->sha256 : QByteArray{});
            if (run->admission.replayed) throw std::runtime_error("重试请求已受理，请勿重复提交。");
        } else run->admission = db.submit(submission, update, cancelled);
        if (submission.presetId == "plan-review" && !run->admission.replayed) {
            const auto& record = run->admission;
            const auto row = db.conversation(record.conversationId);
            run->reviewScope = PlanReviewScope{db.reminderScope(), record.conversationId, row->workspaceId, record.runId};
        }
        if (submission.presetId == "user-question" && !run->admission.replayed) {
            const auto& record = run->admission;
            const auto ownerRow = db.conversation(record.conversationId);
            run->question = std::make_shared<Question>();
            run->question->scope = {db.reminderScope(), record.conversationId, ownerRow->workspaceId, record.runId};
            QJsonArray messages;
            for (const auto& message : request.messages)
                messages.append(QJsonObject{{"role", message.role}, {"content", message.text}});
            if (!db.openUserQuestion(record, run->question->scope, messages)) {
                db.finish(record.runId, record.attemptId, HistoryOutcome::Failed, tr("无法保存本次提问的上下文。"));
                throw std::runtime_error("Failed to admit the question scope");
            }
        }
        if (!submission.materials.isEmpty() && !run->admission.replayed) {
            // Material IDs are minted by the owner transaction, never by the UI.
            for (const auto& turn : db.turns(run->admission.conversationId)) {
                if (turn.runId != run->admission.runId) continue;
                for (const auto& item : turn.materials) {
                    if (run->agent) {
                        run->agent->materials.append({item.materialId, item.name, item.content, item.sha256});
                        request.materialIds.append(item.materialId);
                    } else run->references.append(item.materialId);
                }
            }
        }
        return accepted(db);
    }

    HistoryLane::Delivered accepted(HistoryStore& db)
    {
        owner.catalog_.selection = run->admission.conversationId;
        owner.catalog_.filter.clear();
        return [self = shared_from_this(), state = owner.catalog_.read(db)]() mutable {
            auto& service = self->owner;
            auto& active = self->run;
            // Publishing the new conversation may retire the originating draft.
            // Once accepted, the run belongs to Session and survives this UI change.
            if (!self->directoriesCurrent()) active->stop.requestCancel();
            self->release();
            if (!active->admission.replayed) service.runs_.insert(active->admission.runId, active);
            service.replace(std::move(state));
            self->done.resolve();
            if (self->submission.workspaceSearchSkill && self->context.cancel.isCancellationRequested())
                active->stop.requestCancel();
            // Subscribers can retire an optional provider during publication.
            // Check after publishing and before dispatch, which verifies the route.
            if (self->retry && (self->context.cancel.isCancellationRequested() ||
                self->retryBinding.isCancellationRequested() || !service.retryServicesCurrent(*self->retry)))
                active->stop.requestCancel();
            if (!active->admission.replayed) {
                if (active->fileReview) service.beginReview(active, std::move(self->request));
                else service.dispatch(active, std::move(self->request));
            }
        };
    }
};

pr::Task<void> SessionService::submit(SubmitIntent intent)
{
    return submitChecked(std::move(intent), {});
}

pr::Task<void> SessionService::submitChecked(SubmitIntent intent, std::optional<HistoryWorkspaceReadReference> source,
                                            std::optional<RetryRecord> retry, std::optional<ToolDescription> skill,
                                            std::optional<DirectoryGrant> directories)
{
    if (retiring() || switching_ || admission_ || rootChange_ || summaries_.busy) return invalid(tr("会话服务正忙。"));
    if (intent.text.trimmed().isEmpty() || intent.submissionId.isEmpty()) return invalid(tr("消息和提交标识不能为空。"));
    if (!intent.historyApproval.isEmpty() && (intent.currentOnly || intent.sessionId.isEmpty() ||
        intent.sessionId != snapshot_.selectedId || intent.historyApproval != snapshot_.historyApproval))
        return invalid(tr("会话或历史授权已变化，请重新确认。"));
    const auto& route = intent.route;
    if (route.model.trimmed().isEmpty() || route.endpoint.trimmed().isEmpty() || !authorized(route))
        return invalid(tr("请确认当前模型和端点后重试。"));
    if (intent.agent && (!agent_ || !harness_ || intent.image))
        return invalid(tr("增强模式需要 Agent 和 Harness，图片仅支持直接问答。"));
    if (intent.presetId == "plan-review" && !intent.sessionId.isEmpty() &&
        (intent.sessionId != snapshot_.selectedId || archived_ ||
         (!intent.workspaceId.isEmpty() && intent.workspaceId != snapshot_.selectedWorkspaceId)))
        return invalid(tr("请在原会话和工作区内制定计划。"));
    const bool attachment = intent.file.has_value() || intent.document.has_value() ||
        (retry && !retry->materialId.isEmpty());
    if (isWorkspaceSearchSkillPreset(intent.presetId) != skill.has_value())
        return invalid(tr("工作区检索审阅需要单独确认技能版本和目录。"));
    if (!intent.presetId.isEmpty() && (!intent.agent || intent.search.has_value() != skill.has_value() || intent.image ||
        (attachment != (intent.presetId == "material-workflow")) ||
        (intent.presetId == "user-question" ? !questions_ : !offers(intent.presetId))))
        return invalid(tr("请重新选择可用的纯文本模式。"));
    if (intent.search && (!intent.agent || !snapshot_.searchAvailable || intent.file || intent.document || intent.image ||
        intent.search->workspaceId.isEmpty() || intent.search->rootIdentity.isEmpty() ||
        (!intent.sessionId.isEmpty() && intent.sessionId != snapshot_.selectedId)))
        return invalid(tr("请在当前工作区选择检索目录，检索模式不接受附件。"));
    if (intent.agent && (intent.file || intent.document) && materialTools().isEmpty())
        return invalid(tr("请启用 Materials 后再交给智能体读取。"));
    if (intent.document) {
        const auto& item = *intent.document;
        if (intent.file || intent.image || item.approvedModel != route.model || item.approvedEndpoint != route.endpoint ||
            item.name.trimmed().isEmpty() || item.name.size() > 255 || !item.name.isValidUtf16() || item.name.contains('/') ||
            item.name.contains('\\') || item.name.contains(':') || item.name == "." || item.name == ".." ||
            std::any_of(item.name.cbegin(), item.name.cend(), [](QChar ch) { return ch.category() == QChar::Other_Control; }) ||
            item.utf8.isEmpty() || item.utf8.size() > 4 * 1024 * 1024 || item.utf8.contains('\0') ||
            QString::fromUtf8(item.utf8).toUtf8() != item.utf8) return invalid(tr("请重新确认本轮文本附件。"));
    }
    if (intent.image && (!route.imageInputEnabled || intent.file || intent.image->approvedEndpoint != route.endpoint ||
                         intent.image->approvedModel != route.model))
        return invalid(tr("请为当前模型确认一张图片。"));
    if (intent.file && (!files_ || intent.file->approvedEndpoint != route.endpoint || intent.file->approvedModel != route.model ||
                        intent.file->rootIdentity.isEmpty() || !validWorkspaceReadPath(intent.file->relativeFile) ||
                        intent.file->digest.size() != 64))
        return invalid(tr("请通过 Files 重新选择并批准文件。"));
    if (retry && (!retryServicesCurrent(*retry) || retries().isEmpty() ||
        std::none_of(retryOffers_.cbegin(), retryOffers_.cend(), [&](const auto& offer) {
            return offer.token == retry->offer.token;
        }))) return invalid(tr("原任务或提供服务的插件已变化，请重新确认。"));
    admission_ = std::make_shared<pr::CancellationSource>();
    admittingAutomatic_ = !retry && !(directories && directories->review) && !intent.agent && autoRoute_ && automaticAvailable() &&
        (measured_ || (!intent.currentOnly && !intent.sessionId.isEmpty() && !intent.file && !intent.document && !intent.image));
    admittingAgent_ = intent.agent;
    admittingSearch_ = intent.search.has_value();
    admittingExcerpt_ = source.has_value();
    auto job = std::make_shared<Admission>(*this, intent);
    if (skill) {
        auto& scope = *job->run->agent;
        scope.searchSkill = std::make_shared<AgentScope::SearchSkill>();
        scope.searchSkill->tool = *skill;
        job->submission.workspaceSearchSkill = HistoryWorkspaceSearchSkillSelection{scope.directory, skill->generation};
    }
    if (retry && intent.agent) job->retryBinding = retryAgentLifetime_.token();
    job->retry = std::move(retry);
    job->readSource = std::move(source);
    if (job->readSource) job->run->retainPermission = readLifetime_.token();
    if (directories) {
        directoryLifetime_ = directories->revoked;
        job->run->fileReview = directories->review;
        job->submission.reviewFiles = bool(directories->review);
        job->directories = std::move(directories);
        job->verifyDirectory(0);
    } else if (intent.file) job->read();
    else job->load();
    return job->done.task();
}
}
