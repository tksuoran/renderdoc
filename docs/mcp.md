# MCP Server

**NOTE: This is proof of concept - not intended for any real use**

This fork of RenderDoc embeds a [Model Context Protocol](https://modelcontextprotocol.io)
(MCP) server directly in the `qrenderdoc` UI. It exposes the capture currently open in
RenderDoc to AI tools (Claude Code / Desktop, Cursor, etc.) over a localhost HTTP endpoint, so
an assistant can inspect what is loaded and reason about it without the user copying state out
by hand.

The implementation lives in [`qrenderdoc/Code/mcp/`](../qrenderdoc/Code/mcp/):

- `MCPServer.{h,cpp}` - the server: a `QObject` owning a worker `QThread` that runs the
  `QTcpServer` accept loop and dispatches JSON-RPC 2.0 (`initialize`, `tools/list`,
  `tools/call`). Transport is HTTP POST; JSON is built with Qt's `QJsonDocument` /
  `QJsonObject`, so there is no third-party dependency (Qt Network is already linked).
- `MCPTools.cpp` - the tool catalog and per-tool handlers.

---

## Overview

### What it is

The MCP server is an **in-process bridge** between the live RenderDoc session and an AI agent.
When enabled, `qrenderdoc` listens on `127.0.0.1:7398` (configurable) and speaks the MCP
Streamable-HTTP transport. The agent gets a set of tools that mirror the data the user is
already looking at: the loaded capture, the action/event tree, pipeline state at the current
event, resources, shaders, and the validation log. The inspection tools are read-only; a small,
separately-gated group can also attach to a running process and trigger new captures (see
[Process attach & capture](#process-attach--capture)).

Crucially, the inspection tools operate with capature shared with the live user visible UI. There
is no separate replay process and no second copy of the capture - `set_event` moves the *live* UI
(Event Browser and all viewers), so the user and the agent stay on the same event. This makes
it well suited to collaborative debugging: the user drives RenderDoc, the agent reads the same
state and answers questions about it.

### Design goals

- **Zero extra dependencies** - pure Qt, compiled into `qrenderdoc`. No Python, no extra
  runtime to install or version-match.
- **Zero setup against a running session** - point an MCP client at the port and the currently
  open capture is immediately inspectable.
- **Safe by default** - off unless explicitly enabled; binds to localhost only; inspection is
  read-only apart from navigation (`set_event`); process injection is additionally gated behind
  RenderDoc's existing "Allow process injection" setting; optional bearer-token auth.
- **Consistent state** - all capture access is marshalled onto the correct thread (UI thread
  for cached data, replay thread for replay-controller queries) and tool execution is
  serialised, so concurrent requests can't race the single shared replay controller.

### How it compares to RDC-Agent-Tools

[`RDC-Agent-Tools`](https://github.com/haolange/RDC-Agent-Tools) (`rdx-tools`) is a separate,
unrelated project that provides agentic access to RenderDoc a different way. The two approaches are complementary
rather than competing, and the contrast is worth understanding because it explains what each is
good at:

| | **This fork (embedded MCP)** | **RDC-Agent-Tools (`rdx-tools`)** |
|---|---|---|
| Form factor | MCP server compiled into `qrenderdoc` | Standalone CLI runtime (Python), separate process |
| Agent transport | **Native MCP** (JSON-RPC over HTTP) | **CLI only** - agent shells out to `rdx.bat` / `bin/rdx`; no MCP transport |
| What it drives | The **live, already-open** capture in the GUI | Its **own** headless replay session(s) it opens from `.rdc` files |
| Dependencies | None beyond Qt | Bundles a full Python + `renderdoc.pyd` runtime |
| Surface area | 60 tools (inspection + data readback + perf counters + shader debugging + export + process attach/connect/capture) | 196 `rd.*` tools (read, write, debug, perf, export, remote) |
| Capture source | The open capture; or inject into a running **local** process to make new captures | `rd.capture.open_file` / `open_replay`, incl. remote/Android |
| Mutation | Navigation (`set_event`); opt-in process injection + capture trigger | Shader edit/replace, resource rename, capture trigger, etc. |
| Sessions | Single (the open one) | Multiple isolated daemon contexts, warm resume |
| Best at | Collaborative, interactive inspection alongside a human | Headless/scripted automation and deep programmatic analysis |

In short: **this server gives an agent a window into the session a human is actively driving;
`rdx-tools` gives an agent its own programmable RenderDoc.** The capability gap (section
[Currently missing](#currently-missing-features--future-improvements)) is mapped largely
against what `rdx-tools` demonstrates is possible through the same underlying RenderDoc API.

#### Surface area, area by area

The summary above is the high-level shape; the breakdown below is concrete. This fork's column is
its exact current tool set (60 tools); the `rdx-tools` column is characterised at the `rd.*`
*namespace* level, because it wraps the RenderDoc Python API broadly rather than publishing a
per-tool list (see the note at the end).

| Capability area | This fork (embedded MCP) | RDC-Agent-Tools (`rdx-tools`) |
|---|---|---|
| Capture / frame info | `list_captures`, `get_capture_info`, `get_frame_info`, `get_api_properties` | `rd.capture.*` / `rd.session.*` - open a `.rdc` by path, open replay sessions, manage multiple isolated contexts, preview surface |
| Event / action tree | `get_action_tree`, `set_event`, `get_event_details`, `search_actions`, `get_resource_usage`, `diff_pipeline_state` | `rd.event.*` - comparable tree/search/usage/detail queries over its own session |
| Pipeline state | 12 focused readers: `get_pipeline_state`, `get_vertex_input`, `get_viewports_scissors`, `get_rasterizer_state`, `get_blend_state`, `get_depth_stencil_state`, `get_resource_bindings`, `get_constant_buffers`, `get_multisample_state`, `get_resource_states`, `get_push_constants`, `get_root_signature` | `rd.pipeline.*` (25) - fuller per-API coverage, including corners this fork omits (stream-out / transform-feedback, tessellation domain, predicated rendering, render-pass / subpass structure) |
| Resources | `list_resources`, `list_textures`, `list_buffers`, `get_resource` | `rd.resource.*` - comparable enumeration, plus resource **rename** (write) |
| Shaders (reflection / source) | `get_shader`, `get_shader_source`, `disassemble_shader` | `rd.shader.*` - also raw-binary extract and **edit-and-replace** (write) |
| Shader debugging | `debug_vertex`, `debug_pixel`, `debug_thread` - run a trace to completion | `rd.debug.*` - interactive stepping, breakpoints, watches, expression evaluation |
| Data readback | `get_buffer_data`, `decode_buffer`, `decode_structured_buffer`, `search_buffer`, `pick_pixel`, `read_texture_region`, `get_texture_data`, `get_texture_minmax`, `get_texture_histogram`, `get_texture_stats`, `get_pixel_history`, `get_constant_buffer_contents`, `get_postvs_data`, `get_postvs_outputs` | `rd.texture.*` / `rd.buffer.*` / `rd.mesh.*` - broadly comparable now (raw + structured buffer reads, pattern search, full-subresource texture reads, min/max/histogram, per-channel summary stats via `get_texture_stats`, and the full per-vertex post-VS/GS **output** mesh with all varyings via `get_postvs_outputs`). Saving a subresource to an image file is now also covered (`save_texture`, see the Export row). Still ahead on: debug overlays, and the assembled VS-**input** mesh (decoding bound vertex buffers through the input layout) |
| Performance | `list_counters`, `sample_counters` - enumerate GPU counters and sample them per-event (durations, primitives, invocations, samples); slowest-draw ranking | `rd.perf.*` (6) - GPU performance counters, per-event timing, pipeline statistics; fuller selection / time-unit handling |
| Export / artifacts | `save_texture` (texture subresource → PNG / JPG / BMP / TGA / HDR / EXR / DDS **file**), `export_pipeline_state` (full pipeline state → JSON), `export_event_tree` (action tree → nested JSON), `export_frame_report` (capture summary + slowest draws + validation log → Markdown) | `rd.export.*` / `rd.util.*` - also buffers / meshes to files, screenshots, and bundled "repro" zips |
| Diagnostics / macros | `get_debug_messages` (raw validation log) | `rd.diag.check_*` / `rd.macro.*` - opinionated multi-step analyses ("summarize frame", "why is this pixel this colour") |
| Capture creation | `list_processes`, `attach_to_process`, `list_targets`, `connect_to_target`, `get_attach_status`, `trigger_capture`, `detach_process` - local inject **or** connect | `rd.capture.*` / `rd.remote.*` - launch-and-capture (`ExecuteAndInject`) plus remote-server / Android capture management |

**Where this fork is stronger**

- **It lives in the human's session.** It reads the capture already open in the GUI, and `set_event`
  moves the *live* UI, so a person and an agent inspect the same event together. `rdx-tools` drives
  its own headless replay opened from a file - powerful, but disjoint from whatever a human is
  looking at.
- **Native MCP, zero setup.** Any MCP client connects to a port and speaks JSON-RPC directly; there
  is no shelling out to a CLI and no bundled Python / `renderdoc.pyd` runtime to install or
  version-match.
- **Safe and bounded by default.** Read-only apart from `set_event`; binds to localhost only with
  optional bearer-token auth; every list/readback is paginated and size-capped; the one
  outward-facing capability (process injection) is gated behind RenderDoc's existing
  "Allow process injection" setting.
- **Connect, don't inject.** `list_targets` + `connect_to_target` attaches to an app that already
  loaded RenderDoc (e.g. a Vulkan-layer app) without adding a conflicting second copy - the correct
  path for an already-enabled app, and something a separate headless runtime can't do for the live
  process.

**Where `rdx-tools` is stronger**

- **Raw breadth.** 196 tools vs 60 - fuller pipeline corners, the assembled VS-input mesh, texture
  thumbnail / overlays, buffer/mesh export and repro-bundle tooling, and `macro` / `diag` analyses,
  most of which this fork still lacks (it now exports texture images, pipeline-state / event-tree
  JSON and a Markdown frame report).
- **Mutation.** Shader **edit-and-replace** and resource rename; this fork is read-only apart from
  navigation, by design.
- **Interactive shader debugging.** Step / breakpoint / watch / expression evaluation, versus this
  fork's run-to-completion trace.
- **Multi-capture and headless.** Opens an arbitrary `.rdc` by path, manages multiple isolated
  daemon contexts with warm resume, and supports remote / Android - squarely scripted-automation
  territory. This fork is tied to the single capture open in one running GUI.

> The `rdx-tools` figures here are verified against its bundled tool catalog
> (`spec/tool_catalog.json`, **196** tools). By `rd.*` namespace: `pipeline` 25, `shader` 16,
> `event` 14, `core` 14, `resource` 13, `remote` 12, `export` 12, `texture` 11, `session` 11,
> `diag` 11, `debug` 11, `macro` 10, `capture` 7, `util` 6, `perf` 6, `mesh` 6, `vfs` 4, `replay` 4,
> `buffer` 3. It is **CLI-only** - agents shell out to `rdx.bat` / `bin/rdx`; there is no MCP
> transport - and it manages its own daemon-backed replay sessions and isolated contexts.

---

## Usage

### Enabling the server

The server is **off by default**. Enable it in any of these ways:

- **Command line:** `qrenderdoc.exe --mcp-server` (optionally `--mcp-port 7398`). Passing
  `--mcp-port` alone implies `--mcp-server`.
- **Settings dialog:** **Core → MCP Server (AI Tools) → Enable MCP server**. The checkbox and
  port spin-box are persisted; the change takes effect on the **next launch**.
- **Config file:** set `MCP_Server_Enabled` (bool) and `MCP_Server_Port` (int) in `UI.config`.

The command-line flags override the persisted config for that run. An invalid `--mcp-port`
value is ignored with a warning and the configured/default port is used.

### Connecting an MCP client

Claude Code:

```sh
claude mcp add --transport http renderdoc http://127.0.0.1:7398/
```

Any MCP client that supports the Streamable-HTTP transport works. The server only handles
`POST`; it responds `405` to `GET` (it never pushes server-initiated SSE messages), so
compliant clients fall back to plain request/response.

### Authentication

The server binds to `127.0.0.1` only, so it is not reachable off-machine. For an additional
layer, optional bearer-token auth is supported:

1. Write a secret to `%USERPROFILE%\.claude\renderdoc_mcp_token` (one line).
2. Clients must then send `Authorization: Bearer <token>`.

If the file is absent, auth is disabled (localhost-only). The token is compared in constant
time.

### Typical agent flow

1. `list_captures` / `get_capture_info` - confirm what is loaded.
2. `get_action_tree` - browse draws/dispatches/markers (paginated).
3. `set_event` - navigate to an event of interest (this moves the live UI).
4. `get_pipeline_state`, `get_shader`, `disassemble_shader`, `list_textures`, … - inspect the
   state at that event.
5. `get_debug_messages` - review API validation output.

### Attaching to a running process

Besides inspecting an open capture, the agent can **inject** RenderDoc into a running application
that does not already have it, and capture frames from it. Injection is the only capability gated
behind a setting:

1. **`AllowProcessInject` must be enabled** - it is **off by default**. Only `attach_to_process`
   checks it (it refuses with an error until the setting is on); every other tool, including
   `connect_to_target`, ignores it. It's the same flag that governs RenderDoc's **Inject into
   Process** dialog, so the MCP path never injects when you've disabled injection in the UI. The
   flag is *policy*, not a technical requirement - injecting hooks another running process, so it
   is gated on purpose. Enable it via **Settings → Core → "Allow process injection"** or by setting
   `AllowProcessInject` in `UI.config`; it is read at `attach_to_process` time, so no restart is
   needed.

   **Leave it off unless you specifically need to inject into an app that has no RenderDoc yet.**
   For an app that is already RenderDoc-enabled, prefer `connect_to_target` (below), which requires
   no setting and avoids the double-RenderDoc conflict entirely.
2. `list_processes` - enumerate running processes (pid / name / window title / command line).
3. `attach_to_process` with a `pid` - injects RenderDoc and opens a control connection. Only one
   process can be attached at a time.
4. `get_attach_status` - confirm the connection, the target name/PID, the API in use, and whether
   it is presenting (capturable).
5. `trigger_capture` - capture a frame once the app is presenting; returns the capture file
   path(s). Pass `open: true` to load the result into the replay view.
6. `detach_process` - close the control connection. The target application keeps running.

Injection is a Windows capability (the platform this fork targets); on other platforms only
launch-and-capture exists, which these tools do not cover.

**For an app that is already RenderDoc-enabled** (it loaded the RenderDoc layer or the
in-application API - e.g. a Vulkan app running with the capture layer), do **not** inject - that
would put a second copy of RenderDoc in the process and conflict. Instead connect to the
RenderDoc instance it already exposes:

1. `list_targets` - enumerate RenderDoc instances already running locally (`ident`, `pid`,
   target name, API).
2. `connect_to_target` with that `ident` (or the `pid`) - opens the control connection without
   injecting. Requires the connecting RenderDoc to be the **same build** that is active in the
   target (a target-control connection is version-sensitive).
3. `trigger_capture` / `get_attach_status` / `detach_process` - as above.

### Running this build alongside an installed RenderDoc

Because only this fork has the MCP server, you typically run it next to a stock RenderDoc you keep
installed. The catch is **Vulkan**: RenderDoc captures Vulkan via a loader *layer*, and an
installed RenderDoc registers an implicit layer system-wide. If your app ends up with two
RenderDoc copies (the installed layer + this build) it hits RenderDoc's multi-instance
`__debugbreak()`. Two rules avoid that:

**1. For an already-RenderDoc-enabled app, connect - don't inject.** `connect_to_target` (above)
attaches to the RenderDoc the app already has; `attach_to_process` would add a conflicting second
copy. `attach_to_process` now detects this and refuses with a pointer to `connect_to_target`. A
target-control connection is version-sensitive, so the connecting qrenderdoc and the layer in the
app must be the **same build** - i.e. this one.

**2. Make this build's layer the one that loads, without touching the registry.** All RenderDoc
builds share the Vulkan layer name `VK_LAYER_RENDERDOC_Capture` and the enable var
`ENABLE_VULKAN_RENDERDOC_CAPTURE`; only the **disable var is version-specific**
(`DISABLE_VULKAN_RENDERDOC_CAPTURE_<major>_<minor>`). So you suppress the *other* installed builds
by their version vars and point the loader at this build. Set these in the **target app's
environment, before it creates its `VkInstance`**:

| Variable | Value | Purpose |
|---|---|---|
| `DISABLE_VULKAN_RENDERDOC_CAPTURE_<maj>_<min>` | `1` | One per *other* installed RenderDoc (e.g. `..._1_44` for a 1.44 install). Find the numbers in each install's `renderdoc.json` `disable_environment`. |
| `VK_ADD_IMPLICIT_LAYER_PATH` | path to this build's output dir (contains its `renderdoc.json`) | Lets the loader discover this build's layer. Needs Vulkan loader ≥ 1.3.234. |
| `ENABLE_VULKAN_RENDERDOC_CAPTURE` | `1` | Activates the (now only) enabled RenderDoc layer - this build's. |

`disable` beats `enable` in the loader, so the other builds stay off while this one (whose
version-specific disable var you did *not* set) loads. Result: exactly one `renderdoc.dll` in the
process - this build's - and the app appears in `list_targets`.

Verify with the VS *Modules* window / Process Explorer: a single `renderdoc.dll`, loaded from this
build's directory, and no `__debugbreak`.

For an older loader (< 1.3.234, so `VK_ADD_IMPLICIT_LAYER_PATH` is ignored), enable the layer
explicitly instead: set `VK_ADD_LAYER_PATH` to this build's dir (plus the `DISABLE_…` vars) and add
`"VK_LAYER_RENDERDOC_Capture"` to `VkInstanceCreateInfo::ppEnabledLayerNames`.

> The disable-var version numbers track the *installed* RenderDoc versions; update them if you
> upgrade or remove an install. This is per-process setup only - the system-wide registration of
> your stock RenderDoc is never modified.

### Limits and behaviour

- Request bodies are capped at 8 MiB; header block at 64 KiB.
- List/tree tools are paginated via `offset` / `limit` (default 200, max 2000) and report
  `total` / `returned`.
- `disassemble_shader` output is capped at 200,000 characters and flags `truncated: true` when
  it exceeds that.
- Tools return an error payload (with `isError`) when no capture is loaded, the capture is
  still loading, or replay is in a fatal-error state.
- The server is stopped and its worker thread joined before the `CaptureContext` tears down, so
  an in-flight request can never touch a destroyed capture.

---

## Reference for current capabilities

The 49 inspection, data-readback, performance-counter and shader-debugging tools are **read-only** except `set_event`,
which only changes the navigation position (and `diff_pipeline_state`, which navigates internally to
sample two events then restores the original position). The shader-debugging tools run a replay-side
simulation and reset the replay afterwards, so they do not mutate the capture either. Two groups step
outside read-only: the 4 [export & artifacts](#export--artifacts) tools (`save_texture`,
`export_pipeline_state`, `export_event_tree`, `export_frame_report`) **write a file to disk** (they
do not modify the capture), and the 7
[process attach & capture](#process-attach--capture) tools inject into /
connect to and capture from a running process. Resource IDs are exchanged as their string form (e.g.
`"ResourceId::1234"`) produced by the `list_*` tools and accepted back by `get_resource`.

### Capture & frame

| Tool | Arguments | Returns |
|---|---|---|
| `list_captures` | - | Zero or one entry for the open capture: filename, loaded/loading, local/temporary, current event ID. (RenderDoc holds at most one capture.) |
| `get_capture_info` | - | Filename, API, current event, and resource/texture/buffer/debug-message counts. |
| `get_frame_info` | - | Frame number, file offsets/sizes, persistent & init-data sizes, capture timestamp, annotations flag. |
| `get_api_properties` | - | Graphics API, local renderer, GPU vendor, and replay capabilities (`remoteReplay`, `degraded`, `shaderDebugging`, `pixelHistory`). |

### Event navigation

| Tool | Arguments | Returns |
|---|---|---|
| `get_action_tree` | `offset`, `limit` | The action/event tree (draws, dispatches, markers) flattened to a paginated, depth-annotated list: event ID, action ID, name, depth, flags, index/instance counts, child count. |
| `set_event` | `eventId` *(required)* | Navigates the **live UI** to the event so subsequent queries reflect it; returns the resolved current event and action name. |
| `get_event_details` | `eventId` | Full detail for one action/event (defaults to the current event): name, flags, parent/previous/next event ids, marker colour, draw parameters (indexed/instanced/indirect, index & vertex offsets, counts), dispatch dimensions, copy/resolve source & destination, colour/depth outputs, child event ids, and the per-event API-call list (structured-file chunk names). |
| `search_actions` | `query`, `flags`, `offset`, `limit` | Server-side search of the whole action tree by name substring (`query`) and/or action-type `flags` (drawcall, dispatch, meshdispatch, dispatchray, clear, copy, resolve, genmips, present, marker, indexed, instanced, indirect, multiaction, passboundary). Returns matches as a flattened, paginated, depth-annotated list (same shape as `get_action_tree`). |

### Pipeline state

| Tool | Arguments | Returns |
|---|---|---|
| `get_pipeline_state` | - | Summary at the current event: bound shader per stage (id, name, entry point), primitive topology, render targets (resource + format), and depth target. |
| `diff_pipeline_state` | `eventA` *(required)*, `eventB` *(required)* | Difference of the pipeline-state summary (bound shaders per stage, topology, render targets, depth target) between two events: the fields that changed, each with its value at `eventA` and `eventB` (null where unbound). Navigates the live UI internally to sample each event, then restores the original event. |
| `get_vertex_input` | - | Vertex-input stage detail: topology, rasterized stream, primitive-restart, input attributes (name, slot, byte offset, format, used flag), bound vertex buffers (id/offset/stride/size) and the index buffer. |
| `get_viewports_scissors` | - | The active viewports and scissor rectangles (x/y/width/height, depth range, enabled). |
| `get_rasterizer_state` | - | Common rasterizer state: fill mode, cull mode, front-face winding. |
| `get_blend_state` | - | Blend factor, independent-blend flag, and per-target color/alpha blend equations, write mask and logic op. |
| `get_depth_stencil_state` | - | Depth test/write/function (+ optional depth bounds), and stencil enable with front/back face operations and masks. |
| `get_resource_bindings` | `stage` *(required)*, `onlyUsed` | Read-only resources, read/write (UAV) resources and samplers bound at a stage: slot, declared name, descriptor type, bound resource id/format/range, sub-resource range, sampler state. Metadata only - not the resource contents. |
| `get_constant_buffers` | `stage` *(required)*, `onlyUsed` | Constant blocks/buffers bound at a stage: declared name and size, variable count, and the bound buffer id/offset/range. Metadata only - not the values. |
| `get_multisample_state` | - | API-specific MSAA state: sample count/mask, alpha-to-coverage, and per-API fields (sample shading on Vulkan/GL, forced sample count on D3D, sample coverage on GL). |
| `get_resource_states` | `offset`, `limit` | Explicit resource/barrier states: Vulkan image layouts or D3D12 resource states, per resource (and per sub-resource range where they differ). Other APIs report `supported: false`. |
| `get_push_constants` | - | Push-constant metadata: Vulkan push-constant byte size + declared block layout per stage; D3D12 root-constant parameters (space/register/size/visibility). Metadata only - no values. D3D11/GL report `supported: false`. |
| `get_root_signature` | - | D3D12 root signature + bound descriptor heaps: root signature id, descriptor heaps, root parameters (root constants / root descriptors / descriptor tables with ranges) and static samplers. D3D12 captures only. |

### Resources

| Tool | Arguments | Returns |
|---|---|---|
| `list_resources` | `offset`, `limit`, `type` | Resources (id, name, type), optionally filtered by type (case-insensitive). |
| `list_textures` | `offset`, `limit` | Textures with dimensions, format, mip/array/sample counts, byte size. |
| `list_buffers` | `offset`, `limit` | Buffers with byte length, creation flags, GPU address. |
| `get_resource` | `id` *(required)* | Full detail for one resource: name, type, auto-generated-name flag, derived/parent resources, and texture- or buffer-specific fields. |
| `get_resource_usage` | `resourceId` *(required)*, `offset`, `limit` | The events where a resource (texture or buffer) is read or written across the frame: per event the event id, the usage kind (e.g. vertex buffer, PS resource, colour target, copy source) and the action name. Paginated. |

### Shaders

| Tool | Arguments | Returns |
|---|---|---|
| `get_shader` | `stage` *(required)* | Reflection for the shader bound at a stage: entry point, encoding, input/output counts, constant blocks, read-only/read-write resource bindings, and (compute) thread group dimensions. |
| `get_shader_source` | `stage` *(required)* | High-level source for the bound shader when the capture embeds debug info: the source file(s) and contents (length-capped), entry point, source encoding/compiler, compile flags, whether it is debuggable (and `debugStatus` if not), `sourceDebugInformation`, and any shader messages this stage emitted at the current event. |
| `disassemble_shader` | `stage` *(required)*, `target` | Disassembly for the bound shader, plus the list of `availableTargets`. Defaults to the first target; output is length-capped. |

`stage` accepts `vertex`/`vs`, `hull`/`tess_control`/`hs`, `domain`/`tess_eval`/`ds`,
`geometry`/`gs`, `pixel`/`fragment`/`ps`/`fs`, `compute`/`cs`.

### Shader debugging

These run the bound shader for a single invocation **to completion** on the replay thread and return
the trace: the input variables, a bounded per-step trace (each step's instruction index and changed
registers), and the final variable state (which includes the shader outputs). The trace is stateless
from the client's view - no live debugger is held across calls - and the replay is reset afterwards.
Bounded by a maximum step count (`stepsTruncated` / `truncated` flag when hit). Requires the
capture/replay to support shader debugging (see `get_api_properties.shaderDebugging`) and the
specific shader to be debuggable (see `get_shader_source.debuggable`).

| Tool | Arguments | Returns |
|---|---|---|
| `debug_vertex` | `vertex` *(required)*, `instance`, `index`, `view` | Debugs the vertex shader for one vertex at the current draw. `index` is the actual vertex-input lookup index (from the index buffer with draw offsets applied); it defaults to `vertex`, so pass it explicitly for indexed draws. |
| `debug_pixel` | `x` *(required)*, `y` *(required)*, `sample`, `view`, `primitive` | Debugs the pixel/fragment shader for one pixel (top-left origin) at the current draw; the pixel must be covered by the draw. `primitive` disambiguates when several primitives cover the pixel. |
| `debug_thread` | `group` *(required)*, `thread` *(required)* | Debugs the compute shader for one thread at the current dispatch. `group` and `thread` are 3-element `[x,y,z]` indices. |

### Data readback

Unlike everything above (metadata), these return **actual GPU data** for the current event. They
run on the replay thread.

| Tool | Arguments | Returns |
|---|---|---|
| `get_buffer_data` | `resourceId` *(required)*, `offset`, `length` | Raw bytes of a buffer as a hex string (length-capped, default 256 / max 65536), plus total buffer size and a `truncated` flag. |
| `decode_buffer` | `resourceId` *(required)*, `format` *(required)*, `offset`, `count` | A buffer decoded as an array of typed elements (e.g. `float3` positions, `uint` indices). Numeric values, element count capped at 4096. |
| `pick_pixel` | `resourceId` *(required)*, `x` *(required)*, `y` *(required)*, `mip`, `slice`, `sample` | The RGBA value of one texture pixel (top-left origin), interpreted per the texture's component type. |
| `read_texture_region` | `resourceId` *(required)*, `x`, `y`, `width`, `height`, `mip`, `slice`, `sample` | Decoded RGBA pixels over a rectangle, as rows of pixels. `width*height` ≤ 1024. |
| `get_texture_minmax` | `resourceId` *(required)*, `mip`, `slice`, `sample` | The minimum and maximum RGBA values across a texture subresource. |
| `get_texture_histogram` | `resourceId` *(required)*, `mip`, `slice`, `sample`, `minValue`, `maxValue`, `channels` | Bucket counts over the value range (auto-derived from min/max unless given) for the selected channels. |
| `get_pixel_history` | `resourceId` *(required)*, `x` *(required)*, `y` *(required)*, `mip`, `slice`, `sample` | Per-fragment modification history of one pixel: event id, primitive, pass/fail reasons, and pre/shader-out/post colour-depth-stencil. Needs `pixelHistory` support. |
| `get_constant_buffer_contents` | `stage` *(required)*, `slot`, `arrayIndex` | The live, decoded variable tree of a bound constant block (named, typed scalars/vectors/matrices/structs/arrays). Also covers push constants / root constants / uniforms. |
| `get_postvs_data` | `stage`, `instance`, `view`, `offset`, `count` | The post-transform mesh output at the current draw (the data behind the Mesh Viewer's VS Out / GS Out): the decoded clip-space position stream in draw order (resolving the output index buffer + base vertex), plus topology, output vertex count, stride and position format. `stage` is `vsout` (default) or `gsout`. Vertex count capped (default 64 / max 1024). |
| `get_postvs_outputs` | `stage`, `instance`, `view`, `offset`, `count` | The **full** per-vertex post-transform output at the current draw - every varying the shader produced (`SV_Position` plus `TEXCOORD`/`NORMAL`/`COLOR`/…), not just position. The interleaved layout is derived from the shader's output signature (matching the Mesh Viewer grid, including Vulkan post-VS alignment). Returns an `outputs` layout descriptor and, per output vertex (draw order, resolving the output index buffer), a `values` object mapping each output name to its decoded numeric components. `stage` is `vsout` (default) or `gsout`. Vertex count capped (default 32 / max 1024). |
| `get_texture_data` | `resourceId` *(required)*, `mip`, `slice`, `sample`, `offset`, `length` | The raw bytes of a whole texture subresource as hex, in one bulk readback, plus metadata: mip dimensions, format, and (for regular formats) bytes-per-pixel and row pitch. Length-capped (default 4096 / max 131072) with offset/length paging. Unlike `read_texture_region` (≤1024 pixels via per-pixel picks) this returns the full subresource efficiently. |
| `get_texture_stats` | `resourceId` *(required)*, `mip`, `slice`, `sample`, `maxPixels` | Per-channel (R/G/B/A) summary statistics over a texture subresource: min, max, mean, stddev plus counts of NaN, Inf, exactly-0 and exactly-1 values - a fast "is this texture/render target broken?" check. Decodes regular (uncompressed) formats including depth; rejects block-compressed/packed formats (use `get_texture_minmax` / `get_texture_histogram`). sRGB values are reported as raw normalised (no gamma expansion). Texel count capped (default 1,000,000 / max 16,000,000); larger subresources are stride-sampled across the whole image (reports `sampleStride` / `pixelsSampled`). |
| `search_buffer` | `resourceId` *(required)*, `pattern` *or* `value`+`valueFormat`, `offset`, `length` | Search a buffer for a byte pattern - a hex `pattern` (e.g. `"deadbeef"`), or a typed `value` + `valueFormat` (`float`/`int`/`uint`/…) encoded to bytes. Returns the matching byte offsets (capped at 1000) and total match count. Scanned region bounded (default to end / max 16 MiB). |
| `decode_structured_buffer` | `resourceId` *(required)*, `fields` *(required)*, `stride`, `offset`, `count` | Decode a buffer as an array of structs given a field layout - `fields` is `[{name, format, byteOffset?}]` plus an optional `stride` - for StructuredBuffers / SSBOs / interleaved vertex data. Each element is a named object. (`decode_buffer` handles a flat array of one format.) Element count capped at 1024. |

### Diagnostics

| Tool | Arguments | Returns |
|---|---|---|
| `get_debug_messages` | `offset`, `limit` | API validation/debug messages in the capture: event ID, category, severity, source, message ID, description. |

### Performance counters

| Tool | Arguments | Returns |
|---|---|---|
| `list_counters` | *(none)* | The GPU performance counters available for this capture/replay - each with id, name, category, description, unit and result type. Empty (with a note) if the replay backend exposes none. |
| `sample_counters` | `counters`, `sort`, `minEventId`, `maxEventId`, `limit` | Sample GPU counters across the frame's events in one `FetchCounters` pass. `counters` is an array of ids and/or names (defaults to GPU duration). Rows are `{eventId, values:{counterName:value}}`, sorted by the first counter descending (most-expensive-first) unless `sort:"eventId"` - the direct way to find the slowest draws/dispatches. Row count capped (default 100 / max 2000), bounded with `minEventId`/`maxEventId`; reports `totalEvents` and `truncated`. |

### Export & artifacts

These tools **write a file to disk** (the only tools that do). None modify the capture; each encodes
read-only data and returns the path so the agent can present the artifact to the user with its own
file mechanism (e.g. `SendUserFile`) - the MCP server never surfaces the file itself.

The path policy is conservative by design:

- By default the file is written into **`%TEMP%/renderdoc_mcp/`** (created if missing).
- `filename` (optional) is a **basename only** - anything containing a path separator, drive
  specifier or `..` is rejected - written into that temp directory. If omitted, a name is
  auto-generated as `tex_<resource>_e<event>_m<mip>_s<slice>.<ext>`.
- `path` (optional escape hatch) is an explicit **absolute** path, accepted only if its parent
  directory already exists.
- An existing file is **never overwritten** unless `overwrite: true`.
- The file extension is always forced to match the chosen `format`, so the name matches the bytes.

All four accept the path-policy arguments `filename` (basename in the temp dir), `path` (absolute
escape hatch) and `overwrite`, and return the absolute `path` written plus the byte size.

| Tool | Arguments | Returns |
|---|---|---|
| `save_texture` | `resourceId` *(required)*, `format`, `mip`, `slice`, `sample`, `jpegQuality`, `filename`, `path`, `overwrite` | Saves one texture subresource (mip/slice/sample) to an image file and returns the absolute `path`, byte size, `format`, mip dimensions, and the resource id/name. `format` is `png` (default), `jpg`, `bmp`, `tga`, `hdr`, `exr` or `dds` (PNG/JPG/BMP/TGA are 8-bit LDR; HDR/EXR/DDS preserve float/HDR data). Encoded via RenderDoc's `SaveTexture` with the Texture Viewer's default mapping (samples are resolve-averaged unless `sample` is given; `slice: -1` writes all slices where the format allows). Unlike `get_texture_data` (raw bytes) this produces a **viewable image**. |
| `export_pipeline_state` | `filename`, `path`, `overwrite` | Writes the full pipeline state at the **current** event to a JSON file: the summary, vertex input, viewports/scissors, rasterizer, blend, depth-stencil, multisample, push/root constants, root signature, resource/barrier states, and per-stage resource bindings + constant-buffer metadata. (Composes the read-only pipeline-state readers; navigate with `set_event` first.) |
| `export_event_tree` | `maxDepth`, `filename`, `path`, `overwrite` | Writes the frame's action/event tree to a JSON file as a **nested** hierarchy (each node: `eventId`, `actionId`, `name`, `flags`, index/instance counts, `children`). Unlike `get_action_tree` (flattened + paginated) this captures the whole tree in one file. Bounded by `maxDepth` (-1 = unlimited; deeper children flagged `childrenOmitted`) and a node cap. |
| `export_frame_report` | `topDraws`, `maxMessages`, `filename`, `path`, `overwrite` | Writes a human-readable **Markdown** frame report: capture info (file, API, frame, resource counts), the slowest draws by GPU duration (one `FetchCounters` pass, annotated with action names; `topDraws` default 15), and the validation/debug messages (`maxMessages` default 50). An artifact an agent can attach to a bug. GPU durations vary slightly run to run (the frame is re-sampled). |

### Process attach & capture

These drive the capture side rather than the open replay. There are two ways to obtain the
single headless target-control connection they all share:

- **Inject** into an app that does *not* already have RenderDoc - `attach_to_process` (requires
  RenderDoc's **"Allow process injection"** setting).
- **Connect** to an app that is *already* RenderDoc-enabled (loaded the layer or in-application
  API) - `list_targets` + `connect_to_target`, no injection. This is the right path for an app
  that already has RenderDoc in it; injecting a second copy would conflict.

Once connected by either route, `get_attach_status` / `trigger_capture` / `detach_process`
behave identically. See [Attaching to a running process](#attaching-to-a-running-process).

| Tool | Arguments | Returns |
|---|---|---|
| `list_processes` | `offset`, `limit`, `filter` | Running local processes: pid, name, window title, command line. `filter` is a case-insensitive substring on the name. |
| `attach_to_process` | `pid` *(required)* | Injects RenderDoc into the process and opens a control connection. Returns the target name, PID and API. Errors if injection is disabled, a process is already attached, or **the target already has RenderDoc loaded** - in that case it points you to `connect_to_target` rather than injecting a conflicting second copy. |
| `list_targets` | - | RenderDoc instances already running in local processes (apps that loaded the layer / in-app API). Each entry: `ident`, `pid`, `target` name, `api`, and `busy`/`busyClient` if another client holds it. Connectable without injecting. |
| `connect_to_target` | `ident` *or* `pid` | Connects to an already-running RenderDoc target (from `list_targets`) without injecting. Pass its `ident`, or a `pid` to resolve the ident automatically. |
| `get_attach_status` | - | `attached` flag and, when attached, the target name, PID, API, whether it is presenting/capturable, and how many captures it has produced. |
| `trigger_capture` | `numFrames`, `timeoutMs`, `open` | Triggers a capture and waits (up to `timeoutMs`, default 10 s, max 60 s) for the resulting file(s); returns capture id / frame / path / size per capture, and `timedOut` if none arrived. `open: true` loads the newest into the replay view (replacing any open capture). |
| `detach_process` | - | Closes the control connection; the target application keeps running. Returns `wasAttached`. |

### Protocol surface

Beyond tools, the server implements the MCP `initialize` handshake (advertising
`tools.listChanged: false` and server instructions), `tools/list`, `tools/call`, `ping`, and
silently accepts `notifications/*`.

---

## Implementation

This section records the design choices behind the server - the things worth knowing before
changing it. The code is three translation units in `qrenderdoc/Code/mcp/`:

- `MCPServer.{h,cpp}` - HTTP/JSON-RPC transport, the accept loop, auth, and the JSON-RPC method
  dispatch (`initialize` / `tools/list` / `tools/call` / `ping`).
- `MCPTools.cpp` - the tool catalog (`tools/list` schemas) and every tool handler.
- `MCPTargetControl.{h,cpp}` - the headless target-control connection behind the process attach /
  capture tools.

### No third-party dependencies

The transport is built entirely on Qt: `QTcpServer` for the socket and `QJsonDocument` /
`QJsonObject` for the JSON-RPC envelopes. Nothing pulls in an HTTP framework, a JSON library, or
an MCP SDK. Qt Network is already linked by `qrenderdoc`, so the whole server adds no new build
inputs. This is a deliberate choice: it keeps the feature cheap to build and ship, and it is why
the protocol layer (HTTP framing, JSON-RPC, the MCP handshake) is hand-rolled rather than taken
from a library.

### Transport

MCP **Streamable-HTTP**, `POST`-only. The server reads the header block (capped at 64 KiB), then
the body by `Content-Length` (capped at 8 MiB), dispatches one JSON-RPC message, and writes the
response with `Connection: close`. A `GET` returns `405` - the server never pushes
server-initiated SSE messages, so compliant clients fall back to plain request/response. Notifications
(`notifications/*`, and any message with no `id`) get a `202` with no body.

### Threading model

This is the most important part to understand, because all capture state lives on threads the
network code must not touch directly.

- **The `MCPServer` `QObject` stays on the UI thread.** It is created in `main()` and never
  moved, so it can be used as the *anchor* for marshalling work onto the UI thread.
- **A dedicated `QThread` (`MCPServerThread`) runs the `QTcpServer` accept loop**, so listening
  never blocks the UI while a capture loads.
- **Each accepted connection is handled on its own detached `std::thread`.** This is required:
  MCP HTTP clients keep *several* connections open at once (a request channel plus a long-lived
  stream), and a single-threaded accept loop would let one connection starve the others and stall
  the `initialize` handshake.
- **Tool execution is serialised behind `m_ToolMutex`.** RenderDoc has a single shared replay
  controller; serialising means a `set_event` in one request cannot race a state read in another.
- **Handlers marshal to two places.** Reads of `ICaptureContext` cached data run on the UI thread
  via `GUIInvoke::blockcall(anchor, …)`; replay-controller queries (currently shader disassembly)
  run on the replay thread via `ICaptureContext::Replay().BlockInvoke(…)`. This mirrors how the
  rest of `qrenderdoc` accesses that state, so the server is subject to the same invariants and no
  more.

### Operating on the live session

The inspection tools read **the capture the user already has open** - there is no second replay
instance. `set_event` calls `ICaptureContext::SetEventID` with the focus flag, which moves the
*live* UI (Event Browser and all viewers), so the user and the agent stay on the same event. That
is the whole point of embedding in the GUI rather than shipping a separate process: the agent sees
exactly what the human sees. Every state tool first passes a `captureReady` gate (no capture
loaded / still loading / fatal replay error → a structured error payload with `isError`).

### Output shape and safety rails

Each tool returns a JSON object, serialised compactly and embedded as a single MCP **text**
content block. (Adopting MCP *structured* content is a noted future improvement - see below.)
Payloads are bounded on purpose: list/tree tools paginate (`offset` / `limit`, default 200, max
2000, reporting `total` / `returned`), and `disassemble_shader` is capped at 200 000 characters
with a `truncated` flag. Resource IDs are exchanged as the `ToQStr` string form (e.g.
`"ResourceId::1234"`) and round-tripped back through `get_resource`.

### Process attach (capture side)

`MCPTargetControl` owns a single `ITargetControl` on a dedicated **pump thread**. `ITargetControl`
is not thread-safe and must be pumped continually (`ReceiveMessage`) to stay alive, so every call
to it is confined to that one thread - this is a headless version of what
`LiveCapture::connectionThreadEntry` does for the Live Capture window. Tool threads communicate
with the pump thread only through guarded state:

- A `QSemaphore` (`m_ConnectAttempted`) makes `connect()` synchronous: it starts the pump thread
  and blocks until the initial connect attempt resolves, so the tool can report success/failure.
- Command flags (trigger a capture, disconnect), connection status, and the received-capture list
  are all guarded by `m_Lock`.
- A `QWaitCondition` (`m_NewCaptureCond`) lets `trigger_capture` block for the resulting
  `NewCapture` message up to a timeout, then return the capture file path(s). It must return *only*
  the capture its own trigger produced, which is subtler than "the next capture to arrive": on
  connect the target streams its **pre-existing** captures to the client as `NewCapture` messages
  (each preceded by a slow thumbnail read), so a stale capture can land mid-wait. `trigger_capture`
  therefore identifies its capture **causally, by creation timestamp** - it records the wall-clock
  Unix second when it issues the trigger and accepts only captures created at/after that instant
  (capture creation time is RenderDoc's `Timing::GetUnixTimestamp`, and capture + replay are
  co-located for a local capture, so the clocks match). Matching by list position or frame number
  instead races those re-sends and returns the wrong file. `connect()` also clears the capture list
  so a previous attach's captures can't bleed into a new connection's `captureCount`.

The injection itself (`RENDERDOC_InjectIntoProcess`) runs on the MCP worker thread, never the UI
thread - the same reason `MainWindow` runs it on a background `LambdaThread`. Lifecycle details: a
pump thread that ends because the target process exited is *reaped* on the next attach (so a stale
finished thread doesn't masquerade as "still attached"); and the server is stopped and `m_Target`
deleted before the `CaptureContext` tears down, so an in-flight request can never touch destroyed
state.

`attach_to_process` is gated on the existing `AllowProcessInject` config setting - the same one
that governs the Inject-into-Process dialog - so the MCP path never bypasses the user's choice.
`list_processes` is ungated (harmless enumeration) and `detach_process` only closes our own
connection.

### Authentication and binding

The listener binds to `127.0.0.1` only, so it is not reachable off-machine. Optional bearer-token
auth reads a secret from `~/.claude/renderdoc_mcp_token`; presented tokens are compared in
**constant time**. If the file is absent, auth is disabled (localhost-only is the floor).

### Lifecycle and configuration

The server is constructed in `main()` after `ctx.Begin()` and owned by a `std::unique_ptr` scoped
to the run loop. `start()` binds and waits briefly so a failed bind is reported; `stop()` requests
the accept loop to exit and joins the worker thread (with a hard-stop fallback so shutdown can
never hang on the listener). Enablement is resolved from the `--mcp-server` / `--mcp-port`
command-line options (the flags override config for that run) or the persisted `MCP_Server_Enabled`
/ `MCP_Server_Port` config keys, surfaced in the Settings dialog under Core.

### Building and build-file wiring

> **Reminder:** per [`docs/CONTRIBUTING/Compiling.md`](CONTRIBUTING/Compiling.md), on Windows
> *"There are no external dependencies apart from the Windows SDK"* - Qt is vendored in
> `qrenderdoc/3rdparty/qt`, so **no Qt installation is needed to build**. Just build
> `renderdoc.sln` (the `Development | x64` configuration is recommended for day-to-day work). You
> can compile locally to verify changes.

The MCP sources are registered in every build definition:

- **Windows / MSBuild** - `qrenderdoc/qrenderdoc_local.vcxproj` (the project the solution
  references) and its `.filters`. The three `.cpp` are `ClCompile`; `MCPServer.h` is a
  `CustomBuild` entry that runs `moc` because it is a `QObject` (`Q_OBJECT`); `MCPTargetControl.h`
  is a plain `ClInclude` (no `Q_OBJECT`, so no moc).
- **Linux / macOS** - `qrenderdoc/CMakeLists.txt` does **not** enumerate sources; it drives
  `qmake` on `qrenderdoc.pro`, so that `.pro` is the source of truth and lists the MCP `.cpp`
  (`SOURCES`) and `.h` (`HEADERS`). The only direct file enumeration in CMake is the recursive
  Apple/Xcode `GLOB` over `Code/`, which already picks up `Code/mcp/` for IDE source grouping. The
  Linux/Mac build is wired but has not been compiled yet (deferred until on Linux).

---

## Currently missing features / future improvements

The tool set is still focused on **inspection of an open capture**, now joined by a first
capture-side capability (process attach + `trigger_capture`). The gaps below are organised
roughly by effort/value; the right-hand notes reference the corresponding `rdx-tools`
capabilities, which prove these are reachable through the same RenderDoc API surface.

### Data readback

A broad set of **actual GPU data** reads now exists (these run on the replay thread). Buffers:
`get_buffer_data` (raw bytes as hex), `decode_buffer` (typed element arrays - `float3` positions,
`uint` indices, etc.), `decode_structured_buffer` (a multi-field struct layout) and `search_buffer`
(byte-pattern / typed-value search). Textures: `pick_pixel` (one pixel), `read_texture_region` (a
decoded pixel rectangle), `get_texture_data` (the raw bytes of a whole subresource in one bulk read),
`get_texture_minmax`, `get_texture_histogram`, `get_texture_stats` (per-channel min/max/mean/stddev +
NaN/Inf/zero/one counts - a "is this texture broken" check) and `get_pixel_history` (per-fragment
modification history of a pixel). Shader constants: `get_constant_buffer_contents` (the live, decoded variable
tree - also push constants / root constants / uniforms). Mesh: `get_postvs_data` (the post-VS /
post-GS position stream) and `get_postvs_outputs` (the **full** per-vertex post-VS / post-GS output -
every varying, decoded from the shader's output signature).

What is still missing here:

- **Texture analysis & export** - `get_texture_stats` gives per-channel decoded summary statistics
  (min / max / mean / stddev plus NaN / Inf / zero / one counts) for regular formats, and
  `save_texture` now saves a subresource to an image file (PNG / JPG / BMP / TGA / HDR / EXR / DDS -
  see [Export & artifacts](#export--artifacts)). Still missing: visualisation overlays (wireframe,
  depth/stencil, quad overdraw, etc.). *(cf. `rd.texture.*`)*
- **Mesh / geometry** - `get_postvs_data` returns the post-VS / post-GS **position** stream, and
  `get_postvs_outputs` now returns the **full** per-vertex output (all varyings, decoded via the
  output signature, with Vulkan post-VS alignment), both in draw order resolving the output index
  buffer. Still missing: the assembled **VS-input** mesh (decoding bound vertex buffers through the
  input layout), standalone index-buffer decode, and mesh/task-shader (`MeshOut` / `TaskOut`)
  output. *(cf. `rd.mesh.*`)*

### Deeper pipeline state

`get_pipeline_state` remains a high-level summary, but the per-stage detail the user sees in the
Pipeline State viewer is now exposed through focused tools. From the API-agnostic `PipeState`:
`get_vertex_input` (input layout, vertex/index buffers), `get_viewports_scissors`,
`get_rasterizer_state`, `get_blend_state`, `get_depth_stencil_state`, `get_resource_bindings`
(read-only / read-write / sampler bindings per stage) and `get_constant_buffers`. Reaching into the
API-specific pipeline state for what `PipeState` abstracts away: `get_multisample_state` (MSAA),
`get_resource_states` (Vulkan image layouts / D3D12 resource-barrier states), `get_push_constants`
(Vulkan push constants / D3D12 root constants) and `get_root_signature` (D3D12 root signature +
descriptor heaps). All return binding **metadata** only - ids, slots, formats, sizes and
fixed-function state - consistent with the read-only inspection model.

What is still missing here:

- Other API-specific corners the unified `PipeState` abstracts away that don't yet have a focused
  tool (e.g. transform-feedback / stream-out bindings, tessellation domain detail, conditional/
  predicated rendering, render-pass/subpass structure). For these the specific D3D/Vulkan/GL
  pipeline state is the source. *(cf. the 25 `rd.pipeline.*` tools)*
- The actual **contents** behind these bindings (constant-buffer values, push-constant values,
  buffer/texture data) - that is the separate [Data readback](#data-readback) item, not part of
  this metadata surface.

### Richer event/action queries

This area is now largely covered. `get_event_details` returns the full `ActionDescription` for a
single event - flags, parent/previous/next event ids, marker colour, draw parameters
(indexed/instanced/indirect, index & vertex offsets, counts), dispatch dimensions, copy/resolve
source & destination, colour/depth outputs, child event ids, and the per-event API-call list (the
structured-file chunk names). `search_actions` does a server-side name-substring / action-type-flag
search over the whole tree (previously the agent had to page `get_action_tree` and filter
client-side). `get_resource_usage` lists where a resource is read/written across the frame
(`IReplayController::GetUsage`), with the usage kind and action name per event.
`diff_pipeline_state` reports the pipeline-state summary differences between two events.

What is still missing here:

- **Pass lists** (grouping actions into render passes) and per-event **callstacks** are not yet
  surfaced. *(cf. `rd.event.*`)*

### Shader workflow

`get_shader_source` now fetches the high-level **source** (file contents, entry point, source
encoding/compiler, compile flags) and the shader messages a stage emitted, alongside the existing
`disassemble_shader`. `debug_vertex` / `debug_pixel` / `debug_thread` provide **shader debugging**:
they run a single vertex/pixel/compute invocation to completion and return the inputs, a bounded
per-step trace, and the final variable state (including the outputs).

What is still missing here:

- **Interactive debugging** - the debug tools run a trace to completion; there is no incremental
  stepping, breakpoints, watch/expression evaluation, or source-line stepping held across calls.
  *(cf. `rd.debug.*`)*
- **Extract/save the shader binary** to a file (the raw `rawBytes` blob), and source-to-disassembly
  line mapping. *(cf. `rd.shader.*`)*
- **Shader edit-and-replace** - the marquee *write* capability: edit a shader and re-replay to
  see the effect. This would be the first genuinely mutating tool and needs a deliberate
  safety/consent model. *(cf. `rd.shader.edit_and_replace` and its `edit_plan` contract)*

### Performance

- GPU performance counters are now exposed: `list_counters` enumerates them and `sample_counters`
  samples them per-event (durations, primitives, shader invocations, samples) with most-expensive-
  first ranking. Still thin vs `rd.perf.*`: configurable time units for durations, aggregated
  frame-level pipeline statistics, and counter-set presets. *(cf. `rd.perf.*`)*

### Export & artifacts

- File-writing tools now exist under a conservative temp-dir / no-blind-overwrite policy:
  `save_texture` (a texture subresource → image file), `export_pipeline_state` (full pipeline state →
  JSON), `export_event_tree` (the action tree → nested JSON) and `export_frame_report` (capture
  summary + slowest draws + validation log → Markdown). Still missing: saving **buffers** and
  **meshes** to files, framebuffer screenshots, and a bundled "repro" zip (the `.rdc` plus the
  artifacts above). *(cf. `rd.export.*`, `rd.util.*`)*

### Higher-level analysis ("macros")

- Opinionated, multi-step analyses such as "summarize this frame", "explain why this pixel is
  this colour", "find the unexpected clear", "triage a missing draw", or a resource dependency
  graph. These compose the primitives above into agent-friendly answers. *(cf. `rd.macro.*`,
  `rd.diag.check_*`)* This fork only surfaces the raw validation log today
  (`get_debug_messages`).

### Reach beyond a single open capture

Process attach + `trigger_capture` cover the local inject-and-capture case. What remains:

- **Launch-and-capture** - start an executable under RenderDoc (`ExecuteAndInject`) rather than
  only injecting into an already-running PID; this is also the only capture path on non-Windows.
- **Capture/replay options** - `attach_to_process` uses RenderDoc's default capture options and
  an empty environment; exposing capture options, environment modifications, and queued/delayed
  captures (`QueueCapture`, frame number) would match the Live Capture UI.
- **Remote / Android** capture management - connect to a remote server, list targets, launch
  apps, copy/delete remote captures. *(cf. `rd.remote.*`, `rd.capture.open_*`)* This is a larger
  step toward "drive RenderDoc headlessly", which is squarely `rdx-tools`' territory and may be
  better left to it.
- **Open an arbitrary `.rdc` from a path** for inspection, rather than only the capture the user
  opened or one just triggered. *(cf. `rd.capture.open_file`)*

### Protocol & ergonomics

- **MCP Resources** (in addition to Tools) - expose the capture, shaders, or action tree as
  addressable resources the client can subscribe to.
- **Notifications** - emit `notifications/tools/listChanged` or capture-changed events so a
  client knows when the user loaded a different capture (currently `listChanged` is advertised
  as `false`).
- **Structured tool output** - payloads are currently JSON serialised into a single MCP text
  block; adopting MCP structured content would let clients parse results without a nested
  `JSON.parse`.

### Non-goals / cautions

- **Mutation requires care.** Inspection is read-only apart from `set_event`. The capture-side
  tools are the exception and are why `attach_to_process` is gated behind the existing
  `AllowProcessInject` setting - injection modifies another running process. Any further write
  capability (shader replace, resource rename) should likewise be gated behind explicit opt-in
  and clear consent, since the agent is acting on the user's live session.
- **`trigger_capture` can replace the open capture.** With `open: true` it loads the new capture
  into the replay view, displacing whatever the user had open - kept opt-in (default off) for
  that reason.
- **Single shared replay controller.** Tool execution is already serialised behind a mutex;
  any new long-running tool (e.g. shader debugging) must respect that to avoid stalling the UI.
  The target-control connection runs on its own pump thread, independent of the replay
  controller.
