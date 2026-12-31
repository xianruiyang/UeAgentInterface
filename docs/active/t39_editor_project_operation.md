# T39 EditorProject Operation Authority

The `editor-project-operation` contribution owns exactly the seven
`editor_project.*.update` identities assigned to its domain. Five remain active:
config-section, device-profile, platform-config, project-settings and scalability-group
updates. Localization-target and StringTable updates are centrally dormant because
their registered HJSON profiles are now the normal authoring surface. Every
frozen contract reports `editor-project-operation-owner`; no namespace or
catch-all fallback adds commands.

The exact handlers require `uai:operate`, add only the private
`uai:editor-project:write` mechanics scope and forward one request to the common
OperationService. The EditorProject simple-effect adapter remains the sole owner
of the native config, settings, localization and StringTable mechanics. It is an
internal dependency, not a second public route, registry, handler, contract,
test or documentation authority.

The common lifecycle performs schema validation, exact target and field
resolution, server-owned current-revision binding, native execution, settle,
persistence, reload, independent readback
and rollback or `state_unknown` handling. A stale revision or invalid typed
change fails before mutation; `state_unknown` is not safe for automatic replay.

## Public SDK and CLI

The generated catalog retains all seven identities. Only the five active
identities belong in the named methods of the default `editor_project`
namespace. Callers import only `uai`, use `uai.connect_project()` for the local project and
call methods such as `client.editor_project.config_section_update(...)`. Open
StringTable assets as HJSON drafts with `client.asset.open`. Submit edits
with `client.asset.apply`. For localization settings and existing full
workspaces, use the [explicit workspace flow](t30_external_localization_import.md).
The old individual update handlers remain compatibility-only. Generic
`client.execute(...)`, exact compatibility dispatch, and `ueagentinterfacecmd exec` reuse the same
generated catalog, Client, Protocol and Transport. No T39-specific Python module
remains authoritative.

The five active update methods accept only the readable `target_ref` and typed
`changes`. The EditorProject target resolver reads the current revision and
freezes it inside the same Operation before planning; later prestate and
prewrite checks still reject an internally changed target. The revision is not
a Python/HJSON/CLI parameter. `reference.catalog_search` is retired and must
not be restored as a second target directory.

For example, a config-section target is read through `config.section`:

```python
query_result = client.config.section(
    input={
        "editor_project_capability": "target.read",
        "parameters": {"target_ref": target_ref},
    },
)
# Use query_result.payload["observation"]["entries"] to choose the typed change.
```

The same `target.read` action is closed over `config.section`,
`config.resolved_value`, `project.settings`, `project.platform`, and
`project.validation`. Project-settings observations additionally return
`fields[]` with exact field ref, type and current canonical value. Target and
field revisions remain hidden inside the same server-owned operation. Explicit
capability requests return `observation`; ordinary queries retain their compact
sections/settings/values results. After
the update, repeat `target.read` for independent product readback.

Project-settings discovery hands the native catalog's readable `target_ref` to
the caller. `project_settings.index` exposes it on eligible section rows and
manifest entries; `project_settings.page` exposes it on the page and
`section_info`. It is optional: a custom page, missing settings object or a page
outside the existing authoring catalog does not acquire a writable target merely
because its properties can be inspected. Existing page fields remain unchanged.
Use the returned reference, then obtain the actual typed fields through the
existing action:

```python
page = client.project.settings(input={
    "editor_project_capability": "project_settings.page",
    "parameters": {"section_id": section_id_from_index},
})
target_ref = page.payload["observation"]["target_ref"]
typed = client.project.settings(input={
    "editor_project_capability": "target.read",
    "parameters": {"target_ref": target_ref},
})
# typed.payload["observation"]["fields"] carries field_ref/type_id/canonical_value.
```

Absence of `target_ref` is not permission to derive a URI from `section_id` or
`settings_object_path`. These queries observe settings/configuration, not a
renderer's runtime CVar or the final anti-aliasing mode of a view.
The page's inspection `properties[]` can contain kinds absent from the typed
authoring `fields[]`; only returned field references and types are usable for
the update. Returning a target reference does not add new writable field kinds.

