/******************************************************************************
 * The MIT License (MIT)
 *
 * Copyright (c) 2016-2026 Baldur Karlsson
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 ******************************************************************************/

// Implements the MCP tool catalog (tools/list) and the per-tool handlers (tools/call) for
// MCPServer. All handlers run on the network worker thread and marshal into the UI thread via
// GUIInvoke::blockcall (to read CaptureContext cached data) and into the replay thread via
// ICaptureContext::Replay().BlockInvoke (for replay-controller queries).

#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QStringList>
#include "Code/Interface/QRDInterface.h"
#include "Code/QRDUtils.h"
#include "Code/qprocessinfo.h"
#include "MCPServer.h"
#include "MCPTargetControl.h"

/////////////////////////////////////////////////////////////////////////////////////////////
// small helpers

static QString qs(const rdcstr &s)
{
  return QString(s);
}

static QString resIdStr(ResourceId id)
{
  return ToQStr(id);
}

static QJsonObject errorObj(const QString &msg)
{
  QJsonObject o;
  o[lit("error")] = msg;
  return o;
}

// Reads offset/limit pagination arguments, clamping limit to a sane range.
static void readPaging(const QJsonObject &args, int defaultLimit, int &offset, int &limit)
{
  offset = args.value(lit("offset")).toInt(0);
  if(offset < 0)
    offset = 0;

  limit = args.value(lit("limit")).toInt(defaultLimit);
  if(limit < 1)
    limit = 1;
  if(limit > 2000)
    limit = 2000;
}

// Verifies a capture is loaded and replayable. Runs the check on the UI thread.
static bool captureReady(ICaptureContext &ctx, QObject *anchor, QString &why)
{
  bool ready = false;
  GUIInvoke::blockcall(anchor, [&]() {
    if(!ctx.IsCaptureLoaded())
    {
      why = lit("No capture is currently loaded in RenderDoc.");
      return;
    }
    if(ctx.IsCaptureLoading())
    {
      why = lit("A capture is still loading; try again shortly.");
      return;
    }
    ResultDetails fatal = ctx.GetFatalError();
    if(!fatal.OK())
    {
      why = QFormatStr("Replay is in a fatal error state: %1").arg(qs(fatal.Message()));
      return;
    }
    ready = true;
  });
  return ready;
}

static bool parseStage(const QString &s, ShaderStage &stage)
{
  const QString l = s.toLower();
  if(l == lit("vertex") || l == lit("vs"))
    stage = ShaderStage::Vertex;
  else if(l == lit("hull") || l == lit("tess_control") || l == lit("hs"))
    stage = ShaderStage::Hull;
  else if(l == lit("domain") || l == lit("tess_eval") || l == lit("ds"))
    stage = ShaderStage::Domain;
  else if(l == lit("geometry") || l == lit("gs"))
    stage = ShaderStage::Geometry;
  else if(l == lit("pixel") || l == lit("fragment") || l == lit("ps") || l == lit("fs"))
    stage = ShaderStage::Pixel;
  else if(l == lit("compute") || l == lit("cs"))
    stage = ShaderStage::Compute;
  else
    return false;
  return true;
}

/////////////////////////////////////////////////////////////////////////////////////////////
// tool handlers

static QJsonObject tool_list_captures(ICaptureContext &ctx, QObject *anchor, bool &isError)
{
  (void)isError;

  QJsonArray captures;
  GUIInvoke::blockcall(anchor, [&]() {
    if(ctx.IsCaptureLoaded())
    {
      QJsonObject c;
      c[lit("filename")] = qs(ctx.GetCaptureFilename());
      c[lit("loaded")] = true;
      c[lit("loading")] = ctx.IsCaptureLoading();
      c[lit("local")] = ctx.IsCaptureLocal();
      c[lit("temporary")] = ctx.IsCaptureTemporary();
      c[lit("currentEventId")] = (qint64)ctx.CurEvent();
      captures.append(c);
    }
  });

  QJsonObject o;
  o[lit("count")] = captures.size();
  o[lit("captures")] = captures;
  return o;
}

static QJsonObject tool_get_capture_info(ICaptureContext &ctx, QObject *anchor, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  QJsonObject o;
  GUIInvoke::blockcall(anchor, [&]() {
    o[lit("filename")] = qs(ctx.GetCaptureFilename());
    o[lit("local")] = ctx.IsCaptureLocal();
    o[lit("temporary")] = ctx.IsCaptureTemporary();
    o[lit("currentEventId")] = (qint64)ctx.CurEvent();
    o[lit("api")] = ToQStr(ctx.APIProps().pipelineType);
    o[lit("frameNumber")] = (qint64)ctx.FrameInfo().frameNumber;
    o[lit("resourceCount")] = ctx.GetResources().count();
    o[lit("textureCount")] = ctx.GetTextures().count();
    o[lit("bufferCount")] = ctx.GetBuffers().count();
    o[lit("debugMessageCount")] = ctx.DebugMessages().count();
  });
  return o;
}

static QJsonObject tool_get_frame_info(ICaptureContext &ctx, QObject *anchor, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  QJsonObject o;
  GUIInvoke::blockcall(anchor, [&]() {
    const FrameDescription &f = ctx.FrameInfo();
    o[lit("frameNumber")] = (qint64)f.frameNumber;
    o[lit("fileOffset")] = (qint64)f.fileOffset;
    o[lit("uncompressedFileSize")] = (qint64)f.uncompressedFileSize;
    o[lit("compressedFileSize")] = (qint64)f.compressedFileSize;
    o[lit("persistentSize")] = (qint64)f.persistentSize;
    o[lit("initDataSize")] = (qint64)f.initDataSize;
    o[lit("captureTime")] = (qint64)f.captureTime;
    o[lit("containsAnnotations")] = f.containsAnnotations;
  });
  return o;
}

static QJsonObject tool_get_api_properties(ICaptureContext &ctx, QObject *anchor, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  QJsonObject o;
  GUIInvoke::blockcall(anchor, [&]() {
    const APIProperties &api = ctx.APIProps();
    o[lit("pipelineType")] = ToQStr(api.pipelineType);
    o[lit("localRenderer")] = ToQStr(api.localRenderer);
    o[lit("vendor")] = ToQStr(api.vendor);
    o[lit("remoteReplay")] = api.remoteReplay;
    o[lit("degraded")] = api.degraded;
    o[lit("shaderDebugging")] = api.shaderDebugging;
    o[lit("pixelHistory")] = api.pixelHistory;
  });
  return o;
}

static int countActions(const rdcarray<ActionDescription> &actions)
{
  int n = 0;
  for(const ActionDescription &a : actions)
  {
    n++;
    n += countActions(a.children);
  }
  return n;
}

static void flattenActions(const rdcarray<ActionDescription> &actions, const SDFile &sdfile,
                           int depth, int &index, int offset, int limit, QJsonArray &out)
{
  for(const ActionDescription &a : actions)
  {
    const int myIndex = index++;

    if(myIndex >= offset && out.size() < limit)
    {
      QJsonObject o;
      o[lit("eventId")] = (qint64)a.eventId;
      o[lit("actionId")] = (qint64)a.actionId;
      o[lit("name")] = qs(a.GetName(sdfile));
      o[lit("depth")] = depth;
      o[lit("flags")] = ToQStr(a.flags);
      if(a.numIndices > 0)
        o[lit("numIndices")] = (qint64)a.numIndices;
      if(a.numInstances > 0)
        o[lit("numInstances")] = (qint64)a.numInstances;
      o[lit("childCount")] = a.children.count();
      out.append(o);
    }

    flattenActions(a.children, sdfile, depth + 1, index, offset, limit, out);
  }
}

static QJsonObject tool_get_action_tree(ICaptureContext &ctx, QObject *anchor,
                                        const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  int offset = 0, limit = 0;
  readPaging(args, 200, offset, limit);

  QJsonObject o;
  GUIInvoke::blockcall(anchor, [&]() {
    const rdcarray<ActionDescription> &roots = ctx.CurRootActions();
    const SDFile &sdfile = ctx.GetStructuredFile();

    QJsonArray actions;
    int index = 0;
    flattenActions(roots, sdfile, 0, index, offset, limit, actions);

    o[lit("total")] = countActions(roots);
    o[lit("offset")] = offset;
    o[lit("limit")] = limit;
    o[lit("returned")] = actions.size();
    o[lit("actions")] = actions;
  });
  return o;
}

static QJsonObject tool_set_event(ICaptureContext &ctx, QObject *anchor, const QJsonObject &args,
                                  bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  if(!args.contains(lit("eventId")))
  {
    isError = true;
    return errorObj(lit("Missing required argument 'eventId'."));
  }

  const uint32_t eid = (uint32_t)args.value(lit("eventId")).toDouble();

  QJsonObject o;
  GUIInvoke::blockcall(anchor, [&]() {
    // moves the live UI (Event Browser and all viewers) to this event
    ctx.SetEventID({}, eid, eid, true);

    o[lit("currentEventId")] = (qint64)ctx.CurEvent();
    const ActionDescription *a = ctx.CurAction();
    if(a)
      o[lit("name")] = qs(a->GetName(ctx.GetStructuredFile()));
  });
  o[lit("ok")] = true;
  return o;
}

static QJsonObject tool_get_pipeline_state(ICaptureContext &ctx, QObject *anchor, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  static const ShaderStage stages[] = {ShaderStage::Vertex,   ShaderStage::Hull,
                                       ShaderStage::Domain,   ShaderStage::Geometry,
                                       ShaderStage::Pixel,    ShaderStage::Compute};

  QJsonObject o;
  GUIInvoke::blockcall(anchor, [&]() {
    const PipeState &pipe = ctx.CurPipelineState();

    o[lit("eventId")] = (qint64)ctx.CurEvent();
    o[lit("api")] = ToQStr(ctx.APIProps().pipelineType);
    o[lit("topology")] = ToQStr(pipe.GetPrimitiveTopology());

    QJsonObject shaders;
    for(ShaderStage stage : stages)
    {
      ResourceId sh = pipe.GetShader(stage);
      if(sh == ResourceId())
        continue;

      QJsonObject st;
      st[lit("shader")] = resIdStr(sh);
      st[lit("shaderName")] = qs(ctx.GetResourceName(sh));
      const rdcstr entry = pipe.GetShaderEntryPoint(stage);
      if(!entry.empty())
        st[lit("entryPoint")] = qs(entry);
      shaders[ToQStr(stage)] = st;
    }
    o[lit("shaders")] = shaders;

    QJsonArray rts;
    for(const Descriptor &d : pipe.GetOutputTargets())
    {
      if(d.resource == ResourceId())
        continue;
      QJsonObject rt;
      rt[lit("resource")] = resIdStr(d.resource);
      rt[lit("resourceName")] = qs(ctx.GetResourceName(d.resource));
      rt[lit("format")] = qs(d.format.Name());
      rts.append(rt);
    }
    o[lit("renderTargets")] = rts;

    Descriptor depth = pipe.GetDepthTarget();
    if(depth.resource != ResourceId())
    {
      QJsonObject dt;
      dt[lit("resource")] = resIdStr(depth.resource);
      dt[lit("resourceName")] = qs(ctx.GetResourceName(depth.resource));
      dt[lit("format")] = qs(depth.format.Name());
      o[lit("depthTarget")] = dt;
    }
  });
  return o;
}

