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

每条远程命令通过 `uai.command.v1` 发送并返回 `Result`。命名方法、`Client.execute()` 和 CLI 共用同一套客户端、协议与传输实现。SDK 还可在本地保存定位结果和编辑 HJSON。保存草稿只改变文件，UE 的字段语义、引用校验、写入、保存与读回由插件负责。

常规编辑用 `asset.open`、`asset.find` 与 `asset.apply`。已有完整结构化工作区的导入导出见 [HJSON 使用范围](HjsonAuthoring_Guide.md)。

`Result.diagnostics` 保留独立于业务 payload 的附加公开诊断，包含源头原因、相关值和可用输入位置；
它不参与业务字段过滤，也不改变 `ok` 或业务终态。没有附加诊断时该属性为空列表。

`/api/uai/command` 是业务命令的唯一 HTTP ingress。ping/status/listener 只负责连接
与服务状态，不拥有业务语义。未出现在正式 manifest 中的命令必须 fail closed。

## Python SDK

在已配置的项目内用 `connect_project()` 连接。需要指定独立配置文件时，可改用 `uai.connect("connection.toml")`。

```python
import uai

with uai.connect_project() as ue:
    result = ue.project.summary()

if not result.ok:
    raise RuntimeError(result.error)
print(result.payload)
```

已知动态命令名时，可在同一 `with` 作用域内把上述调用换成 `result = ue.execute("project.summary", {})`。

生成的命名方法与 `execute()` 指向同一条业务命令。组合工作流可能执行多次查询或等待依赖操作。先判断 `Result`，再按实际读回决定后续操作。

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
2. 新建时在目标目录查询 `want="addable", template=True`，按实际类型和 `select` 选择模板，将完整的 `create` 和 `needs` 指明的输入交给 `asset.open`。此时只生成草稿。模板列表仅含已接入的工厂，可能有多项。只有未接入工厂命中时，返回空列表和 `pending`，省略 `template` 可浏览完整菜单。
3. 编辑返回的 `draft` 目录中的业务文件，调用 `asset.apply(drafts=[draft])` 保存。`open`、`find` 和 `apply` 都接受草稿绝对目录或相对于当前 UE 项目的 `tmp/uai-drafts/…`，不以编辑器进程的工作目录为基准。原有文件选择范围、草稿归属和基线检查不变。只检查用 `mode="check"`，预览配置可单独选 `scope="preview"`。
4. C++ 领域负责原生构造、通知、保存和读回。冲突或失败按结果中的位置和实际包状态继续。机器基线由服务端维护。

### 定位、填写与结果

