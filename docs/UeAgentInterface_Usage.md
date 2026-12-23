# UeAgentInterface 使用入口

本文只说明当前正式公开入口和验证边界。命令全集与参数以
`Resources/UaiCommandManifest.json` 为真源；Python 签名以该 manifest 生成的
`UeAgentInterfaceCMD/cli/uai/commands/generated.pyi` 为准。

## 统一调用链

公开调用固定经过以下链路：

```text
Agent / 用户
  -> import uai 或薄 CLI
  -> Connection TOML
  -> 可替换 Transport（当前为 HTTP Adapter）
  -> POST /api/uai/command
  -> CommandService
  -> 正式 Command Registry
  -> 唯一 C++ 业务 owner
  -> UE mechanics / save / settle / readback
```

Python 只负责读取连接配置、编码一条 `uai.command.v1` 请求、发送并无损还原
`Result`。它不实现 HJSON、Planning、Verification、领域默认值、route 选择、业务
重试或第二套 UE 逻辑。命名方法、`Client.execute()` 和 CLI 共用同一 Client、
Protocol 与 Transport。

`Result.diagnostics` 保留独立于业务 payload 的附加公开诊断，包含源头原因、相关值和可用输入位置；
它不参与业务字段过滤，也不改变 `ok` 或业务终态。没有附加诊断时该属性为空列表。

`/api/uai/command` 是业务命令的唯一 HTTP ingress。ping/status/listener 只负责连接
与服务状态，不拥有业务语义。未出现在正式 manifest 中的命令必须 fail closed。

## Python SDK

调用方只需导入一个包，并用一行 Connection TOML 建立连接：

```python
import uai

with uai.connect("connection.toml") as ue:
    result = ue.project.summary()

if not result.ok:
    raise RuntimeError(result.error)
print(result.payload)
```

动态 command ID 使用同一个 Client：

```python
result = ue.execute("project.summary", {})
```

一个命名方法或一次 `execute()` 只发送一条同名 command。多步骤工作流由调用者
显式逐条执行；每一步先判断稳定 Result，再根据独立 readback 决定是否继续。

Connection TOML、认证引用和完整 SDK 说明见
`UeAgentInterfaceCMD/docs/PYTHON_SDK_AND_CLI.md`。认证 secret 只通过 TOML 支持的
环境变量或受控文件引用，不进入业务参数、report 或日志。

## CLI

CLI 是同一 SDK 的薄入口：

```powershell
uai-cli --connection connection.toml connection probe
uai-cli --connection connection.toml exec project.summary
uai-cli --connection connection.toml exec reference.origin.resolve --params-file params.json
```

复杂参数写入 `<UserWorkDir>/tmp/uai_params/`；report、程序日志和 runner receipt 写入
任务专属 `<UserWorkDir>/tmp/<run-id>/`。不得重新创建已废弃的 `runtimeLogs/` 或 `reports/`；
CLI 不提供隐藏的批处理语义、业务默认值或兼容 route。

## 查询、修改与读回

标准节奏是：

```text
query/export -> choose one command -> execute -> settle/save -> independent readback -> cleanup
```

- Query 必须无业务副作用。
- 写命令返回 `ok=true` 只证明服务端完成了该 command 的返回语义。
- 持久资产通过正式读取 command 和与本次修改直接相关的独立 readback 确认；领域本身要求重新装载时再执行 unload/reload 或等价机制。
- compile、probe、screenshot 或 diff 只在本次结果确实需要相应证据时使用，不作为普通开发前置。
- 失败时读取 `result.error`；不得静默重放 effectful command。
- Result envelope 有效不等于业务成功，必须先检查 `ok` 和领域错误字段。

## HJSON authoring

资产使用 CLI 和 SDK 共用的三条合同。

1. 已知 UE 资产可直接 `asset.open(at=...)`。需要定位已有对象、真实关系、填写规则或原生候选时用 `asset.find`，返回的位置可以直接复用。
2. 新建时在目标目录查询 `want="addable"`，将候选的 `create` 及必需输入交给 `asset.open`。此时只生成草稿。
3. 编辑返回的绝对 `draft` 目录中的业务文件，调用 `asset.apply(drafts=[draft])` 保存。检查用 `mode="check"`，预览配置可单独选 `scope="preview"`。
4. C++ 领域负责原生构造、通知、保存和读回。冲突或失败按结果中的位置和实际包状态继续。机器基线由服务端维护。

蓝图节点和组件的新增候选从图、引脚或 SCS 父组件上的 `asset.find` 取得。复制既有 Niagara 模板并完成编译使用 `niagara.asset.duplicate`。查询独立的原生图结构、属性存在状态或引脚接口使用 `content_graph.compound` 的 `section/options`，返回按节分组的条目。字段选择、状态层与求值边界见 [ContentGraph 查询合同](active/t06_non_hjson_query_migration.md)。

已有旧格式目录、项目设置和显式外部文件输入继续使用各自的 workspace handle，其布局和恢复规则见下列分册。

完整规则见 `HjsonAuthoring_Guide.md`、`hjson-authoring/` 分册，以及
`active/t07_hjson_model.md` 至 `active/t10_operation_lifecycle_core.md` 和
`active/t60_hjson_external_input_domain.md` 的当前实现与验证边界。

