**English** · [简体中文](README.zh-CN.md)

# Engine patches for UE 5.9.0

[Plugin setup](../README.md) · [UE 5.6.1 patch guide](https://github.com/xianruiyang/UeAgentInterface/blob/ue5.6/EnginePatches/README.md)

**Start with stock Windows UE 5.9.0** (CL 61469031). Building and loading UAI does not require an engine patch. Use the table when you depend on one of these specific engine behaviors. Engine changes affect every project using that installation.

## Which patch applies?

| Feature | What the patch changes | Rebuild |
| --- | --- | --- |
| [BSP placement](UE5.9/bsp-builder-class-identity.patch) | Exposes the brush builder class on the native placement entry so a script can create the correct brush. Check saved brush polygons and CSG. | BspMode in GeometryMode |
| [Paper2D atlas changes](UE5.6/paper-sprite-atlas-notification.patch) | Prevents recursive atlas generation during sprite notifications and reloads. Check regrouping and the old atlas. This particular patch is shared with 5.6. | Paper2D and Paper2DEditor together |
| [Niagara script compilation](UE5.9/niagara-script-sync-copy-release.patch) | Releases synchronous compile copies, including on a cache hit. Asynchronous jobs keep their own cleanup. | Niagara |
| [PCG Landscape splines](UE5.9/pcg-landscape-terminal-sample.patch) | Preserves interpolation at the last sample. UE 5.9 already handles spline mesh tangent conversion. | PCG |
| [Late Blueprint errors in PIE](UE5.9/pie-blueprint-compile-error-handler.patch) | Provides a per-request error callback when another tool triggers a compile during interactive PIE startup. Stock UE may show a dialog for these late errors. | UnrealEd, then UAI |

UE 5.9 handles edit conditions, widget and audio candidates, redirectors, render targets and Enhanced Input through its own APIs or plugin-side logic. Leave the rest of the 5.6 patches out of a 5.9 build.

## Apply one change

1. Use a separate, rebuildable engine. Verify `Engine/Build/Build.version`. Close editors using it and preserve the affected source files, DLLs, symbols, import libraries and module manifests.
2. From this `EnginePatches` directory, run the commands below for the feature you need. The example selects BSP.

```powershell
$UE = 'D:\Epic Games\UE_5.9'
$Patch = (Resolve-Path .\UE5.9\bsp-builder-class-identity.patch).Path
git -C $UE apply --check $Patch
if ($LASTEXITCODE -eq 0) { git -C $UE apply $Patch }
```

3. Inspect the result and rebuild the affected editor modules. For a configured source engine, a normal Editor build is sufficient.

```powershell
& "$UE\Engine\Build\BatchFiles\Build.bat" UnrealEditor Win64 Development -WaitMutex
```

4. Rebuild UAI if an engine interface changed. Open the project with the same engine and check the behavior in the table. A successful `apply --check` verifies the patch context only. In particular, the optional PIE callback has not been validated in a patched interactive editor in this release.

A normal project build against a precompiled installation skips engine modules. Use a source build if the installed toolchain cannot rebuild the required module.

## Undo a patch

Close the editor. Check `git -C $UE apply -R --check $Patch` before running `git -C $UE apply -R $Patch`. Rebuild the same modules and any dependent plugin, or restore the matching sources and binaries together.
