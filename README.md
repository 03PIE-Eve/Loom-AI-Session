# Loom AI Session

Loom 的独立会话服务。提供 `loom.ai.session` 和 `loom.ai.session-summary`，负责会话目录、历史检索、分支、工作区分组、运行受理、流式状态与停止。模型通过 `loom.ai.gateway` 调用。页面释放后取消订阅，服务仍可完成本轮并写入历史。

## 安装与存储

配合工作台契约 7、Loom AI LLM 和 Loom AI UI 使用。默认在应用本地数据目录的 `loom-ai-session/<工作区摘要>/history` 下保存历史。可用绝对路径配置 `historyDir` 固定目录。未固定时，用户可在会话空闲时通过 UI 切换到其他历史目录。首次提交会在同一事务创建会话及运行。重新打开只读取已保存的信息，不自动发起模型请求。

普通停用保留历史，完全卸载才删除本插件登记且能确认归属的会话数据库及附属文件。模型配置和凭据由网关插件管理。

## 可选功能

- 通过 `loom.ai.session.history-search` 搜索本地提问和已完成的回答。可按归档状态和工作区筛选。搜索词最长 128 个 UTF-16 代码单元，每次最多返回 100 条命中。相关性排序使用内存索引，短于三个字符的查询或索引不可用时按字面检索，优先显示最近的消息。搜索不会向模型发送内容。
- 启用 Compaction 后可预览并应用摘要。纯文本会话保留至少一轮完整问答，超出模型预算时可自动压缩更早的问答。停用后仍可发送短消息和恢复原文。
- 启用 Files 后可绑定工作区根目录并为当前提问选择一份 UTF-8 文件。会话服务按已确认的模型、端点、目录身份和文件摘要读取内容。模型启用图片输入时也可以单独附一张 PNG 或 JPEG 图片。
- 附件只随本轮发送。历史中含附件、图片或工作区检索时，用户可单独批准既往问答文本，也可只发本轮。服务在受理时核对历史范围，已过期的批准不能用于新内容。引用回答节录只发选区和当前提问。包含附件的会话暂不生成新摘要。
- 启用 Agent 与 Harness 后可运行增强问答、计划清单、文本技能和澄清提问。页面重开时恢复当前运行状态和公开事件。待答问题可以随历史库重新打开，继续时校验原调度范围和目标模型。
- “制定计划并审核”先展示草案，批准后才生成清单。若核验中断，可在原会话继续确认已保存的决定。审核不会自动执行清单步骤。
- 智能体读取用户已选文本需要 Materials。提供工作区目录后，还可通过 Files 执行有界检索和文件节录读取，两项操作分别审批。检索工件由 Harness 保管，Session 校验索引和摘要后供本地查看。详见 [运行和授权边界](docs/agent.md)。
- 读取工作区文件时可另行同意在本机保留超出片段上限的原文。原文由 Harness 保管。重新打开后可选取至多 4 KiB 文本，确认后随本轮问题发给本机模型。

## 构建

在 MSVC x64 开发环境中分别将 `PLUGIN_RUNTIME_WORKBENCH_SDK`、`PLUGIN_RUNTIME_QT5152_ROOT`、`LOOM_AI_CONTRACTS` 指向已安装的 Loom SDK 0.4.0、Qt 5.15.2 和 LoomAiContracts 2.4.0 或更高的兼容版本。项目无需检出其他插件的私有源码。

```powershell
cmake --preset msvc-release
cmake --build --preset msvc-release
ctest --preset msvc-release
```

生成的 `loom_ai_session.pluginpkg` 和 `plugin-release.json` 位于 `build/msvc-release`。更多说明见 [设计记录](docs/architecture.md) 与 [SQLite 来源](third_party/sqlite/README.md)。
