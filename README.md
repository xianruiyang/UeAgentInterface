**English** · [简体中文](README.zh-CN.md)

# UeAgentInterface · Unreal Editor plugin 0.7.0

UAI lets a Python script or AI assistant work with a running editor. The plugin queries Unreal objects, exports editable HJSON drafts and applies validated changes through Unreal. You can also build level geometry, author skeletal animation and capture previews.

**[Install on UE 5.9.0](https://github.com/xianruiyang/UeAgentInterfacePak/blob/v2026.12.28/docs/INSTALL.md)** · [Complete source package](https://github.com/xianruiyang/UeAgentInterfacePak/releases/download/v2026.12.28/UAI-UE5.9.0-Win64-Source.zip) · [Python SDK 0.8.0](https://github.com/xianruiyang/UeAgentInterfaceCMD/blob/v2026.12.28/README.md) · [Other versions](https://github.com/xianruiyang/UeAgentInterfacePak/blob/v2026.12.28/docs/UPGRADING.md)

This update groups candidate lookups and improves Blueprint submissions, explicit property writes and capture. [See the eight-task token benchmark](https://github.com/xianruiyang/UeAgentInterfacePak/blob/v2026.12.28/docs/benchmarks/2026-12-28.md)

## Before you build

The main branch targets **Windows UE 5.9.0**. A stock engine can build and load this plugin. The [patch guide](EnginePatches/README.md) lists optional engine changes for specific features.

## Add the plugin to a project

1. Close the editor. Place this repository at `<Project>/Plugins/UeAgentInterface`. Check that `UeAgentInterface.uplugin` is directly inside that folder. Include the materials in `Content` and the command manifest in `Resources`.
2. Add the following section to `<Project>/Config/DefaultUeAgentInterface.ini`. Pick an unused port if another project already uses 17777.

```ini
[/Script/UeAgentInterface.UeAgentInterfaceSettings]
Port=17777
```

3. Build the project's **Development Editor** target for Win64. The [installation guide](https://github.com/xianruiyang/UeAgentInterfacePak/blob/v2026.12.28/docs/INSTALL.md) includes commands for C++ and content-only projects.
4. Open the project and choose **Window → UeAgentInterface → Start UeAgentInterface Server**. With the matching SDK installed, run `ueagentinterfacecmd exec project.summary` in the project directory.

The editor accepts local connections only. It creates the authentication token on startup. Keep generated settings private.

[Engine patches](EnginePatches/README.md) · [Command manifest](Resources/UaiCommandManifest.json) · [License](LICENSE)
