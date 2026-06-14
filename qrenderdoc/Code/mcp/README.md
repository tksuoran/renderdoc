# Embedded MCP server

This directory implements a [Model Context Protocol](https://modelcontextprotocol.io) (MCP)
server embedded directly in the qrenderdoc UI. It exposes the capture currently open in
RenderDoc to AI tools (Claude Code / Desktop, etc.) over a localhost HTTP endpoint, so an AI
can ask what capture is loaded and inspect its contents.

## Files

- `MCPServer.{h,cpp}` — the server: a `QObject` owning a worker `QThread` that runs a
  `QTcpServer` accept/parse loop and dispatches JSON-RPC 2.0 (`initialize`, `tools/list`,
  `tools/call`). Transport is HTTP POST; JSON is built with Qt's `QJsonDocument`/`QJsonObject`
  (no third-party dependencies — Qt Network is already linked).
- `MCPTools.cpp` — the tool catalog and per-tool handlers.
- `MCPTargetControl.{h,cpp}` — a headless target-control connection (and its pump thread) to a
  process that has had RenderDoc injected, backing the process attach / capture tools.

## Enabling it

Off by default. Enable any of:

- Command line: `qrenderdoc.exe --mcp-server` (optionally `--mcp-port 7398`).
- Settings dialog: **Core → MCP Server (AI Tools) → Enable MCP server** (takes effect on next
  launch).
- Config: set `MCP_Server_Enabled` / `MCP_Server_Port` in `UI.config`.

The server binds to `127.0.0.1` only. Optional bearer-token auth: write a secret to
`%USERPROFILE%\.claude\renderdoc_mcp_token` and clients must send
`Authorization: Bearer <token>`. If the file is absent, auth is disabled.

## Connecting Claude Code

```
claude mcp add --transport http renderdoc http://127.0.0.1:7398/
```

## Threading model

All capture access is marshalled off the worker thread:

- `GUIInvoke::blockcall(this, ...)` runs a lambda on the **UI thread** to read `ICaptureContext`
  cached data (resources, textures, pipeline state, action tree).
- `ICaptureContext::Replay().BlockInvoke(...)` runs on the **replay thread** for replay-controller
  queries (e.g. shader disassembly).

`set_event` calls `ICaptureContext::SetEventID`, moving the **live UI** to the selected event so
subsequent state queries are consistent (RenderDoc has a single shared replay controller).

## Tools

Read-only inspection of the open capture:
`list_captures`, `get_capture_info`, `get_frame_info`, `get_api_properties`,
`get_action_tree` (paginated), `set_event`, `get_event_details`, `search_actions`,
`get_resource_usage`, `diff_pipeline_state`, `get_pipeline_state`, `get_vertex_input`,
`get_viewports_scissors`, `get_rasterizer_state`, `get_blend_state`, `get_depth_stencil_state`,
`get_resource_bindings`, `get_constant_buffers`, `get_multisample_state`, `get_resource_states`,
`get_push_constants`, `get_root_signature`, `list_resources`, `list_textures`, `list_buffers`,
`get_resource`, `get_shader`, `get_shader_source`, `disassemble_shader`, `debug_vertex`,
`debug_pixel`, `debug_thread`, `get_debug_messages`.

Richer event/action queries dig deeper into the action tree than `get_action_tree`:
`get_event_details` (a single event's full `ActionDescription` — flags, parent/prev/next, marker
colour, draw/dispatch/copy parameters, outputs, child event ids and the per-event API-call list),
`search_actions` (server-side name-substring / action-type-flag search over the whole tree),
`get_resource_usage` (the events where a resource is read/written, with usage kind and action name,
via `IReplayController::GetUsage` on the replay thread) and `diff_pipeline_state` (the pipeline-state
summary differences between two events — it navigates the live UI internally to sample each, then
restores the original event).

The `get_*` pipeline-state tools beyond `get_pipeline_state` expose the per-stage detail of the
Pipeline State viewer tabs as **metadata only** — ids, slots, formats and sizes, never GPU data
contents. Most read the API-agnostic `PipeState` (vertex input, viewports/scissors, rasterizer,
blend, depth-stencil, resource bindings, constant buffers); `get_resource_bindings` /
`get_constant_buffers` take a `stage` argument. Four reach into the API-specific pipeline state for
what `PipeState` abstracts away: `get_multisample_state` (MSAA, all APIs), `get_resource_states`
(Vulkan image layouts / D3D12 resource states), `get_push_constants` (Vulkan push constants / D3D12
root constants) and `get_root_signature` (D3D12 only).

Data readback (actual GPU data, run on the replay thread): `get_buffer_data` (raw buffer bytes as
hex), `decode_buffer` (typed element arrays — `float3` positions, `uint` indices, …),
`decode_structured_buffer` (a multi-field struct layout — StructuredBuffers / SSBOs / interleaved
vertex data), `search_buffer` (byte-pattern / typed-value search), `pick_pixel` (one texture pixel),
`read_texture_region` (a decoded pixel rectangle), `get_texture_data` (raw bytes of a whole
subresource in one bulk read), `get_texture_minmax`, `get_texture_histogram`, `get_texture_stats`
(per-channel min/max/mean/stddev + NaN/Inf/zero/one counts — a quick "is this texture broken" check),
`get_pixel_history` (per-fragment modification history of a pixel), `get_constant_buffer_contents` (the live, decoded
constant-block variable tree — also push constants / root constants / uniforms), `get_postvs_data`
(the post-VS / post-GS mesh output — the decoded clip-space position stream in draw order, behind the
Mesh Viewer's VS Out / GS Out) and `get_postvs_outputs` (the **full** per-vertex post-VS / post-GS
output — every varying decoded from the shader's output signature, with the interleaved layout and
Vulkan post-VS alignment, behind the same Mesh Viewer grid).

Shader workflow: `get_shader_source` returns the high-level source (when the capture embeds debug
info) plus entry point, compile flags, debuggability and per-stage shader messages. `debug_vertex`,
`debug_pixel` and `debug_thread` run a single shader invocation **to completion** on the replay
thread (start a trace via `DebugVertex`/`DebugPixel`/`DebugThread`, loop `ContinueDebug` until it
ends, reset the frame event and `FreeTrace`), returning the inputs, a bounded per-step trace and the
final variable state (which includes the outputs). They are stateless from the client's view (no
live debugger held across calls) and bounded by a maximum step count.

