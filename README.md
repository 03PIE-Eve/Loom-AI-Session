# Loom AI Session

Loom 的独立会话服务。提供 `loom.ai.session/v1`，负责会话目录、历史检索、分支、工作区分组、运行受理、流式状态与停止。模型通过 `loom.ai.gateway/v1` 调用。页面释放后取消订阅，服务仍可完成本轮并写入历史。

## 安装与存储

配合工作台契约 7、Loom AI LLM 和 Loom AI UI 使用。默认在应用本地数据目录的 `loom-ai-session/<工作区摘要>/history` 下保存历史。可用绝对路径配置 `historyDir` 固定目录。未固定时，用户可在会话空闲时通过 UI 切换到其他历史目录。首次提交会在同一事务创建会话及运行。重新打开只读取已保存的信息，不自动发起模型请求。

普通停用保留历史，完全卸载才删除本插件登记且能确认归属的会话数据库及附属文件。模型配置和凭据由网关插件管理。

## 构建

在 MSVC x64 开发环境中分别将 `PLUGIN_RUNTIME_WORKBENCH_SDK`、`PLUGIN_RUNTIME_QT5152_ROOT`、`LOOM_AI_CONTRACTS` 指向已安装的 Loom SDK 0.4.0、Qt 5.15.2 和 LoomAiContracts 2.x。项目无需检出其他插件的私有源码。

```powershell
cmake --preset msvc-release
cmake --build --preset msvc-release
ctest --preset msvc-release
```

生成的 `loom_ai_session.pluginpkg` 和 `plugin-release.json` 位于 `build/msvc-release`。更多说明见 [设计记录](docs/architecture.md) 与 [SQLite 来源](third_party/sqlite/README.md)。