Scalar config enums (`FEnumProperty` and enum-backed `FByteProperty`) use the
additive typed field `type_id: "uai.value.enum.v1"`. Its `canonical_value` is the
ordinary enum record `{"selected": "<native enum name>"}`. The same returned
field contains `descriptor`, with the shared `type.kind: "enum"`, `enum_path`,
constraints and `candidates_header`/`candidates` rows. Select an actual candidate
name from that descriptor; integers are not enum selections. Hidden entries and
the native MAX sentinel are not authoring candidates. Bitmasks and fixed arrays
are outside this scalar addition. Existing boolean, string and integer fields
keep their existing shapes.

```python
# enum_field is one actual fields[] row from target.read; selected_name is a
# name from that row's descriptor candidate table, not a display label.
result = client.editor_project.project_settings_update(
    target_ref=target_ref,
    changes=[{
        "field_id": "properties", "presence": "set",
        "value": {
            "type_id": "uai.editor_project.settings_property_changes.v1",
            "canonical_value": [{
                "field_ref": enum_field["field_ref"], "presence": "set",
                "type_id": enum_field["type_id"],
                "value": {"selected": selected_name},
            }],
        },
    }],
)
```

Enums retain the project-config/catalog and native edit-declaration boundaries.
`EditCondition` metadata has the shared property's Details UI meaning; it is not
a new settings-specific permission parser. Native `PreEditChange` /
`PostEditChangeProperty`, scoped config persistence and independent disk readback
remain in the existing update path. The expected state and native value use the
same enum codec normalization. Unknown names retain codec diagnostics; native
PostEdit normalization is verified rather than silently reported as the desired
value. A setting's restart requirement comes from its native metadata/owner, not
from the enum type. Configuration readback still does not directly observe a
view's runtime CVar or final rendering mode.

Persistence merges the native config values changed by the operation and its
callbacks into the existing file; unrelated sections and keys are retained.
Config-document targets use the same section-preserving staging owner. Persisted
settings snapshots retain their registered canonical target identity. A failed
verification keeps the native rollback state until recovery has run; rollback
is confirmed only after native values/cache and the whole-file durable backup
have been restored. Unconfirmed recovery remains `state_unknown`.

```text
ueagentinterfacecmd exec editor_project.config_section.update --params-json '{"changes":[{"field_id":"entries","presence":"set","value":{"type_id":"uai.editor_project.config_entry_map.v1","canonical_value":{"UAI_StrictV2_T39":"public-write"}}}],"target_ref":"uai://editor-project/v1/config-section/game/%2FScript%2FEngineSettings.GeneralProjectSettings"}'
```

For unknown command names or parameter shapes, follow [public command discovery](https://github.com/xianruiyang/UeAgentInterfaceCMD/blob/v2026.12.31/docs/PYTHON_SDK_AND_CLI.md#command-discovery).
Search matches only positive tokens from command IDs, registered keywords and
registered synonyms; call the selected generated method by name.

## Historical read capabilities

The fifteen retained historical read/diff/validate behaviors are closed
capability actions on the five Query commands, not public aliases:

- `config.section`: `device_profile.export`, `device_profile.query`,
  `scalability.export`;
- `config.resolved_value`: `device_profile.resolve_cvars`;
- `project.settings`: `project_settings.index`, `project_settings.page`;
- `project.platform`: `platform_config.export`, `target_platform.query`;
- `project.validation`: `device_profile.diff`, `device_profile.validate`,
  `platform_config.validate`, `platform_profile.validate_packaging`,
  `project_settings.diff`, `project_settings.validate`,
  `scalability.validate`.

Put the exact action in `input.editor_project_capability` and its historical
parameters in `input.parameters`. File-output parameters are provenance only:
the Query route forces `write_file=false` and `write_files=false` and never
writes a server-side export file.