Performance counters: `list_counters` enumerates the GPU counters the replay backend exposes (id,
name, category, unit, result type); `sample_counters` runs one `FetchCounters` pass and returns
per-event values (defaulting to GPU duration), sorted most-expensive-first - the direct way to find
the slowest draws/dispatches. Results are capped and bounded by an optional event-id range.

Export & artifacts (the only tools that **write files**): `save_texture` encodes one texture
subresource to an image file via `IReplayController::SaveTexture` (PNG / JPG / BMP / TGA / HDR / EXR /
DDS); `export_pipeline_state` serialises the full pipeline state at the current event to JSON;
`export_event_tree` serialises the frame's action tree to nested JSON; and `export_frame_report`
composes capture info, the slowest draws (one `FetchCounters` pass) and the validation log into a
Markdown report. None modify the capture, and the server does not surface the file itself — each
returns the path for the agent to present (e.g. via `SendUserFile`). File-writing is gated by a
shared, conservative path policy (`resolveOutputPath`): by default it writes into
`%TEMP%/renderdoc_mcp/` (created if missing); an optional `filename` must be a bare basename (no
separators / drive / `..`); an optional absolute `path` escape hatch is allowed only if its parent
directory already exists; and an existing file is never overwritten unless `overwrite: true`. The
extension is forced to match the format.

Process attach / connect / capture (capture side): `list_processes`, `attach_to_process`,
`list_targets`, `connect_to_target`, `get_attach_status`, `trigger_capture`, `detach_process`.
`attach_to_process` injects RenderDoc into a PID (gated behind the `AllowProcessInject` config
setting, the same one that governs the Inject-into-Process UI). `connect_to_target` instead
connects to a RenderDoc instance *already* present in a process (enumerated by `list_targets`) -
the right path for an already-RenderDoc-enabled app, since injecting a second copy would conflict.
Either route yields the single connection owned by `MCPTargetControl` on its own pump thread.

Resource ids are exchanged as the string form (e.g. `"ResourceId::1234"`) produced by the
`list_*` tools and accepted back by `get_resource`.

See [`docs/mcp.md`](../../../docs/mcp.md) for the full reference.