/////////////////////////////////////////////////////////////////////////////////////////////
// deeper pipeline state tools
//
// These expose the per-stage detail of the Pipeline State viewer that get_pipeline_state only
// summarises, mirroring its tabs (vertex input, viewports, rasterizer, blend, depth/stencil,
// bindings, constant buffers). All reads go through the API-agnostic PipeState
// (ctx.CurPipelineState()) on the UI thread. They return METADATA only - ids, slots, formats,
// sizes and fixed-function state - never GPU data contents (texture pixels, buffer bytes, live
// constant-buffer values), which are a separate "data readback" concern.

// The unified PipeState exposes GetViewport(i)/GetScissor(i) but no count; the count is
// API-specific, so read it from the active API's pipeline state (as each PipelineStateViewer
// does). Only one CurXPipelineState() is non-NULL for a given capture.
static int activeViewportCount(ICaptureContext &ctx)
{
  if(const D3D11Pipe::State *s = ctx.CurD3D11PipelineState())
    return s->rasterizer.viewports.count();
  if(const D3D12Pipe::State *s = ctx.CurD3D12PipelineState())
    return s->rasterizer.viewports.count();
  if(const GLPipe::State *s = ctx.CurGLPipelineState())
    return s->rasterizer.viewports.count();
  if(const VKPipe::State *s = ctx.CurVulkanPipelineState())
    return s->viewportScissor.viewportScissors.count();
  return 0;
}

static QJsonObject stencilFaceJson(const StencilFace &f)
{
  QJsonObject o;
  o[lit("failOperation")] = ToQStr(f.failOperation);
  o[lit("depthFailOperation")] = ToQStr(f.depthFailOperation);
  o[lit("passOperation")] = ToQStr(f.passOperation);
  o[lit("function")] = ToQStr(f.function);
  o[lit("reference")] = (qint64)f.reference;
  o[lit("compareMask")] = (qint64)f.compareMask;
  o[lit("writeMask")] = (qint64)f.writeMask;
  return o;
}

// Record a buffer byte size, mapping RenderDoc's "rest of the buffer" sentinels (0xFFFFFFFF on
// D3D/GL, VK_WHOLE_SIZE / UINT64_MAX on Vulkan) to a clear wholeBuffer flag rather than a raw size
// that would otherwise wrap to a negative number in JSON.
static void setByteSize(QJsonObject &o, uint64_t byteSize)
{
  if(byteSize == 0xFFFFFFFFull || byteSize == 0xFFFFFFFFFFFFFFFFull)
    o[lit("wholeBuffer")] = true;
  else
    o[lit("byteSize")] = (qint64)byteSize;
}

// Append the bound-resource metadata of a (non-sampler) Descriptor to a binding object. Reads
// only ids/formats/sizes/sub-resource ranges - never the referenced GPU data.
static void appendDescriptorContents(ICaptureContext &ctx, QJsonObject &b, const Descriptor &d)
{
  if(d.resource != ResourceId())
  {
    b[lit("resource")] = resIdStr(d.resource);
    b[lit("resourceName")] = qs(ctx.GetResourceName(d.resource));
  }
  const QString fmt = qs(d.format.Name());
  if(!fmt.isEmpty() && fmt != lit("Undefined"))
    b[lit("format")] = fmt;
  if(d.view != ResourceId())
    b[lit("view")] = resIdStr(d.view);
  if(d.byteSize != 0)
  {
    b[lit("byteOffset")] = (qint64)d.byteOffset;
    setByteSize(b, d.byteSize);
  }
  if(d.firstMip != 0 || d.numMips != 1)
  {
    b[lit("firstMip")] = (qint64)d.firstMip;
    b[lit("numMips")] = (qint64)d.numMips;
  }
  if(d.firstSlice != 0 || d.numSlices != 1)
  {
    b[lit("firstSlice")] = (qint64)d.firstSlice;
    b[lit("numSlices")] = (qint64)d.numSlices;
  }
}

// Serialise read-only / read-write resource bindings. 'refl' is the matching reflection list
// (readOnlyResources or readWriteResources) used to recover the declared binding name from the
// access index.
static QJsonArray resourceBindingsArray(ICaptureContext &ctx, const rdcarray<UsedDescriptor> &binds,
                                        const rdcarray<ShaderResource> &refl)
{
  QJsonArray arr;
  for(const UsedDescriptor &ud : binds)
  {
    const DescriptorAccess &a = ud.access;
    QJsonObject b;
    if(a.index != DescriptorAccess::NoShaderBinding)
    {
      b[lit("index")] = (qint64)a.index;
      if(a.index < refl.count())
        b[lit("name")] = qs(refl[a.index].name);
    }
    if(a.arrayElement != 0)
      b[lit("arrayElement")] = (qint64)a.arrayElement;
    b[lit("descriptorType")] = ToQStr(a.type);
    if(a.staticallyUnused)
      b[lit("staticallyUnused")] = true;
    appendDescriptorContents(ctx, b, ud.descriptor);
    arr.append(b);
  }
  return arr;
}

// Serialise sampler bindings (metadata: the sampler object id plus address/filter state).
static QJsonArray samplerBindingsArray(ICaptureContext &ctx, const rdcarray<UsedDescriptor> &binds,
                                       const rdcarray<ShaderSampler> &refl)
{
  QJsonArray arr;
  for(const UsedDescriptor &ud : binds)
  {
    const DescriptorAccess &a = ud.access;
    const SamplerDescriptor &s = ud.sampler;
    QJsonObject b;
    if(a.index != DescriptorAccess::NoShaderBinding)
    {
      b[lit("index")] = (qint64)a.index;
      if(a.index < refl.count())
        b[lit("name")] = qs(refl[a.index].name);
    }
    if(a.arrayElement != 0)
      b[lit("arrayElement")] = (qint64)a.arrayElement;
    if(s.object != ResourceId())
    {
      b[lit("sampler")] = resIdStr(s.object);
      b[lit("samplerName")] = qs(ctx.GetResourceName(s.object));
    }
    b[lit("addressU")] = ToQStr(s.addressU);
    b[lit("addressV")] = ToQStr(s.addressV);
    b[lit("addressW")] = ToQStr(s.addressW);
    b[lit("compareFunction")] = ToQStr(s.compareFunction);
    if(s.maxAnisotropy > 1.0f)
      b[lit("maxAnisotropy")] = s.maxAnisotropy;
    b[lit("minLOD")] = s.minLOD;
    b[lit("maxLOD")] = s.maxLOD;
    if(s.mipBias != 0.0f)
      b[lit("mipBias")] = s.mipBias;
    arr.append(b);
  }
  return arr;
}

static QJsonObject tool_get_vertex_input(ICaptureContext &ctx, QObject *anchor, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  QJsonObject o;
  GUIInvoke::blockcall(anchor, [&]() {
    const PipeState &pipe = ctx.CurPipelineState();

    o[lit("eventId")] = (qint64)ctx.CurEvent();
    o[lit("topology")] = ToQStr(pipe.GetPrimitiveTopology());
    o[lit("rasterizedStream")] = pipe.GetRasterizedStream();
    if(pipe.IsRestartEnabled())
    {
      o[lit("primitiveRestart")] = true;
      o[lit("restartIndex")] = (qint64)pipe.GetRestartIndex();
    }

    QJsonArray attrs;
    for(const VertexInputAttribute &a : pipe.GetVertexInputs())
    {
      QJsonObject at;
      at[lit("name")] = qs(a.name);
      at[lit("vertexBuffer")] = a.vertexBuffer;
      at[lit("byteOffset")] = (qint64)a.byteOffset;
      at[lit("format")] = qs(a.format.Name());
      at[lit("used")] = a.used;
      if(a.perInstance)
      {
        at[lit("perInstance")] = true;
        at[lit("instanceRate")] = a.instanceRate;
      }
      if(a.genericEnabled)
        at[lit("genericEnabled")] = true;
      attrs.append(at);
    }
    o[lit("attributes")] = attrs;

    QJsonArray vbs;
    const rdcarray<BoundVBuffer> vbuffers = pipe.GetVBuffers();
    for(int i = 0; i < vbuffers.count(); i++)
    {
      const BoundVBuffer &vb = vbuffers[i];
      if(vb.resourceId == ResourceId())
        continue;
      QJsonObject v;
      v[lit("slot")] = i;
      v[lit("resource")] = resIdStr(vb.resourceId);
      v[lit("resourceName")] = qs(ctx.GetResourceName(vb.resourceId));
      v[lit("byteOffset")] = (qint64)vb.byteOffset;
      v[lit("byteStride")] = (qint64)vb.byteStride;
      setByteSize(v, vb.byteSize);
      vbs.append(v);
    }
    o[lit("vertexBuffers")] = vbs;

    const BoundVBuffer ib = pipe.GetIBuffer();
    if(ib.resourceId != ResourceId())
    {
      QJsonObject ibo;
      ibo[lit("resource")] = resIdStr(ib.resourceId);
      ibo[lit("resourceName")] = qs(ctx.GetResourceName(ib.resourceId));
      ibo[lit("byteOffset")] = (qint64)ib.byteOffset;
      ibo[lit("byteStride")] = (qint64)ib.byteStride;
      setByteSize(ibo, ib.byteSize);
      o[lit("indexBuffer")] = ibo;
    }
  });
  return o;
}

