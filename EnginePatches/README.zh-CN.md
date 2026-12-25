[English](README.md) · **简体中文**

# UE 5.6.1 引擎补丁

[UE 5.6.1 安装说明](https://github.com/xianruiyang/UeAgentInterfacePak/blob/ue5.6/docs/INSTALL.zh-CN.md) · [UE 5.9 补丁说明](https://github.com/xianruiyang/UeAgentInterface/blob/v2026.12.25/EnginePatches/README.zh-CN.md)

**UAI 0.5.0 依赖三份引擎补丁。** 对应 Windows UE 5.6.1，CL 44394996。插件会调用这些补丁提供的导出接口。只更新头文件会导致模块二进制仍缺少对应符号。

## 编译 UAI 所需的补丁

| 补丁 | 用途 | 需要重编的模块 |
| --- | --- | --- |
| [属性编辑条件](UE5.6/property-editor-edit-condition-controls.patch) | 查询原生布尔编辑开关。 | PropertyEditor |
| [编辑器候选](UE5.6/editor-candidate-catalog-context.patch) | 根据实际上下文查询控件、Sound Cue 节点和 MetaSound 类。 | UMGEditor、AudioEditor 和 MetasoundEditor |
| [PIE 编译错误](UE5.6/pie-blueprint-compile-error-handler.patch) | 蓝图编译失败后，允许 UAI 取消对应的运行请求。 | UnrealEd |

## 应用与编译

建议使用独立源码引擎。核对 `Engine/Build/Build.version`，关闭所有使用该引擎的编辑器。备份涉及的源文件、DLL、符号、导入库及模块清单。修改会影响共用该引擎的所有项目。

在插件的 `EnginePatches` 目录执行以下命令，先替换引擎路径。

```powershell
$UE = 'D:\Epic Games\UE_5.6'
$Required = @(
    'property-editor-edit-condition-controls.patch'
    'editor-candidate-catalog-context.patch'
    'pie-blueprint-compile-error-handler.patch'
)
$Files = $Required | ForEach-Object { (Resolve-Path ".\UE5.6\$_").Path }
git -C $UE apply --check $Files
if ($LASTEXITCODE -eq 0) { git -C $UE apply $Files }
```

检查应用结果。先重编包含上述五个模块的编辑器，再[编译项目插件](https://github.com/xianruiyang/UeAgentInterfacePak/blob/ue5.6/docs/INSTALL.zh-CN.md)。已配置好的源码引擎可使用以下命令。

```powershell
& "$UE\Engine\Build\BatchFiles\Build.bat" UnrealEditor Win64 Development -WaitMutex
```

检查失败时，先核对已有改动及引擎版本。需要在干净的源码树上撤回时，先执行 `git -C $UE apply -R --check $Files`，再执行 `git -C $UE apply -R $Files`。随后重编所有受影响模块，或从备份中成套恢复。

## 按功能选择的补丁

| 功能 | 使用场景 | 重编模块 |
| --- | --- | --- |
| [BSP](UE5.6/bsp-placeable-builder-identity.patch) | 从放置目录按原生构建器类型创建刷体。 | BspMode |
| [增强输入](UE5.6/enhanced-input-reload-notifications.patch) | 包重载后继续刷新输入节点的引脚。 | InputBlueprintNodes |
| [Niagara](UE5.6/niagara-request-compile-release.patch) | 回收同步脚本编译副本。 | Niagara |
| [Paper2D](UE5.6/paper-sprite-atlas-notification.patch) | 避免精灵和图集的递归通知。 | Paper2D 和 Paper2DEditor |
| [PCG](UE5.6/pcg-spline-mesh-world-tangents.patch) | 修复样条旋转或缩放后的切线。移除图中重复的坐标转换。 | PCG |
| [渲染目标](UE5.6/render-target-remove-modal.patch) | 编辑大尺寸目标时避开 2048 确认框。 | Engine |
| [重定向器](UE5.6/asset-tools-unattended-redirector-report.patch) | 返回无人值守清理重定向器的结果。 | AssetTools |

## 已预编译的引擎

普通项目构建会跳过预编译引擎模块。请使用源码引擎或独立且可恢复的构建环境。对于内置插件，支持外部插件编译的工具链可以单独指定描述文件与模块。例如重编 MetaSound 时，可在编辑器构建命令中加上以下参数。

```text
-Plugin <UE>/Engine/Plugins/Runtime/Metasound/Metasound.uplugin -Module MetasoundEditor -NoUBTMakefiles
```

[原版 5.6.1 模块编译说明](https://github.com/xianruiyang/UeAgentInterface/blob/v2026.12.23/EnginePatches/README.md)保留了安装版引擎的处理与恢复细节。保留引擎构建规则、安装标记和规则程序集。完成后恢复临时设置，确认模块确实加载并在目标项目中验证相应功能。
