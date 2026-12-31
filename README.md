**English** · [简体中文](README.zh-CN.md)

# <img src="https://raw.githubusercontent.com/xianruiyang/UeAgentInterfacePak/main/docs/images/uai-mark.svg" alt="" width="42" height="42" align="middle"> UAI · HJSON editing for Unreal Engine

UAI organizes editable parts of Blueprints, materials, Niagara effects and levels into local HJSON files. An AI agent uses the same operations across asset types. The plugin queries Unreal for available actions, validates the edits and uses native editor APIs to save and read back the result.

**[Install on UE 5.9.0](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/INSTALL.md)** · [Complete source package](https://github.com/xianruiyang/UeAgentInterfacePak/releases/download/v2026.12.31/UAI-UE5.9.0-Win64-Source.zip) · [Python SDK 0.10.0](https://github.com/xianruiyang/UeAgentInterfaceCMD/blob/main/README.md)

## Token savings vs. the official UE 5.9 MCP

UAI used **32.24% fewer tokens** with a fresh agent and project for each task and **35.64% fewer** when one agent completed all eight in sequence.

[![Token counts for UAI and the official UE 5.9 MCP by task, including cached input. UAI used 32.24% fewer tokens across independent tasks and 35.64% fewer in sequence.](https://raw.githubusercontent.com/xianruiyang/UeAgentInterfacePak/main/docs/benchmarks/tokens.svg)](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/README.md#costs)

**[Savings and demos by task →](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/README.md#tasks)** · [Full-size chart](https://raw.githubusercontent.com/xianruiyang/UeAgentInterfacePak/main/docs/benchmarks/tokens.svg) · [Method](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/README.md#method) · [Disclaimer](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/README.md#disclaimer) · [Showcase](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/README.md#showcase)

[Doors](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/prompts/01-door.md) · [Material](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/prompts/02-material.md) · [UI](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/prompts/03-ui.md) · [Niagara](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/prompts/04-niagara.md) · [PCG](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/prompts/05-pcg.md) · [Combat](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/prompts/06-knight.md) · [Blockout](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/prompts/07-whitebox.md) · [Enemy AI](https://github.com/xianruiyang/UeAgentInterfacePak/blob/main/docs/benchmarks/prompts/08-enemy.md)

## From draft to saved asset

- Open the asset with `asset.open`. The draft stays on disk, so the agent can read just the files it needs.
- Use `asset.find` to locate entries or discover nodes and components available in context. Reuse the returned identifiers and look up field rules as needed.
- Submit related edits together with `asset.apply`. Set `mode="check"` for a validation pass. After applying, check the saved values and inspect the result in the editor.

This repository contains **editor plugin 0.9.0**. It also supports level modeling, skeletal animation authoring and preview capture.

## Test the result in Unreal

Start a background Play in Editor (PIE) session to try the level from the player’s viewpoint. Capture the HUD and game audio on demand, switch to an existing camera, or sample specific properties to debug a problem. For skeletal motion, author target paths and timing in HJSON and let the plugin solve the joint chains within their limits.

[Watch the playtest](https://github.com/xianruiyang/UeAgentInterfacePak/blob/v2026.12.31/README.md#playtesting) · [Skeletal animation examples](https://github.com/xianruiyang/UeAgentInterfacePak/blob/v2026.12.31/README.md#animation) · [What changed in v2026.12.31](https://github.com/xianruiyang/UeAgentInterfacePak/blob/v2026.12.31/docs/releases/2026-12-31.md)

## Before you build

The main branch targets **Windows UE 5.9.0**. A stock engine can build and load this plugin. The [patch guide](EnginePatches/README.md) lists optional engine changes for specific features.

## Add the plugin to a project

1. Close the editor. Place this repository at `<Project>/Plugins/UeAgentInterface`. Check that `UeAgentInterface.uplugin` is directly inside that folder. Include the materials in `Content` and the command manifest in `Resources`.
2. Add the following section to `<Project>/Config/DefaultUeAgentInterface.ini`. Pick an unused port if another project already uses 17777.

```ini
[/Script/UeAgentInterface.UeAgentInterfaceSettings]
Port=17777
```

3. Build the project's **Development Editor** target for Win64. The [installation guide](https://github.com/xianruiyang/UeAgentInterfacePak/blob/v2026.12.31/docs/INSTALL.md) includes commands for C++ and content-only projects.
4. Open the project and choose **Window → UeAgentInterface → Start UeAgentInterface Server**. With the matching SDK installed, run `ueagentinterfacecmd exec project.summary` in the project directory.

The editor accepts local connections only. It creates the authentication token on startup. Keep generated settings private.

[Engine patches](EnginePatches/README.md) · [Command manifest](Resources/UaiCommandManifest.json) · [License](LICENSE)