static QJsonObject tool_get_viewports_scissors(ICaptureContext &ctx, QObject *anchor, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  QJsonObject o;
  GUIInvoke::blockcall(anchor, [&]() {
    const PipeState &pipe = ctx.CurPipelineState();
    o[lit("eventId")] = (qint64)ctx.CurEvent();

    const int count = activeViewportCount(ctx);

    QJsonArray vps;
    QJsonArray scs;
    for(int i = 0; i < count; i++)
    {
      const Viewport vp = pipe.GetViewport((uint32_t)i);
      QJsonObject v;
      v[lit("index")] = i;
      v[lit("x")] = vp.x;
      v[lit("y")] = vp.y;
      v[lit("width")] = vp.width;
      v[lit("height")] = vp.height;
      v[lit("minDepth")] = vp.minDepth;
      v[lit("maxDepth")] = vp.maxDepth;
      v[lit("enabled")] = vp.enabled;
      vps.append(v);

      const Scissor sc = pipe.GetScissor((uint32_t)i);
      QJsonObject s;
      s[lit("index")] = i;
      s[lit("x")] = sc.x;
      s[lit("y")] = sc.y;
      s[lit("width")] = sc.width;
      s[lit("height")] = sc.height;
      s[lit("enabled")] = sc.enabled;
      scs.append(s);
    }
    o[lit("count")] = count;
    o[lit("viewports")] = vps;
    o[lit("scissors")] = scs;
  });
  return o;
}

static QJsonObject tool_get_rasterizer_state(ICaptureContext &ctx, QObject *anchor, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  QJsonObject o;
  GUIInvoke::blockcall(anchor, [&]() {
    const PipeState &pipe = ctx.CurPipelineState();
    const RasterState rs = pipe.GetRasterState();
    o[lit("eventId")] = (qint64)ctx.CurEvent();
    o[lit("fillMode")] = ToQStr(rs.fillMode);
    o[lit("cullMode")] = ToQStr(rs.cullMode);
    o[lit("frontCCW")] = rs.frontCCW;
  });
  return o;
}

static QJsonObject tool_get_blend_state(ICaptureContext &ctx, QObject *anchor, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  QJsonObject o;
  GUIInvoke::blockcall(anchor, [&]() {
    const PipeState &pipe = ctx.CurPipelineState();
    o[lit("eventId")] = (qint64)ctx.CurEvent();
    o[lit("independentBlend")] = pipe.IsIndependentBlendingEnabled();

    const rdcfixedarray<float, 4> bf = pipe.GetBlendFactor();
    QJsonArray factor;
    for(int i = 0; i < 4; i++)
      factor.append(bf[i]);
    o[lit("blendFactor")] = factor;

    QJsonArray blends;
    int idx = 0;
    for(const ColorBlend &cb : pipe.GetColorBlends())
    {
      QJsonObject b;
      b[lit("index")] = idx++;
      b[lit("enabled")] = cb.enabled;
      b[lit("writeMask")] = (qint64)cb.writeMask;
      if(cb.logicOperationEnabled)
        b[lit("logicOperation")] = ToQStr(cb.logicOperation);

      QJsonObject color;
      color[lit("source")] = ToQStr(cb.colorBlend.source);
      color[lit("destination")] = ToQStr(cb.colorBlend.destination);
      color[lit("operation")] = ToQStr(cb.colorBlend.operation);
      b[lit("colorBlend")] = color;

      QJsonObject alpha;
      alpha[lit("source")] = ToQStr(cb.alphaBlend.source);
      alpha[lit("destination")] = ToQStr(cb.alphaBlend.destination);
      alpha[lit("operation")] = ToQStr(cb.alphaBlend.operation);
      b[lit("alphaBlend")] = alpha;

      blends.append(b);
    }
    o[lit("targetBlends")] = blends;
  });
  return o;
}

static QJsonObject tool_get_depth_stencil_state(ICaptureContext &ctx, QObject *anchor, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  QJsonObject o;
  GUIInvoke::blockcall(anchor, [&]() {
    const PipeState &pipe = ctx.CurPipelineState();
    o[lit("eventId")] = (qint64)ctx.CurEvent();

    const DepthTestState d = pipe.GetDepthTestState();
    QJsonObject depth;
    depth[lit("depthEnable")] = d.depthEnable;
    depth[lit("depthWrites")] = d.depthWrites;
    depth[lit("depthFunction")] = ToQStr(d.depthFunction);
    if(d.depthBounds)
    {
      depth[lit("depthBounds")] = true;
      depth[lit("minDepthBounds")] = d.minDepthBounds;
      depth[lit("maxDepthBounds")] = d.maxDepthBounds;
    }
    o[lit("depth")] = depth;

    o[lit("stencilEnable")] = pipe.IsStencilTestEnabled();
    const rdcpair<StencilFace, StencilFace> faces = pipe.GetStencilFaces();
    o[lit("stencilFront")] = stencilFaceJson(faces.first);
    o[lit("stencilBack")] = stencilFaceJson(faces.second);
  });
  return o;
}

static QJsonObject tool_get_resource_bindings(ICaptureContext &ctx, QObject *anchor,
                                              const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  ShaderStage stage = ShaderStage::Vertex;
  if(!parseStage(args.value(lit("stage")).toString(), stage))
  {
    isError = true;
    return errorObj(
        lit("Missing or invalid 'stage' (vertex|hull|domain|geometry|pixel|compute)."));
  }

  const bool onlyUsed = args.value(lit("onlyUsed")).toBool(false);

  QJsonObject o;
  bool found = false;
  GUIInvoke::blockcall(anchor, [&]() {
    const PipeState &pipe = ctx.CurPipelineState();
    const ShaderReflection *refl = pipe.GetShaderReflection(stage);
    if(!refl)
      return;

    found = true;
    o[lit("eventId")] = (qint64)ctx.CurEvent();
    o[lit("stage")] = ToQStr(stage);
    o[lit("onlyUsed")] = onlyUsed;
    o[lit("readOnlyResources")] =
        resourceBindingsArray(ctx, pipe.GetReadOnlyResources(stage, onlyUsed), refl->readOnlyResources);
    o[lit("readWriteResources")] = resourceBindingsArray(
        ctx, pipe.GetReadWriteResources(stage, onlyUsed), refl->readWriteResources);
    o[lit("samplers")] = samplerBindingsArray(ctx, pipe.GetSamplers(stage, onlyUsed), refl->samplers);
  });

  if(!found)
  {
    isError = true;
    return errorObj(lit("No shader bound at the requested stage for the current event."));
  }
  return o;
}

static QJsonObject tool_get_constant_buffers(ICaptureContext &ctx, QObject *anchor,
                                             const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  ShaderStage stage = ShaderStage::Vertex;
  if(!parseStage(args.value(lit("stage")).toString(), stage))
  {
    isError = true;
    return errorObj(
        lit("Missing or invalid 'stage' (vertex|hull|domain|geometry|pixel|compute)."));
  }

  const bool onlyUsed = args.value(lit("onlyUsed")).toBool(false);

  QJsonObject o;
  bool found = false;
  GUIInvoke::blockcall(anchor, [&]() {
    const PipeState &pipe = ctx.CurPipelineState();
    const ShaderReflection *refl = pipe.GetShaderReflection(stage);
    if(!refl)
      return;

    found = true;
    o[lit("eventId")] = (qint64)ctx.CurEvent();
    o[lit("stage")] = ToQStr(stage);
    o[lit("onlyUsed")] = onlyUsed;

    QJsonArray arr;
    for(const UsedDescriptor &ud : pipe.GetConstantBlocks(stage, onlyUsed))
    {
      const DescriptorAccess &a = ud.access;
      QJsonObject b;
      if(a.index != DescriptorAccess::NoShaderBinding)
      {
        b[lit("index")] = (qint64)a.index;
        if(a.index < refl->constantBlocks.count())
        {
          const ConstantBlock &cb = refl->constantBlocks[a.index];
          b[lit("name")] = qs(cb.name);
          b[lit("declaredByteSize")] = (qint64)cb.byteSize;
          b[lit("variableCount")] = cb.variables.count();
          b[lit("bufferBacked")] = cb.bufferBacked;
        }
      }
      if(a.arrayElement != 0)
        b[lit("arrayElement")] = (qint64)a.arrayElement;
      if(a.staticallyUnused)
        b[lit("staticallyUnused")] = true;

      // the bound buffer behind this constant block - metadata only, contents are not read back
      const Descriptor &d = ud.descriptor;
      if(d.resource != ResourceId())
      {
        b[lit("resource")] = resIdStr(d.resource);
        b[lit("resourceName")] = qs(ctx.GetResourceName(d.resource));
        b[lit("byteOffset")] = (qint64)d.byteOffset;
        setByteSize(b, d.byteSize);
      }
      arr.append(b);
    }
    o[lit("constantBuffers")] = arr;
  });

  if(!found)
  {
    isError = true;
    return errorObj(lit("No shader bound at the requested stage for the current event."));
  }
  return o;
}

/////////////////////////////////////////////////////////////////////////////////////////////
// API-specific pipeline state tools
//
// The tools above read the API-agnostic PipeState. The state below has no unified accessor because
// it is API-specific - multisample/MSAA detail, push constants vs D3D12 root constants, the D3D12
// root signature / descriptor heaps, and Vulkan image-layout / D3D12 resource (barrier) states. So
// these reach into the active API's pipeline state via ctx.CurXPipelineState() (only one is
// non-NULL for a given capture). Still metadata only - no GPU data contents are read back.

