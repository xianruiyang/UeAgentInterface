[English](README.md) · **简体中文**

# <img src="https://raw.githubusercontent.com/xianruiyang/UeAgentInterfacePak/main/docs/images/uai-mark.svg" alt="" width="42" height="42" align="middle"> UAI · Unreal Engine 的 HJSON 编辑插件

UAI 把蓝图、材质、Niagara 特效和关卡中可编辑的内容分成多份本地 HJSON 文件。模型能用同一套操作定位和编辑不同类型的资产。插件负责查询 UE 当前允许的操作、检查填写的值，并通过 UE 原生接口保存和读回结果。

**[安装到 UE 5.9.0](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/INSTALL.zh-CN.md)** · [完整源码包](https://github.com/xianruiyang/UeAgentInterfacePak/releases/download/v2026.12.31/UAI-UE5.9.0-Win64-Source.zip) · [Python SDK 0.10.0](https://github.com/xianruiyang/UeAgentInterfaceCMD/blob/main/README.zh-CN.md)

## 与 UE 5.9 官方 MCP 相比，UAI 省了多少 Token？

每题使用新代理和独立工程时，UAI 合计少用 **32.24%** 的 Token。同一代理在同一工程连续完成八题时，合计少用 **35.64%**。

[![UAI 与 UE 5.9 官方 MCP 逐题 Token 用量，含缓存输入。独立八题少用 32.24%，连续八题少用 35.64%。](https://raw.githubusercontent.com/xianruiyang/UeAgentInterfacePak/main/docs/benchmarks/tokens.zh-CN.svg)](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/README.zh-CN.md#costs)

**[逐题节省比例、素材与成品 →](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/README.zh-CN.md#tasks)** · [查看大图](https://raw.githubusercontent.com/xianruiyang/UeAgentInterfacePak/main/docs/benchmarks/tokens.zh-CN.svg) · [测试方法](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/README.zh-CN.md#method) · [免责声明](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/README.zh-CN.md#disclaimer) · [作品展示](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/README.zh-CN.md#showcase)

[双开门](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/prompts/01-door.zh-CN.md) · [太极材质](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/prompts/02-material.zh-CN.md) · [技能树](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/prompts/03-ui.zh-CN.md) · [Niagara](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/prompts/04-niagara.zh-CN.md) · [PCG](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/prompts/05-pcg.zh-CN.md) · [骑士连击](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/prompts/06-knight.zh-CN.md) · [关卡白盒](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/prompts/07-whitebox.zh-CN.md) · [远程敌人](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/prompts/08-enemy.zh-CN.md)

## 一份草稿如何回到 UE

- 用 `asset.open` 打开资产。草稿留在本地，模型可以只读需要改的文件。
- 用 `asset.find` 定位已有条目，或查询当前位置能添加的节点和组件。编辑时沿用查询返回的标识，遇到陌生字段再查填写规则。
- 多处改动可以一起交给 `asset.apply`。传入 `mode="check"` 可以先校验草稿。正式应用后按回执核对保存值，再查看实际效果。

本仓库提供编辑器插件 **0.9.0**，还支持关卡建模、骨骼动画制作和预览采集。

## 在 UE 里检查成品

可以从玩家视角在后台试玩关卡，按需采集 HUD 和游戏声。调试时可切换到场景已有摄像机，或对指定属性连续采样。制作骨骼动画时，在 HJSON 里描述作用点的轨迹和发力节奏，插件在关节限位内解算骨链。

[看裂谷学院试玩](https://github.com/xianruiyang/UeAgentInterfacePak/blob/v2026.12.31/README.zh-CN.md#playtesting) · [看骨骼动画](https://github.com/xianruiyang/UeAgentInterfacePak/blob/v2026.12.31/README.zh-CN.md#animation) · [v2026.12.31 更新说明](https://github.com/xianruiyang/UeAgentInterfacePak/blob/v2026.12.31/docs/releases/2026-12-31.zh-CN.md)

## 编译前

主线面向 **Windows UE 5.9.0**。原版引擎即可编译并加载插件。使用特定功能时，请按[补丁说明](EnginePatches/README.zh-CN.md)判断是否需要调整引擎。

## 添加到项目

1. 关闭编辑器，把本仓库放在 `<项目>/Plugins/UeAgentInterface`。确认该目录直接包含 `UeAgentInterface.uplugin`，并保留 `Content` 中的材质和 `Resources` 中的指令清单。
2. 在项目的 `Config/DefaultUeAgentInterface.ini` 中配置以下内容。如果其他项目占用了 17777，请改用空闲端口。

```ini
[/Script/UeAgentInterface.UeAgentInterfaceSettings]
Port=17777
```

3. 在 Win64 下编译项目的 **Development Editor** 目标。纯内容项目和 C++ 项目的命令见[安装说明](https://github.com/xianruiyang/UeAgentInterfacePak/blob/v2026.12.31/docs/INSTALL.zh-CN.md)。
4. 打开项目，选择 **窗口 → UeAgentInterface → Start UeAgentInterface Server**。安装配套 SDK 后，在项目目录运行 `ueagentinterfacecmd exec project.summary`。

服务只接受本机连接。启动时会生成认证凭据，请勿公开生成的本地配置。

[引擎补丁](EnginePatches/README.zh-CN.md) · [指令清单](Resources/UaiCommandManifest.json) · [许可证](LICENSE)