## Editor 与长任务

默认复用并保持用户主 Editor 运行。只有任务确实需要自行创建一个 owned Editor 时，才使用项目正式入口
`scripts/ue/StartUaiEditorLifecycle.ps1`；不要自行组合进程启动、端口轮询和失败清理。该 runner 通过
`RunEditor.ps1` 默认以不激活的最小化方式启动普通 Editor，保留任务栏入口，并生成
`uai.editor_startup_lifecycle_receipt.v1`。`-Minimized` 显式选择默认方式，`-Visible` 显示并激活窗口；
仅 `-Offscreen` 使用 hidden、RenderOffScreen、unattended 模式，三种方式互斥。
Windows 插件在主窗口首次显示前临时阻止本 UI 线程的隐藏或最小化窗口取得焦点，显示完成后立即撤销，
不持续干预用户恢复窗口。默认底层启动参数仍是：

```text
-UeAgentInterfaceAutoStart -UeAgentInterfaceStartMinimized
```

这些参数只控制启动首态，不能单独证明 UAI 已就绪。只有 runner 保存的 PID、start-time 与 executable identity
仍精确匹配，UAI 监听端口的 owning PID 等于该启动 PID，并且认证 public SDK 的只读
`editor.open_assets` 调用成功时，receipt 才能进入 `ready`。端口开放、窗口出现或任一单独条件都不能替代该
组合判据；readiness 不要求公开命令重复返回 OS 已能精确确认的进程 ID。

启动前若同一项目已有 Editor，runner 直接返回 `preexisting_project_editor`，不再启动第二个实例。
启动后以日志中的 Editor 初始化和 UAI 启动事实划分阶段：没有形成启动日志、Editor 初始化超时、Editor 已初始化但
UAI 未启动，以及 UAI 已报告启动但认证公共探针仍不可用，分别返回
`editor_start_evidence_missing`、`editor_initialization_timeout`、`uai_startup_timeout` 和
`uai_authenticated_probe_timeout`。`port_conflict`、`exited_before_ready` 与
`readiness_process_identity_mismatch` 仍保持独立。Editor 一旦完成初始化，UAI 阶段只再等待一个短的独立期限，
不会继续消耗完整冷启动期限。runner 只清理本次 owned process tree，并保留既有 Editor 与 listener。
普通读写、readback、screenshot 和 smoke 结束后不得关闭用户 Editor。

项目通过 `Config/DefaultEditorPerProjectUserSettings.ini` 默认启用 Live Coding；
`RunEditor.ps1` 沿用 Editor 配置，也允许通过 `ExtraArgs` 选择 Live Coding 启动状态。
UAI 插件开发不使用 Live Coding，插件 C++ 修改仍须关闭 Editor 后普通编译；传统 Hot Reload 启动参数仍不接纳。

只有插件或 Editor C++ 普通编译、证据确认必须重启，或用户明确要求时才关闭。
启动就绪与关闭是两个不同职责。关闭前先调用 `editor.dirty_resources()` 并裁决 exact dirty resource 集合；实际关闭使用项目
`scripts/ue/SafeExitLifecycle.py`，向它传入 startup receipt 的 `process_identity.process_id`（或底层
`RunEditor.ps1 -PassThru` 返回的同一精确 PID）、正式
Connection TOML、输出路径和 `reject|save|discard` 决策。普通调用方不得直接拼装
`editor.safe_exit(...)` 的 `external_witness`，也不得把异步 accepted、transport disconnect、
PID 消失或强杀解释为完成；只有 runner 合并 Plugin pre-exit 回执与精确进程退出回执后形成的
durable terminal 才证明正常关闭。
长任务、cancel/recovery 和 terminal state 见
`contracts/long_running_session_public_commands.md`。

## 证据等级

manifest、generated binding、handler forwarding 或 mock 只能证明结构层。声明命令
production-ready 还必须证明正式 public ingress、唯一 C++ owner、真实 UE mechanics、
必要的 compile/settle、持久化、独立读回、失败语义和 cleanup。旧实现、旧测试与旧
fixture 只作为待审资产，不得形成第二套权威。

## 文档路由

- 当前架构与覆盖边界：`UeAgentInterface_Status.md`
- 正式命令集合与参数：`Resources/UaiCommandManifest.json`
- Python 静态签名：`UeAgentInterfaceCMD/cli/uai/commands/generated.pyi`
- 当前实现与验证边界：`active/`；该目录只描述产品合同和验证边界，不承担交付工作区的需求、任务状态或最终完成裁判
- Python SDK 与 CLI：`UeAgentInterfaceCMD/docs/PYTHON_SDK_AND_CLI.md`
- AssetDurable journal 只读检查、无重放 reconcile 与正式 runner：
  `contracts/asset_durable_maintenance.md`
- Read/Export：`contracts/read_export_command_contract.md`
- Reference CRUD：`contracts/reference_crud_route.md`
- SimpleAuthoring typed CRUD：`contracts/simple_authoring_typed_crud.md`
- Long-running / Session：`contracts/long_running_session_public_commands.md`
- Fab 资源查询、下载与导入：`contracts/fab_command_contract.md`

历史命令分册、生成式命令规格和覆盖债务报告已退出活动文档路径；不得用它们反推
当前命令合同或实现状态。