static QJsonObject tool_get_multisample_state(ICaptureContext &ctx, QObject *anchor, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  QJsonObject o;
  GUIInvoke::blockcall(anchor, [&]() {
    o[lit("eventId")] = (qint64)ctx.CurEvent();
    o[lit("api")] = ToQStr(ctx.APIProps().pipelineType);

    if(const VKPipe::State *vk = ctx.CurVulkanPipelineState())
    {
      o[lit("rasterSamples")] = (qint64)vk->multisample.rasterSamples;
      o[lit("sampleShadingEnable")] = vk->multisample.sampleShadingEnable;
      o[lit("minSampleShading")] = vk->multisample.minSampleShading;
      o[lit("sampleMask")] = (qint64)vk->multisample.sampleMask;
      o[lit("alphaToCoverage")] = vk->colorBlend.alphaToCoverageEnable;
      o[lit("alphaToOne")] = vk->colorBlend.alphaToOneEnable;
    }
    else if(const D3D12Pipe::State *d12 = ctx.CurD3D12PipelineState())
    {
      o[lit("sampleMask")] = (qint64)d12->rasterizer.sampleMask;
      o[lit("forcedSampleCount")] = (qint64)d12->rasterizer.state.forcedSampleCount;
      o[lit("alphaToCoverage")] = d12->outputMerger.blendState.alphaToCoverage;
    }
    else if(const D3D11Pipe::State *d11 = ctx.CurD3D11PipelineState())
    {
      o[lit("multisampleEnable")] = d11->rasterizer.state.multisampleEnable;
      o[lit("antialiasedLines")] = d11->rasterizer.state.antialiasedLines;
      o[lit("forcedSampleCount")] = (qint64)d11->rasterizer.state.forcedSampleCount;
      o[lit("sampleMask")] = (qint64)d11->outputMerger.blendState.sampleMask;
      o[lit("alphaToCoverage")] = d11->outputMerger.blendState.alphaToCoverage;
    }
    else if(const GLPipe::State *gl = ctx.CurGLPipelineState())
    {
      o[lit("multisampleEnable")] = gl->rasterizer.state.multisampleEnable;
      o[lit("sampleShading")] = gl->rasterizer.state.sampleShading;
      o[lit("minSampleShadingRate")] = gl->rasterizer.state.minSampleShadingRate;
      o[lit("sampleMask")] = gl->rasterizer.state.sampleMask;
      o[lit("sampleMaskValue")] = (qint64)gl->rasterizer.state.sampleMaskValue;
      o[lit("sampleCoverage")] = gl->rasterizer.state.sampleCoverage;
      o[lit("sampleCoverageValue")] = gl->rasterizer.state.sampleCoverageValue;
      o[lit("sampleCoverageInvert")] = gl->rasterizer.state.sampleCoverageInvert;
      o[lit("alphaToCoverage")] = gl->rasterizer.state.alphaToCoverage;
    }
  });
  return o;
}

static QJsonObject tool_get_resource_states(ICaptureContext &ctx, QObject *anchor,
                                            const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  int offset = 0, limit = 0;
  readPaging(args, 200, offset, limit);

  QJsonObject o;
  GUIInvoke::blockcall(anchor, [&]() {
    o[lit("eventId")] = (qint64)ctx.CurEvent();
    o[lit("api")] = ToQStr(ctx.APIProps().pipelineType);

    QJsonArray arr;
    int total = 0;

    if(const VKPipe::State *vk = ctx.CurVulkanPipelineState())
    {
      total = vk->images.count();
      for(int i = offset; i < vk->images.count() && arr.size() < limit; i++)
      {
        const VKPipe::ImageData &img = vk->images[i];
        QJsonObject r;
        r[lit("resource")] = resIdStr(img.resourceId);
        r[lit("resourceName")] = qs(ctx.GetResourceName(img.resourceId));
        if(img.layouts.count() == 1)
        {
          r[lit("state")] = qs(img.layouts[0].name);
        }
        else
        {
          QJsonArray subs;
          for(const VKPipe::ImageLayout &l : img.layouts)
          {
            QJsonObject sub;
            sub[lit("state")] = qs(l.name);
            sub[lit("baseMip")] = (qint64)l.baseMip;
            sub[lit("numMip")] = (qint64)l.numMip;
            sub[lit("baseLayer")] = (qint64)l.baseLayer;
            sub[lit("numLayer")] = (qint64)l.numLayer;
            subs.append(sub);
          }
          r[lit("subresourceStates")] = subs;
        }
        arr.append(r);
      }
    }
    else if(const D3D12Pipe::State *d12 = ctx.CurD3D12PipelineState())
    {
      total = d12->resourceStates.count();
      for(int i = offset; i < d12->resourceStates.count() && arr.size() < limit; i++)
      {
        const D3D12Pipe::ResourceData &rd = d12->resourceStates[i];
        QJsonObject r;
        r[lit("resource")] = resIdStr(rd.resourceId);
        r[lit("resourceName")] = qs(ctx.GetResourceName(rd.resourceId));
        if(rd.states.count() == 1)
        {
          r[lit("state")] = qs(rd.states[0].name);
        }
        else
        {
          QJsonArray subs;
          for(const D3D12Pipe::ResourceState &st : rd.states)
            subs.append(qs(st.name));
          r[lit("subresourceStates")] = subs;
        }
        arr.append(r);
      }
    }
    else
    {
      o[lit("supported")] = false;
      o[lit("note")] =
          lit("Explicit resource/barrier states are tracked only for Vulkan (image layouts) and "
              "D3D12 (resource states).");
    }

    o[lit("total")] = total;
    o[lit("offset")] = offset;
    o[lit("limit")] = limit;
    o[lit("returned")] = arr.size();
    o[lit("resources")] = arr;
  });
  return o;
}

static QJsonObject tool_get_push_constants(ICaptureContext &ctx, QObject *anchor, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  static const ShaderStage stages[] = {ShaderStage::Vertex,   ShaderStage::Hull,
                                       ShaderStage::Domain,   ShaderStage::Geometry,
                                       ShaderStage::Pixel,    ShaderStage::Compute};

  QJsonObject o;
  GUIInvoke::blockcall(anchor, [&]() {
    o[lit("eventId")] = (qint64)ctx.CurEvent();
    o[lit("api")] = ToQStr(ctx.APIProps().pipelineType);

    if(const VKPipe::State *vk = ctx.CurVulkanPipelineState())
    {
      o[lit("byteSize")] = (qint64)vk->pushconsts.size();

      // the declared push-constant block layout from reflection (metadata only - no values). Push
      // constants reflect as a non-buffer-backed constant block that is neither a specialization
      // constant nor an inline uniform block.
      const PipeState &pipe = ctx.CurPipelineState();
      QJsonArray blocks;
      for(ShaderStage stage : stages)
      {
        const ShaderReflection *refl = pipe.GetShaderReflection(stage);
        if(!refl)
          continue;
        for(const ConstantBlock &cb : refl->constantBlocks)
        {
          if(cb.bufferBacked || cb.compileConstants || cb.inlineDataBytes)
            continue;
          QJsonObject b;
          b[lit("stage")] = ToQStr(stage);
          b[lit("name")] = qs(cb.name);
          b[lit("byteSize")] = (qint64)cb.byteSize;
          b[lit("variableCount")] = cb.variables.count();
          blocks.append(b);
        }
      }
      o[lit("blocks")] = blocks;
    }
    else if(const D3D12Pipe::State *d12 = ctx.CurD3D12PipelineState())
    {
      // D3D12's equivalent of push constants are root constants in the root signature
      QJsonArray rc;
      for(const D3D12Pipe::RootParam &p : d12->rootSignature.parameters)
      {
        if(p.constants.empty())
          continue;
        QJsonObject b;
        b[lit("space")] = (qint64)p.space;
        b[lit("register")] = (qint64)p.reg;
        b[lit("byteSize")] = (qint64)p.constants.size();
        b[lit("visibility")] = ToQStr(p.visibility);
        rc.append(b);
      }
      o[lit("rootConstants")] = rc;
      o[lit("note")] = lit("D3D12 push constants are root constants; see get_root_signature for the "
                           "full root parameter layout.");
    }
    else
    {
      o[lit("supported")] = false;
      o[lit("note")] = lit("Push constants are a Vulkan concept (and D3D12 root constants); D3D11 "
                           "and OpenGL use uniforms instead.");
    }
  });
  return o;
}

// Summarise a single D3D12 root parameter (kind inferred from which payload is populated).
static QJsonObject d3d12RootParamJson(ICaptureContext &ctx, const D3D12Pipe::RootParam &p, int index)
{
  QJsonObject o;
  o[lit("index")] = index;
  o[lit("visibility")] = ToQStr(p.visibility);
  if(!p.constants.empty())
  {
    o[lit("kind")] = lit("rootConstant");
    o[lit("space")] = (qint64)p.space;
    o[lit("register")] = (qint64)p.reg;
    o[lit("byteSize")] = (qint64)p.constants.size();
  }
  else if(!p.tableRanges.empty())
  {
    o[lit("kind")] = lit("descriptorTable");
    if(p.heap != ResourceId())
    {
      o[lit("heap")] = resIdStr(p.heap);
      o[lit("heapName")] = qs(ctx.GetResourceName(p.heap));
    }
    QJsonArray ranges;
    for(const D3D12Pipe::RootTableRange &rg : p.tableRanges)
    {
      QJsonObject r;
      r[lit("category")] = ToQStr(rg.category);
      r[lit("space")] = (qint64)rg.space;
      r[lit("baseRegister")] = (qint64)rg.baseRegister;
      r[lit("count")] = (qint64)rg.count;
      ranges.append(r);
    }
    o[lit("ranges")] = ranges;
  }
  else
  {
    o[lit("kind")] = lit("rootDescriptor");
    o[lit("space")] = (qint64)p.space;
    o[lit("register")] = (qint64)p.reg;
    if(p.descriptor.resource != ResourceId())
    {
      o[lit("resource")] = resIdStr(p.descriptor.resource);
      o[lit("resourceName")] = qs(ctx.GetResourceName(p.descriptor.resource));
    }
  }
  return o;
}

static QJsonObject tool_get_root_signature(ICaptureContext &ctx, QObject *anchor, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  QJsonObject o;
  bool isD3D12 = false;
  GUIInvoke::blockcall(anchor, [&]() {
    const D3D12Pipe::State *s = ctx.CurD3D12PipelineState();
    if(!s)
      return;

    isD3D12 = true;
    o[lit("eventId")] = (qint64)ctx.CurEvent();

    const D3D12Pipe::RootSignature &rs = s->rootSignature;
    if(rs.resourceId != ResourceId())
    {
      o[lit("rootSignature")] = resIdStr(rs.resourceId);
      o[lit("rootSignatureName")] = qs(ctx.GetResourceName(rs.resourceId));
    }

    QJsonArray heaps;
    for(ResourceId h : s->descriptorHeaps)
    {
      QJsonObject hh;
      hh[lit("resource")] = resIdStr(h);
      hh[lit("resourceName")] = qs(ctx.GetResourceName(h));
      heaps.append(hh);
    }
    o[lit("descriptorHeaps")] = heaps;

    QJsonArray params;
    for(int i = 0; i < rs.parameters.count(); i++)
      params.append(d3d12RootParamJson(ctx, rs.parameters[i], i));
    o[lit("parameters")] = params;

    QJsonArray statics;
    for(const D3D12Pipe::StaticSampler &ss : rs.staticSamplers)
    {
      QJsonObject sj;
      sj[lit("space")] = (qint64)ss.space;
      sj[lit("register")] = (qint64)ss.reg;
      sj[lit("visibility")] = ToQStr(ss.visibility);
      sj[lit("addressU")] = ToQStr(ss.descriptor.addressU);
      sj[lit("addressV")] = ToQStr(ss.descriptor.addressV);
      sj[lit("addressW")] = ToQStr(ss.descriptor.addressW);
      statics.append(sj);
    }
    o[lit("staticSamplers")] = statics;
  });

  if(!isD3D12)
  {
    isError = true;
    return errorObj(lit("get_root_signature applies to D3D12 captures only - root signatures and "
                        "descriptor heaps are a D3D12 concept."));
  }
  return o;
}

