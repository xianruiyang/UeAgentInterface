[English](README.md) · **简体中文**

# UE 5.9.0 引擎补丁

[插件安装](../README.zh-CN.md) · [UE 5.6.1 补丁说明](https://github.com/xianruiyang/UeAgentInterface/blob/ue5.6/EnginePatches/README.zh-CN.md)

**先用原版 Windows UE 5.9.0**（CL 61469031）编译并加载 UAI。只有需要下表中的特定行为时才应用对应补丁。修改引擎会影响使用该安装的所有项目。

## 如何选择补丁

| 功能 | 补丁解决的问题 | 重编模块 |
| --- | --- | --- |
| [BSP 放置](UE5.9/bsp-builder-class-identity.patch) | 在原生放置项上提供刷体构建器的类信息，以便脚本创建正确的刷体。检查保存后的多边形和 CSG。 | GeometryMode 中的 BspMode |
| [Paper2D 图集](UE5.6/paper-sprite-atlas-notification.patch) | 避免精灵通知及重新加载时递归生成图集。检查换组和旧图集。这一份补丁与 5.6 共用。 | 同时重编 Paper2D 和 Paper2DEditor |
| [Niagara 脚本编译](UE5.9/niagara-script-sync-copy-release.patch) | 回收同步编译副本，包括命中缓存的情况。异步任务继续自行清理。 | Niagara |
| [PCG 地形样条](UE5.9/pcg-landscape-terminal-sample.patch) | 保留终点采样的插值系数。5.9 已处理样条网格切线变换。 | PCG |
| [PIE 启动后期的蓝图错误](UE5.9/pie-blueprint-compile-error-handler.patch) | 交互式启动 PIE 时，第三方在启动阶段触发的编译错误可按请求处理。原版引擎在这种情况下可能弹窗。 | 先 UnrealEd，再 UAI |

编辑条件、控件与音频候选、重定向器、渲染目标和增强输入已通过 5.9 接口或插件内部逻辑处理。其余 5.6 补丁无需带到 5.9。

## 按需部署

1. 选用可以重编的独立引擎，核对 `Engine/Build/Build.version`。关闭所有使用它的编辑器，备份涉及的源文件、模块 DLL、符号、导入库及模块清单。
2. 在当前 `EnginePatches` 目录执行检查和应用命令。下面以 BSP 为例。

```powershell
$UE = 'D:\Epic Games\UE_5.9'
$Patch = (Resolve-Path .\UE5.9\bsp-builder-class-identity.patch).Path
git -C $UE apply --check $Patch
if ($LASTEXITCODE -eq 0) { git -C $UE apply $Patch }
```

3. 确认补丁已应用，再重编表中的模块。已配置好的源码引擎可直接构建 Editor。

```powershell
& "$UE\Engine\Build\BatchFiles\Build.bat" UnrealEditor Win64 Development -WaitMutex
```

4. 如果引擎接口有变化，重编 UAI。用同一引擎启动项目，复查表中行为。`apply --check` 只能证明补丁上下文匹配。本次发布没有在打过补丁的交互式编辑器中验证可选的 PIE 回调。

安装版引擎的普通项目构建会跳过预编译的引擎模块。如果当前工具链无法重编所需模块，请选用源码引擎。

## 撤回补丁

关闭编辑器。先执行 `git -C $UE apply -R --check $Patch`，确认可撤回后再执行 `git -C $UE apply -R $Patch`。重编相同模块和依赖它们的插件，或成套恢复原有源码与二进制。
