# MCP Server

This fork of RenderDoc embeds a [Model Context Protocol](https://modelcontextprotocol.io)
(MCP) server directly in the `qrenderdoc` UI. It exposes the capture currently open in
RenderDoc to AI tools (Claude Code / Desktop, Cursor, etc.) over a localhost HTTP endpoint, so
an assistant can inspect what is loaded and reason about it without the user copying state out
by hand.

The implementation lives in [`qrenderdoc/Code/mcp/`](../qrenderdoc/Code/mcp/):

- `MCPServer.{h,cpp}` — the server: a `QObject` owning a worker `QThread` that runs the
  `QTcpServer` accept loop and dispatches JSON-RPC 2.0 (`initialize`, `tools/list`,
  `tools/call`). Transport is HTTP POST; JSON is built with Qt's `QJsonDocument` /
  `QJsonObject`, so there is no third-party dependency (Qt Network is already linked).
- `MCPTools.cpp` — the tool catalog and per-tool handlers.

---

## Overview

### What it is

The MCP server is an **in-process bridge** between the live RenderDoc session and an AI agent.
When enabled, `qrenderdoc` listens on `127.0.0.1:7398` (configurable) and speaks the MCP
Streamable-HTTP transport. The agent gets a set of read-only tools that mirror the data the
user is already looking at: the loaded capture, the action/event tree, pipeline state at the
current event, resources, shaders, and the validation log.

Crucially, the server operates on **the capture the human already has open**. There is no
separate replay process and no second copy of the capture — `set_event` moves the *live* UI
(Event Browser and all viewers), so the user and the agent stay on the same event. This makes
it well suited to collaborative debugging: the user drives RenderDoc, the agent reads the same
state and answers questions about it.

### Design goals

- **Zero extra dependencies** — pure Qt, compiled into `qrenderdoc`. No Python, no extra
  runtime to install or version-match.
- **Zero setup against a running session** — point an MCP client at the port and the currently
  open capture is immediately inspectable.
- **Safe by default** — off unless explicitly enabled; binds to localhost only; read-only
  except for navigation (`set_event`); optional bearer-token auth.
- **Consistent state** — all capture access is marshalled onto the correct thread (UI thread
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
| Agent transport | **Native MCP** (JSON-RPC over HTTP) | **CLI only** — agent shells out to `rdx.bat` / `bin/rdx`; no MCP transport |
| What it drives | The **live, already-open** capture in the GUI | Its **own** headless replay session(s) it opens from `.rdc` files |
| Dependencies | None beyond Qt | Bundles a full Python + `renderdoc.pyd` runtime |
| Surface area | 14 read-only inspection tools | ~196 `rd.*` tools (read, write, debug, perf, export, remote) |
| Capture source | Whatever the user opened | `rd.capture.open_file` / `open_replay`, incl. remote/Android |
| Mutation | Navigation only (`set_event`) | Shader edit/replace, resource rename, capture trigger, etc. |
| Sessions | Single (the open one) | Multiple isolated daemon contexts, warm resume |
| Best at | Collaborative, interactive inspection alongside a human | Headless/scripted automation and deep programmatic analysis |

In short: **this server gives an agent a window into the session a human is actively driving;
`rdx-tools` gives an agent its own programmable RenderDoc.** The capability gap (section
[Currently missing](#currently-missing-features--future-improvements)) is mapped largely
against what `rdx-tools` demonstrates is possible through the same underlying RenderDoc API.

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

1. `list_captures` / `get_capture_info` — confirm what is loaded.
2. `get_action_tree` — browse draws/dispatches/markers (paginated).
3. `set_event` — navigate to an event of interest (this moves the live UI).
4. `get_pipeline_state`, `get_shader`, `disassemble_shader`, `list_textures`, … — inspect the
   state at that event.
5. `get_debug_messages` — review API validation output.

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

All 14 tools are **read-only** except `set_event`, which only changes the navigation position.
Resource IDs are exchanged as their string form (e.g. `"ResourceId::1234"`) produced by the
`list_*` tools and accepted back by `get_resource`.

### Capture & frame

| Tool | Arguments | Returns |
|---|---|---|
| `list_captures` | — | Zero or one entry for the open capture: filename, loaded/loading, local/temporary, current event ID. (RenderDoc holds at most one capture.) |
| `get_capture_info` | — | Filename, API, current event, and resource/texture/buffer/debug-message counts. |
| `get_frame_info` | — | Frame number, file offsets/sizes, persistent & init-data sizes, capture timestamp, annotations flag. |
| `get_api_properties` | — | Graphics API, local renderer, GPU vendor, and replay capabilities (`remoteReplay`, `degraded`, `shaderDebugging`, `pixelHistory`). |

### Event navigation

| Tool | Arguments | Returns |
|---|---|---|
| `get_action_tree` | `offset`, `limit` | The action/event tree (draws, dispatches, markers) flattened to a paginated, depth-annotated list: event ID, action ID, name, depth, flags, index/instance counts, child count. |
| `set_event` | `eventId` *(required)* | Navigates the **live UI** to the event so subsequent queries reflect it; returns the resolved current event and action name. |

### Pipeline state

| Tool | Arguments | Returns |
|---|---|---|
| `get_pipeline_state` | — | Summary at the current event: bound shader per stage (id, name, entry point), primitive topology, render targets (resource + format), and depth target. |

### Resources

| Tool | Arguments | Returns |
|---|---|---|
| `list_resources` | `offset`, `limit`, `type` | Resources (id, name, type), optionally filtered by type (case-insensitive). |
| `list_textures` | `offset`, `limit` | Textures with dimensions, format, mip/array/sample counts, byte size. |
| `list_buffers` | `offset`, `limit` | Buffers with byte length, creation flags, GPU address. |
| `get_resource` | `id` *(required)* | Full detail for one resource: name, type, auto-generated-name flag, derived/parent resources, and texture- or buffer-specific fields. |

### Shaders

| Tool | Arguments | Returns |
|---|---|---|
| `get_shader` | `stage` *(required)* | Reflection for the shader bound at a stage: entry point, encoding, input/output counts, constant blocks, read-only/read-write resource bindings, and (compute) thread group dimensions. |
| `disassemble_shader` | `stage` *(required)*, `target` | Disassembly for the bound shader, plus the list of `availableTargets`. Defaults to the first target; output is length-capped. |

`stage` accepts `vertex`/`vs`, `hull`/`tess_control`/`hs`, `domain`/`tess_eval`/`ds`,
`geometry`/`gs`, `pixel`/`fragment`/`ps`/`fs`, `compute`/`cs`.

### Diagnostics

| Tool | Arguments | Returns |
|---|---|---|
| `get_debug_messages` | `offset`, `limit` | API validation/debug messages in the capture: event ID, category, severity, source, message ID, description. |

### Protocol surface

Beyond tools, the server implements the MCP `initialize` handshake (advertising
`tools.listChanged: false` and server instructions), `tools/list`, `tools/call`, `ping`, and
silently accepts `notifications/*`.

---

## Currently missing features / future improvements

The current tool set (iteration 1) is deliberately scoped to **read-only inspection of static
state**. The gaps below are organised roughly by effort/value; the right-hand notes reference
the corresponding `rdx-tools` capabilities, which prove these are reachable through the same
RenderDoc API surface.

### Data readback (highest value, currently absent)

The single biggest gap is that no tool returns **actual GPU data** — only metadata. An agent
can see that a texture exists but cannot look at its pixels, nor read a buffer or the
post-transform vertices.

- **Texture contents & analysis** — pixel values, region/subresource readback, min/max,
  histogram, per-pixel history, thumbnails, overlays. *(cf. `rd.texture.*`)*
- **Buffer contents** — raw and structured (format-decoded) reads, pattern search.
  *(cf. `rd.buffer.*`)*
- **Mesh / geometry** — post-VS and post-GS vertex data, decoded vertex/index buffers, the
  drawcall mesh config used by the Mesh Viewer. *(cf. `rd.mesh.*`)*
- **Constant buffer contents** — current `get_shader` lists constant *blocks* and their sizes
  but not the live values. *(cf. `rd.pipeline.get_constant_buffers`,
  `rd.shader.get_constant_buffer_contents`)*

### Deeper pipeline state

`get_pipeline_state` is a high-level summary. A full breakdown would expose per-stage detail
the user can see in the Pipeline State viewer but the agent currently cannot:

- Vertex input layout, vertex/index buffers, viewports & scissors, rasterizer / multisample /
  blend / depth-stencil state, full resource/UAV/sampler/descriptor bindings, push constants,
  root signature / descriptor heaps, and resource (barrier) states.
  *(cf. the ~30 `rd.pipeline.*` tools)*

### Richer event/action queries

- Action *details* for a single event, drawcall children, parent/marker chains, pass lists,
  per-event API call lists, callstacks, resource usage at an event, and **pipeline-state diff
  between two events**. *(cf. `rd.event.*`)*
- Server-side **search** of the action tree (currently the agent must page through
  `get_action_tree` and filter client-side). *(cf. `rd.event.search_actions`)*

### Shader workflow

- Fetch high-level **source** (not just disassembly), list entry points, extract/save the
  shader binary, and read shader compile/debug messages. *(cf. `rd.shader.*`)*
- **Shader debugging** — start a debug trace at a pixel/vertex/thread, step, inspect variables,
  evaluate expressions. *(cf. `rd.debug.*`)*
- **Shader edit-and-replace** — the marquee *write* capability: edit a shader and re-replay to
  see the effect. This would be the first genuinely mutating tool and needs a deliberate
  safety/consent model. *(cf. `rd.shader.edit_and_replace` and its `edit_plan` contract)*

### Performance

- Enumerate/sample GPU performance counters, per-event durations, frame timing, pipeline
  statistics. *(cf. `rd.perf.*`)* RenderDoc already exposes these via the replay controller.

### Export & artifacts

- Save textures/buffers/meshes to files, export pipeline-state / event-tree JSON, screenshots,
  and bundled "repro" or Markdown reports an agent could attach to a bug. *(cf. `rd.export.*`,
  `rd.util.*`)*

### Higher-level analysis ("macros")

- Opinionated, multi-step analyses such as "summarize this frame", "explain why this pixel is
  this colour", "find the unexpected clear", "triage a missing draw", or a resource dependency
  graph. These compose the primitives above into agent-friendly answers. *(cf. `rd.macro.*`,
  `rd.diag.check_*`)* This fork only surfaces the raw validation log today
  (`get_debug_messages`).

### Reach beyond a single open capture

- **Open a capture** from a path (rather than only inspecting what the user opened), and
  **remote / Android** capture management — connect to a remote server, list targets, launch
  apps, trigger/queue/copy captures. *(cf. `rd.remote.*`, `rd.capture.open_*`)* This is a
  larger philosophical step: it moves the server from "inspect the live session" toward
  "drive RenderDoc headlessly", which is squarely `rdx-tools`' territory and may be better left
  to it.

### Protocol & ergonomics

- **MCP Resources** (in addition to Tools) — expose the capture, shaders, or action tree as
  addressable resources the client can subscribe to.
- **Notifications** — emit `notifications/tools/listChanged` or capture-changed events so a
  client knows when the user loaded a different capture (currently `listChanged` is advertised
  as `false`).
- **Structured tool output** — payloads are currently JSON serialised into a single MCP text
  block; adopting MCP structured content would let clients parse results without a nested
  `JSON.parse`.

### Non-goals / cautions

- **Mutation requires care.** Everything except `set_event` is read-only today, which keeps the
  trust model simple. Any write capability (shader replace, resource rename) should be gated
  behind explicit opt-in and clear consent, since the agent is acting on the user's live
  session.
- **Single shared replay controller.** Tool execution is already serialised behind a mutex;
  any new long-running tool (e.g. shader debugging) must respect that to avoid stalling the UI.