static QJsonObject tool_list_resources(ICaptureContext &ctx, QObject *anchor,
                                       const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  int offset = 0, limit = 0;
  readPaging(args, 200, offset, limit);
  const QString typeFilter = args.value(lit("type")).toString();

  QJsonObject o;
  GUIInvoke::blockcall(anchor, [&]() {
    const rdcarray<ResourceDescription> &resources = ctx.GetResources();

    QJsonArray arr;
    int matched = 0;
    for(const ResourceDescription &res : resources)
    {
      const QString typeStr = ToQStr(res.type);
      if(!typeFilter.isEmpty() && typeStr.compare(typeFilter, Qt::CaseInsensitive) != 0)
        continue;

      if(matched >= offset && arr.size() < limit)
      {
        QJsonObject r;
        r[lit("id")] = resIdStr(res.resourceId);
        r[lit("name")] = qs(ctx.GetResourceName(res.resourceId));
        r[lit("type")] = typeStr;
        arr.append(r);
      }
      matched++;
    }

    o[lit("total")] = matched;
    o[lit("offset")] = offset;
    o[lit("limit")] = limit;
    o[lit("returned")] = arr.size();
    o[lit("resources")] = arr;
  });
  return o;
}

static QJsonObject tool_list_textures(ICaptureContext &ctx, QObject *anchor,
                                      const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  int offset = 0, limit = 0;
  readPaging(args, 200, offset, limit);

  QJsonObject o;
  GUIInvoke::blockcall(anchor, [&]() {
    const rdcarray<TextureDescription> &textures = ctx.GetTextures();

    QJsonArray arr;
    for(int i = offset; i < textures.count() && arr.size() < limit; i++)
    {
      const TextureDescription &t = textures[i];
      QJsonObject r;
      r[lit("id")] = resIdStr(t.resourceId);
      r[lit("name")] = qs(ctx.GetResourceName(t.resourceId));
      r[lit("type")] = ToQStr(t.type);
      r[lit("format")] = qs(t.format.Name());
      r[lit("width")] = (qint64)t.width;
      r[lit("height")] = (qint64)t.height;
      r[lit("depth")] = (qint64)t.depth;
      r[lit("mips")] = (qint64)t.mips;
      r[lit("arraySize")] = (qint64)t.arraysize;
      r[lit("samples")] = (qint64)t.msSamp;
      r[lit("byteSize")] = (qint64)t.byteSize;
      arr.append(r);
    }

    o[lit("total")] = textures.count();
    o[lit("offset")] = offset;
    o[lit("limit")] = limit;
    o[lit("returned")] = arr.size();
    o[lit("textures")] = arr;
  });
  return o;
}

static QJsonObject tool_list_buffers(ICaptureContext &ctx, QObject *anchor, const QJsonObject &args,
                                     bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  int offset = 0, limit = 0;
  readPaging(args, 200, offset, limit);

  QJsonObject o;
  GUIInvoke::blockcall(anchor, [&]() {
    const rdcarray<BufferDescription> &buffers = ctx.GetBuffers();

    QJsonArray arr;
    for(int i = offset; i < buffers.count() && arr.size() < limit; i++)
    {
      const BufferDescription &b = buffers[i];
      QJsonObject r;
      r[lit("id")] = resIdStr(b.resourceId);
      r[lit("name")] = qs(ctx.GetResourceName(b.resourceId));
      r[lit("byteLength")] = (qint64)b.length;
      r[lit("flags")] = ToQStr(b.creationFlags);
      if(b.gpuAddress != 0)
        r[lit("gpuAddress")] = (qint64)b.gpuAddress;
      arr.append(r);
    }

    o[lit("total")] = buffers.count();
    o[lit("offset")] = offset;
    o[lit("limit")] = limit;
    o[lit("returned")] = arr.size();
    o[lit("buffers")] = arr;
  });
  return o;
}

static QJsonObject tool_get_resource(ICaptureContext &ctx, QObject *anchor, const QJsonObject &args,
                                     bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  const QString idStr = args.value(lit("id")).toString();
  if(idStr.isEmpty())
  {
    isError = true;
    return errorObj(lit("Missing required argument 'id' (use the id string from a list_* tool)."));
  }

  QJsonObject o;
  bool found = false;
  GUIInvoke::blockcall(anchor, [&]() {
    for(const ResourceDescription &res : ctx.GetResources())
    {
      if(resIdStr(res.resourceId) != idStr)
        continue;

      found = true;
      o[lit("id")] = idStr;
      o[lit("name")] = qs(ctx.GetResourceName(res.resourceId));
      o[lit("type")] = ToQStr(res.type);
      o[lit("autogeneratedName")] = res.autogeneratedName;

      QJsonArray derived;
      for(ResourceId d : res.derivedResources)
        derived.append(resIdStr(d));
      o[lit("derivedResources")] = derived;

      QJsonArray parents;
      for(ResourceId p : res.parentResources)
        parents.append(resIdStr(p));
      o[lit("parentResources")] = parents;

      TextureDescription *tex = ctx.GetTexture(res.resourceId);
      if(tex)
      {
        QJsonObject t;
        t[lit("format")] = qs(tex->format.Name());
        t[lit("textureType")] = ToQStr(tex->type);
        t[lit("width")] = (qint64)tex->width;
        t[lit("height")] = (qint64)tex->height;
        t[lit("depth")] = (qint64)tex->depth;
        t[lit("mips")] = (qint64)tex->mips;
        t[lit("arraySize")] = (qint64)tex->arraysize;
        t[lit("samples")] = (qint64)tex->msSamp;
        t[lit("byteSize")] = (qint64)tex->byteSize;
        o[lit("texture")] = t;
      }

      BufferDescription *buf = ctx.GetBuffer(res.resourceId);
      if(buf)
      {
        QJsonObject b;
        b[lit("byteLength")] = (qint64)buf->length;
        b[lit("flags")] = ToQStr(buf->creationFlags);
        if(buf->gpuAddress != 0)
          b[lit("gpuAddress")] = (qint64)buf->gpuAddress;
        o[lit("buffer")] = b;
      }
      break;
    }
  });

  if(!found)
  {
    isError = true;
    return errorObj(lit("No resource found with id ") + idStr);
  }
  return o;
}

static QJsonObject tool_get_shader(ICaptureContext &ctx, QObject *anchor, const QJsonObject &args,
                                   bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  ShaderStage stage = ShaderStage::Vertex;
  if(!parseStage(args.value(lit("stage")).toString(), stage))
  {
    isError = true;
    return errorObj(
        lit("Missing or invalid 'stage' (vertex|hull|domain|geometry|pixel|compute)."));
  }

  QJsonObject o;
  bool found = false;
  GUIInvoke::blockcall(anchor, [&]() {
    const PipeState &pipe = ctx.CurPipelineState();
    const ShaderReflection *refl = pipe.GetShaderReflection(stage);
    if(!refl)
      return;

    found = true;
    o[lit("stage")] = ToQStr(stage);
    o[lit("resourceId")] = resIdStr(refl->resourceId);
    o[lit("resourceName")] = qs(ctx.GetResourceName(refl->resourceId));
    o[lit("entryPoint")] = qs(refl->entryPoint);
    o[lit("encoding")] = ToQStr(refl->encoding);
    o[lit("inputCount")] = refl->inputSignature.count();
    o[lit("outputCount")] = refl->outputSignature.count();

    QJsonArray cbs;
    for(const ConstantBlock &cb : refl->constantBlocks)
    {
      QJsonObject c;
      c[lit("name")] = qs(cb.name);
      c[lit("variableCount")] = cb.variables.count();
      c[lit("byteSize")] = (qint64)cb.byteSize;
      c[lit("bufferBacked")] = cb.bufferBacked;
      cbs.append(c);
    }
    o[lit("constantBlocks")] = cbs;

    QJsonArray ro;
    for(const ShaderResource &res : refl->readOnlyResources)
    {
      QJsonObject r;
      r[lit("name")] = qs(res.name);
      r[lit("descriptorType")] = ToQStr(res.descriptorType);
      ro.append(r);
    }
    o[lit("readOnlyResources")] = ro;

    QJsonArray rw;
    for(const ShaderResource &res : refl->readWriteResources)
    {
      QJsonObject r;
      r[lit("name")] = qs(res.name);
      r[lit("descriptorType")] = ToQStr(res.descriptorType);
      rw.append(r);
    }
    o[lit("readWriteResources")] = rw;

    if(stage == ShaderStage::Compute)
    {
      QJsonArray dim;
      dim.append((qint64)refl->dispatchThreadsDimension[0]);
      dim.append((qint64)refl->dispatchThreadsDimension[1]);
      dim.append((qint64)refl->dispatchThreadsDimension[2]);
      o[lit("threadDimensions")] = dim;
    }
  });

  if(!found)
  {
    isError = true;
    return errorObj(lit("No shader bound at the requested stage for the current event."));
  }
  return o;
}

