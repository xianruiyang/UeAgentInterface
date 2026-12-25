**English** · [简体中文](README.zh-CN.md)

# Engine patches for UE 5.6.1

[UE 5.6.1 installation](https://github.com/xianruiyang/UeAgentInterfacePak/blob/ue5.6/docs/INSTALL.md) · [UE 5.9 guide](https://github.com/xianruiyang/UeAgentInterface/blob/v2026.12.25/EnginePatches/README.md)

**UAI 0.5.0 needs three engine patches.** The baseline is Windows UE 5.6.1, CL 44394996. The plugin uses additional exported symbols. Updating the headers alone leaves the module binaries without those exports.

## Required for building UAI

| Patch | Purpose | Modules to rebuild |
| --- | --- | --- |
| [Edit conditions](UE5.6/property-editor-edit-condition-controls.patch) | Makes the native boolean edit toggle discoverable. | PropertyEditor |
| [Editor candidates](UE5.6/editor-candidate-catalog-context.patch) | Queries the widget palette, Sound Cue nodes and MetaSound classes in context. | UMGEditor, AudioEditor and MetasoundEditor |
| [PIE compilation errors](UE5.6/pie-blueprint-compile-error-handler.patch) | Allows UAI to cancel the affected play request after a Blueprint compile failure. | UnrealEd |

## Apply and build

Use a separate UE source build if possible. Check `Engine/Build/Build.version`, close all editors using this engine and back up the affected sources, DLLs, symbols, import libraries and module manifests. Changes apply to every project using that installation.

Run the following from the plugin's `EnginePatches` directory. Change the engine path first.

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

Check the result of the apply command. Rebuild the editor, including the five modules above, then [build the project plugin](https://github.com/xianruiyang/UeAgentInterfacePak/blob/ue5.6/docs/INSTALL.md). For a configured source engine the editor build is:

```powershell
& "$UE\Engine\Build\BatchFiles\Build.bat" UnrealEditor Win64 Development -WaitMutex
```

If the check fails, inspect existing changes and confirm the engine revision. To reverse the changes on a clean source tree, run `git -C $UE apply -R --check $Files` before `git -C $UE apply -R $Files`. Rebuild all affected modules together or restore the matching files from backup.

## Additional fixes by feature

| Feature | When to apply | Rebuild |
| --- | --- | --- |
| [BSP](UE5.6/bsp-placeable-builder-identity.patch) | Create brushes from the placement catalog using their native builder class. | BspMode |
| [Enhanced Input](UE5.6/enhanced-input-reload-notifications.patch) | Keep pending input pin refreshes across package reloads. | InputBlueprintNodes |
| [Niagara](UE5.6/niagara-request-compile-release.patch) | Release synchronous script compilation copies. | Niagara |
| [Paper2D](UE5.6/paper-sprite-atlas-notification.patch) | Avoid recursive sprite and atlas notifications. | Paper2D and Paper2DEditor |
| [PCG](UE5.6/pcg-spline-mesh-world-tangents.patch) | Correct tangents on rotated or scaled spline meshes. Remove duplicate graph conversions. | PCG |
| [Render targets](UE5.6/render-target-remove-modal.patch) | Edit large targets without the 2048 confirmation dialog. | Engine |
| [Redirectors](UE5.6/asset-tools-unattended-redirector-report.patch) | Report unattended redirector cleanup results. | AssetTools |

## Precompiled installations

An ordinary project build skips precompiled engine modules. Rebuild engine modules in a source engine or use a dedicated, recoverable build environment. For a built-in plugin, a toolchain supporting foreign-plugin builds can select its descriptor and module. For example, append these arguments to the editor build for MetaSound.

```text
-Plugin <UE>/Engine/Plugins/Runtime/Metasound/Metasound.uplugin -Module MetasoundEditor -NoUBTMakefiles
```

The [original 5.6.1 module notes in Chinese](https://github.com/xianruiyang/UeAgentInterface/blob/v2026.12.23/EnginePatches/README.md) retain the installed-build procedure and rollback details. Preserve the engine's build rules, installation marker and rule assemblies. Restore any temporary build settings after compilation. Confirm the new modules load and the feature works in the target project.
