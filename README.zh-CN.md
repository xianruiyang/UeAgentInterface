[English](README.md) · **简体中文**

# UeAgentInterface · Unreal 编辑器插件 0.8.0

UAI 让 Python 脚本或 AI 助手操作正在运行的编辑器。插件从 UE 查询对象，导出可编辑的 HJSON 草稿，校验后通过 UE 应用更改。也支持关卡建模、骨骼动画制作和预览采集。

**[安装到 UE 5.9.0](https://github.com/xianruiyang/UeAgentInterfacePak/blob/v2026.12.29/docs/INSTALL.zh-CN.md)** · [完整源码包](https://github.com/xianruiyang/UeAgentInterfacePak/releases/download/v2026.12.29/UAI-UE5.9.0-Win64-Source.zip) · [Python SDK 0.9.0](https://github.com/xianruiyang/UeAgentInterfaceCMD/blob/v2026.12.29/README.zh-CN.md)

可用 UE 菜单名或省略空格的写法查询候选，在同一份 HJSON 草稿里编辑，再读回保存结果。 [八题实测与成品](https://github.com/xianruiyang/UeAgentInterfacePak/blob/v2026.12.29/docs/benchmarks/README.zh-CN.md)

## 编译前

主线面向 **Windows UE 5.9.0**。原版引擎即可编译并加载插件。使用特定功能时，请按[补丁说明](EnginePatches/README.zh-CN.md)判断是否需要调整引擎。

## 添加到项目

1. 关闭编辑器，把本仓库放在 `<项目>/Plugins/UeAgentInterface`。确认该目录直接包含 `UeAgentInterface.uplugin`，并保留 `Content` 中的材质和 `Resources` 中的指令清单。
2. 在项目的 `Config/DefaultUeAgentInterface.ini` 中配置以下内容。如果其他项目占用了 17777，请改用空闲端口。

```ini
[/Script/UeAgentInterface.UeAgentInterfaceSettings]
Port=17777
```

3. 在 Win64 下编译项目的 **Development Editor** 目标。纯内容项目和 C++ 项目的命令见[安装说明](https://github.com/xianruiyang/UeAgentInterfacePak/blob/v2026.12.29/docs/INSTALL.zh-CN.md)。
4. 打开项目，选择 **窗口 → UeAgentInterface → Start UeAgentInterface Server**。安装配套 SDK 后，在项目目录运行 `ueagentinterfacecmd exec project.summary`。

服务只接受本机连接。启动时会生成认证凭据，请勿公开生成的本地配置。

[引擎补丁](EnginePatches/README.zh-CN.md) · [指令清单](Resources/UaiCommandManifest.json) · [许可证](LICENSE)