static QJsonObject tool_disassemble_shader(ICaptureContext &ctx, QObject *anchor,
                                           const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  ShaderStage stage = ShaderStage::Vertex;
  if(!parseStage(args.value(lit("stage")).toString(), stage))
  {
    isError = true;
    return errorObj(
        lit("Missing or invalid 'stage' (vertex|hull|domain|geometry|pixel|compute)."));
  }

  const QString requestedTarget = args.value(lit("target")).toString();

  // grab the reflection + owning pipeline on the UI thread (reads cached pipeline state)
  const ShaderReflection *refl = NULL;
  ResourceId pipeline;
  GUIInvoke::blockcall(anchor, [&]() {
    const PipeState &pipe = ctx.CurPipelineState();
    refl = pipe.GetShaderReflection(stage);
    if(refl)
      pipeline = (stage == ShaderStage::Compute) ? pipe.GetComputePipelineObject()
                                                 : pipe.GetGraphicsPipelineObject();
  });

  if(!refl)
  {
    isError = true;
    return errorObj(lit("No shader bound at the requested stage for the current event."));
  }

  QString disassembly;
  QString usedTarget = requestedTarget;
  QStringList availableTargets;

  // disassembly is a replay-controller query - run it on the replay thread
  ctx.Replay().BlockInvoke([&](IReplayController *r) {
    rdcarray<rdcstr> targets = r->GetDisassemblyTargets(true);
    for(const rdcstr &t : targets)
      availableTargets.append(qs(t));

    rdcstr target(requestedTarget);
    if(target.empty() && !targets.empty())
    {
      target = targets[0];
      usedTarget = qs(target);
    }

    disassembly = qs(r->DisassembleShader(pipeline, refl, target));
  });

  const int cap = 200000;
  const bool truncated = disassembly.size() > cap;
  if(truncated)
    disassembly = disassembly.left(cap);

  QJsonObject o;
  o[lit("stage")] = ToQStr(stage);
  o[lit("target")] = usedTarget;

  QJsonArray targetsArr;
  for(const QString &t : availableTargets)
    targetsArr.append(t);
  o[lit("availableTargets")] = targetsArr;

  o[lit("disassembly")] = disassembly;
  if(truncated)
    o[lit("truncated")] = true;
  return o;
}

static QJsonObject tool_get_debug_messages(ICaptureContext &ctx, QObject *anchor,
                                           const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  int offset = 0, limit = 0;
  readPaging(args, 200, offset, limit);

  QJsonObject o;
  GUIInvoke::blockcall(anchor, [&]() {
    const rdcarray<DebugMessage> &msgs = ctx.DebugMessages();

    QJsonArray arr;
    for(int i = offset; i < msgs.count() && arr.size() < limit; i++)
    {
      const DebugMessage &m = msgs[i];
      QJsonObject r;
      r[lit("eventId")] = (qint64)m.eventId;
      r[lit("category")] = ToQStr(m.category);
      r[lit("severity")] = ToQStr(m.severity);
      r[lit("source")] = ToQStr(m.source);
      r[lit("messageId")] = (qint64)m.messageID;
      r[lit("description")] = qs(m.description);
      arr.append(r);
    }

    o[lit("total")] = msgs.count();
    o[lit("offset")] = offset;
    o[lit("limit")] = limit;
    o[lit("returned")] = arr.size();
    o[lit("messages")] = arr;
  });
  return o;
}

/////////////////////////////////////////////////////////////////////////////////////////////
// target enumeration (shared by attach_to_process's already-present check and the connect tools)

struct TargetInfo
{
  uint32_t ident = 0;
  uint32_t pid = 0;
  QString target;
  QString api;
  bool busy = false;
  QString busyClient;
};

// Enumerate RenderDoc target-control connections active on the local machine. For each, a
// short-lived connection is opened (without forcing) just to read identifying metadata.
static QList<TargetInfo> enumerateLocalTargets()
{
  QList<TargetInfo> out;

  uint32_t ident = 0;
  for(int guard = 0; guard < 256; guard++)
  {
    ident = RENDERDOC_EnumerateRemoteTargets(rdcstr(), ident);
    if(ident == 0)
      break;

    TargetInfo ti;
    ti.ident = ident;

    // don't force the connection - we don't want to kick off whoever is already controlling it
    ITargetControl *c =
        RENDERDOC_CreateTargetControl(rdcstr(), ident, rdcstr("renderdoc-mcp-enum"), false);
    if(c)
    {
      if(c->Connected())
      {
        ti.pid = c->GetPID();
        ti.target = qs(c->GetTarget());
        ti.api = qs(c->GetAPI());
      }
      else
      {
        ti.busy = true;
        ti.busyClient = qs(c->GetBusyClient());
        ti.target = qs(c->GetTarget());
        ti.pid = c->GetPID();
      }
      c->Shutdown();
    }

    out.append(ti);
  }

  return out;
}

/////////////////////////////////////////////////////////////////////////////////////////////
// process attach / capture tools
//
// Unlike the inspection tools above (which read the open replay capture), these drive the capture
// side: enumerating processes, injecting RenderDoc into one, and triggering captures over a
// headless target-control connection owned by MCPServer (see MCPTargetControl). 'server' is used
// both as the GUIInvoke anchor and to reach that connection.

static QJsonObject tool_list_processes(MCPServer *server, const QJsonObject &args, bool &isError)
{
  (void)isError;

  int offset = 0, limit = 0;
  readPaging(args, 200, offset, limit);
  const QString nameFilter = args.value(lit("filter")).toString();

  // QProcessInfo::enumerate touches OS process/window APIs; run it on the UI thread, as the
  // Inject-into-Process dialog does.
  QProcessList processes;
  GUIInvoke::blockcall(server, [&]() { processes = QProcessInfo::enumerate(); });

  QJsonArray arr;
  int matched = 0;
  for(const QProcessInfo &p : processes)
  {
    if(!nameFilter.isEmpty() && !p.name().contains(nameFilter, Qt::CaseInsensitive))
      continue;

    if(matched >= offset && arr.size() < limit)
    {
      QJsonObject o;
      o[lit("pid")] = (qint64)p.pid();
      o[lit("name")] = p.name();
      if(!p.windowTitle().isEmpty())
        o[lit("windowTitle")] = p.windowTitle();
      if(!p.commandLine().isEmpty())
        o[lit("commandLine")] = p.commandLine();
      arr.append(o);
    }
    matched++;
  }

  QJsonObject o;
  o[lit("total")] = matched;
  o[lit("offset")] = offset;
  o[lit("limit")] = limit;
  o[lit("returned")] = arr.size();
  o[lit("processes")] = arr;
  return o;
}

static QJsonObject tool_attach_to_process(MCPServer *server, ICaptureContext &ctx,
                                          const QJsonObject &args, bool &isError)
{
  if(!args.contains(lit("pid")))
  {
    isError = true;
    return errorObj(lit("Missing required argument 'pid'."));
  }

  const uint32_t pid = (uint32_t)args.value(lit("pid")).toDouble();
  if(pid == 0)
  {
    isError = true;
    return errorObj(lit("Invalid 'pid'."));
  }

  // gate on the same setting that governs the Inject-into-Process UI, and build the capture path
  bool allowed = false;
  QString capturefile;
  GUIInvoke::blockcall(server, [&]() {
    allowed = ctx.Config().AllowProcessInject;
    capturefile = ctx.TempCaptureFilename(QFormatStr("process_%1").arg(pid));
  });

  if(!allowed)
  {
    isError = true;
    return errorObj(lit("Process injection is disabled. Enable \"Allow process injection\" in "
                        "RenderDoc Settings (Core) before using attach_to_process."));
  }

  MCPTargetControl *target = server->targetControl();
  if(target->isConnected())
  {
    MCPTargetControl::Status s = target->status();
    isError = true;
    return errorObj(QFormatStr("Already attached to %1 [PID %2]. Call detach_process first.")
                        .arg(s.target)
                        .arg(s.pid));
  }

  // Refuse to inject if the process already has RenderDoc loaded (it's exposing a target-control
  // port). Injecting a second copy collides with the existing one and trips RenderDoc's
  // multi-instance guard; connect_to_target is the right tool for an already-enabled app.
  for(const TargetInfo &t : enumerateLocalTargets())
  {
    if(t.pid == pid)
    {
      isError = true;
      return errorObj(
          QFormatStr("PID %1 (%2) already has RenderDoc loaded (target ident %3). Use "
                     "connect_to_target instead of injecting a second copy.")
              .arg(pid)
              .arg(t.target.isEmpty() ? lit("unknown") : t.target)
              .arg(t.ident));
    }
  }

  // inject RenderDoc into the running process. waitForExit=false returns once injection completes,
  // yielding the ident the target now listens on for control.
  CaptureOptions opts;
  RENDERDOC_GetDefaultCaptureOptions(&opts);

  rdcarray<EnvironmentModification> env;
  ExecuteResult res = RENDERDOC_InjectIntoProcess(pid, env, capturefile, opts, false);

  if(res.result.code != ResultCode::Succeeded)
  {
    isError = true;
    return errorObj(
        QFormatStr("Failed to inject into PID %1: %2").arg(pid).arg(qs(res.result.Message())));
  }

  QString error;
  if(!target->connect(res.ident, lit("renderdoc-mcp"), error))
  {
    isError = true;
    return errorObj(
        QFormatStr("Injected into PID %1 but could not establish a control connection: %2")
            .arg(pid)
            .arg(error));
  }

  MCPTargetControl::Status s = target->status();
  QJsonObject o;
  o[lit("ok")] = true;
  o[lit("attached")] = true;
  o[lit("pid")] = (qint64)(s.pid ? s.pid : pid);
  o[lit("target")] = s.target;
  if(!s.api.isEmpty())
    o[lit("api")] = s.api;
  return o;
}

static QJsonObject tool_get_attach_status(MCPServer *server, bool &isError)
{
  (void)isError;

  MCPTargetControl::Status s = server->targetControl()->status();

  QJsonObject o;
  o[lit("attached")] = s.connected;
  if(s.connected)
  {
    o[lit("pid")] = (qint64)s.pid;
    o[lit("target")] = s.target;
    if(!s.api.isEmpty())
      o[lit("api")] = s.api;
    o[lit("apiPresenting")] = s.apiPresenting;
    o[lit("apiSupported")] = s.apiSupported;
    o[lit("captureCount")] = s.captureCount;
  }
  return o;
}

static QJsonObject tool_detach_process(MCPServer *server, bool &isError)
{
  (void)isError;

  MCPTargetControl *target = server->targetControl();
  const bool was = target->isConnected();
  target->disconnect();

  QJsonObject o;
  o[lit("ok")] = true;
  o[lit("wasAttached")] = was;
  return o;
}