- 从资产或草稿根按业务键、名称或 `where.kind` 找已声明的集合。蓝图支持图、成员、组件及各图节点，材质支持节点或实例参数，Niagara 支持发射器、阶段、模块、渲染器及绑定，表按 `row` 找行。查分组属性用 `where={"kind":"field","category":"分组名"}`，可省略类别。关卡从根或 `level.hjson` 按实例名或标签跨分片查找，也可用 `where={"kind":"actor"}` 列举。
- 已声明节点集合的图可用 `where={"kind":"pin"}` 直接查输入、输出引脚。按名称查询未命中对象和字段时也会查这些引脚。取 `at.file`、`at.key` 区分所属图和节点，数组下标保持数字类型。只检索草稿或 UE 对应视图实际列出的通道。未要求布局时新节点可省略坐标，保留已有节点的位置。
- 带搜索词的同名引脚在同一文件的当前结果页内有不同上游来源时，可附 `via`。其中键是同节点上的一个输入，值是它直接相连的上游节点键。只选各项都有单一来源且能区分最多上游的一项。它只是定位线索，不代替完整连线，不保证全局唯一。没有可区分的输入时不附带。
- 名称搜索忽略大小写，也接受空格不同的写法。例如 `GetSplineData` 能找到菜单里的 `Get Spline Data`。图菜单还可按 UE 提供的标题、关键字等搜索。名称相同或仅空格不同的对象可能同时出现。编辑时沿用命中项的地址和原始名称，不把搜索词写成对象键。
- 集合可声明来源资产字段，例如 Niagara 发射器的 `source` 和模块的 `script`。通过来源名、真实类型或节点声明命中时，`source_name` 可提供命中依据，`at.key` 仍指向本地实例。显式子文件和键限定查询范围，任意文本值和引用关系另查。
- 同名项按返回的 `at.file` 和 `at.key` 区分，可直接传命中项继续查。`asset.find` 只给 `root` 查询整个资产，带 `key` 而省略 `file` 时按该资产类型的入口文件定位，`key=[]` 指文件根。可用资产包名或草稿目录，同包有多份草稿时仍需选定目录。查子文件传实际 `file`。默认读已打开的草稿，显式 `source="ue"` 读取当前对象。
- 选用 `want="addable", template=True` 在实际图、引脚、父组件或集合取候选，把 `entry` 合入 `into` 指定的集合。查询不会写入或跨请求预留名字，合并结果时核对键和引用。
- 在同一位置查多个新增候选，用 `asset.find(at=pos, want="addable", where={"names": names})`。非空列表中的每一项是名称，或含 `name` 和 `select` 的对象，选择值使用返回的字符串。默认取模板，不与顶层 `text`、`select` 或其他过滤组合。按原列表顺序每页至多 32 项，续查用同一列表和返回的 `next_page`。
- 每行 `query` 对应原名称。完整名称优先于部分匹配，搜索拼写相同的候选都保留。AI 图模板也可按实际载荷类名或其生成资产名定位。明确命中时沿用单项的 `create` 或 `entry` 与 `into`。有歧义或未找到时读该行的 `choose`、`options`、`miss` 和 `pending`，其他已就绪的行仍可使用。建议项不代替选择，`more` 表示还可用单项搜索展开。位置无效或候选来源出错仍按命令错误处理。蓝图节点的同页模板键彼此消歧，详见[节点模板与引脚](active/t11_blueprint_node.md)。
- 空列表先看 `miss.reason`。需要选择所属对象时，取 `choices[].at` 直接查候选，或在 `choices[].find_owner_at` 查已有对象后把选中的命中传给 `addable`。范围过窄可用 `wider_at`，页码超出时看 `last_page`，分类或类型过滤可核对 `seen_kinds`。缺少查询能力、`pending` 或 `unexamined` 表示还没有该范围的结论。
- 首次保存蓝图前可从根、`members` 或 `graphs` 查 `want="addable", template=true`。变量写 `kind`，新图采用候选提供的 `document`。函数入口由 UE 创建，首个执行输入的 `from` 引用该函数键及 `then` 引脚。在新图的节点集合和父组件处分别查询候选。成员、组件、节点和连线可同次提交。声明有误时仍可查声明规则，实际提交会按文件和键报告错误。
- UE 5.9 中，未绑定引脚的蓝图节点模板查找可识别省略空格的原生显示名。能确认唯一的静态函数库动作时只构造匹配项，返回的候选和 HJSON 仍用原生公开名称。存在命名冲突、额外选择条件或上下文依赖时沿用原生查找和消歧。宽泛浏览、按引脚查找和按已有候选提交的语义保持不变。
- 材质图新增表达式时，模板查询能识别唯一对应的无空格节点键，返回值保留 UE 菜单名。将 `entry` 写入草稿，即可[查新节点的属性和引脚](active/t17_material_domain.md#new-expression-drafts)，属性、节点和接线可一次提交。同图复制可将已导出的完整节点放到新键下。
- 蓝图组件、控件及其槽位、动画图节点、PCG、Sound Cue、关卡 Actor 及组件都可以在新增时直接写 `properties.<组>.<字段>.value`。变形器图节点沿用 `settings.<组>.<字段>.value`，动画图中已暴露的引脚走 `inputs`。保存模板到草稿后查成员 `rules`，用 `rule.fields` 定位组，再按需查组或字段。`prototype=class_defaults` 表示以类默认值叠加草稿，实例化和保存仍会触发原生回调。
- 保留模板里的候选选择，包括 MetaSound 的声道版本 `candidate.select`。Niagara 渲染器可在新增时直接写 `bindings.<绑定名>.from`，按 `rule.bindings` 选择参数。向已有阶段加入模块后，可在提交前查询其 `inputs`，带 `preview` 的结果来自临时副本。提交后用 `source="ue"` 核对生效值和来源，与脚本默认值相同的常量可能没有独立的本地覆盖。
- 对实际字段查 `want="rules"`，用 `source="draft"` 看拟编辑值，`source="ue"` 读当前对象。类型、枚举、容器元素、对象类、界面提示和硬边界按原生声明及当前实例取得。界面提示不构成硬边界。`condition` 和 `depends_on` 说明条件与控制值，`enabled` 和 `editable` 的含义分别是当前是否启用、草稿是否可写。按意图在同一批次提交开关和受控值，UAI 按依赖重新查询。对 Niagara 还要区分栈内覆盖、启用、绑定和继承。
- `asset.apply` 先看 `status`、`issues` 和 `warnings`。出错时按 `at`、行列和原生校验提供的 `expected`、`actual`、`choices`、`fix` 修改草稿。大值可能只返回类型。保留用户选择，不自动改写或放宽校验。
- 省略字段沿用创建后的实际默认值或已有值。要关掉开关、清零、清空文本或解除可空引用，按类型写 `false`、`0`、`""` 或 `null`。新建或复制反射资产时，如果 UE 在正式发布时重置了预览中已满足的显式属性，UAI 对这些属性重新应用原填写值并核对。未指定的属性保留 UE 的初始化和联动结果。
- 按包核对 `readback[]` 的 `state`。有实际编辑时，`edits` 是有效修改项数，`observed` 最多列出三个从提交后原生读回中确认的地址，含短值、类型或确认缺失的 `absent`。缺项或仅有类型时按需单查。条件字段看 `effects`，`expected` 是预期，`saved` 是已存值。即使已存，`enabled=false` 时仍可能由上游决定，核对 `effective_source`。
- 这些地址涉及已有图时，`graphs[文件名]` 可提供原生读回的 `nodes`、`links` 和 `same_ids`。前两项统计节点及输入端连线。最后一项对照草稿打开基线和保存后的整张图，只有全部节点的键与唯一有效 GUID 一一对应且未改变时为 true。未绑定、重复、无效标识或缺乏基线时不推断，字段缺失不代表通过。连线端点及业务值另行核对。
- 重开旧稿时只合并有依据的作者差量。字段移除、类型、条件、来源、单位改变且无法安全合并时，保留意图并按具体定位处理。显式选择解决冲突时以本次 `current` 为准，原生值又改变则重新确认。预览配置独立应用，截图不提交草稿。
- 批量排查新增与修改是否一致时，在隔离的同版本工程从 `addable` 枚举候选，对照空白实例和指定值实例。分别在新增时写入、保存后改回另一值，核对每次从 UE 读出的类型和值。重点选与模板相同、与工厂默认值不同以及零、关、空值。分开统计未指定字段的联动、有效值和独立覆盖。保存后移开隔离副本的草稿并重启编辑器，按重新导出的真实成员和连接关系核对，避免由旧稿、临时别名或同名节点造成误判。

### 保存后的编译状态

对实际写入的蓝图、Control Rig、材质及 Niagara，按 `readback[].asset` 匹配包，读取 `result.compile_status`。在同批写入结束时解析资产并读取原生状态，不额外发起编译。只检查、未改动、仅预览及缺少读回字段都不能据此判断编译成功。部分保存时按已写入的包分别核对。独立的 `niagara.compile_refresh_settle` 在结果根返回同名字段。

| 状态 | 含义 |
| --- | --- |
| `up_to_date` / `up_to_date_with_warnings` | 受检范围已通过 / 通过但有警告 |
| `pending` / `being_created` / `stale` / `dirty` | 仍在处理或当前状态未更新 |
| `error` / `unknown` / `unavailable` | 原生错误、状态未知或没有可读取的资源 |
| `inherited` / `not_applicable` | 材质实例借用父级资源，或定义本身不持有独立的编译结果 |

材质只检查当前活跃平台的资源。Niagara 系统的 `compile_scripts` 是受检脚本数，包含系统及启用发射器的可编译脚本。独立发射器在临时系统中的编译不能证明各使用方已经更新。需要原生错误、警告与观察范围时查 `content_graph.diagnostics`。

### 原生对象与版本

5.9 的 Control Rig 由实际工厂及对象类型区分旧蓝图、独立运行资产和编辑对象。StateTree 函数使用候选给出的输出名和绑定位置，SmartObject 按根或槽位提供不同模板。复制既有 Niagara 模板并完成编译使用 `niagara.asset.duplicate`。查询独立的原生图结构、属性存在状态或引脚接口使用 `content_graph.compound` 的 `section/options`，返回按节分组的条目。查询已加载对象或可加载资产来源时向 `reference.origin_resolve` 提供 `target.source="ue_object"` 和 `target.full_name`。字段选择和状态层见 [ContentGraph 查询合同](active/t06_non_hjson_query_migration.md)，引擎支持范围见[原生模块说明](../EnginePatches/README.md)。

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