static QJsonObject tool_trigger_capture(MCPServer *server, ICaptureContext &ctx,
                                        const QJsonObject &args, bool &isError)
{
  MCPTargetControl *target = server->targetControl();
  if(!target->isConnected())
  {
    isError = true;
    return errorObj(lit("Not attached to any process. Call attach_to_process first."));
  }

  uint32_t numFrames = (uint32_t)args.value(lit("numFrames")).toInt(1);
  if(numFrames < 1)
    numFrames = 1;

  int timeoutMs = args.value(lit("timeoutMs")).toInt(10000);
  if(timeoutMs < 100)
    timeoutMs = 100;
  if(timeoutMs > 60000)
    timeoutMs = 60000;

  const bool autoOpen = args.value(lit("open")).toBool(false);

  QList<MCPTargetControl::Capture> caps;
  bool timedOut = false;
  QString error;
  if(!target->triggerCapture(numFrames, timeoutMs, caps, timedOut, error))
  {
    isError = true;
    return errorObj(error);
  }

  QJsonArray arr;
  for(const MCPTargetControl::Capture &c : caps)
  {
    QJsonObject o;
    o[lit("captureId")] = (qint64)c.captureId;
    o[lit("frameNumber")] = (qint64)c.frameNumber;
    o[lit("path")] = c.path;
    if(!c.api.isEmpty())
      o[lit("api")] = c.api;
    o[lit("byteSize")] = (qint64)c.byteSize;
    o[lit("local")] = c.local;
    arr.append(o);
  }

  // optionally open the most recent capture in the live replay view. Done asynchronously so we
  // don't block the worker on the (potentially lengthy) load; it replaces any open capture.
  QString openPath;
  if(autoOpen && !caps.isEmpty() && caps.back().local && !caps.back().path.isEmpty())
    openPath = caps.back().path;

  if(!openPath.isEmpty())
  {
    GUIInvoke::call(server, [&ctx, openPath]() {
      ctx.LoadCapture(openPath, ctx.Config().DefaultReplayOptions, openPath, true, true);
    });
  }

  QJsonObject o;
  o[lit("triggered")] = true;
  o[lit("timedOut")] = timedOut;
  o[lit("returned")] = arr.size();
  o[lit("captures")] = arr;
  if(!openPath.isEmpty())
    o[lit("openRequested")] = openPath;
  return o;
}

/////////////////////////////////////////////////////////////////////////////////////////////
// target connect tools (for apps that already have RenderDoc loaded)
//
// Unlike attach_to_process (which injects), these talk to RenderDoc instances already present in
// a process - e.g. an app that loaded the RenderDoc layer or the in-application API. Such an app
// exposes a target-control port; we connect to one (enumerated by enumerateLocalTargets above)
// without injecting.

static QJsonObject tool_list_targets(MCPServer *server, bool &isError)
{
  (void)isError;
  (void)server;

  QList<TargetInfo> targets = enumerateLocalTargets();

  QJsonArray arr;
  for(const TargetInfo &t : targets)
  {
    QJsonObject o;
    o[lit("ident")] = (qint64)t.ident;
    if(t.pid)
      o[lit("pid")] = (qint64)t.pid;
    if(!t.target.isEmpty())
      o[lit("target")] = t.target;
    if(!t.api.isEmpty())
      o[lit("api")] = t.api;
    if(t.busy)
    {
      o[lit("busy")] = true;
      if(!t.busyClient.isEmpty())
        o[lit("busyClient")] = t.busyClient;
    }
    arr.append(o);
  }

  QJsonObject o;
  o[lit("count")] = arr.size();
  o[lit("targets")] = arr;
  return o;
}

static QJsonObject tool_connect_to_target(MCPServer *server, const QJsonObject &args, bool &isError)
{
  MCPTargetControl *target = server->targetControl();
  if(target->isConnected())
  {
    MCPTargetControl::Status s = target->status();
    isError = true;
    return errorObj(QFormatStr("Already connected to %1 [PID %2]. Call detach_process first.")
                        .arg(s.target)
                        .arg(s.pid));
  }

  uint32_t ident = (uint32_t)args.value(lit("ident")).toDouble();
  const uint32_t pid = (uint32_t)args.value(lit("pid")).toDouble();

  if(ident == 0 && pid == 0)
  {
    isError = true;
    return errorObj(lit("Provide 'ident' (from list_targets) or 'pid'."));
  }

  // resolve a pid to its target ident by enumerating
  if(ident == 0)
  {
    for(const TargetInfo &t : enumerateLocalTargets())
    {
      if(t.pid == pid)
      {
        ident = t.ident;
        break;
      }
    }

    if(ident == 0)
    {
      isError = true;
      return errorObj(QFormatStr("No running RenderDoc target found for PID %1. Is the app "
                                 "RenderDoc-enabled (layer active)?")
                          .arg(pid));
    }
  }

  QString error;
  if(!target->connect(ident, lit("renderdoc-mcp"), error))
  {
    isError = true;
    return errorObj(QFormatStr("Failed to connect to target ident %1: %2").arg(ident).arg(error));
  }

  MCPTargetControl::Status s = target->status();
  QJsonObject o;
  o[lit("ok")] = true;
  o[lit("connected")] = true;
  o[lit("ident")] = (qint64)ident;
  o[lit("pid")] = (qint64)s.pid;
  o[lit("target")] = s.target;
  if(!s.api.isEmpty())
    o[lit("api")] = s.api;
  return o;
}

/////////////////////////////////////////////////////////////////////////////////////////////
// tool catalog

static QJsonObject prop(const QString &type, const QString &desc)
{
  QJsonObject o;
  o[lit("type")] = type;
  o[lit("description")] = desc;
  return o;
}

static QJsonObject toolDef(const QString &name, const QString &desc, const QJsonObject &properties,
                           const QStringList &required = QStringList())
{
  QJsonObject schema;
  schema[lit("type")] = lit("object");
  schema[lit("properties")] = properties;
  if(!required.isEmpty())
  {
    QJsonArray req;
    for(const QString &r : required)
      req.append(r);
    schema[lit("required")] = req;
  }

  QJsonObject t;
  t[lit("name")] = name;
  t[lit("description")] = desc;
  t[lit("inputSchema")] = schema;
  return t;
}

static QJsonObject pagingProps(const QString &what)
{
  QJsonObject props;
  props[lit("offset")] = prop(lit("integer"), lit("Index of the first ") + what + lit(" to return (default 0)."));
  props[lit("limit")] = prop(lit("integer"), lit("Maximum number of ") + what + lit(" to return (default 200, max 2000)."));
  return props;
}

QJsonArray MCPServer::toolDefinitions()
{
  QJsonArray tools;

  tools.append(toolDef(lit("list_captures"),
                       lit("List the capture(s) currently open in RenderDoc. RenderDoc holds at "
                           "most one capture at a time, so this returns zero or one entry."),
                       QJsonObject()));

  tools.append(toolDef(lit("get_capture_info"),
                       lit("Get summary information about the currently loaded capture: filename, "
                           "API, current event, and resource/texture/buffer counts."),
                       QJsonObject()));

  tools.append(toolDef(lit("get_frame_info"),
                       lit("Get frame metadata for the loaded capture: frame number, file sizes, "
                           "and capture timestamp."),
                       QJsonObject()));

  tools.append(toolDef(lit("get_api_properties"),
                       lit("Get API properties of the loaded capture: graphics API, GPU vendor, "
                           "and replay capabilities."),
                       QJsonObject()));

  {
    QJsonObject props = pagingProps(lit("actions"));
    tools.append(toolDef(
        lit("get_action_tree"),
        lit("Browse the action/event tree (draws, dispatches, markers, etc.) of the loaded "
            "capture as a flattened, paginated, depth-annotated list."),
        props));
  }

  {
    QJsonObject props;
    props[lit("eventId")] = prop(lit("integer"), lit("The event ID to navigate to."));
    tools.append(toolDef(
        lit("set_event"),
        lit("Navigate RenderDoc to a specific event. This moves the live UI (Event Browser and "
            "all viewers) so subsequent state queries reflect this event."),
        props, QStringList() << lit("eventId")));
  }

  tools.append(toolDef(lit("get_pipeline_state"),
                       lit("Get a summary of the bound pipeline state at the current event: bound "
                           "shaders per stage, primitive topology, render targets and depth target. "
                           "For per-stage detail use the focused get_vertex_input / "
                           "get_viewports_scissors / get_rasterizer_state / get_blend_state / "
                           "get_depth_stencil_state / get_resource_bindings / get_constant_buffers "
                           "tools."),
                       QJsonObject()));

  tools.append(toolDef(
      lit("get_vertex_input"),
      lit("Get the vertex-input stage state at the current event: primitive topology, rasterized "
          "stream, primitive-restart, vertex input attributes (name, slot, offset, format), bound "
          "vertex buffers and the index buffer (ids/offsets/strides/sizes - no contents)."),
      QJsonObject()));

  tools.append(toolDef(
      lit("get_viewports_scissors"),
      lit("Get the bound viewports and scissor rectangles at the current event (x/y/width/height, "
          "depth range, enabled flag)."),
      QJsonObject()));

  tools.append(toolDef(lit("get_rasterizer_state"),
                       lit("Get the common rasterizer state at the current event: fill mode, cull "
                           "mode and front-face winding."),
                       QJsonObject()));

  tools.append(toolDef(
      lit("get_blend_state"),
      lit("Get the output-merger blend state at the current event: the blend factor, whether "
          "independent blending is enabled, and per-target color/alpha blend equations, write mask "
          "and logic op."),
      QJsonObject()));

  tools.append(toolDef(
      lit("get_depth_stencil_state"),
      lit("Get the depth-stencil state at the current event: depth test/write/function and optional "
          "depth bounds, plus stencil enable and the front/back stencil face operations and masks."),
      QJsonObject()));

  {
    QJsonObject props;
    props[lit("stage")] = prop(lit("string"), lit("Shader stage: vertex, hull, domain, geometry, "
                                                  "pixel, or compute."));
    props[lit("onlyUsed")] = prop(lit("boolean"), lit("If true, omit descriptors declared but not "
                                                      "accessed by the shader (default false)."));
    tools.append(toolDef(
        lit("get_resource_bindings"),
        lit("Get the resource bindings for a shader stage at the current event: read-only "
            "resources, read/write (UAV) resources and samplers. Returns binding metadata only "
            "(slot, declared name, descriptor type, bound resource id/format/range, sub-resource "
            "range, sampler state) - not the resource contents."),
        props, QStringList() << lit("stage")));
  }

  {
    QJsonObject props;
    props[lit("stage")] = prop(lit("string"), lit("Shader stage: vertex, hull, domain, geometry, "
                                                  "pixel, or compute."));
    props[lit("onlyUsed")] = prop(lit("boolean"), lit("If true, omit constant blocks declared but "
                                                      "not accessed by the shader (default false)."));
    tools.append(toolDef(
        lit("get_constant_buffers"),
        lit("Get the constant blocks / constant buffers bound to a shader stage at the current "
            "event: declared name and size, variable count, and the bound buffer id/offset/range. "
            "Metadata only - it does not read back the constant buffer values."),
        props, QStringList() << lit("stage")));
  }

  tools.append(toolDef(
      lit("get_multisample_state"),
      lit("Get the multisample / MSAA state at the current event (API-specific): sample count/mask, "
          "alpha-to-coverage, and per-API fields such as sample shading (Vulkan/GL), forced sample "
          "count (D3D) and sample coverage (GL)."),
      QJsonObject()));

  {
    QJsonObject props = pagingProps(lit("resources"));
    tools.append(toolDef(
        lit("get_resource_states"),
        lit("Get the explicit resource/barrier states at the current event: Vulkan image layouts or "
            "D3D12 resource states, per resource (and per sub-resource range where they differ). "
            "Only Vulkan and D3D12 track these; other APIs report supported=false."),
        props));
  }

  tools.append(toolDef(
      lit("get_push_constants"),
      lit("Get push-constant metadata at the current event: on Vulkan the bound push-constant byte "
          "size and the declared block layout (name/size/variable count per stage); on D3D12 the "
          "root-constant parameters (space/register/size/visibility). Metadata only - no values. "
          "D3D11/OpenGL report supported=false (they use uniforms)."),
      QJsonObject()));

  tools.append(toolDef(
      lit("get_root_signature"),
      lit("Get the D3D12 root signature and bound descriptor heaps at the current event: root "
          "signature id, bound descriptor heaps, root parameters (root constants / root descriptors "
          "/ descriptor tables with their ranges) and static samplers. D3D12 captures only."),
      QJsonObject()));

  {
    QJsonObject props = pagingProps(lit("resources"));
    props[lit("type")] = prop(lit("string"), lit("Optional resource type filter (e.g. Texture, "
                                                  "Buffer, Shader), case-insensitive."));
    tools.append(toolDef(lit("list_resources"),
                         lit("List resources in the loaded capture (id, name, type)."), props));
  }

  tools.append(toolDef(lit("list_textures"),
                       lit("List textures in the loaded capture with dimensions, format and mip/"
                           "array/sample counts."),
                       pagingProps(lit("textures"))));

  tools.append(toolDef(lit("list_buffers"),
                       lit("List buffers in the loaded capture with byte length and usage flags."),
                       pagingProps(lit("buffers"))));

  {
    QJsonObject props;
    props[lit("id")] = prop(lit("string"), lit("The resource id string from a list_* tool (e.g. "
                                               "\"ResourceId::1234\")."));
    tools.append(toolDef(lit("get_resource"),
                         lit("Get full details for a single resource by id, including texture or "
                             "buffer specifics and derived/parent resources."),
                         props, QStringList() << lit("id")));
  }

  {
    QJsonObject props;
    props[lit("stage")] = prop(lit("string"), lit("Shader stage: vertex, hull, domain, geometry, "
                                                  "pixel, or compute."));
    tools.append(toolDef(lit("get_shader"),
                         lit("Get shader reflection for the shader bound at a stage at the current "
                             "event: entry point, encoding, constant blocks and resource bindings."),
                         props, QStringList() << lit("stage")));
  }

  {
    QJsonObject props;
    props[lit("stage")] = prop(lit("string"), lit("Shader stage: vertex, hull, domain, geometry, "
                                                  "pixel, or compute."));
    props[lit("target")] = prop(lit("string"), lit("Optional disassembly target (see "
                                                   "availableTargets); defaults to the first."));
    tools.append(toolDef(lit("disassemble_shader"),
                         lit("Disassemble the shader bound at a stage at the current event. Output "
                             "is capped in length."),
                         props, QStringList() << lit("stage")));
  }

  tools.append(toolDef(lit("get_debug_messages"),
                       lit("List validation/debug messages recorded in the loaded capture."),
                       pagingProps(lit("messages"))));

  // process attach / capture tools

  {
    QJsonObject props = pagingProps(lit("processes"));
    props[lit("filter")] = prop(lit("string"), lit("Optional case-insensitive substring to match "
                                                   "against the process name."));
    tools.append(toolDef(lit("list_processes"),
                         lit("List running processes on the local machine (pid, name, window title, "
                             "command line) that RenderDoc could attach to."),
                         props));
  }

  {
    QJsonObject props;
    props[lit("pid")] = prop(lit("integer"), lit("The process ID to inject RenderDoc into (from "
                                                 "list_processes)."));
    tools.append(toolDef(
        lit("attach_to_process"),
        lit("Inject RenderDoc into a running process by PID and open a control connection to it so "
            "captures can be triggered. Requires \"Allow process injection\" to be enabled in "
            "RenderDoc settings. Only one process can be attached at a time."),
        props, QStringList() << lit("pid")));
  }

  tools.append(toolDef(lit("get_attach_status"),
                       lit("Report whether RenderDoc is currently attached to a process, including "
                           "the target name, PID, API in use, and how many captures it has produced."),
                       QJsonObject()));

  tools.append(toolDef(lit("detach_process"),
                       lit("Close the control connection to the attached process. The target "
                           "application keeps running."),
                       QJsonObject()));

  {
    QJsonObject props;
    props[lit("numFrames")] = prop(lit("integer"), lit("How many frames to capture (default 1)."));
    props[lit("timeoutMs")] = prop(lit("integer"), lit("How long to wait for the capture to be "
                                                       "produced, in ms (default 10000, max 60000)."));
    props[lit("open")] = prop(lit("boolean"), lit("If true, open the resulting capture in "
                                                  "RenderDoc's replay view (replaces any capture "
                                                  "currently open)."));
    tools.append(toolDef(
        lit("trigger_capture"),
        lit("Trigger a frame capture on the attached process and wait for the resulting capture "
            "file. The process must be presenting frames. Returns the capture file path(s)."),
        props));
  }

  // target connect tools (for apps that already have RenderDoc - no injection)

  tools.append(toolDef(
      lit("list_targets"),
      lit("List RenderDoc instances already running in local processes (apps that loaded the "
          "RenderDoc layer or in-application API). Each entry has an ident (for connect_to_target), "
          "pid, target name and API. Unlike list_processes, these are connectable without injecting."),
      QJsonObject()));

  {
    QJsonObject props;
    props[lit("ident")] = prop(lit("integer"), lit("The target ident from list_targets."));
    props[lit("pid")] = prop(lit("integer"), lit("Alternatively, the process ID; its ident is "
                                                 "resolved automatically from list_targets."));
    tools.append(toolDef(
        lit("connect_to_target"),
        lit("Connect to a RenderDoc instance already running in a process (from list_targets), "
            "without injecting. Use this for apps that are already RenderDoc-enabled. Afterwards "
            "use trigger_capture / get_attach_status / detach_process as with attach_to_process."),
        props));
  }

  return tools;
}

/////////////////////////////////////////////////////////////////////////////////////////////
// dispatch

bool MCPServer::callTool(const QString &name, const QJsonObject &args, QJsonObject &payload,
                         bool &isError)
{
  isError = false;

  if(name == lit("list_captures"))
    payload = tool_list_captures(m_Ctx, this, isError);
  else if(name == lit("get_capture_info"))
    payload = tool_get_capture_info(m_Ctx, this, isError);
  else if(name == lit("get_frame_info"))
    payload = tool_get_frame_info(m_Ctx, this, isError);
  else if(name == lit("get_api_properties"))
    payload = tool_get_api_properties(m_Ctx, this, isError);
  else if(name == lit("get_action_tree"))
    payload = tool_get_action_tree(m_Ctx, this, args, isError);
  else if(name == lit("set_event"))
    payload = tool_set_event(m_Ctx, this, args, isError);
  else if(name == lit("get_pipeline_state"))
    payload = tool_get_pipeline_state(m_Ctx, this, isError);
  else if(name == lit("get_vertex_input"))
    payload = tool_get_vertex_input(m_Ctx, this, isError);
  else if(name == lit("get_viewports_scissors"))
    payload = tool_get_viewports_scissors(m_Ctx, this, isError);
  else if(name == lit("get_rasterizer_state"))
    payload = tool_get_rasterizer_state(m_Ctx, this, isError);
  else if(name == lit("get_blend_state"))
    payload = tool_get_blend_state(m_Ctx, this, isError);
  else if(name == lit("get_depth_stencil_state"))
    payload = tool_get_depth_stencil_state(m_Ctx, this, isError);
  else if(name == lit("get_resource_bindings"))
    payload = tool_get_resource_bindings(m_Ctx, this, args, isError);
  else if(name == lit("get_constant_buffers"))
    payload = tool_get_constant_buffers(m_Ctx, this, args, isError);
  else if(name == lit("get_multisample_state"))
    payload = tool_get_multisample_state(m_Ctx, this, isError);
  else if(name == lit("get_resource_states"))
    payload = tool_get_resource_states(m_Ctx, this, args, isError);
  else if(name == lit("get_push_constants"))
    payload = tool_get_push_constants(m_Ctx, this, isError);
  else if(name == lit("get_root_signature"))
    payload = tool_get_root_signature(m_Ctx, this, isError);
  else if(name == lit("list_resources"))
    payload = tool_list_resources(m_Ctx, this, args, isError);
  else if(name == lit("list_textures"))
    payload = tool_list_textures(m_Ctx, this, args, isError);
  else if(name == lit("list_buffers"))
    payload = tool_list_buffers(m_Ctx, this, args, isError);
  else if(name == lit("get_resource"))
    payload = tool_get_resource(m_Ctx, this, args, isError);
  else if(name == lit("get_shader"))
    payload = tool_get_shader(m_Ctx, this, args, isError);
  else if(name == lit("disassemble_shader"))
    payload = tool_disassemble_shader(m_Ctx, this, args, isError);
  else if(name == lit("get_debug_messages"))
    payload = tool_get_debug_messages(m_Ctx, this, args, isError);
  else if(name == lit("list_processes"))
    payload = tool_list_processes(this, args, isError);
  else if(name == lit("attach_to_process"))
    payload = tool_attach_to_process(this, m_Ctx, args, isError);
  else if(name == lit("get_attach_status"))
    payload = tool_get_attach_status(this, isError);
  else if(name == lit("detach_process"))
    payload = tool_detach_process(this, isError);
  else if(name == lit("trigger_capture"))
    payload = tool_trigger_capture(this, m_Ctx, args, isError);
  else if(name == lit("list_targets"))
    payload = tool_list_targets(this, isError);
  else if(name == lit("connect_to_target"))
    payload = tool_connect_to_target(this, args, isError);
  else
    return false;

  return true;
}
