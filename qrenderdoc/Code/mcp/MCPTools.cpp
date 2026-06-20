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

#include <string.h>
#include <algorithm>
#include <cmath>
#include <functional>
#include <vector>
#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QMap>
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

// Vulkan dynamic UBO/SSBO bindings (VK_DESCRIPTOR_TYPE_*_DYNAMIC) split their location: the
// descriptor carries the static base byteOffset (often 0) and the actual per-bind offset lives in
// the API pipeline state as a dynamic offset. Return the dynamic offset to ADD to
// descriptor.byteOffset. Without it, a constant block bound from a ring buffer (a per-draw
// sub-allocation - the common pattern) is read at the wrong sub-range and comes back all zeros.
// Mirrors VulkanPipelineStateViewer's constant-buffer resolution; non-Vulkan APIs report 0. Must be
// called on the UI thread (reads CurVulkanPipelineState).
static uint64_t vulkanDynamicByteOffset(ICaptureContext &ctx, ShaderStage stage,
                                        const DescriptorAccess &access)
{
  const VKPipe::State *vk = ctx.CurVulkanPipelineState();
  if(vk == NULL)
    return 0;

  // descriptor sets live on the bound pipeline object (compute vs graphics)
  const VKPipe::Pipeline &pipe = (stage == ShaderStage::Compute) ? vk->compute : vk->graphics;

  uint64_t dynamicOffset = 0;
  for(const VKPipe::DescriptorSet &set : pipe.descriptorSets)
  {
    for(const VKPipe::DynamicOffset &offs : set.dynamicOffsets)
    {
      if(set.descriptorSetResourceId == access.descriptorStore &&
         offs.descriptorByteOffset == access.byteOffset)
        dynamicOffset += offs.dynamicBufferByteOffset;
    }
  }
  return dynamicOffset;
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
        b[lit("byteOffset")] = (qint64)(d.byteOffset + vulkanDynamicByteOffset(ctx, stage, ud.access));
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

/////////////////////////////////////////////////////////////////////////////////////////////
// data readback tools
//
// Everything above returns metadata. These return actual GPU data, which means a replay-controller
// query: the read runs on the replay thread via ctx.Replay().BlockInvoke(...) (like
// disassemble_shader), after resolving ids / gathering bound state on the UI thread. Payloads are
// bounded (buffer reads are length-capped; constant-buffer variable trees have a node budget).

// Resolve a resource id string (as produced by the list_* tools) back to a ResourceId. Must run on
// the UI thread (reads the cached resource list).
static bool resolveResourceId(ICaptureContext &ctx, const QString &idStr, ResourceId &out)
{
  for(const ResourceDescription &res : ctx.GetResources())
  {
    if(resIdStr(res.resourceId) == idStr)
    {
      out = res.resourceId;
      return true;
    }
  }
  return false;
}

// The id argument is accepted as either "resourceId" or "id" for convenience.
static QString readIdArg(const QJsonObject &args)
{
  QString id = args.value(lit("resourceId")).toString();
  if(id.isEmpty())
    id = args.value(lit("id")).toString();
  return id;
}

// Serialise a PixelValue using the interpretation that matches the texture's component type.
static QJsonArray pixelValueJson(const PixelValue &pv, CompType ct)
{
  QJsonArray a;
  for(int i = 0; i < 4; i++)
  {
    if(ct == CompType::UInt)
      a.append((qint64)pv.uintValue[i]);
    else if(ct == CompType::SInt)
      a.append(pv.intValue[i]);
    else
      a.append(pv.floatValue[i]);
  }
  return a;
}

// Serialise the scalar/vector/matrix value of a leaf shader variable, reading the union member that
// matches its basic type.
static QJsonArray shaderVarValueJson(const ShaderVariable &v)
{
  int n = (int)v.rows * (int)v.columns;
  if(n < 1)
    n = 1;
  if(n > 16)
    n = 16;

  QJsonArray a;
  for(int i = 0; i < n; i++)
  {
    switch(v.type)
    {
      case VarType::Double: a.append(v.value.f64v[i]); break;
      case VarType::Half: a.append((double)(float)v.value.f16v[i]); break;
      case VarType::SInt: a.append(v.value.s32v[i]); break;
      case VarType::SShort: a.append(v.value.s16v[i]); break;
      case VarType::SByte: a.append(v.value.s8v[i]); break;
      case VarType::SLong: a.append((qint64)v.value.s64v[i]); break;
      case VarType::UInt: a.append((qint64)v.value.u32v[i]); break;
      case VarType::UShort: a.append((qint64)v.value.u16v[i]); break;
      case VarType::UByte: a.append((qint64)v.value.u8v[i]); break;
      case VarType::ULong: a.append((qint64)v.value.u64v[i]); break;
      case VarType::Bool: a.append(v.value.u32v[i] != 0); break;
      case VarType::Float:
      default: a.append(v.value.f32v[i]); break;
    }
  }
  return a;
}

// Recursively serialise a decoded shader variable (struct/array members or a leaf value). 'budget'
// bounds the total number of nodes emitted so a huge array can't blow the payload.
static QJsonObject shaderVarJson(const ShaderVariable &v, int &budget)
{
  QJsonObject o;
  o[lit("name")] = qs(v.name);
  o[lit("type")] = ToQStr(v.type);

  if(!v.members.empty())
  {
    QJsonArray m;
    for(const ShaderVariable &child : v.members)
    {
      if(budget <= 0)
      {
        o[lit("truncated")] = true;
        break;
      }
      budget--;
      m.append(shaderVarJson(child, budget));
    }
    o[lit("members")] = m;
  }
  else
  {
    if(v.rows > 1)
      o[lit("rows")] = v.rows;
    if(v.columns > 1)
      o[lit("columns")] = v.columns;
    o[lit("value")] = shaderVarValueJson(v);
  }
  return o;
}

static QJsonObject tool_get_buffer_data(ICaptureContext &ctx, QObject *anchor,
                                        const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  const QString idStr = readIdArg(args);
  if(idStr.isEmpty())
  {
    isError = true;
    return errorObj(lit("Missing required argument 'resourceId' (a buffer id from a list_* tool)."));
  }

  uint64_t offset = (uint64_t)args.value(lit("offset")).toDouble(0);
  int length = args.value(lit("length")).toInt(256);
  if(length < 1)
    length = 1;
  if(length > 65536)
    length = 65536;

  ResourceId id;
  bool found = false;
  uint64_t bufLen = 0;
  GUIInvoke::blockcall(anchor, [&]() {
    if(!resolveResourceId(ctx, idStr, id))
      return;
    BufferDescription *b = ctx.GetBuffer(id);
    if(!b)
      return;
    found = true;
    bufLen = b->length;
  });

  if(!found)
  {
    isError = true;
    return errorObj(lit("No buffer found with id ") + idStr);
  }

  if(offset > bufLen)
    offset = bufLen;
  uint64_t readLen = (uint64_t)length;
  if(readLen > bufLen - offset)
    readLen = bufLen - offset;

  bytebuf data;
  ctx.Replay().BlockInvoke(
      [&](IReplayController *r) { data = r->GetBufferData(id, offset, readLen); });

  const QByteArray raw((const char *)data.data(), (int)data.size());

  QJsonObject o;
  o[lit("resource")] = idStr;
  o[lit("bufferByteLength")] = (qint64)bufLen;
  o[lit("byteOffset")] = (qint64)offset;
  o[lit("returnedBytes")] = (qint64)data.size();
  o[lit("truncated")] = (offset + (uint64_t)data.size() < bufLen);
  o[lit("hex")] = QString::fromLatin1(raw.toHex().constData());
  return o;
}

static QJsonObject tool_pick_pixel(ICaptureContext &ctx, QObject *anchor, const QJsonObject &args,
                                   bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  const QString idStr = readIdArg(args);
  if(idStr.isEmpty())
  {
    isError = true;
    return errorObj(lit("Missing required argument 'resourceId' (a texture id from a list_* tool)."));
  }
  if(!args.contains(lit("x")) || !args.contains(lit("y")))
  {
    isError = true;
    return errorObj(lit("Missing required arguments 'x' and 'y' (pixel coordinates, top-left origin)."));
  }

  const uint32_t x = (uint32_t)args.value(lit("x")).toDouble();
  const uint32_t y = (uint32_t)args.value(lit("y")).toDouble();
  const uint32_t mip = (uint32_t)args.value(lit("mip")).toInt(0);
  const uint32_t slice = (uint32_t)args.value(lit("slice")).toInt(0);
  const uint32_t sample = (uint32_t)args.value(lit("sample")).toInt(0);

  ResourceId id;
  bool found = false;
  CompType ct = CompType::Float;
  uint32_t w = 0, h = 0;
  GUIInvoke::blockcall(anchor, [&]() {
    if(!resolveResourceId(ctx, idStr, id))
      return;
    TextureDescription *t = ctx.GetTexture(id);
    if(!t)
      return;
    found = true;
    ct = t->format.compType;
    w = t->width;
    h = t->height;
  });

  if(!found)
  {
    isError = true;
    return errorObj(lit("No texture found with id ") + idStr);
  }

  const Subresource sub(mip, slice, sample);
  PixelValue pv = {};
  ctx.Replay().BlockInvoke(
      [&](IReplayController *r) { pv = r->PickPixel(id, x, y, sub, CompType::Typeless); });

  QJsonObject o;
  o[lit("resource")] = idStr;
  o[lit("x")] = (qint64)x;
  o[lit("y")] = (qint64)y;
  o[lit("mip")] = (qint64)mip;
  o[lit("slice")] = (qint64)slice;
  o[lit("sample")] = (qint64)sample;
  o[lit("width")] = (qint64)w;
  o[lit("height")] = (qint64)h;
  o[lit("componentType")] = ToQStr(ct);
  o[lit("value")] = pixelValueJson(pv, ct);
  return o;
}

static QJsonObject tool_get_texture_minmax(ICaptureContext &ctx, QObject *anchor,
                                           const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  const QString idStr = readIdArg(args);
  if(idStr.isEmpty())
  {
    isError = true;
    return errorObj(lit("Missing required argument 'resourceId' (a texture id from a list_* tool)."));
  }

  const uint32_t mip = (uint32_t)args.value(lit("mip")).toInt(0);
  const uint32_t slice = (uint32_t)args.value(lit("slice")).toInt(0);
  const uint32_t sample = (uint32_t)args.value(lit("sample")).toInt(0);

  ResourceId id;
  bool found = false;
  CompType ct = CompType::Float;
  GUIInvoke::blockcall(anchor, [&]() {
    if(!resolveResourceId(ctx, idStr, id))
      return;
    TextureDescription *t = ctx.GetTexture(id);
    if(!t)
      return;
    found = true;
    ct = t->format.compType;
  });

  if(!found)
  {
    isError = true;
    return errorObj(lit("No texture found with id ") + idStr);
  }

  const Subresource sub(mip, slice, sample);
  rdcpair<PixelValue, PixelValue> mm;
  ctx.Replay().BlockInvoke(
      [&](IReplayController *r) { mm = r->GetMinMax(id, sub, CompType::Typeless); });

  QJsonObject o;
  o[lit("resource")] = idStr;
  o[lit("mip")] = (qint64)mip;
  o[lit("slice")] = (qint64)slice;
  o[lit("sample")] = (qint64)sample;
  o[lit("componentType")] = ToQStr(ct);
  o[lit("min")] = pixelValueJson(mm.first, ct);
  o[lit("max")] = pixelValueJson(mm.second, ct);
  return o;
}

static QJsonObject tool_get_constant_buffer_contents(ICaptureContext &ctx, QObject *anchor,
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

  const int slot = args.value(lit("slot")).toInt(0);
  const uint32_t arrayIndex = (uint32_t)args.value(lit("arrayIndex")).toInt(0);

  // gather everything GetCBufferVariableContents needs on the UI thread
  ResourceId pipeline, shader, buffer;
  rdcstr entry;
  uint64_t offset = 0, length = 0;
  QString cbName;
  uint32_t eid = 0;
  bool bufferBacked = false;
  bool found = false;
  bool badSlot = false;
  GUIInvoke::blockcall(anchor, [&]() {
    eid = ctx.CurEvent();
    const PipeState &pipe = ctx.CurPipelineState();
    const ShaderReflection *refl = pipe.GetShaderReflection(stage);
    if(!refl)
      return;
    if(slot < 0 || slot >= refl->constantBlocks.count())
    {
      badSlot = true;
      return;
    }
    found = true;

    const ConstantBlock &cb = refl->constantBlocks[slot];
    cbName = qs(cb.name);
    bufferBacked = cb.bufferBacked;
    shader = refl->resourceId;
    entry = refl->entryPoint;
    pipeline = (stage == ShaderStage::Compute) ? pipe.GetComputePipelineObject()
                                               : pipe.GetGraphicsPipelineObject();

    // Resolve the bound descriptor for this reflection slot by enumeration so we have the
    // DescriptorAccess, then add any Vulkan dynamic-UBO offset to the descriptor's static base.
    // A ring-buffer-backed block bound as a dynamic UBO would otherwise be read at the static base
    // (typically 0) and come back all zeros. Mirrors VulkanPipelineStateViewer.
    for(const UsedDescriptor &ud : pipe.GetConstantBlocks(stage))
    {
      if(ud.access.index == (uint32_t)slot && ud.access.arrayElement == arrayIndex)
      {
        buffer = ud.descriptor.resource;
        offset = ud.descriptor.byteOffset + vulkanDynamicByteOffset(ctx, stage, ud.access);
        length = ud.descriptor.byteSize;
        break;
      }
    }
  });

  if(badSlot)
  {
    isError = true;
    return errorObj(lit("Constant block 'slot' is out of range for the shader at this stage (see "
                        "get_shader / get_constant_buffers for valid slots)."));
  }
  if(!found)
  {
    isError = true;
    return errorObj(lit("No shader bound at the requested stage for the current event."));
  }

  // a whole-buffer size sentinel means "read the rest of the buffer", which the API expresses as 0
  if(length == 0xFFFFFFFFull || length == 0xFFFFFFFFFFFFFFFFull)
    length = 0;

  rdcarray<ShaderVariable> vars;
  ctx.Replay().BlockInvoke([&](IReplayController *r) {
    vars = r->GetCBufferVariableContents(pipeline, shader, stage, entry, (uint32_t)slot, buffer,
                                         offset, length);
  });

  QJsonObject o;
  o[lit("eventId")] = (qint64)eid;
  o[lit("stage")] = ToQStr(stage);
  o[lit("slot")] = slot;
  o[lit("name")] = cbName;
  o[lit("bufferBacked")] = bufferBacked;
  if(buffer != ResourceId())
  {
    o[lit("buffer")] = resIdStr(buffer);
    o[lit("byteOffset")] = (qint64)offset;
  }

  int budget = 4096;
  QJsonArray arr;
  for(const ShaderVariable &v : vars)
  {
    if(budget <= 0)
    {
      o[lit("truncated")] = true;
      break;
    }
    budget--;
    arr.append(shaderVarJson(v, budget));
  }
  o[lit("variables")] = arr;
  return o;
}

// Serialise a pixel-history ModificationValue (the colour interpreted per the texture's type, plus
// depth/stencil).
static QJsonObject modValueJson(const ModificationValue &m, CompType ct)
{
  QJsonObject o;
  o[lit("color")] = pixelValueJson(m.col, ct);
  o[lit("depth")] = m.depth;
  o[lit("stencil")] = m.stencil;
  return o;
}

// A simple buffer element format (e.g. "float3", "uint", "half2") for decode_buffer.
struct BufElemFormat
{
  int components = 1;
  int compSize = 4;
  bool isFloat = true;
  bool isHalf = false;
  bool isSigned = true;
};

static bool parseBufferFormat(const QString &fmt, BufElemFormat &out)
{
  QString s = fmt.trimmed().toLower();
  if(s.isEmpty())
    return false;

  out.components = 1;
  const QChar last = s.at(s.length() - 1);
  if(last.isDigit())
  {
    out.components = last.digitValue();
    s.chop(1);
  }
  if(out.components < 1 || out.components > 4)
    return false;

  if(s == lit("float") || s == lit("float32") || s == lit("f32"))
  {
    out.isFloat = true;
    out.isHalf = false;
    out.compSize = 4;
  }
  else if(s == lit("half") || s == lit("float16") || s == lit("f16"))
  {
    out.isFloat = true;
    out.isHalf = true;
    out.compSize = 2;
  }
  else if(s == lit("uint") || s == lit("uint32") || s == lit("u32"))
  {
    out.isFloat = false;
    out.isSigned = false;
    out.compSize = 4;
  }
  else if(s == lit("int") || s == lit("int32") || s == lit("i32") || s == lit("sint"))
  {
    out.isFloat = false;
    out.isSigned = true;
    out.compSize = 4;
  }
  else if(s == lit("ushort") || s == lit("uint16") || s == lit("u16"))
  {
    out.isFloat = false;
    out.isSigned = false;
    out.compSize = 2;
  }
  else if(s == lit("short") || s == lit("int16") || s == lit("i16"))
  {
    out.isFloat = false;
    out.isSigned = true;
    out.compSize = 2;
  }
  else if(s == lit("ubyte") || s == lit("uint8") || s == lit("u8"))
  {
    out.isFloat = false;
    out.isSigned = false;
    out.compSize = 1;
  }
  else if(s == lit("byte") || s == lit("sbyte") || s == lit("int8") || s == lit("i8"))
  {
    out.isFloat = false;
    out.isSigned = true;
    out.compSize = 1;
  }
  else
  {
    return false;
  }
  return true;
}

static QJsonValue decodeBufferComponent(const byte *p, const BufElemFormat &f)
{
  if(f.isFloat)
  {
    if(f.isHalf)
    {
      uint16_t h;
      memcpy(&h, p, 2);
      return (double)(float)rdhalf::make(h);
    }
    float v;
    memcpy(&v, p, 4);
    return (double)v;
  }
  if(f.isSigned)
  {
    if(f.compSize == 4)
    {
      int32_t v;
      memcpy(&v, p, 4);
      return v;
    }
    if(f.compSize == 2)
    {
      int16_t v;
      memcpy(&v, p, 2);
      return (int)v;
    }
    int8_t v;
    memcpy(&v, p, 1);
    return (int)v;
  }
  if(f.compSize == 4)
  {
    uint32_t v;
    memcpy(&v, p, 4);
    return (qint64)v;
  }
  if(f.compSize == 2)
  {
    uint16_t v;
    memcpy(&v, p, 2);
    return (qint64)v;
  }
  uint8_t v;
  memcpy(&v, p, 1);
  return (qint64)v;
}

static QJsonObject tool_read_texture_region(ICaptureContext &ctx, QObject *anchor,
                                            const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  const QString idStr = readIdArg(args);
  if(idStr.isEmpty())
  {
    isError = true;
    return errorObj(lit("Missing required argument 'resourceId' (a texture id from a list_* tool)."));
  }

  const uint32_t x = (uint32_t)args.value(lit("x")).toDouble(0);
  const uint32_t y = (uint32_t)args.value(lit("y")).toDouble(0);
  uint32_t width = (uint32_t)args.value(lit("width")).toInt(8);
  uint32_t height = (uint32_t)args.value(lit("height")).toInt(8);
  const uint32_t mip = (uint32_t)args.value(lit("mip")).toInt(0);
  const uint32_t slice = (uint32_t)args.value(lit("slice")).toInt(0);
  const uint32_t sample = (uint32_t)args.value(lit("sample")).toInt(0);

  if(width < 1)
    width = 1;
  if(height < 1)
    height = 1;

  ResourceId id;
  bool found = false;
  CompType ct = CompType::Float;
  uint32_t texW = 0, texH = 0;
  GUIInvoke::blockcall(anchor, [&]() {
    if(!resolveResourceId(ctx, idStr, id))
      return;
    TextureDescription *t = ctx.GetTexture(id);
    if(!t)
      return;
    found = true;
    ct = t->format.compType;
    texW = t->width;
    texH = t->height;
  });

  if(!found)
  {
    isError = true;
    return errorObj(lit("No texture found with id ") + idStr);
  }

  // clamp the region to the (mip 0) texture bounds
  uint32_t mipW = texW >> mip, mipH = texH >> mip;
  if(mipW < 1)
    mipW = 1;
  if(mipH < 1)
    mipH = 1;
  if(x >= mipW || y >= mipH)
  {
    isError = true;
    return errorObj(lit("Region origin is outside the texture/mip bounds."));
  }
  if(x + width > mipW)
    width = mipW - x;
  if(y + height > mipH)
    height = mipH - y;

  if((uint64_t)width * height > 1024)
  {
    isError = true;
    return errorObj(lit("Region too large: width*height must be <= 1024 pixels (each pixel is a "
                        "separate readback). Reduce width/height or call multiple times."));
  }

  const Subresource sub(mip, slice, sample);

  // all picks run in a single replay-thread hop
  QJsonArray rows;
  ctx.Replay().BlockInvoke([&](IReplayController *r) {
    for(uint32_t j = 0; j < height; j++)
    {
      QJsonArray row;
      for(uint32_t i = 0; i < width; i++)
      {
        PixelValue pv = r->PickPixel(id, x + i, y + j, sub, CompType::Typeless);
        row.append(pixelValueJson(pv, ct));
      }
      rows.append(row);
    }
  });

  QJsonObject o;
  o[lit("resource")] = idStr;
  o[lit("x")] = (qint64)x;
  o[lit("y")] = (qint64)y;
  o[lit("width")] = (qint64)width;
  o[lit("height")] = (qint64)height;
  o[lit("mip")] = (qint64)mip;
  o[lit("slice")] = (qint64)slice;
  o[lit("sample")] = (qint64)sample;
  o[lit("componentType")] = ToQStr(ct);
  o[lit("pixels")] = rows;
  return o;
}

static QJsonObject tool_get_texture_histogram(ICaptureContext &ctx, QObject *anchor,
                                              const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  const QString idStr = readIdArg(args);
  if(idStr.isEmpty())
  {
    isError = true;
    return errorObj(lit("Missing required argument 'resourceId' (a texture id from a list_* tool)."));
  }

  const uint32_t mip = (uint32_t)args.value(lit("mip")).toInt(0);
  const uint32_t slice = (uint32_t)args.value(lit("slice")).toInt(0);
  const uint32_t sample = (uint32_t)args.value(lit("sample")).toInt(0);

  rdcfixedarray<bool, 4> channels;
  channels[0] = channels[1] = channels[2] = true;
  channels[3] = false;
  if(args.value(lit("channels")).isArray())
  {
    const QJsonArray ch = args.value(lit("channels")).toArray();
    for(int i = 0; i < 4 && i < ch.size(); i++)
      channels[i] = ch[i].toBool();
  }

  const bool hasMin = args.contains(lit("minValue"));
  const bool hasMax = args.contains(lit("maxValue"));
  float minval = (float)args.value(lit("minValue")).toDouble(0.0);
  float maxval = (float)args.value(lit("maxValue")).toDouble(1.0);

  ResourceId id;
  bool found = false;
  CompType ct = CompType::Float;
  GUIInvoke::blockcall(anchor, [&]() {
    if(!resolveResourceId(ctx, idStr, id))
      return;
    TextureDescription *t = ctx.GetTexture(id);
    if(!t)
      return;
    found = true;
    ct = t->format.compType;
  });

  if(!found)
  {
    isError = true;
    return errorObj(lit("No texture found with id ") + idStr);
  }

  const Subresource sub(mip, slice, sample);

  rdcarray<uint32_t> buckets;
  ctx.Replay().BlockInvoke([&](IReplayController *r) {
    // auto-derive the value range from the actual min/max if not supplied
    if(!hasMin || !hasMax)
    {
      rdcpair<PixelValue, PixelValue> mm = r->GetMinMax(id, sub, CompType::Typeless);
      float lo = 0.0f, hi = 0.0f;
      bool first = true;
      for(int c = 0; c < 4; c++)
      {
        if(!channels[c])
          continue;
        float cmin, cmax;
        if(ct == CompType::UInt)
        {
          cmin = (float)mm.first.uintValue[c];
          cmax = (float)mm.second.uintValue[c];
        }
        else if(ct == CompType::SInt)
        {
          cmin = (float)mm.first.intValue[c];
          cmax = (float)mm.second.intValue[c];
        }
        else
        {
          cmin = mm.first.floatValue[c];
          cmax = mm.second.floatValue[c];
        }
        if(first || cmin < lo)
          lo = cmin;
        if(first || cmax > hi)
          hi = cmax;
        first = false;
      }
      if(!hasMin)
        minval = lo;
      if(!hasMax)
        maxval = hi;
    }

    if(maxval <= minval)
      maxval = minval + 1.0f;

    buckets = r->GetHistogram(id, sub, CompType::Typeless, minval, maxval, channels);
  });

  QJsonArray ch;
  for(int i = 0; i < 4; i++)
    ch.append(channels[i]);
  QJsonArray bucketArr;
  for(uint32_t b : buckets)
    bucketArr.append((qint64)b);

  QJsonObject o;
  o[lit("resource")] = idStr;
  o[lit("mip")] = (qint64)mip;
  o[lit("slice")] = (qint64)slice;
  o[lit("sample")] = (qint64)sample;
  o[lit("componentType")] = ToQStr(ct);
  o[lit("minValue")] = minval;
  o[lit("maxValue")] = maxval;
  o[lit("channels")] = ch;
  o[lit("bucketCount")] = bucketArr.size();
  o[lit("buckets")] = bucketArr;
  return o;
}

static QJsonObject tool_get_pixel_history(ICaptureContext &ctx, QObject *anchor,
                                          const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  const QString idStr = readIdArg(args);
  if(idStr.isEmpty())
  {
    isError = true;
    return errorObj(lit("Missing required argument 'resourceId' (a texture id from a list_* tool)."));
  }
  if(!args.contains(lit("x")) || !args.contains(lit("y")))
  {
    isError = true;
    return errorObj(lit("Missing required arguments 'x' and 'y' (pixel coordinates, top-left origin)."));
  }

  const uint32_t x = (uint32_t)args.value(lit("x")).toDouble();
  const uint32_t y = (uint32_t)args.value(lit("y")).toDouble();
  const uint32_t mip = (uint32_t)args.value(lit("mip")).toInt(0);
  const uint32_t slice = (uint32_t)args.value(lit("slice")).toInt(0);
  const uint32_t sample = (uint32_t)args.value(lit("sample")).toInt(0);

  ResourceId id;
  bool found = false;
  bool supported = false;
  CompType ct = CompType::Float;
  GUIInvoke::blockcall(anchor, [&]() {
    supported = ctx.APIProps().pixelHistory;
    if(!resolveResourceId(ctx, idStr, id))
      return;
    TextureDescription *t = ctx.GetTexture(id);
    if(!t)
      return;
    found = true;
    ct = t->format.compType;
  });

  if(!found)
  {
    isError = true;
    return errorObj(lit("No texture found with id ") + idStr);
  }
  if(!supported)
  {
    isError = true;
    return errorObj(lit("Pixel history is not supported for this capture/replay (see "
                        "get_api_properties.pixelHistory)."));
  }

  const Subresource sub(mip, slice, sample);
  rdcarray<PixelModification> history;
  ctx.Replay().BlockInvoke(
      [&](IReplayController *r) { history = r->PixelHistory(id, x, y, sub, CompType::Typeless); });

  QJsonArray arr;
  const int cap = 1000;
  bool truncated = false;
  for(const PixelModification &pm : history)
  {
    if(arr.size() >= cap)
    {
      truncated = true;
      break;
    }
    QJsonObject e;
    e[lit("eventId")] = (qint64)pm.eventId;
    e[lit("primitiveId")] = (qint64)pm.primitiveID;
    e[lit("fragIndex")] = (qint64)pm.fragIndex;
    e[lit("passed")] = pm.Passed();
    if(pm.shaderDiscarded)
      e[lit("shaderDiscarded")] = true;
    if(pm.depthTestFailed)
      e[lit("depthTestFailed")] = true;
    if(pm.stencilTestFailed)
      e[lit("stencilTestFailed")] = true;
    if(pm.backfaceCulled)
      e[lit("backfaceCulled")] = true;
    if(pm.scissorClipped)
      e[lit("scissorClipped")] = true;
    if(pm.depthClipped)
      e[lit("depthClipped")] = true;
    if(pm.depthBoundsFailed)
      e[lit("depthBoundsFailed")] = true;
    if(pm.viewClipped)
      e[lit("viewClipped")] = true;
    if(pm.sampleMasked)
      e[lit("sampleMasked")] = true;
    if(pm.unboundPS)
      e[lit("unboundPS")] = true;
    if(pm.directShaderWrite)
      e[lit("directShaderWrite")] = true;
    e[lit("preMod")] = modValueJson(pm.preMod, ct);
    e[lit("shaderOut")] = modValueJson(pm.shaderOut, ct);
    e[lit("postMod")] = modValueJson(pm.postMod, ct);
    arr.append(e);
  }

  QJsonObject o;
  o[lit("resource")] = idStr;
  o[lit("x")] = (qint64)x;
  o[lit("y")] = (qint64)y;
  o[lit("mip")] = (qint64)mip;
  o[lit("slice")] = (qint64)slice;
  o[lit("sample")] = (qint64)sample;
  o[lit("componentType")] = ToQStr(ct);
  o[lit("returned")] = arr.size();
  if(truncated)
    o[lit("truncated")] = true;
  o[lit("modifications")] = arr;
  return o;
}

static QJsonObject tool_decode_buffer(ICaptureContext &ctx, QObject *anchor, const QJsonObject &args,
                                      bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  const QString idStr = readIdArg(args);
  if(idStr.isEmpty())
  {
    isError = true;
    return errorObj(lit("Missing required argument 'resourceId' (a buffer id from a list_* tool)."));
  }

  BufElemFormat fmt;
  if(!parseBufferFormat(args.value(lit("format")).toString(), fmt))
  {
    isError = true;
    return errorObj(lit("Missing or invalid 'format'. Use e.g. float, float2..float4, half2, int, "
                        "uint, short, ushort, byte, ubyte (optionally with a 1-4 component suffix)."));
  }

  const uint64_t offset = (uint64_t)args.value(lit("offset")).toDouble(0);
  const int elemSize = fmt.compSize * fmt.components;

  int count = args.value(lit("count")).toInt(0);    // 0 = as many as fit (capped)

  ResourceId id;
  bool found = false;
  uint64_t bufLen = 0;
  GUIInvoke::blockcall(anchor, [&]() {
    if(!resolveResourceId(ctx, idStr, id))
      return;
    BufferDescription *b = ctx.GetBuffer(id);
    if(!b)
      return;
    found = true;
    bufLen = b->length;
  });

  if(!found)
  {
    isError = true;
    return errorObj(lit("No buffer found with id ") + idStr);
  }

  uint64_t avail = (offset < bufLen) ? (bufLen - offset) : 0;
  int maxCount = (int)(avail / (uint64_t)elemSize);
  if(count <= 0 || count > maxCount)
    count = maxCount;
  if(count > 4096)
    count = 4096;

  const uint64_t readLen = (uint64_t)count * (uint64_t)elemSize;

  bytebuf data;
  if(readLen > 0)
    ctx.Replay().BlockInvoke(
        [&](IReplayController *r) { data = r->GetBufferData(id, offset, readLen); });

  const byte *p = data.data();
  const int have = (int)(data.size() / (size_t)elemSize);

  QJsonArray elems;
  for(int e = 0; e < have; e++)
  {
    if(fmt.components == 1)
    {
      elems.append(decodeBufferComponent(p + (size_t)e * elemSize, fmt));
    }
    else
    {
      QJsonArray comps;
      for(int c = 0; c < fmt.components; c++)
        comps.append(decodeBufferComponent(p + (size_t)e * elemSize + (size_t)c * fmt.compSize, fmt));
      elems.append(comps);
    }
  }

  QJsonObject o;
  o[lit("resource")] = idStr;
  o[lit("format")] = args.value(lit("format")).toString();
  o[lit("byteOffset")] = (qint64)offset;
  o[lit("elementByteSize")] = elemSize;
  o[lit("bufferByteLength")] = (qint64)bufLen;
  o[lit("returnedElements")] = elems.size();
  o[lit("truncated")] = (offset + readLen < bufLen);
  o[lit("elements")] = elems;
  return o;
}

// Decode one element described by a *regular* ResourceFormat into a JSON array of component values.
// Handles the float/half and integer cases that cover post-VS position output; returns false for
// special/packed or otherwise unsupported formats (the caller then falls back to raw hex).
static bool decodeResourceFormatElement(const byte *p, const ResourceFormat &fmt, QJsonArray &out)
{
  if(fmt.Special())
    return false;
  const int n = (int)fmt.compCount;
  const int w = (int)fmt.compByteWidth;
  if(n < 1 || n > 4)
    return false;

  for(int c = 0; c < n; c++)
  {
    const byte *cp = p + (size_t)c * (size_t)w;
    if(fmt.compType == CompType::Float)
    {
      if(w == 4)
      {
        float v;
        memcpy(&v, cp, 4);
        out.append((double)v);
      }
      else if(w == 2)
      {
        uint16_t h;
        memcpy(&h, cp, 2);
        out.append((double)(float)rdhalf::make(h));
      }
      else if(w == 8)
      {
        double v;
        memcpy(&v, cp, 8);
        out.append(v);
      }
      else
      {
        return false;
      }
    }
    else if(fmt.compType == CompType::UInt || fmt.compType == CompType::UScaled)
    {
      if(w == 4)
      {
        uint32_t v;
        memcpy(&v, cp, 4);
        out.append((qint64)v);
      }
      else if(w == 2)
      {
        uint16_t v;
        memcpy(&v, cp, 2);
        out.append((qint64)v);
      }
      else if(w == 1)
      {
        out.append((qint64)*cp);
      }
      else
      {
        return false;
      }
    }
    else if(fmt.compType == CompType::SInt || fmt.compType == CompType::SScaled)
    {
      if(w == 4)
      {
        int32_t v;
        memcpy(&v, cp, 4);
        out.append(v);
      }
      else if(w == 2)
      {
        int16_t v;
        memcpy(&v, cp, 2);
        out.append((int)v);
      }
      else if(w == 1)
      {
        int8_t v;
        memcpy(&v, cp, 1);
        out.append((int)v);
      }
      else
      {
        return false;
      }
    }
    else
    {
      // UNorm/SNorm/SRGB/etc. - not needed for clip-space position output
      return false;
    }
  }
  return true;
}

// Resolve a raw post-VS index (zero-extended to 32-bit) into a vertex index, applying base vertex
// and primitive restart, mirroring the Mesh Viewer's CalcIndex. Sets 'restart' when the value is the
// restart sentinel (the full restart index, or the all-ones value for the index width).
static uint32_t resolvePostVSIndex(uint32_t rawIdx, const MeshFormat &mf, bool &restart)
{
  restart = false;
  if(mf.allowRestart)
  {
    uint32_t widthMax = 0xffffffffu;
    if(mf.indexByteStride == 1)
      widthMax = 0xffu;
    else if(mf.indexByteStride == 2)
      widthMax = 0xffffu;
    if(rawIdx == mf.restartIndex || rawIdx == widthMax)
    {
      restart = true;
      return rawIdx;
    }
  }

  // apply base vertex (clamp to 0 when subtracting), as CalcIndex does
  if(mf.baseVertex < 0)
  {
    uint32_t sub = (uint32_t)(-mf.baseVertex);
    return rawIdx < sub ? 0 : rawIdx - sub;
  }
  return rawIdx + (uint32_t)mf.baseVertex;
}

static QJsonObject tool_get_postvs_data(ICaptureContext &ctx, QObject *anchor,
                                        const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  // map the requested stage to the post-transform mesh output stage
  const QString stageStr = args.value(lit("stage")).toString().toLower();
  MeshDataStage meshStage = MeshDataStage::VSOut;
  if(stageStr.isEmpty() || stageStr == lit("vsout") || stageStr == lit("vs") ||
     stageStr == lit("vertex") || stageStr == lit("out"))
    meshStage = MeshDataStage::VSOut;
  else if(stageStr == lit("gsout") || stageStr == lit("gs") || stageStr == lit("geometry") ||
          stageStr == lit("ds") || stageStr == lit("domain") || stageStr == lit("tess_eval"))
    meshStage = MeshDataStage::GSOut;
  else
  {
    isError = true;
    return errorObj(lit("Invalid 'stage'. Use 'vsout' (vertex shader output) or 'gsout' "
                        "(geometry/tessellation output)."));
  }

  const uint32_t instance = (uint32_t)args.value(lit("instance")).toInt(0);
  const uint32_t view = (uint32_t)args.value(lit("view")).toInt(0);
  uint32_t offset = (uint32_t)args.value(lit("offset")).toInt(0);
  int count = args.value(lit("count")).toInt(64);
  if(count < 1)
    count = 1;
  if(count > 1024)
    count = 1024;

  // GetPostVSData is only meaningful at a drawcall
  bool isDraw = false;
  uint32_t eid = 0;
  GUIInvoke::blockcall(anchor, [&]() {
    eid = ctx.CurEvent();
    const ActionDescription *a = ctx.CurAction();
    isDraw = a && (a->flags & (ActionFlags::Drawcall | ActionFlags::MeshDispatch));
  });

  if(!isDraw)
  {
    isError = true;
    return errorObj(lit("The current event is not a drawcall; navigate to a draw with set_event "
                        "first."));
  }

  QJsonObject o;
  // everything (fetch + buffer reads + decode) happens on the replay thread in one hop
  ctx.Replay().BlockInvoke([&](IReplayController *r) {
    const MeshFormat mf = r->GetPostVSData(instance, view, meshStage);

    o[lit("eventId")] = (qint64)eid;
    o[lit("stage")] = (meshStage == MeshDataStage::VSOut) ? lit("vsout") : lit("gsout");
    o[lit("topology")] = ToQStr(mf.topology);
    o[lit("numIndices")] = (qint64)mf.numIndices;
    o[lit("vertexByteStride")] = (qint64)mf.vertexByteStride;
    o[lit("positionFormat")] = qs(mf.format.Name());
    o[lit("baseVertex")] = mf.baseVertex;
    o[lit("instanced")] = mf.instanced;
    o[lit("unproject")] = mf.unproject;
    o[lit("flipY")] = mf.flipY;
    const bool indexed = (mf.indexResourceId != ResourceId() && mf.indexByteStride > 0);
    o[lit("indexed")] = indexed;
    if(!mf.status.empty())
      o[lit("status")] = qs(mf.status);

    if(mf.numIndices == 0 || mf.vertexResourceId == ResourceId() || mf.vertexByteStride == 0)
    {
      // no output for this stage (e.g. gsout with no geometry/tess shader, or fetch failed)
      o[lit("offset")] = (qint64)offset;
      o[lit("returned")] = 0;
      o[lit("vertices")] = QJsonArray();
      o[lit("note")] = lit("No post-transform vertex output for this stage at this event.");
      return;
    }

    if(offset > mf.numIndices)
      offset = mf.numIndices;
    uint32_t rows = (uint32_t)count;
    if(rows > mf.numIndices - offset)
      rows = mf.numIndices - offset;

    // read the index window in one go (indexed draws only)
    bytebuf idxData;
    if(indexed)
      idxData = r->GetBufferData(mf.indexResourceId,
                                 mf.indexByteOffset + (uint64_t)offset * mf.indexByteStride,
                                 (uint64_t)rows * mf.indexByteStride);

    QJsonArray verts;
    // for non-indexed output the vertices are contiguous, so read the whole window once
    bytebuf vtxBlock;
    if(!indexed)
      vtxBlock = r->GetBufferData(mf.vertexResourceId,
                                  mf.vertexByteOffset + (uint64_t)offset * mf.vertexByteStride,
                                  (uint64_t)rows * mf.vertexByteStride);

    for(uint32_t i = 0; i < rows; i++)
    {
      QJsonObject ve;
      ve[lit("row")] = (qint64)(offset + i);

      uint32_t idx = offset + i;
      const byte *vp = NULL;
      bytebuf vtxOne;

      if(indexed)
      {
        // decode the raw index of the element's width, zero-extended
        uint32_t rawIdx = 0;
        const byte *ip = idxData.data() + (size_t)i * mf.indexByteStride;
        if(ip + mf.indexByteStride <= idxData.end())
        {
          if(mf.indexByteStride == 4)
            memcpy(&rawIdx, ip, 4);
          else if(mf.indexByteStride == 2)
          {
            uint16_t v;
            memcpy(&v, ip, 2);
            rawIdx = v;
          }
          else
          {
            rawIdx = *ip;
          }
        }

        bool restart = false;
        idx = resolvePostVSIndex(rawIdx, mf, restart);
        ve[lit("index")] = (qint64)idx;
        if(restart)
        {
          ve[lit("restart")] = true;
          verts.append(ve);
          continue;
        }

        // read this vertex individually (indices can be scattered)
        vtxOne = r->GetBufferData(mf.vertexResourceId,
                                  mf.vertexByteOffset + (uint64_t)idx * mf.vertexByteStride,
                                  mf.vertexByteStride);
        vp = vtxOne.data();
        if(vp + mf.vertexByteStride > vtxOne.end())
          vp = NULL;
      }
      else
      {
        ve[lit("index")] = (qint64)idx;
        const size_t boff = (size_t)i * mf.vertexByteStride;
        if(boff + mf.vertexByteStride <= vtxBlock.size())
          vp = vtxBlock.data() + boff;
      }

      if(vp)
      {
        QJsonArray pos;
        if(decodeResourceFormatElement(vp, mf.format, pos))
          ve[lit("position")] = pos;
        else
          ve[lit("positionHex")] =
              QString::fromLatin1(QByteArray((const char *)vp, (int)mf.vertexByteStride).toHex().constData());
      }
      verts.append(ve);
    }

    o[lit("offset")] = (qint64)offset;
    o[lit("returned")] = verts.size();
    o[lit("truncated")] = (offset + rows < mf.numIndices);
    o[lit("vertices")] = verts;
  });

  return o;
}

// One decoded post-VS/GS output element (a single varying), derived from the shader's output
// signature exactly as the Mesh Viewer's ConfigureColumnsForShader does.
struct PostVSColumn
{
  QString name;
  uint32_t compCount = 0;
  uint32_t compByteWidth = 0;    // promoted to >= 4 bytes, matching the dumped post-VS layout
  CompType compType = CompType::Float;
  uint32_t byteOffset = 0;
  bool isPosition = false;
  bool perPrim = false;
};

static QJsonObject tool_get_postvs_outputs(ICaptureContext &ctx, QObject *anchor,
                                           const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  // map the requested stage to the post-transform mesh output stage
  const QString stageStr = args.value(lit("stage")).toString().toLower();
  MeshDataStage meshStage = MeshDataStage::VSOut;
  if(stageStr.isEmpty() || stageStr == lit("vsout") || stageStr == lit("vs") ||
     stageStr == lit("vertex") || stageStr == lit("out"))
    meshStage = MeshDataStage::VSOut;
  else if(stageStr == lit("gsout") || stageStr == lit("gs") || stageStr == lit("geometry") ||
          stageStr == lit("ds") || stageStr == lit("domain") || stageStr == lit("tess_eval"))
    meshStage = MeshDataStage::GSOut;
  else
  {
    isError = true;
    return errorObj(lit("Invalid 'stage'. Use 'vsout' (vertex shader output) or 'gsout' "
                        "(geometry/tessellation output)."));
  }

  const uint32_t instance = (uint32_t)args.value(lit("instance")).toInt(0);
  const uint32_t view = (uint32_t)args.value(lit("view")).toInt(0);
  uint32_t offset = (uint32_t)args.value(lit("offset")).toInt(0);
  int count = args.value(lit("count")).toInt(32);
  if(count < 1)
    count = 1;
  if(count > 1024)
    count = 1024;

  // Resolve the output layout from the shader reflection on the UI thread (cached pipeline state),
  // mirroring BufferViewer::ConfigureColumnsForShader exactly.
  bool isDraw = false, haveRefl = false;
  uint32_t eid = 0;
  int32_t streamSelect = 0;
  uint32_t reflVertexStride = 0;
  QString reflStage, shaderName;
  std::vector<PostVSColumn> cols;
  GUIInvoke::blockcall(anchor, [&]() {
    eid = ctx.CurEvent();
    const ActionDescription *a = ctx.CurAction();
    isDraw = a && (a->flags & (ActionFlags::Drawcall | ActionFlags::MeshDispatch));
    if(!isDraw)
      return;

    const PipeState &pipe = ctx.CurPipelineState();
    const ShaderReflection *refl = NULL;
    if(meshStage == MeshDataStage::VSOut)
    {
      refl = pipe.GetShaderReflection(ShaderStage::Vertex);
      reflStage = lit("vertex");
      streamSelect = 0;
    }
    else
    {
      refl = pipe.GetShaderReflection(ShaderStage::Geometry);
      reflStage = lit("geometry");
      if(refl == NULL)
      {
        refl = pipe.GetShaderReflection(ShaderStage::Domain);
        reflStage = lit("domain");
      }
      streamSelect = pipe.GetRasterizedStream();
      if(streamSelect < 0)
        streamSelect = 0;
    }

    if(refl == NULL)
      return;
    haveRefl = true;
    shaderName = qs(ctx.GetResourceName(refl->resourceId));

    int posidx = -1, i = 0;
    for(const SigParameter &sig : refl->outputSignature)
    {
      if(sig.stream != (uint32_t)streamSelect)
        continue;
      if(sig.systemValue == ShaderBuiltin::OutputIndices)
        continue;

      PostVSColumn c;
      c.name = !sig.varName.isEmpty() ? qs(sig.varName) : qs(sig.semanticIdxName);
      c.compCount = sig.compCount;
      c.compByteWidth = qMax<uint32_t>(sizeof(float), VarTypeByteSize(sig.varType));
      c.compType = VarTypeCompType(sig.varType);
      c.isPosition = (sig.systemValue == ShaderBuiltin::Position);
      c.perPrim = sig.perPrimitiveRate;
      if(c.isPosition)
        posidx = i;
      cols.push_back(c);
      i++;
    }

    // shift the position attribute to first, keeping the rest in order (as the Mesh Viewer does)
    if(posidx > 0)
    {
      PostVSColumn p = cols[posidx];
      cols.erase(cols.begin() + posidx);
      cols.insert(cols.begin(), p);
    }

    // assign interleaved byte offsets; VK VS-out data is aligned, everything else tightly packed
    const bool aligned = pipe.HasAlignedPostVSData(meshStage);
    uint32_t perVert = 0, perPrim = 0;
    for(PostVSColumn &c : cols)
    {
      const uint32_t numComps = c.compCount;
      const uint32_t elemSize = c.compByteWidth > 4 ? 8U : 4U;
      uint32_t &off = c.perPrim ? perPrim : perVert;
      if(aligned)
      {
        if(numComps == 2)
          off = (off + (2U * elemSize - 1)) / (2U * elemSize) * (2U * elemSize);
        else if(numComps > 2)
          off = (off + (4U * elemSize - 1)) / (4U * elemSize) * (4U * elemSize);
      }
      c.byteOffset = off;
      off += numComps * elemSize;
    }
    reflVertexStride = perVert;
  });

  if(!isDraw)
  {
    isError = true;
    return errorObj(lit("The current event is not a drawcall; navigate to a draw with set_event "
                        "first."));
  }
  if(!haveRefl)
  {
    isError = true;
    return errorObj(lit("No shader/output signature available for this stage at the current event "
                        "(e.g. 'gsout' with no geometry/tessellation/mesh stage)."));
  }

  QJsonObject o;
  // fetch + buffer reads + decode all happen on the replay thread in one hop
  ctx.Replay().BlockInvoke([&](IReplayController *r) {
    const MeshFormat mf = r->GetPostVSData(instance, view, meshStage);

    o[lit("eventId")] = (qint64)eid;
    o[lit("stage")] = (meshStage == MeshDataStage::VSOut) ? lit("vsout") : lit("gsout");
    o[lit("reflectionStage")] = reflStage;
    o[lit("shader")] = shaderName;
    o[lit("topology")] = ToQStr(mf.topology);
    o[lit("numIndices")] = (qint64)mf.numIndices;
    o[lit("vertexByteStride")] = (qint64)mf.vertexByteStride;
    o[lit("reflectedVertexStride")] = (qint64)reflVertexStride;
    o[lit("baseVertex")] = mf.baseVertex;
    o[lit("instanced")] = mf.instanced;
    if(meshStage == MeshDataStage::GSOut)
      o[lit("rasterizedStream")] = streamSelect;
    const bool indexed = (mf.indexResourceId != ResourceId() && mf.indexByteStride > 0);
    o[lit("indexed")] = indexed;
    if(!mf.status.empty())
      o[lit("status")] = qs(mf.status);

    // describe the decoded layout so the consumer can interpret 'values'
    QJsonArray colsJson;
    for(const PostVSColumn &c : cols)
    {
      QJsonObject cj;
      cj[lit("name")] = c.name;
      cj[lit("components")] = (int)c.compCount;
      cj[lit("byteOffset")] = (qint64)c.byteOffset;
      cj[lit("byteWidth")] = (qint64)c.compByteWidth;
      cj[lit("type")] = ToQStr(c.compType);
      if(c.isPosition)
        cj[lit("position")] = true;
      if(c.perPrim)
        cj[lit("perPrimitive")] = true;
      colsJson.append(cj);
    }
    o[lit("outputs")] = colsJson;

    if(mf.numIndices == 0 || mf.vertexResourceId == ResourceId() || mf.vertexByteStride == 0)
    {
      o[lit("offset")] = (qint64)offset;
      o[lit("returned")] = 0;
      o[lit("vertices")] = QJsonArray();
      o[lit("note")] = lit("No post-transform vertex output for this stage at this event.");
      return;
    }

    if(offset > mf.numIndices)
      offset = mf.numIndices;
    uint32_t rows = (uint32_t)count;
    if(rows > mf.numIndices - offset)
      rows = mf.numIndices - offset;

    // read the index window in one go (indexed draws only)
    bytebuf idxData;
    if(indexed)
      idxData = r->GetBufferData(mf.indexResourceId,
                                 mf.indexByteOffset + (uint64_t)offset * mf.indexByteStride,
                                 (uint64_t)rows * mf.indexByteStride);

    // for non-indexed output the vertices are contiguous, so read the whole window once
    bytebuf vtxBlock;
    if(!indexed)
      vtxBlock = r->GetBufferData(mf.vertexResourceId,
                                  mf.vertexByteOffset + (uint64_t)offset * mf.vertexByteStride,
                                  (uint64_t)rows * mf.vertexByteStride);

    QJsonArray verts;
    for(uint32_t i = 0; i < rows; i++)
    {
      QJsonObject ve;
      ve[lit("row")] = (qint64)(offset + i);

      uint32_t idx = offset + i;
      const byte *vp = NULL;
      bytebuf vtxOne;

      if(indexed)
      {
        uint32_t rawIdx = 0;
        const byte *ip = idxData.data() + (size_t)i * mf.indexByteStride;
        if(ip + mf.indexByteStride <= idxData.end())
        {
          if(mf.indexByteStride == 4)
            memcpy(&rawIdx, ip, 4);
          else if(mf.indexByteStride == 2)
          {
            uint16_t v;
            memcpy(&v, ip, 2);
            rawIdx = v;
          }
          else
          {
            rawIdx = *ip;
          }
        }

        bool restart = false;
        idx = resolvePostVSIndex(rawIdx, mf, restart);
        ve[lit("index")] = (qint64)idx;
        if(restart)
        {
          ve[lit("restart")] = true;
          verts.append(ve);
          continue;
        }

        vtxOne = r->GetBufferData(mf.vertexResourceId,
                                  mf.vertexByteOffset + (uint64_t)idx * mf.vertexByteStride,
                                  mf.vertexByteStride);
        vp = vtxOne.data();
        if(vp + mf.vertexByteStride > vtxOne.end())
          vp = NULL;
      }
      else
      {
        ve[lit("index")] = (qint64)idx;
        const size_t boff = (size_t)i * mf.vertexByteStride;
        if(boff + mf.vertexByteStride <= vtxBlock.size())
          vp = vtxBlock.data() + boff;
      }

      if(vp)
      {
        QJsonObject vals;
        for(const PostVSColumn &c : cols)
        {
          const uint32_t span = c.compCount * c.compByteWidth;
          QJsonArray arr;
          if(c.byteOffset + span <= mf.vertexByteStride)
          {
            ResourceFormat fmt;
            fmt.type = ResourceFormatType::Regular;
            fmt.compCount = (uint8_t)c.compCount;
            fmt.compByteWidth = (uint8_t)c.compByteWidth;
            fmt.compType = c.compType;
            if(decodeResourceFormatElement(vp + c.byteOffset, fmt, arr))
            {
              vals[c.name] = arr;
              continue;
            }
            vals[c.name + lit("Hex")] = QString::fromLatin1(
                QByteArray((const char *)(vp + c.byteOffset), (int)span).toHex().constData());
          }
        }
        ve[lit("values")] = vals;
      }
      verts.append(ve);
    }

    o[lit("offset")] = (qint64)offset;
    o[lit("returned")] = verts.size();
    o[lit("truncated")] = (offset + rows < mf.numIndices);
    o[lit("vertices")] = verts;
  });

  return o;
}

static QJsonObject tool_get_texture_data(ICaptureContext &ctx, QObject *anchor,
                                         const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  const QString idStr = readIdArg(args);
  if(idStr.isEmpty())
  {
    isError = true;
    return errorObj(lit("Missing required argument 'resourceId' (a texture id from list_textures)."));
  }

  const uint32_t mip = (uint32_t)args.value(lit("mip")).toInt(0);
  const uint32_t slice = (uint32_t)args.value(lit("slice")).toInt(0);
  const uint32_t sample = (uint32_t)args.value(lit("sample")).toInt(0);
  uint64_t offset = (uint64_t)args.value(lit("offset")).toDouble(0);
  int length = args.value(lit("length")).toInt(4096);
  if(length < 1)
    length = 1;
  if(length > 131072)
    length = 131072;

  ResourceId id;
  bool found = false;
  ResourceFormat fmt;
  uint32_t w = 0, h = 0, d = 0;
  GUIInvoke::blockcall(anchor, [&]() {
    if(!resolveResourceId(ctx, idStr, id))
      return;
    TextureDescription *t = ctx.GetTexture(id);
    if(!t)
      return;
    found = true;
    fmt = t->format;
    w = t->width;
    h = t->height;
    d = t->depth;
  });

  if(!found)
  {
    isError = true;
    return errorObj(lit("No texture found with id ") + idStr);
  }

  bytebuf data;
  ctx.Replay().BlockInvoke(
      [&](IReplayController *r) { data = r->GetTextureData(id, Subresource(mip, slice, sample)); });

  const uint64_t total = data.size();
  if(offset > total)
    offset = total;
  uint64_t len = (uint64_t)length;
  if(len > total - offset)
    len = total - offset;

  const QByteArray raw((const char *)data.data() + (size_t)offset, (int)len);

  uint32_t mipW = w >> mip, mipH = h >> mip, mipD = d >> mip;
  if(mipW < 1)
    mipW = 1;
  if(mipH < 1)
    mipH = 1;
  if(mipD < 1)
    mipD = 1;

  QJsonObject o;
  o[lit("resource")] = idStr;
  o[lit("mip")] = (qint64)mip;
  o[lit("slice")] = (qint64)slice;
  o[lit("sample")] = (qint64)sample;
  o[lit("width")] = (qint64)mipW;
  o[lit("height")] = (qint64)mipH;
  o[lit("depth")] = (qint64)mipD;
  o[lit("format")] = qs(fmt.Name());
  if(!fmt.Special())
  {
    const int bpp = (int)fmt.compByteWidth * (int)fmt.compCount;
    o[lit("bytesPerPixel")] = bpp;
    o[lit("rowPitchBytes")] = (qint64)((uint64_t)mipW * (uint64_t)bpp);
  }
  else
  {
    o[lit("note")] = lit("Special/packed or block-compressed format - bytes are raw; interpret per "
                         "the format name.");
  }
  o[lit("subresourceByteLength")] = (qint64)total;
  o[lit("byteOffset")] = (qint64)offset;
  o[lit("returnedBytes")] = (qint64)len;
  o[lit("truncated")] = (offset + len < total);
  o[lit("hex")] = QString::fromLatin1(raw.toHex().constData());
  return o;
}

// Decode one texel of a *regular* (uncompressed, non-packed) format into up to 4 float channel
// values, in logical RGBA order (BGRA-stored formats are swapped to RGBA). Handles Float (16/32/64),
// UNorm/UNormSRGB, SNorm, UInt/UScaled and SInt/SScaled at 1/2/4/8-byte component widths. Returns
// false for block-compressed / packed / depth / typeless formats (callers should reject those).
static bool decodeTexelToFloats(const ResourceFormat &fmt, const byte *p, float out[4])
{
  if(fmt.type != ResourceFormatType::Regular)
    return false;
  const int n = (int)fmt.compCount;
  const int w = (int)fmt.compByteWidth;
  if(n < 1 || n > 4)
    return false;

  const CompType ct = fmt.compType;
  for(int c = 0; c < n; c++)
  {
    const byte *cp = p + (size_t)c * (size_t)w;
    double v = 0.0;
    if(ct == CompType::Float)
    {
      if(w == 4)
      {
        float f;
        memcpy(&f, cp, 4);
        v = f;
      }
      else if(w == 2)
      {
        uint16_t h;
        memcpy(&h, cp, 2);
        v = (float)rdhalf::make(h);
      }
      else if(w == 8)
      {
        double d;
        memcpy(&d, cp, 8);
        v = d;
      }
      else
      {
        return false;
      }
    }
    else if(ct == CompType::UNorm || ct == CompType::UNormSRGB)
    {
      if(w == 1)
        v = (double)(*cp) / 255.0;
      else if(w == 2)
      {
        uint16_t x;
        memcpy(&x, cp, 2);
        v = (double)x / 65535.0;
      }
      else if(w == 4)
      {
        uint32_t x;
        memcpy(&x, cp, 4);
        v = (double)x / 4294967295.0;
      }
      else
      {
        return false;
      }
    }
    else if(ct == CompType::SNorm)
    {
      if(w == 1)
      {
        int8_t x;
        memcpy(&x, cp, 1);
        v = x <= -127 ? -1.0 : (double)x / 127.0;
      }
      else if(w == 2)
      {
        int16_t x;
        memcpy(&x, cp, 2);
        v = x <= -32767 ? -1.0 : (double)x / 32767.0;
      }
      else if(w == 4)
      {
        int32_t x;
        memcpy(&x, cp, 4);
        v = (double)x / 2147483647.0;
        if(v < -1.0)
          v = -1.0;
      }
      else
      {
        return false;
      }
    }
    else if(ct == CompType::UInt || ct == CompType::UScaled)
    {
      if(w == 1)
        v = (double)(*cp);
      else if(w == 2)
      {
        uint16_t x;
        memcpy(&x, cp, 2);
        v = (double)x;
      }
      else if(w == 4)
      {
        uint32_t x;
        memcpy(&x, cp, 4);
        v = (double)x;
      }
      else if(w == 8)
      {
        uint64_t x;
        memcpy(&x, cp, 8);
        v = (double)x;
      }
      else
      {
        return false;
      }
    }
    else if(ct == CompType::SInt || ct == CompType::SScaled)
    {
      if(w == 1)
      {
        int8_t x;
        memcpy(&x, cp, 1);
        v = (double)x;
      }
      else if(w == 2)
      {
        int16_t x;
        memcpy(&x, cp, 2);
        v = (double)x;
      }
      else if(w == 4)
      {
        int32_t x;
        memcpy(&x, cp, 4);
        v = (double)x;
      }
      else if(w == 8)
      {
        int64_t x;
        memcpy(&x, cp, 8);
        v = (double)x;
      }
      else
      {
        return false;
      }
    }
    else if(ct == CompType::Depth)
    {
      // regular-type depth: D16 is 16-bit unorm, D32 is 32-bit float
      if(w == 2)
      {
        uint16_t x;
        memcpy(&x, cp, 2);
        v = (double)x / 65535.0;
      }
      else if(w == 4)
      {
        float f;
        memcpy(&f, cp, 4);
        v = f;
      }
      else
      {
        return false;
      }
    }
    else
    {
      // Typeless / etc.
      return false;
    }
    out[c] = (float)v;
  }

  // present results in logical RGBA order
  if(fmt.BGRAOrder() && n >= 3)
  {
    float t = out[0];
    out[0] = out[2];
    out[2] = t;
  }
  return true;
}

static QJsonObject tool_get_texture_stats(ICaptureContext &ctx, QObject *anchor,
                                          const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  const QString idStr = readIdArg(args);
  if(idStr.isEmpty())
  {
    isError = true;
    return errorObj(lit("Missing required argument 'resourceId' (a texture id from list_textures)."));
  }

  const uint32_t mip = (uint32_t)args.value(lit("mip")).toInt(0);
  const uint32_t slice = (uint32_t)args.value(lit("slice")).toInt(0);
  const uint32_t sample = (uint32_t)args.value(lit("sample")).toInt(0);
  int maxPixels = args.value(lit("maxPixels")).toInt(1000000);
  if(maxPixels < 1)
    maxPixels = 1;
  if(maxPixels > 16000000)
    maxPixels = 16000000;

  ResourceId id;
  bool found = false;
  ResourceFormat fmt;
  uint32_t w = 0, h = 0, d = 0;
  GUIInvoke::blockcall(anchor, [&]() {
    if(!resolveResourceId(ctx, idStr, id))
      return;
    TextureDescription *t = ctx.GetTexture(id);
    if(!t)
      return;
    found = true;
    fmt = t->format;
    w = t->width;
    h = t->height;
    d = t->depth;
  });

  if(!found)
  {
    isError = true;
    return errorObj(lit("No texture found with id ") + idStr);
  }

  if(fmt.Special())
  {
    isError = true;
    return errorObj(
        lit("Statistics are only computed for regular (uncompressed, non-packed) formats; '") +
        qs(fmt.Name()) +
        lit("' is block-compressed/packed/planar. Use get_texture_minmax / get_texture_histogram "
            "instead."));
  }

  const uint32_t elemSize = fmt.ElementSize();
  if(elemSize == 0)
  {
    isError = true;
    return errorObj(lit("Could not determine the texel size for format '") + qs(fmt.Name()) +
                    lit("'."));
  }

  bytebuf data;
  ctx.Replay().BlockInvoke(
      [&](IReplayController *r) { data = r->GetTextureData(id, Subresource(mip, slice, sample)); });

  const uint64_t total = data.size();
  const uint64_t texelCount = total / elemSize;

  uint32_t mipW = w >> mip, mipH = h >> mip, mipD = d >> mip;
  if(mipW < 1)
    mipW = 1;
  if(mipH < 1)
    mipH = 1;
  if(mipD < 1)
    mipD = 1;

  const int channels = (int)fmt.compCount;

  // stride-sample across the whole subresource so a cap still covers the full image
  uint64_t stride = 1;
  if(texelCount > (uint64_t)maxPixels)
    stride = (texelCount + (uint64_t)maxPixels - 1) / (uint64_t)maxPixels;

  double sum[4] = {0, 0, 0, 0};
  double sumsq[4] = {0, 0, 0, 0};
  double mn[4] = {0, 0, 0, 0};
  double mx[4] = {0, 0, 0, 0};
  qint64 finiteCount[4] = {0, 0, 0, 0};
  qint64 nanCount[4] = {0, 0, 0, 0};
  qint64 infCount[4] = {0, 0, 0, 0};
  qint64 zeroCount[4] = {0, 0, 0, 0};
  qint64 oneCount[4] = {0, 0, 0, 0};

  qint64 sampled = 0;
  bool anyDecoded = false;
  for(uint64_t i = 0; i < texelCount; i += stride)
  {
    const byte *p = data.data() + (size_t)(i * elemSize);
    float comps[4] = {0, 0, 0, 0};
    if(!decodeTexelToFloats(fmt, p, comps))
      continue;
    anyDecoded = true;
    sampled++;
    for(int c = 0; c < channels; c++)
    {
      const float f = comps[c];
      if(std::isnan(f))
      {
        nanCount[c]++;
      }
      else if(std::isinf(f))
      {
        infCount[c]++;
      }
      else
      {
        if(finiteCount[c] == 0 || f < mn[c])
          mn[c] = f;
        if(finiteCount[c] == 0 || f > mx[c])
          mx[c] = f;
        sum[c] += f;
        sumsq[c] += (double)f * (double)f;
        if(f == 0.0f)
          zeroCount[c]++;
        if(f == 1.0f)
          oneCount[c]++;
        finiteCount[c]++;
      }
    }
  }

  QJsonObject o;
  o[lit("resource")] = idStr;
  o[lit("mip")] = (qint64)mip;
  o[lit("slice")] = (qint64)slice;
  o[lit("sample")] = (qint64)sample;
  o[lit("width")] = (qint64)mipW;
  o[lit("height")] = (qint64)mipH;
  o[lit("depth")] = (qint64)mipD;
  o[lit("format")] = qs(fmt.Name());
  o[lit("channels")] = channels;
  o[lit("texelCount")] = (qint64)texelCount;
  o[lit("pixelsSampled")] = sampled;
  o[lit("sampleStride")] = (qint64)stride;
  o[lit("sampled")] = (stride > 1);

  if(!anyDecoded)
  {
    o[lit("note")] = lit("No texels could be decoded for this format.");
    o[lit("stats")] = QJsonArray();
    return o;
  }

  static const char *chNames[4] = {"R", "G", "B", "A"};
  QJsonArray stats;
  for(int c = 0; c < channels; c++)
  {
    QJsonObject s;
    s[lit("channel")] = QString::fromLatin1(chNames[c]);
    if(finiteCount[c] > 0)
    {
      const double mean = sum[c] / (double)finiteCount[c];
      double var = sumsq[c] / (double)finiteCount[c] - mean * mean;
      if(var < 0.0)
        var = 0.0;
      s[lit("min")] = mn[c];
      s[lit("max")] = mx[c];
      s[lit("mean")] = mean;
      s[lit("stddev")] = std::sqrt(var);
    }
    else
    {
      s[lit("min")] = QJsonValue();
      s[lit("max")] = QJsonValue();
      s[lit("mean")] = QJsonValue();
      s[lit("stddev")] = QJsonValue();
    }
    s[lit("finite")] = finiteCount[c];
    s[lit("nan")] = nanCount[c];
    s[lit("inf")] = infCount[c];
    s[lit("zero")] = zeroCount[c];
    s[lit("one")] = oneCount[c];
    stats.append(s);
  }
  o[lit("stats")] = stats;
  return o;
}

/////////////////////////////////////////////////////////////////////////////////////////////
// file-writing tools (export & artifacts)
//
// These are the only tools that write to disk. The path policy is conservative on purpose:
//   - Default target dir is %TEMP%/renderdoc_mcp (created if missing).
//   - Optional 'filename' is a basename only (no separators / drive / "..") written into that dir.
//   - Optional 'path' is an explicit absolute escape hatch, allowed only if its parent dir exists.
//   - An existing file is never overwritten unless overwrite:true.
//   - The correct extension for the chosen format is always enforced so the name matches the bytes.
// The MCP server returns the path to the agent; it does NOT surface files itself - the agent hands
// the returned path to its own file-presentation mechanism (e.g. SendUserFile).

// Replace any character that isn't safe in a bare filename with '_', and bound the length.
static QString sanitizeForFilename(const QString &in)
{
  QString out;
  for(const QChar c : in)
  {
    if(c.isLetterOrNumber() || c == QLatin1Char('_') || c == QLatin1Char('-') ||
       c == QLatin1Char('.'))
      out += c;
    else
      out += QLatin1Char('_');
  }
  if(out.isEmpty())
    out = lit("unnamed");
  if(out.length() > 64)
    out = out.left(64);
  return out;
}

// Resolve and validate the absolute output path for a file-writing tool, applying the temp-dir
// policy described above. 'autoBaseName' is the auto-generated basename (no extension) used when no
// explicit 'filename'/'path' is given; 'ext' is the canonical extension (no dot) forced onto the
// result. Returns false and sets 'err' on any policy violation.
static bool resolveOutputPath(const QJsonObject &args, const QString &autoBaseName,
                              const QString &ext, QString &outPath, QString &err)
{
  const QString explicitPath = args.value(lit("path")).toString();
  const bool overwrite = args.value(lit("overwrite")).toBool(false);

  QString finalPath;
  if(!explicitPath.isEmpty())
  {
    QFileInfo fi(explicitPath);
    if(!fi.isAbsolute())
    {
      err = lit("'path' must be an absolute path. Omit it to write into the default temp directory, "
                "or pass 'filename' for a basename within that directory.");
      return false;
    }
    const QDir parent = fi.absoluteDir();
    if(!parent.exists())
    {
      err = lit("The parent directory of 'path' does not exist (it must be created first): ") +
            QDir::toNativeSeparators(parent.absolutePath());
      return false;
    }
    finalPath = fi.absoluteFilePath();
  }
  else
  {
    const QString dir = QDir::tempPath() + lit("/renderdoc_mcp");
    QDir d(dir);
    if(!d.exists() && !d.mkpath(lit(".")))
    {
      err = lit("Could not create the output directory: ") + QDir::toNativeSeparators(dir);
      return false;
    }

    QString base = args.value(lit("filename")).toString();
    if(!base.isEmpty())
    {
      if(base.contains(QLatin1Char('/')) || base.contains(QLatin1Char('\\')) ||
         base.contains(QLatin1Char(':')) || base.contains(lit("..")))
      {
        err = lit("'filename' must be a bare file name with no path separators, drive specifier or "
                  "'..'. Use 'path' for an explicit absolute location.");
        return false;
      }
    }
    else
    {
      base = autoBaseName;
    }
    finalPath = d.absoluteFilePath(base);
  }

  // enforce the extension so the file's name matches its actual contents/format
  if(!finalPath.endsWith(lit(".") + ext, Qt::CaseInsensitive))
    finalPath += lit(".") + ext;

  const QFileInfo out(finalPath);
  if(out.exists() && !overwrite)
  {
    err = lit("Refusing to overwrite an existing file: ") +
          QDir::toNativeSeparators(out.absoluteFilePath()) +
          lit(". Pass overwrite:true to replace it, or choose a different name.");
    return false;
  }

  outPath = out.absoluteFilePath();
  return true;
}

// Map a format string to an image FileType plus its canonical extension. Returns false if unknown.
static bool parseImageFileType(const QString &s, FileType &ft, QString &ext)
{
  const QString l = s.toLower();
  if(l == lit("png"))
  {
    ft = FileType::PNG;
    ext = lit("png");
  }
  else if(l == lit("jpg") || l == lit("jpeg"))
  {
    ft = FileType::JPG;
    ext = lit("jpg");
  }
  else if(l == lit("bmp"))
  {
    ft = FileType::BMP;
    ext = lit("bmp");
  }
  else if(l == lit("tga"))
  {
    ft = FileType::TGA;
    ext = lit("tga");
  }
  else if(l == lit("hdr"))
  {
    ft = FileType::HDR;
    ext = lit("hdr");
  }
  else if(l == lit("exr"))
  {
    ft = FileType::EXR;
    ext = lit("exr");
  }
  else if(l == lit("dds"))
  {
    ft = FileType::DDS;
    ext = lit("dds");
  }
  else
  {
    return false;
  }
  return true;
}

static QJsonObject tool_save_texture(ICaptureContext &ctx, QObject *anchor, const QJsonObject &args,
                                     bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  const QString idStr = readIdArg(args);
  if(idStr.isEmpty())
  {
    isError = true;
    return errorObj(lit("Missing required argument 'resourceId' (a texture id from list_textures)."));
  }

  QString fmtArg = args.value(lit("format")).toString();
  if(fmtArg.isEmpty())
    fmtArg = lit("png");
  FileType fileType;
  QString ext;
  if(!parseImageFileType(fmtArg, fileType, ext))
  {
    isError = true;
    return errorObj(lit("Unknown 'format' '") + fmtArg +
                    lit("'. Use one of: png, jpg, bmp, tga, hdr, exr, dds."));
  }

  const int mip = args.value(lit("mip")).toInt(0);
  const int slice = args.value(lit("slice")).toInt(0);
  const bool haveSample = args.contains(lit("sample"));
  const int sampleArg = args.value(lit("sample")).toInt(0);
  int jpegQuality = args.value(lit("jpegQuality")).toInt(90);
  if(jpegQuality < 1)
    jpegQuality = 1;
  if(jpegQuality > 100)
    jpegQuality = 100;

  // resolve the texture and grab its description on the UI thread first
  ResourceId id;
  bool found = false;
  uint32_t w = 0, h = 0, mips = 1, arraysize = 1, msSamp = 1;
  uint32_t curEvent = 0;
  QString resName;
  GUIInvoke::blockcall(anchor, [&]() {
    if(!resolveResourceId(ctx, idStr, id))
      return;
    TextureDescription *t = ctx.GetTexture(id);
    if(!t)
      return;
    found = true;
    w = t->width;
    h = t->height;
    mips = t->mips;
    arraysize = t->arraysize;
    msSamp = t->msSamp;
    curEvent = ctx.CurEvent();
    resName = qs(ctx.GetResourceName(id));
  });

  if(!found)
  {
    isError = true;
    return errorObj(lit("No texture found with id ") + idStr);
  }

  // build the default basename: tex_<name>_e<event>_m<mip>_s<slice>
  const QString autoBase = lit("tex_") + sanitizeForFilename(resName) + lit("_e") +
                           QString::number(curEvent) + lit("_m") + QString::number(mip) + lit("_s") +
                           QString::number(slice);

  QString outPath;
  QString pathErr;
  if(!resolveOutputPath(args, autoBase, ext, outPath, pathErr))
  {
    isError = true;
    return errorObj(pathErr);
  }

  const QString nativePath = QDir::toNativeSeparators(outPath);

  TextureSave save;
  save.resourceId = id;
  save.destType = fileType;
  save.mip = mip;
  save.slice.sliceIndex = slice;
  save.sample.sampleIndex =
      haveSample && sampleArg >= 0 ? (uint32_t)sampleArg : TextureSampleMapping::ResolveSamples;
  save.jpegQuality = jpegQuality;
  // typeCast (Typeless = no cast), comp (0..1 black/white point), alpha (Preserve), channelExtract
  // (-1 = all) all keep their defaults: a faithful "save this subresource as an image".

  ResultDetails res = {ResultCode::Succeeded};
  ctx.Replay().BlockInvoke([&](IReplayController *r) { res = r->SaveTexture(save, nativePath); });

  if(!res.OK())
  {
    isError = true;
    return errorObj(lit("SaveTexture failed: ") + qs(res.Message()));
  }

  const QFileInfo written(outPath);
  if(!written.exists() || written.size() == 0)
  {
    isError = true;
    return errorObj(lit("SaveTexture reported success but no non-empty file was produced at ") +
                    nativePath);
  }

  uint32_t mipW = w >> mip, mipH = h >> mip;
  if(mipW < 1)
    mipW = 1;
  if(mipH < 1)
    mipH = 1;

  QJsonObject o;
  o[lit("path")] = nativePath;
  o[lit("bytes")] = (qint64)written.size();
  o[lit("format")] = ext;
  o[lit("width")] = (qint64)mipW;
  o[lit("height")] = (qint64)mipH;
  o[lit("mip")] = (qint64)mip;
  o[lit("slice")] = (qint64)slice;
  if(haveSample && sampleArg >= 0)
    o[lit("sample")] = (qint64)sampleArg;
  else
    o[lit("sample")] = lit("resolve-average");
  o[lit("multisampled")] = (msSamp > 1);
  o[lit("arraySlices")] = (qint64)arraysize;
  o[lit("mipCount")] = (qint64)mips;
  o[lit("resource")] = idStr;
  o[lit("resourceName")] = resName;
  o[lit("note")] = lit("File written to disk by RenderDoc. The path is returned to the agent; the "
                       "MCP server does not surface the file itself - present it to the user with "
                       "your own file mechanism (e.g. SendUserFile).");
  return o;
}

// Human-readable suffix for a counter's unit.
static QString counterUnitStr(CounterUnit u)
{
  switch(u)
  {
    case CounterUnit::Absolute: return lit("absolute");
    case CounterUnit::Seconds: return lit("seconds");
    case CounterUnit::Percentage: return lit("percent");
    case CounterUnit::Ratio: return lit("ratio");
    case CounterUnit::Bytes: return lit("bytes");
    case CounterUnit::Cycles: return lit("cycles");
    case CounterUnit::Hertz: return lit("hertz");
    case CounterUnit::Volt: return lit("volt");
    case CounterUnit::Celsius: return lit("celsius");
  }
  return lit("absolute");
}

// Extract a counter result value as a typed JSON value, and (out) its magnitude as a double for
// sorting, interpreting the union per the counter description (mirrors PerformanceCounterViewer).
static QJsonValue counterValueJson(const CounterDescription &d, const CounterValue &v,
                                   double &asDouble)
{
  if(d.resultType == CompType::UInt)
  {
    if(d.resultByteWidth == 8)
    {
      asDouble = (double)v.u64;
      return (qint64)v.u64;
    }
    asDouble = (double)v.u32;
    return (qint64)v.u32;
  }
  if(d.resultByteWidth == 8)
  {
    asDouble = v.d;
    return v.d;
  }
  asDouble = (double)v.f;
  return (double)v.f;
}

static QJsonObject tool_list_counters(ICaptureContext &ctx, QObject *anchor, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  QJsonObject o;
  ctx.Replay().BlockInvoke([&](IReplayController *r) {
    const rdcarray<GPUCounter> counters = r->EnumerateCounters();

    QJsonArray arr;
    for(const GPUCounter c : counters)
    {
      const CounterDescription d = r->DescribeCounter(c);
      QJsonObject co;
      co[lit("id")] = (qint64)(uint32_t)c;
      co[lit("name")] = qs(d.name);
      if(!d.category.empty())
        co[lit("category")] = qs(d.category);
      if(!d.description.empty())
        co[lit("description")] = qs(d.description);
      co[lit("unit")] = counterUnitStr(d.unit);
      co[lit("resultType")] = ToQStr(d.resultType);
      co[lit("resultByteWidth")] = (qint64)d.resultByteWidth;
      arr.append(co);
    }

    o[lit("count")] = arr.size();
    o[lit("counters")] = arr;
    if(arr.isEmpty())
      o[lit("note")] = lit("No GPU performance counters are available for this capture/replay.");
  });

  return o;
}

static QJsonObject tool_sample_counters(ICaptureContext &ctx, QObject *anchor,
                                        const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  // requested counters: integers (counter ids) and/or strings (case-insensitive counter names).
  // defaults to GPU duration per event, the most common request.
  QStringList wantNames;
  QList<int> wantIds;
  const QJsonValue cv = args.value(lit("counters"));
  if(cv.isArray())
  {
    for(const QJsonValue &e : cv.toArray())
    {
      if(e.isDouble())
        wantIds.append((int)e.toDouble());
      else if(e.isString())
        wantNames.append(e.toString().trimmed().toLower());
    }
  }
  const bool defaultDuration = (wantIds.isEmpty() && wantNames.isEmpty());
  if(defaultDuration)
    wantIds.append((int)GPUCounter::EventGPUDuration);

  int minEid = args.value(lit("minEventId")).toInt(-1);
  int maxEid = args.value(lit("maxEventId")).toInt(-1);
  const QString sortMode = args.value(lit("sort")).toString().toLower();
  const bool sortByEvent = (sortMode == lit("eventid") || sortMode == lit("event"));

  int limit = args.value(lit("limit")).toInt(100);
  if(limit < 1)
    limit = 1;
  if(limit > 2000)
    limit = 2000;

  QJsonObject o;
  QString resolveErr;
  ctx.Replay().BlockInvoke([&](IReplayController *r) {
    const rdcarray<GPUCounter> available = r->EnumerateCounters();
    if(available.isEmpty())
    {
      o[lit("note")] = lit("No GPU performance counters are available for this capture/replay.");
      o[lit("counters")] = QJsonArray();
      o[lit("returned")] = 0;
      o[lit("rows")] = QJsonArray();
      return;
    }

    // build a name/id lookup over the available counters
    QMap<QString, GPUCounter> byName;
    QMap<int, GPUCounter> byId;
    QMap<int, CounterDescription> descById;
    for(const GPUCounter c : available)
    {
      const CounterDescription d = r->DescribeCounter(c);
      byName[qs(d.name).toLower()] = c;
      byId[(int)(uint32_t)c] = c;
      descById[(int)(uint32_t)c] = d;
    }

    // resolve the request into a concrete, de-duplicated counter list (preserving order)
    rdcarray<GPUCounter> resolved;
    QList<int> seen;
    auto addCounter = [&](GPUCounter c) {
      const int key = (int)(uint32_t)c;
      if(!seen.contains(key))
      {
        seen.append(key);
        resolved.push_back(c);
      }
    };
    for(int id : wantIds)
    {
      if(byId.contains(id))
        addCounter(byId[id]);
      else
        resolveErr += QFormatStr("Counter id %1 is not available. ").arg(id);
    }
    for(const QString &nm : wantNames)
    {
      if(byName.contains(nm))
        addCounter(byName[nm]);
      else
        resolveErr += QFormatStr("Counter name '%1' is not available. ").arg(nm);
    }

    if(resolved.isEmpty())
      return;

    const rdcarray<CounterResult> results = r->FetchCounters(resolved);

    // primary counter (first resolved) used for value-sorting and as the magnitude key
    const GPUCounter primary = resolved[0];

    // group results by eventId into rows
    QMap<uint32_t, QMap<int, CounterValue>> rowsByEid;
    for(const CounterResult &res : results)
    {
      if(minEid >= 0 && (int)res.eventId < minEid)
        continue;
      if(maxEid >= 0 && (int)res.eventId > maxEid)
        continue;
      rowsByEid[res.eventId][(int)(uint32_t)res.counter] = res.value;
    }

    // describe the requested counters in the output
    QJsonArray countersJson;
    for(const GPUCounter c : resolved)
    {
      const CounterDescription &d = descById[(int)(uint32_t)c];
      QJsonObject co;
      co[lit("id")] = (qint64)(uint32_t)c;
      co[lit("name")] = qs(d.name);
      co[lit("unit")] = counterUnitStr(d.unit);
      co[lit("resultType")] = ToQStr(d.resultType);
      countersJson.append(co);
    }
    o[lit("counters")] = countersJson;

    // flatten rows, computing the primary magnitude for sorting
    struct Row
    {
      uint32_t eid;
      double primaryVal;
      QJsonObject obj;
    };
    std::vector<Row> rows;
    rows.reserve(rowsByEid.size());
    for(auto it = rowsByEid.begin(); it != rowsByEid.end(); ++it)
    {
      QJsonObject ro;
      ro[lit("eventId")] = (qint64)it.key();
      QJsonObject vals;
      double primaryVal = 0.0;
      for(const GPUCounter c : resolved)
      {
        const int key = (int)(uint32_t)c;
        if(!it.value().contains(key))
          continue;
        const CounterDescription &d = descById[key];
        double mag = 0.0;
        vals[qs(d.name)] = counterValueJson(d, it.value()[key], mag);
        if(c == primary)
          primaryVal = mag;
      }
      ro[lit("values")] = vals;
      Row row;
      row.eid = it.key();
      row.primaryVal = primaryVal;
      row.obj = ro;
      rows.push_back(row);
    }

    if(sortByEvent)
      std::sort(rows.begin(), rows.end(),
                [](const Row &a, const Row &b) { return a.eid < b.eid; });
    else
      std::sort(rows.begin(), rows.end(),
                [](const Row &a, const Row &b) { return a.primaryVal > b.primaryVal; });

    const int totalRows = (int)rows.size();
    QJsonArray rowsJson;
    for(int i = 0; i < totalRows && i < limit; i++)
      rowsJson.append(rows[(size_t)i].obj);

    o[lit("primaryCounter")] = qs(descById[(int)(uint32_t)primary].name);
    o[lit("sortedBy")] = sortByEvent ? lit("eventId") : lit("primaryCounterValue desc");
    o[lit("totalEvents")] = totalRows;
    o[lit("returned")] = rowsJson.size();
    o[lit("truncated")] = (totalRows > limit);
    o[lit("rows")] = rowsJson;
  });

  if(!resolveErr.isEmpty() && !o.contains(lit("rows")))
  {
    isError = true;
    return errorObj(resolveErr.trimmed() +
                    lit(" Use list_counters to see available counter ids/names."));
  }
  if(!resolveErr.isEmpty())
    o[lit("warning")] = resolveErr.trimmed();

  return o;
}

// Parse a hex byte string (optionally "0x"-prefixed / whitespace-separated) into raw bytes.
static bool parseHexBytes(const QString &in, QByteArray &out)
{
  QString s = in;
  s.remove(QLatin1Char(' '));
  s.remove(QLatin1Char('\t'));
  if(s.startsWith(lit("0x")) || s.startsWith(lit("0X")))
    s = s.mid(2);
  if(s.isEmpty() || (s.size() % 2) != 0)
    return false;
  out = QByteArray::fromHex(s.toLatin1());
  // fromHex silently drops invalid nibbles, so confirm the full string was hex
  return out.size() == s.size() / 2;
}

// Encode a single scalar (a BufElemFormat, components ignored) into little-endian bytes. Half is not
// supported (callers should use a hex pattern for those).
static bool encodeScalarBytes(const BufElemFormat &f, double value, QByteArray &out)
{
  if(f.isFloat && f.isHalf)
    return false;
  out.resize(f.compSize);
  byte *p = (byte *)out.data();
  if(f.isFloat)
  {
    float v = (float)value;
    memcpy(p, &v, 4);
  }
  else if(f.isSigned)
  {
    int64_t v = (int64_t)value;
    if(f.compSize == 4)
    {
      int32_t x = (int32_t)v;
      memcpy(p, &x, 4);
    }
    else if(f.compSize == 2)
    {
      int16_t x = (int16_t)v;
      memcpy(p, &x, 2);
    }
    else
    {
      int8_t x = (int8_t)v;
      memcpy(p, &x, 1);
    }
  }
  else
  {
    uint64_t v = (uint64_t)value;
    if(f.compSize == 4)
    {
      uint32_t x = (uint32_t)v;
      memcpy(p, &x, 4);
    }
    else if(f.compSize == 2)
    {
      uint16_t x = (uint16_t)v;
      memcpy(p, &x, 2);
    }
    else
    {
      uint8_t x = (uint8_t)v;
      memcpy(p, &x, 1);
    }
  }
  return true;
}

static QJsonObject tool_search_buffer(ICaptureContext &ctx, QObject *anchor, const QJsonObject &args,
                                      bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  const QString idStr = readIdArg(args);
  if(idStr.isEmpty())
  {
    isError = true;
    return errorObj(lit("Missing required argument 'resourceId' (a buffer id from list_buffers)."));
  }

  // build the search needle from either a hex pattern or a typed scalar value
  QByteArray needle;
  const QString patHex = args.value(lit("pattern")).toString();
  if(!patHex.isEmpty())
  {
    if(!parseHexBytes(patHex, needle))
    {
      isError = true;
      return errorObj(lit("Invalid 'pattern' - expected an even-length hex byte string, e.g. "
                          "\"deadbeef\" or \"00 00 80 3f\"."));
    }
  }
  else if(args.contains(lit("value")))
  {
    BufElemFormat f;
    if(!parseBufferFormat(args.value(lit("valueFormat")).toString(), f) || f.isHalf)
    {
      isError = true;
      return errorObj(lit("For 'value', provide 'valueFormat' as one of float|int|uint|short|"
                          "ushort|byte|ubyte (half not supported - use a hex 'pattern')."));
    }
    if(!encodeScalarBytes(f, args.value(lit("value")).toDouble(), needle))
    {
      isError = true;
      return errorObj(lit("Could not encode 'value' for the given 'valueFormat'."));
    }
  }
  else
  {
    isError = true;
    return errorObj(lit("Provide 'pattern' (hex bytes) or 'value' + 'valueFormat'."));
  }

  if(needle.isEmpty())
  {
    isError = true;
    return errorObj(lit("Empty search pattern."));
  }

  ResourceId id;
  bool found = false;
  uint64_t bufLen = 0;
  GUIInvoke::blockcall(anchor, [&]() {
    if(!resolveResourceId(ctx, idStr, id))
      return;
    BufferDescription *b = ctx.GetBuffer(id);
    if(!b)
      return;
    found = true;
    bufLen = b->length;
  });

  if(!found)
  {
    isError = true;
    return errorObj(lit("No buffer found with id ") + idStr);
  }

  uint64_t offset = (uint64_t)args.value(lit("offset")).toDouble(0);
  if(offset > bufLen)
    offset = bufLen;
  const uint64_t avail = bufLen - offset;
  uint64_t lenArg = (uint64_t)args.value(lit("length")).toDouble(0);
  uint64_t regionLen = (lenArg > 0 && lenArg < avail) ? lenArg : avail;

  // bound the scanned region so a long-running tool can't stall the shared replay controller
  const uint64_t cap = 16ull * 1024 * 1024;
  bool searchTruncated = false;
  if(regionLen > cap)
  {
    regionLen = cap;
    searchTruncated = true;
  }

  bytebuf data;
  if(regionLen > 0)
    ctx.Replay().BlockInvoke(
        [&](IReplayController *r) { data = r->GetBufferData(id, offset, regionLen); });

  const byte *dptr = data.data();
  const int n = (int)data.size();
  const int m = needle.size();
  const int maxMatches = 1000;

  QJsonArray offsets;
  int matchCount = 0;
  for(int i = 0; i + m <= n; i++)
  {
    if(memcmp(dptr + i, needle.constData(), (size_t)m) == 0)
    {
      if(offsets.size() < maxMatches)
        offsets.append((qint64)(offset + (uint64_t)i));
      matchCount++;
    }
  }

  QJsonObject o;
  o[lit("resource")] = idStr;
  o[lit("bufferByteLength")] = (qint64)bufLen;
  o[lit("searchByteOffset")] = (qint64)offset;
  o[lit("searchedBytes")] = (qint64)data.size();
  o[lit("patternBytes")] = QString::fromLatin1(needle.toHex().constData());
  o[lit("matchCount")] = matchCount;
  o[lit("returned")] = offsets.size();
  if(offsets.size() < matchCount)
    o[lit("offsetsTruncated")] = true;
  if(searchTruncated)
    o[lit("searchTruncated")] = true;
  o[lit("offsets")] = offsets;
  return o;
}

// One field of a struct layout for decode_structured_buffer.
struct StructBufField
{
  QString name;
  BufElemFormat fmt;
  int byteOffset = 0;
  int size = 0;
};

static QJsonObject tool_decode_structured_buffer(ICaptureContext &ctx, QObject *anchor,
                                                 const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  const QString idStr = readIdArg(args);
  if(idStr.isEmpty())
  {
    isError = true;
    return errorObj(lit("Missing required argument 'resourceId' (a buffer id from list_buffers)."));
  }

  const QJsonArray fieldsArr = args.value(lit("fields")).toArray();
  if(fieldsArr.isEmpty())
  {
    isError = true;
    return errorObj(lit("Missing 'fields' - an array of {name, format, byteOffset?} objects "
                        "describing the struct layout (format: float, float2..4, int, uint, etc.)."));
  }

  // parse the layout; byteOffset defaults to tightly-packed running offset
  std::vector<StructBufField> fields;
  int running = 0, maxEnd = 0;
  for(const QJsonValue &fv : fieldsArr)
  {
    const QJsonObject fo = fv.toObject();
    StructBufField sf;
    sf.name = fo.value(lit("name")).toString();
    if(sf.name.isEmpty())
      sf.name = QFormatStr("field%1").arg((int)fields.size());
    if(!parseBufferFormat(fo.value(lit("format")).toString(), sf.fmt))
    {
      isError = true;
      return errorObj(lit("Invalid 'format' for field '") + sf.name +
                      lit("' (use float, float2..4, int, uint, short, ushort, byte, ubyte)."));
    }
    sf.size = sf.fmt.compSize * sf.fmt.components;
    sf.byteOffset = fo.contains(lit("byteOffset")) ? (int)fo.value(lit("byteOffset")).toDouble() : running;
    running = sf.byteOffset + sf.size;
    if(sf.byteOffset + sf.size > maxEnd)
      maxEnd = sf.byteOffset + sf.size;
    fields.push_back(sf);
  }

  int stride = args.value(lit("stride")).toInt(0);
  if(stride <= 0)
    stride = maxEnd;
  if(stride <= 0)
  {
    isError = true;
    return errorObj(lit("Computed struct stride is zero; specify 'stride' explicitly."));
  }

  const uint64_t offset = (uint64_t)args.value(lit("offset")).toDouble(0);
  int count = args.value(lit("count")).toInt(0);

  ResourceId id;
  bool found = false;
  uint64_t bufLen = 0;
  GUIInvoke::blockcall(anchor, [&]() {
    if(!resolveResourceId(ctx, idStr, id))
      return;
    BufferDescription *b = ctx.GetBuffer(id);
    if(!b)
      return;
    found = true;
    bufLen = b->length;
  });

  if(!found)
  {
    isError = true;
    return errorObj(lit("No buffer found with id ") + idStr);
  }

  const uint64_t avail = (offset < bufLen) ? (bufLen - offset) : 0;
  int maxCount = (int)(avail / (uint64_t)stride);
  if(count <= 0 || count > maxCount)
    count = maxCount;
  if(count > 1024)
    count = 1024;

  const uint64_t readLen = (uint64_t)count * (uint64_t)stride;

  bytebuf data;
  if(readLen > 0)
    ctx.Replay().BlockInvoke(
        [&](IReplayController *r) { data = r->GetBufferData(id, offset, readLen); });

  const byte *p = data.data();
  const int have = (int)(data.size() / (size_t)stride);

  QJsonArray elems;
  for(int e = 0; e < have; e++)
  {
    const byte *base = p + (size_t)e * (size_t)stride;
    QJsonObject obj;
    for(const StructBufField &sf : fields)
    {
      const byte *fp = base + sf.byteOffset;
      if(fp + sf.size > p + data.size())
        continue;
      if(sf.fmt.components == 1)
      {
        obj[sf.name] = decodeBufferComponent(fp, sf.fmt);
      }
      else
      {
        QJsonArray comps;
        for(int c = 0; c < sf.fmt.components; c++)
          comps.append(decodeBufferComponent(fp + (size_t)c * sf.fmt.compSize, sf.fmt));
        obj[sf.name] = comps;
      }
    }
    elems.append(obj);
  }

  QJsonObject o;
  o[lit("resource")] = idStr;
  o[lit("stride")] = stride;
  o[lit("fieldCount")] = (int)fields.size();
  o[lit("byteOffset")] = (qint64)offset;
  o[lit("bufferByteLength")] = (qint64)bufLen;
  o[lit("returnedElements")] = elems.size();
  o[lit("truncated")] = (offset + readLen < bufLen);
  o[lit("elements")] = elems;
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

static QJsonObject tool_get_shader_source(ICaptureContext &ctx, QObject *anchor,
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

  QJsonObject o;
  bool found = false;
  GUIInvoke::blockcall(anchor, [&]() {
    const PipeState &pipe = ctx.CurPipelineState();
    const ShaderReflection *refl = pipe.GetShaderReflection(stage);
    if(!refl)
      return;

    found = true;
    const ShaderDebugInfo &dbg = refl->debugInfo;

    o[lit("stage")] = ToQStr(stage);
    o[lit("resourceId")] = resIdStr(refl->resourceId);
    o[lit("resourceName")] = qs(ctx.GetResourceName(refl->resourceId));
    o[lit("entryPoint")] = qs(refl->entryPoint);
    o[lit("encoding")] = ToQStr(refl->encoding);
    o[lit("debuggable")] = dbg.debuggable;
    if(!dbg.debuggable && !dbg.debugStatus.empty())
      o[lit("debugStatus")] = qs(dbg.debugStatus);
    o[lit("sourceDebugInformation")] = dbg.sourceDebugInformation;
    if(!dbg.entrySourceName.empty())
      o[lit("entrySourceName")] = qs(dbg.entrySourceName);
    if(dbg.encoding != ShaderEncoding::Unknown)
      o[lit("sourceEncoding")] = ToQStr(dbg.encoding);
    if(dbg.compiler != KnownShaderTool::Unknown)
      o[lit("compiler")] = ToQStr(dbg.compiler);

    QJsonArray flags;
    for(const ShaderCompileFlag &f : dbg.compileFlags.flags)
    {
      QJsonObject fo;
      fo[lit("name")] = qs(f.name);
      if(!f.value.empty())
        fo[lit("value")] = qs(f.value);
      flags.append(fo);
    }
    o[lit("compileFlags")] = flags;

    // source files, with a total-size cap (a single MCP text block)
    o[lit("fileCount")] = dbg.files.count();
    o[lit("hasSource")] = !dbg.files.empty();
    const int cap = 200000;
    int total = 0;
    bool filesTruncated = false;
    QJsonArray files;
    for(const ShaderSourceFile &f : dbg.files)
    {
      QJsonObject fo;
      fo[lit("filename")] = qs(f.filename);
      QString contents = qs(f.contents);
      const int remain = cap > total ? cap - total : 0;
      if(contents.size() > remain)
      {
        contents = contents.left(remain);
        fo[lit("truncated")] = true;
        filesTruncated = true;
      }
      fo[lit("contents")] = contents;
      total += contents.size();
      files.append(fo);
      if(filesTruncated)
        break;
    }
    o[lit("files")] = files;
    if(filesTruncated)
      o[lit("truncated")] = true;

    // shader messages (printf / validation) emitted by this stage at the current event
    QJsonArray msgs;
    const int msgCap = 500;
    bool msgsTruncated = false;
    for(const ShaderMessage &m : pipe.GetShaderMessages())
    {
      if(m.stage != stage)
        continue;
      if(msgs.size() >= msgCap)
      {
        msgsTruncated = true;
        break;
      }
      QJsonObject mo;
      if(m.disassemblyLine >= 0)
        mo[lit("disassemblyLine")] = (qint64)m.disassemblyLine;
      mo[lit("message")] = qs(m.message);
      msgs.append(mo);
    }
    o[lit("shaderMessages")] = msgs;
    if(msgsTruncated)
      o[lit("shaderMessagesTruncated")] = true;
  });

  if(!found)
  {
    isError = true;
    return errorObj(lit("No shader bound at the requested stage for the current event."));
  }
  return o;
}

/////////////////////////////////////////////////////////////////////////////////////////////
// shader debugging
//
// Run-to-completion shader debugging: start a trace (DebugVertex / DebugPixel / DebugThread) at the
// current draw/dispatch, then loop ContinueDebug until the trace ends, collecting the inputs, a
// bounded step trace and the final variable state. This is stateless from the MCP side - no live
// debugger is held across tool calls - which matches the serialised, single-shared-replay-controller
// model. The replay's frame event is reset and the trace freed before returning. Bounded by a max
// step count to keep both the runtime and the payload in check.

// Serialise one shader-variable change (the post-change value of a debug register/temporary).
static QJsonObject debugChangeJson(const ShaderVariable &v)
{
  QJsonObject o;
  o[lit("name")] = qs(v.name);
  o[lit("value")] = shaderVarValueJson(v);
  return o;
}

static QJsonObject runShaderDebug(ICaptureContext &ctx, QObject *anchor, ShaderStage stage,
                                  std::function<ShaderDebugTrace *(IReplayController *)> startDebug,
                                  bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  // validate the stage / debuggability and gather context on the UI thread
  uint32_t eid = 0;
  bool haveRefl = false, apiDebug = false, debuggable = false, sourceDbg = false;
  QString entry, debugStatus;
  GUIInvoke::blockcall(anchor, [&]() {
    eid = ctx.CurEvent();
    apiDebug = ctx.APIProps().shaderDebugging;
    const PipeState &pipe = ctx.CurPipelineState();
    const ShaderReflection *refl = pipe.GetShaderReflection(stage);
    if(!refl)
      return;
    haveRefl = true;
    entry = qs(refl->entryPoint);
    debuggable = refl->debugInfo.debuggable;
    sourceDbg = refl->debugInfo.sourceDebugInformation;
    debugStatus = qs(refl->debugInfo.debugStatus);
  });

  if(!haveRefl)
  {
    isError = true;
    return errorObj(QFormatStr("No %1 shader is bound at the current event.").arg(ToQStr(stage)));
  }
  if(!apiDebug)
  {
    isError = true;
    return errorObj(lit("Shader debugging is not supported for this capture/replay (see "
                        "get_api_properties.shaderDebugging)."));
  }
  if(!debuggable)
  {
    isError = true;
    return errorObj(lit("This shader cannot be debugged: ") +
                    (debugStatus.isEmpty() ? lit("unsupported functionality") : debugStatus));
  }

  const int maxSteps = 4096;       // bound the ContinueDebug loop (runtime + payload)
  const int emitStepCap = 256;     // emit detailed steps only for the first N
  const int changesPerStepCap = 64;
  const int finalStateCap = 256;

  bool started = false;
  ShaderStage traceStage = stage;
  QJsonArray inputsArr, stepsArr, finalArr;
  int stepCount = 0;
  bool stepsTruncated = false, truncated = false;

  // the debug trace runs on the replay thread
  ctx.Replay().BlockInvoke([&](IReplayController *r) {
    ShaderDebugTrace *trace = startDebug(r);
    if(!trace)
      return;
    if(trace->debugger == NULL)
    {
      r->FreeTrace(trace);
      return;
    }
    started = true;
    traceStage = trace->stage;

    int budget = 1024;
    for(const ShaderVariable &v : trace->inputs)
    {
      if(budget <= 0)
      {
        truncated = true;
        break;
      }
      budget--;
      inputsArr.append(shaderVarJson(v, budget));
    }

    // accumulate the final value of each named variable (last write wins) while collecting steps
    QMap<QString, ShaderVariable> finalVars;

    rdcarray<ShaderDebugState> states = r->ContinueDebug(trace->debugger);
    while(!states.empty())
    {
      for(const ShaderDebugState &st : states)
      {
        const bool emitStep = stepCount < emitStepCap;
        QJsonArray ch;
        int cc = 0;
        for(const ShaderVariableChange &c : st.changes)
        {
          if(!c.after.name.empty())
            finalVars[qs(c.after.name)] = c.after;
          if(emitStep && cc < changesPerStepCap)
          {
            ch.append(debugChangeJson(c.after));
            cc++;
          }
        }
        if(emitStep)
        {
          QJsonObject s;
          s[lit("step")] = (qint64)st.stepIndex;
          s[lit("nextInstruction")] = (qint64)st.nextInstruction;
          s[lit("changes")] = ch;
          stepsArr.append(s);
        }
        else
        {
          stepsTruncated = true;
        }
        stepCount++;
      }

      if(stepCount >= maxSteps)
      {
        truncated = true;
        break;
      }
      states = r->ContinueDebug(trace->debugger);
    }

    int fcount = 0;
    for(auto it = finalVars.begin(); it != finalVars.end(); ++it)
    {
      if(fcount >= finalStateCap)
      {
        truncated = true;
        break;
      }
      int b = 8;
      finalArr.append(shaderVarJson(it.value(), b));
      fcount++;
    }

    // restore normal replay state for the current event, then free the trace
    r->SetFrameEvent(eid, true);
    r->FreeTrace(trace);
  });

  if(!started)
  {
    isError = true;
    QString msg = lit("Could not produce a shader debug trace at this event");
    if(!debugStatus.isEmpty())
      msg += lit(": ") + debugStatus;
    else
      msg += lit(
          " - the selected pixel/vertex/thread may not be covered by this draw/dispatch, or this is "
          "not the right kind of action for this stage.");
    return errorObj(msg);
  }

  QJsonObject o;
  o[lit("eventId")] = (qint64)eid;
  o[lit("stage")] = ToQStr(traceStage);
  o[lit("entryPoint")] = entry;
  o[lit("sourceDebugInformation")] = sourceDbg;
  o[lit("inputs")] = inputsArr;
  o[lit("stepCount")] = stepCount;
  if(stepsTruncated)
    o[lit("stepsTruncated")] = true;
  o[lit("steps")] = stepsArr;
  o[lit("finalState")] = finalArr;
  if(truncated)
    o[lit("truncated")] = true;
  return o;
}

static QJsonObject tool_debug_vertex(ICaptureContext &ctx, QObject *anchor, const QJsonObject &args,
                                     bool &isError)
{
  if(!args.contains(lit("vertex")))
  {
    isError = true;
    return errorObj(lit("Missing required argument 'vertex' (0-based vertex index within the draw)."));
  }

  const uint32_t vertid = (uint32_t)args.value(lit("vertex")).toDouble();
  const uint32_t instid = (uint32_t)args.value(lit("instance")).toInt(0);
  // 'index' is the actual value used to look up vertex inputs (from the index buffer for indexed
  // draws, with draw offsets applied). For non-indexed draws it equals the vertex id; callers
  // debugging an indexed draw should pass the fetched index explicitly.
  const uint32_t index =
      args.contains(lit("index")) ? (uint32_t)args.value(lit("index")).toDouble() : vertid;
  const uint32_t view = (uint32_t)args.value(lit("view")).toInt(0);

  return runShaderDebug(ctx, anchor, ShaderStage::Vertex,
                        [vertid, instid, index, view](IReplayController *r) {
                          return r->DebugVertex(vertid, instid, index, view);
                        },
                        isError);
}

static QJsonObject tool_debug_pixel(ICaptureContext &ctx, QObject *anchor, const QJsonObject &args,
                                    bool &isError)
{
  if(!args.contains(lit("x")) || !args.contains(lit("y")))
  {
    isError = true;
    return errorObj(lit("Missing required arguments 'x' and 'y' (pixel coordinates, top-left "
                        "origin)."));
  }

  const uint32_t x = (uint32_t)args.value(lit("x")).toDouble();
  const uint32_t y = (uint32_t)args.value(lit("y")).toDouble();

  DebugPixelInputs inputs;
  inputs.sample = (uint32_t)args.value(lit("sample")).toInt(0);
  inputs.view = (uint32_t)args.value(lit("view")).toInt(0);
  // leave primitive as NoPreference (~0U) unless the caller disambiguates
  if(args.contains(lit("primitive")))
    inputs.primitive = (uint32_t)args.value(lit("primitive")).toDouble();

  return runShaderDebug(ctx, anchor, ShaderStage::Pixel,
                        [x, y, inputs](IReplayController *r) { return r->DebugPixel(x, y, inputs); },
                        isError);
}

static QJsonObject tool_debug_thread(ICaptureContext &ctx, QObject *anchor, const QJsonObject &args,
                                     bool &isError)
{
  rdcfixedarray<uint32_t, 3> group;
  group[0] = group[1] = group[2] = 0;
  rdcfixedarray<uint32_t, 3> thread;
  thread[0] = thread[1] = thread[2] = 0;

  const QJsonArray ga = args.value(lit("group")).toArray();
  const QJsonArray ta = args.value(lit("thread")).toArray();
  for(int i = 0; i < 3 && i < ga.size(); i++)
    group[i] = (uint32_t)ga[i].toDouble();
  for(int i = 0; i < 3 && i < ta.size(); i++)
    thread[i] = (uint32_t)ta[i].toDouble();

  return runShaderDebug(ctx, anchor, ShaderStage::Compute,
                        [group, thread](IReplayController *r) {
                          return r->DebugThread(group, thread);
                        },
                        isError);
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
// richer event / action queries
//
// These dig deeper into the action/event tree than get_action_tree / set_event: the full
// ActionDescription detail for a single event (get_event_details), a server-side search over the
// tree (search_actions), where a resource is read/written across the frame (get_resource_usage),
// and a pipeline-state summary diff between two events (diff_pipeline_state). All read-only;
// diff_pipeline_state navigates the live UI internally but restores the original event before
// returning. Action-tree data is cached on the UI thread; GetUsage is a replay-thread query.

// Append a 3-component dispatch/draw dimension as a JSON array, only if any component is non-zero.
static void appendDim3(QJsonObject &o, const QString &key, const rdcfixedarray<uint32_t, 3> &d)
{
  if(d[0] == 0 && d[1] == 0 && d[2] == 0)
    return;
  QJsonArray a;
  a.append((qint64)d[0]);
  a.append((qint64)d[1]);
  a.append((qint64)d[2]);
  o[key] = a;
}

static QJsonObject tool_get_event_details(ICaptureContext &ctx, QObject *anchor,
                                          const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  // default to the current event when no eventId is given
  const bool haveArg = args.contains(lit("eventId"));
  const uint32_t reqEid = (uint32_t)args.value(lit("eventId")).toDouble();

  QJsonObject o;
  bool found = false;
  GUIInvoke::blockcall(anchor, [&]() {
    const uint32_t eid = haveArg ? reqEid : ctx.CurEvent();
    const ActionDescription *a = ctx.GetAction(eid);
    if(!a)
      return;
    found = true;

    const SDFile &sdfile = ctx.GetStructuredFile();

    o[lit("eventId")] = (qint64)a->eventId;
    o[lit("actionId")] = (qint64)a->actionId;
    o[lit("name")] = qs(a->GetName(sdfile));
    o[lit("flags")] = ToQStr(a->flags);

    if(a->parent)
    {
      QJsonObject p;
      p[lit("eventId")] = (qint64)a->parent->eventId;
      p[lit("name")] = qs(a->parent->GetName(sdfile));
      o[lit("parent")] = p;
    }
    if(a->previous)
      o[lit("previousEventId")] = (qint64)a->previous->eventId;
    if(a->next)
      o[lit("nextEventId")] = (qint64)a->next->eventId;

    // markers carry a colour
    if(a->flags & (ActionFlags::SetMarker | ActionFlags::PushMarker))
    {
      QJsonArray col;
      col.append(a->markerColor.x);
      col.append(a->markerColor.y);
      col.append(a->markerColor.z);
      col.append(a->markerColor.w);
      o[lit("markerColor")] = col;
    }

    // draw parameters
    if(a->flags & (ActionFlags::Drawcall | ActionFlags::MeshDispatch | ActionFlags::DispatchRay))
    {
      if(a->numIndices > 0)
        o[lit("numIndices")] = (qint64)a->numIndices;
      if(a->numInstances > 0)
        o[lit("numInstances")] = (qint64)a->numInstances;
      if(a->flags & ActionFlags::Indexed)
      {
        o[lit("indexed")] = true;
        o[lit("baseVertex")] = a->baseVertex;
        o[lit("indexOffset")] = (qint64)a->indexOffset;
      }
      else
      {
        o[lit("vertexOffset")] = (qint64)a->vertexOffset;
      }
      if(a->flags & ActionFlags::Instanced)
        o[lit("instanceOffset")] = (qint64)a->instanceOffset;
      if(a->flags & ActionFlags::Indirect)
        o[lit("indirect")] = true;
    }

    // dispatch parameters
    if(a->flags & ActionFlags::Dispatch)
    {
      appendDim3(o, lit("dispatchDimension"), a->dispatchDimension);
      appendDim3(o, lit("dispatchThreadsDimension"), a->dispatchThreadsDimension);
      appendDim3(o, lit("dispatchBase"), a->dispatchBase);
    }

    // copy / resolve / blit source & destination
    if(a->copySource != ResourceId())
    {
      o[lit("copySource")] = resIdStr(a->copySource);
      o[lit("copySourceName")] = qs(ctx.GetResourceName(a->copySource));
    }
    if(a->copyDestination != ResourceId())
    {
      o[lit("copyDestination")] = resIdStr(a->copyDestination);
      o[lit("copyDestinationName")] = qs(ctx.GetResourceName(a->copyDestination));
    }

    // colour/depth outputs (coarse pass bucketing)
    QJsonArray outs;
    for(ResourceId out : a->outputs)
    {
      if(out != ResourceId())
        outs.append(resIdStr(out));
    }
    if(!outs.isEmpty())
      o[lit("colorOutputs")] = outs;
    if(a->depthOut != ResourceId())
      o[lit("depthOutput")] = resIdStr(a->depthOut);

    // child actions (eventIds only - use get_event_details / get_action_tree for each child's detail)
    o[lit("childCount")] = a->children.count();
    if(!a->children.empty())
    {
      QJsonArray kids;
      const int kidCap = 1000;
      for(const ActionDescription &c : a->children)
      {
        if(kids.size() >= kidCap)
          break;
        kids.append((qint64)c.eventId);
      }
      o[lit("childEventIds")] = kids;
    }

    // the API calls (structured-file chunks) recorded for this event
    QJsonArray calls;
    const int apiCallCap = 500;
    bool truncated = false;
    for(const APIEvent &ev : a->events)
    {
      if(calls.size() >= apiCallCap)
      {
        truncated = true;
        break;
      }
      QJsonObject c;
      c[lit("eventId")] = (qint64)ev.eventId;
      if(ev.chunkIndex != APIEvent::NoChunk && ev.chunkIndex < sdfile.chunks.size())
        c[lit("name")] = qs(sdfile.chunks[ev.chunkIndex]->name) + lit("()");
      calls.append(c);
    }
    o[lit("apiCallCount")] = a->events.count();
    if(truncated)
      o[lit("apiCallsTruncated")] = true;
    o[lit("apiCalls")] = calls;
  });

  if(!found)
  {
    isError = true;
    return errorObj(lit("No action/event found with that eventId (use get_action_tree to find "
                        "valid event IDs)."));
  }
  return o;
}

// Parse a single action-type/flag filter token (case-insensitive) into an ActionFlags mask used by
// search_actions. Returns false for an unrecognised token.
static bool parseActionFlag(const QString &s, ActionFlags &out)
{
  const QString l = s.toLower();
  if(l == lit("drawcall") || l == lit("draw"))
    out = ActionFlags::Drawcall;
  else if(l == lit("dispatch") || l == lit("compute"))
    out = ActionFlags::Dispatch;
  else if(l == lit("meshdispatch"))
    out = ActionFlags::MeshDispatch;
  else if(l == lit("dispatchray") || l == lit("raytrace"))
    out = ActionFlags::DispatchRay;
  else if(l == lit("clear"))
    out = ActionFlags::Clear;
  else if(l == lit("copy"))
    out = ActionFlags::Copy;
  else if(l == lit("resolve"))
    out = ActionFlags::Resolve;
  else if(l == lit("genmips"))
    out = ActionFlags::GenMips;
  else if(l == lit("present"))
    out = ActionFlags::Present;
  else if(l == lit("marker"))
    out = ActionFlags::SetMarker | ActionFlags::PushMarker;
  else if(l == lit("indexed"))
    out = ActionFlags::Indexed;
  else if(l == lit("instanced"))
    out = ActionFlags::Instanced;
  else if(l == lit("indirect"))
    out = ActionFlags::Indirect;
  else if(l == lit("multiaction"))
    out = ActionFlags::MultiAction;
  else if(l == lit("passboundary"))
    out = ActionFlags::PassBoundary;
  else
    return false;
  return true;
}

// Recursively walk the action tree, emitting actions whose name contains 'query' (if non-empty) and
// whose flags intersect 'flagMask' (if hasFlags). 'matched' counts all matches for pagination.
static void searchActionsWalk(const rdcarray<ActionDescription> &actions, const SDFile &sdfile,
                              int depth, const QString &query, bool hasFlags, ActionFlags flagMask,
                              int offset, int limit, int &matched, QJsonArray &out)
{
  for(const ActionDescription &a : actions)
  {
    const QString name = qs(a.GetName(sdfile));
    const bool nameOk = query.isEmpty() || name.contains(query, Qt::CaseInsensitive);
    const bool flagOk = !hasFlags || ((a.flags & flagMask) != ActionFlags::NoFlags);
    if(nameOk && flagOk)
    {
      if(matched >= offset && out.size() < limit)
      {
        QJsonObject o;
        o[lit("eventId")] = (qint64)a.eventId;
        o[lit("actionId")] = (qint64)a.actionId;
        o[lit("name")] = name;
        o[lit("depth")] = depth;
        o[lit("flags")] = ToQStr(a.flags);
        if(a.numIndices > 0)
          o[lit("numIndices")] = (qint64)a.numIndices;
        if(a.numInstances > 0)
          o[lit("numInstances")] = (qint64)a.numInstances;
        o[lit("childCount")] = a.children.count();
        out.append(o);
      }
      matched++;
    }

    searchActionsWalk(a.children, sdfile, depth + 1, query, hasFlags, flagMask, offset, limit,
                      matched, out);
  }
}

static QJsonObject tool_search_actions(ICaptureContext &ctx, QObject *anchor,
                                       const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  const QString query = args.value(lit("query")).toString();
  const QString flagStr = args.value(lit("flags")).toString();

  const bool hasFlags = !flagStr.isEmpty();
  ActionFlags flagMask = ActionFlags::NoFlags;
  if(hasFlags && !parseActionFlag(flagStr, flagMask))
  {
    isError = true;
    return errorObj(lit("Invalid 'flags' filter. Use one of: drawcall, dispatch, meshdispatch, "
                        "dispatchray, clear, copy, resolve, genmips, present, marker, indexed, "
                        "instanced, indirect, multiaction, passboundary."));
  }

  if(query.isEmpty() && !hasFlags)
  {
    isError = true;
    return errorObj(lit("Provide 'query' (a name substring) and/or 'flags' (an action-type "
                        "filter)."));
  }

  int offset = 0, limit = 0;
  readPaging(args, 200, offset, limit);

  QJsonObject o;
  GUIInvoke::blockcall(anchor, [&]() {
    const rdcarray<ActionDescription> &roots = ctx.CurRootActions();
    const SDFile &sdfile = ctx.GetStructuredFile();

    QJsonArray matches;
    int matched = 0;
    searchActionsWalk(roots, sdfile, 0, query, hasFlags, flagMask, offset, limit, matched, matches);

    if(!query.isEmpty())
      o[lit("query")] = query;
    if(hasFlags)
      o[lit("flags")] = flagStr;
    o[lit("total")] = matched;
    o[lit("offset")] = offset;
    o[lit("limit")] = limit;
    o[lit("returned")] = matches.size();
    o[lit("actions")] = matches;
  });
  return o;
}

static QJsonObject tool_get_resource_usage(ICaptureContext &ctx, QObject *anchor,
                                           const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  const QString idStr = readIdArg(args);
  if(idStr.isEmpty())
  {
    isError = true;
    return errorObj(lit("Missing required argument 'resourceId' (a resource id from a list_* tool)."));
  }

  int offset = 0, limit = 0;
  readPaging(args, 200, offset, limit);

  ResourceId id;
  bool found = false;
  GUIInvoke::blockcall(anchor, [&]() {
    if(resolveResourceId(ctx, idStr, id))
      found = true;
  });

  if(!found)
  {
    isError = true;
    return errorObj(lit("No resource found with id ") + idStr);
  }

  // GetUsage is a replay-controller query - run it on the replay thread
  rdcarray<EventUsage> usages;
  ctx.Replay().BlockInvoke([&](IReplayController *r) { usages = r->GetUsage(id); });

  // build the requested page on the UI thread (action names + API-specific usage strings are
  // cached/UI data)
  QJsonObject o;
  GUIInvoke::blockcall(anchor, [&]() {
    const SDFile &sdfile = ctx.GetStructuredFile();
    const GraphicsAPI api = ctx.APIProps().pipelineType;

    QJsonArray arr;
    for(int i = offset; i < usages.count() && arr.size() < limit; i++)
    {
      QJsonObject e;
      e[lit("eventId")] = (qint64)usages[i].eventId;
      e[lit("usage")] = ToQStr(usages[i].usage, api);
      const ActionDescription *a = ctx.GetAction(usages[i].eventId);
      if(a)
        e[lit("action")] = qs(a->GetName(sdfile));
      arr.append(e);
    }

    o[lit("resource")] = idStr;
    o[lit("resourceName")] = qs(ctx.GetResourceName(id));
    o[lit("total")] = usages.count();
    o[lit("offset")] = offset;
    o[lit("limit")] = limit;
    o[lit("returned")] = arr.size();
    o[lit("usages")] = arr;
  });
  return o;
}

// Build a flat field->value summary of the bound pipeline state at the *current* event, used by
// diff_pipeline_state. Mirrors get_pipeline_state (shaders per stage, topology, render/depth
// targets) but as comparable strings. Must run on the UI thread.
static QMap<QString, QString> pipelineSummaryFlat(ICaptureContext &ctx)
{
  static const ShaderStage stages[] = {ShaderStage::Vertex,   ShaderStage::Hull,
                                       ShaderStage::Domain,   ShaderStage::Geometry,
                                       ShaderStage::Pixel,    ShaderStage::Compute};

  QMap<QString, QString> m;
  const PipeState &pipe = ctx.CurPipelineState();

  m[lit("topology")] = ToQStr(pipe.GetPrimitiveTopology());

  for(ShaderStage stage : stages)
  {
    ResourceId sh = pipe.GetShader(stage);
    if(sh == ResourceId())
      continue;
    QString v = resIdStr(sh) + lit(" (") + qs(ctx.GetResourceName(sh)) + lit(")");
    const rdcstr entry = pipe.GetShaderEntryPoint(stage);
    if(!entry.empty())
      v += lit(" entry=") + qs(entry);
    m[lit("shader.") + ToQStr(stage)] = v;
  }

  int slot = 0;
  for(const Descriptor &d : pipe.GetOutputTargets())
  {
    if(d.resource != ResourceId())
      m[QFormatStr("renderTarget[%1]").arg(slot)] = resIdStr(d.resource) + lit(" (") +
                                                    qs(ctx.GetResourceName(d.resource)) + lit(") ") +
                                                    qs(d.format.Name());
    slot++;
  }

  const Descriptor depth = pipe.GetDepthTarget();
  if(depth.resource != ResourceId())
    m[lit("depthTarget")] = resIdStr(depth.resource) + lit(" (") +
                            qs(ctx.GetResourceName(depth.resource)) + lit(") ") +
                            qs(depth.format.Name());

  return m;
}

static QJsonObject tool_diff_pipeline_state(ICaptureContext &ctx, QObject *anchor,
                                            const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  if(!args.contains(lit("eventA")) || !args.contains(lit("eventB")))
  {
    isError = true;
    return errorObj(lit("Missing required arguments 'eventA' and 'eventB' (the two event IDs to "
                        "compare; from get_action_tree)."));
  }

  const uint32_t eventA = (uint32_t)args.value(lit("eventA")).toDouble();
  const uint32_t eventB = (uint32_t)args.value(lit("eventB")).toDouble();

  QJsonObject o;
  bool badEvent = false;
  GUIInvoke::blockcall(anchor, [&]() {
    const ActionDescription *last = ctx.GetLastAction();
    const uint32_t lastEid = last ? last->eventId : 0;
    if(eventA > lastEid || eventB > lastEid)
    {
      badEvent = true;
      return;
    }

    const uint32_t original = ctx.CurEvent();

    // snapshot the pipeline summary at each event. SetEventID blocks until the replay completes, so
    // the pipeline state reflects the requested event by the time it returns.
    ctx.SetEventID({}, eventA, eventA, true);
    const QMap<QString, QString> a = pipelineSummaryFlat(ctx);

    ctx.SetEventID({}, eventB, eventB, true);
    const QMap<QString, QString> b = pipelineSummaryFlat(ctx);

    // restore the navigation position so the diff leaves the live UI where it found it
    ctx.SetEventID({}, original, original, true);

    QStringList keys = a.keys();
    for(const QString &k : b.keys())
      if(!keys.contains(k))
        keys.append(k);
    keys.sort();

    QJsonArray changes;
    for(const QString &k : keys)
    {
      const bool inA = a.contains(k);
      const bool inB = b.contains(k);
      if(inA && inB && a[k] == b[k])
        continue;
      QJsonObject c;
      c[lit("field")] = k;
      c[lit("eventA")] = inA ? QJsonValue(a[k]) : QJsonValue(QJsonValue::Null);
      c[lit("eventB")] = inB ? QJsonValue(b[k]) : QJsonValue(QJsonValue::Null);
      changes.append(c);
    }

    o[lit("eventA")] = (qint64)eventA;
    o[lit("eventB")] = (qint64)eventB;
    o[lit("changeCount")] = changes.size();
    o[lit("changes")] = changes;
  });

  if(badEvent)
  {
    isError = true;
    return errorObj(lit("eventA/eventB out of range for this capture (each must be <= the last "
                        "event id; see get_action_tree)."));
  }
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
// shader edit & replace (the only mutating replay capability)
//
// replace_shader compiles caller-supplied source and swaps it in for a bound shader in the live
// replay (IReplayController::BuildTargetShader + ReplaceResource), then re-replays the current
// event so subsequent reads reflect the edit - no recapture. It does NOT modify the .rdc on disk
// and is reversible (revert_shader -> RemoveReplacement). Gated behind MCP_Server_AllowShaderEdit.

static bool parseShaderEncoding(const QString &s, ShaderEncoding &enc)
{
  const QString e = s.trimmed().toLower();
  if(e == lit("glsl"))
    enc = ShaderEncoding::GLSL;
  else if(e == lit("hlsl"))
    enc = ShaderEncoding::HLSL;
  else if(e == lit("spirv"))
    enc = ShaderEncoding::SPIRV;
  else if(e == lit("spirv-asm") || e == lit("spirvasm"))
    enc = ShaderEncoding::SPIRVAsm;
  else if(e == lit("slang"))
    enc = ShaderEncoding::Slang;
  else if(e == lit("dxbc"))
    enc = ShaderEncoding::DXBC;
  else if(e == lit("dxil"))
    enc = ShaderEncoding::DXIL;
  else
    return false;
  return true;
}

static QJsonObject tool_replace_shader(MCPServer *server, ICaptureContext &ctx,
                                       const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, server, why))
  {
    isError = true;
    return errorObj(why);
  }

  // Mutating the replay is opt-in, like process injection (but reversible and replay-only).
  bool allowed = false;
  GUIInvoke::blockcall(server, [&]() { allowed = ctx.Config().MCP_Server_AllowShaderEdit; });
  if(!allowed)
  {
    isError = true;
    return errorObj(lit("Shader editing is disabled. Set MCP_Server_AllowShaderEdit=true in "
                        "UI.config to allow replacing a shader in the replay. It is replay-only "
                        "(the capture file is never modified) and reversible via revert_shader."));
  }

  ShaderStage stage = ShaderStage::Vertex;
  if(!parseStage(args.value(lit("stage")).toString(), stage))
  {
    isError = true;
    return errorObj(lit("Missing or invalid 'stage' (vertex|hull|domain|geometry|pixel|compute)."));
  }

  const QString sourceStr = args.value(lit("source")).toString();
  if(sourceStr.isEmpty())
  {
    isError = true;
    return errorObj(lit("Missing 'source' (the full replacement shader text). It must be "
                        "self-contained: resolve any #includes yourself, the replay compiler has "
                        "no filesystem to find them."));
  }

  // Gather the bound shader's id, entry point, source encoding and compile flags (UI thread).
  ResourceId origId;
  rdcstr entry;
  ShaderEncoding srcEnc = ShaderEncoding::Unknown;
  ShaderCompileFlags flags;
  QString resName;
  bool found = false;
  GUIInvoke::blockcall(server, [&]() {
    const ShaderReflection *refl = ctx.CurPipelineState().GetShaderReflection(stage);
    if(!refl)
      return;
    found = true;
    origId = refl->resourceId;
    entry = refl->entryPoint;
    srcEnc = (refl->debugInfo.encoding != ShaderEncoding::Unknown) ? refl->debugInfo.encoding
                                                                   : refl->encoding;
    flags = refl->debugInfo.compileFlags;
    resName = qs(ctx.GetResourceName(refl->resourceId));
  });
  if(!found)
  {
    isError = true;
    return errorObj(lit("No shader bound at the requested stage for the current event."));
  }

  // Optional entry-point / encoding overrides.
  const QString entryArg = args.value(lit("entryPoint")).toString();
  if(!entryArg.isEmpty())
    entry = entryArg.toUtf8().constData();

  ShaderEncoding enc = srcEnc;
  const QString encArg = args.value(lit("encoding")).toString();
  if(!encArg.isEmpty() && !parseShaderEncoding(encArg, enc))
  {
    isError = true;
    return errorObj(lit("Invalid 'encoding' (glsl|hlsl|spirv|spirv-asm|slang)."));
  }
  if(enc == ShaderEncoding::Unknown)
    enc = ShaderEncoding::GLSL;

  // Source text -> bytes, NUL-terminated for the text compilers.
  QByteArray utf8 = sourceStr.toUtf8();
  utf8.append('\0');
  bytebuf source;
  source.assign((const byte *)utf8.constData(), (size_t)utf8.size());

  uint32_t eid = 0;
  GUIInvoke::blockcall(server, [&]() { eid = ctx.CurEvent(); });

  // Compile and apply on the replay thread.
  ResourceId newId;
  rdcstr errs;
  rdcarray<ShaderEncoding> targets;
  ctx.Replay().BlockInvoke([&](IReplayController *r) {
    targets = r->GetTargetShaderEncodings();
    rdctie(newId, errs) = r->BuildTargetShader(entry, enc, source, flags, stage);
    if(newId != ResourceId())
    {
      r->ReplaceResource(origId, newId);
      r->SetFrameEvent(eid, true);
    }
  });

  QJsonObject o;
  o[lit("stage")] = ToQStr(stage);
  o[lit("resource")] = resIdStr(origId);
  o[lit("resourceName")] = resName;
  o[lit("encoding")] = ToQStr(enc);
  o[lit("entryPoint")] = qs(entry);

  QJsonArray encs;
  for(ShaderEncoding e : targets)
    encs.append(ToQStr(e));
  o[lit("availableEncodings")] = encs;

  if(newId == ResourceId())
  {
    isError = true;
    o[lit("replaced")] = false;
    o[lit("errors")] = errs.empty() ? lit("Shader compilation failed (no diagnostics returned). "
                                          "Check the encoding is one of availableEncodings.")
                                    : qs(errs);
    return o;
  }

  server->trackShaderReplacement(resIdStr(origId), resIdStr(newId));

  // Refresh the live UI so viewers (and metadata reads) reflect the edit too.
  GUIInvoke::blockcall(server, [&]() { ctx.SetEventID({}, eid, eid, true); });

  o[lit("replaced")] = true;
  o[lit("replacementId")] = resIdStr(newId);
  if(!errs.empty())
    o[lit("warnings")] = qs(errs);
  return o;
}

static QJsonObject tool_revert_shader(MCPServer *server, ICaptureContext &ctx,
                                      const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, server, why))
  {
    isError = true;
    return errorObj(why);
  }

  const QMap<QString, QString> repls = server->shaderReplacements();

  QStringList toRevert;
  const QString idArg = args.value(lit("resourceId")).toString();
  if(!idArg.isEmpty())
  {
    if(!repls.contains(idArg))
    {
      isError = true;
      return errorObj(
          QFormatStr("No active shader replacement for %1 (see list_shader_replacements).")
              .arg(idArg));
    }
    toRevert << idArg;
  }
  else
  {
    toRevert = repls.keys();    // default: revert everything
  }

  if(toRevert.isEmpty())
  {
    QJsonObject o;
    o[lit("count")] = 0;
    o[lit("note")] = lit("No active shader replacements.");
    return o;
  }

  uint32_t eid = 0;
  QList<ResourceId> ids;
  GUIInvoke::blockcall(server, [&]() {
    eid = ctx.CurEvent();
    for(const QString &fromStr : toRevert)
    {
      ResourceId id;
      if(resolveResourceId(ctx, fromStr, id))
        ids.push_back(id);
    }
  });

  ctx.Replay().BlockInvoke([&](IReplayController *r) {
    for(const ResourceId &id : ids)
      r->RemoveReplacement(id);
    r->SetFrameEvent(eid, true);
  });

  QJsonArray arr;
  for(const QString &fromStr : toRevert)
  {
    server->untrackShaderReplacement(fromStr);
    arr.append(fromStr);
  }

  GUIInvoke::blockcall(server, [&]() { ctx.SetEventID({}, eid, eid, true); });

  QJsonObject o;
  o[lit("reverted")] = arr;
  o[lit("count")] = arr.size();
  return o;
}

static QJsonObject tool_list_shader_replacements(MCPServer *server, ICaptureContext &ctx,
                                                 bool &isError)
{
  (void)isError;

  const QMap<QString, QString> repls = server->shaderReplacements();

  QJsonArray arr;
  GUIInvoke::blockcall(server, [&]() {
    for(auto it = repls.constBegin(); it != repls.constEnd(); ++it)
    {
      QJsonObject e;
      e[lit("resource")] = it.key();
      ResourceId from;
      if(resolveResourceId(ctx, it.key(), from))
        e[lit("resourceName")] = qs(ctx.GetResourceName(from));
      e[lit("replacementId")] = it.value();
      arr.append(e);
    }
  });

  QJsonObject o;
  o[lit("count")] = arr.size();
  o[lit("replacements")] = arr;
  return o;
}

/////////////////////////////////////////////////////////////////////////////////////////////
// export & artifacts (serialise read-only data to JSON / Markdown files)
//
// These compose existing read-only handlers and write the result to disk under the same path
// policy as save_texture (resolveOutputPath). They do not modify the capture, and the server
// returns only the written path - the agent presents the file itself (e.g. via SendUserFile).

// Write raw bytes to a file (truncating). Returns false + err on failure.
static bool writeBytesToFile(const QString &path, const QByteArray &bytes, QString &err)
{
  QFile f(path);
  if(!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
  {
    err = lit("Could not open file for writing: ") + QDir::toNativeSeparators(path) + lit(" (") +
          f.errorString() + lit(")");
    return false;
  }
  const qint64 n = f.write(bytes);
  f.close();
  if(n != (qint64)bytes.size())
  {
    err = lit("Failed to write all bytes to ") + QDir::toNativeSeparators(path);
    return false;
  }
  return true;
}

// Write the bytes, verify, and build the standard {path, bytes, format, note} return object.
static QJsonObject finishFileExport(const QString &outPath, const QByteArray &bytes,
                                    const QString &ext, bool &isError)
{
  QString werr;
  if(!writeBytesToFile(outPath, bytes, werr))
  {
    isError = true;
    return errorObj(werr);
  }
  const QFileInfo fi(outPath);
  if(!fi.exists() || fi.size() == 0)
  {
    isError = true;
    return errorObj(lit("No non-empty file was produced at ") + QDir::toNativeSeparators(outPath));
  }
  QJsonObject o;
  o[lit("path")] = QDir::toNativeSeparators(outPath);
  o[lit("bytes")] = (qint64)fi.size();
  o[lit("format")] = ext;
  o[lit("note")] = lit("File written to disk. The path is returned to the agent; the MCP server "
                       "does not surface the file itself - present it to the user with your own "
                       "file mechanism (e.g. SendUserFile).");
  return o;
}

static QJsonObject tool_export_pipeline_state(ICaptureContext &ctx, QObject *anchor,
                                              const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  uint32_t curEvent = 0;
  GUIInvoke::blockcall(anchor, [&]() { curEvent = ctx.CurEvent(); });

  // compose the read-only pipeline-state handlers (their own error/supported fields are embedded)
  bool e = false;
  QJsonObject ps;
  ps[lit("eventId")] = (qint64)curEvent;
  ps[lit("summary")] = tool_get_pipeline_state(ctx, anchor, e);
  ps[lit("vertexInput")] = tool_get_vertex_input(ctx, anchor, e);
  ps[lit("viewportsScissors")] = tool_get_viewports_scissors(ctx, anchor, e);
  ps[lit("rasterizer")] = tool_get_rasterizer_state(ctx, anchor, e);
  ps[lit("blend")] = tool_get_blend_state(ctx, anchor, e);
  ps[lit("depthStencil")] = tool_get_depth_stencil_state(ctx, anchor, e);
  ps[lit("multisample")] = tool_get_multisample_state(ctx, anchor, e);
  ps[lit("pushConstants")] = tool_get_push_constants(ctx, anchor, e);
  ps[lit("rootSignature")] = tool_get_root_signature(ctx, anchor, e);
  ps[lit("resourceStates")] = tool_get_resource_states(ctx, anchor, QJsonObject(), e);

  QJsonObject stages;
  static const char *const stageNames[] = {"vertex",   "hull",  "domain",
                                           "geometry", "pixel", "compute"};
  for(const char *const sname : stageNames)
  {
    QJsonObject stageArgs;
    stageArgs[lit("stage")] = QString::fromLatin1(sname);
    bool se = false;
    QJsonObject st;
    st[lit("resourceBindings")] = tool_get_resource_bindings(ctx, anchor, stageArgs, se);
    se = false;
    st[lit("constantBuffers")] = tool_get_constant_buffers(ctx, anchor, stageArgs, se);
    stages[QString::fromLatin1(sname)] = st;
  }
  ps[lit("stages")] = stages;

  const QString autoBase = lit("pipeline_state_e") + QString::number(curEvent);
  QString outPath, perr;
  if(!resolveOutputPath(args, autoBase, lit("json"), outPath, perr))
  {
    isError = true;
    return errorObj(perr);
  }

  const QByteArray bytes = QJsonDocument(ps).toJson(QJsonDocument::Indented);
  QJsonObject o = finishFileExport(outPath, bytes, lit("json"), isError);
  if(!isError)
    o[lit("eventId")] = (qint64)curEvent;
  return o;
}

// Recursively serialise an action and its children into a nested JSON node, bounded by maxDepth
// (-1 = unlimited) and a global node budget.
static QJsonObject actionNodeJson(const ActionDescription &a, const SDFile &sdfile, int depth,
                                  int maxDepth, int &budget)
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

  if(!a.children.empty())
  {
    o[lit("childCount")] = a.children.count();
    if(maxDepth >= 0 && depth >= maxDepth)
    {
      o[lit("childrenOmitted")] = true;
    }
    else
    {
      QJsonArray kids;
      for(const ActionDescription &c : a.children)
      {
        if(budget <= 0)
        {
          o[lit("truncated")] = true;
          break;
        }
        budget--;
        kids.append(actionNodeJson(c, sdfile, depth + 1, maxDepth, budget));
      }
      o[lit("children")] = kids;
    }
  }
  return o;
}

static QJsonObject tool_export_event_tree(ICaptureContext &ctx, QObject *anchor,
                                          const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  const int maxDepth = args.value(lit("maxDepth")).toInt(-1);

  QJsonObject tree;
  int totalActions = 0;
  int nodeBudget = 200000;
  GUIInvoke::blockcall(anchor, [&]() {
    const rdcarray<ActionDescription> &roots = ctx.CurRootActions();
    const SDFile &sdfile = ctx.GetStructuredFile();
    totalActions = countActions(roots);

    QJsonArray arr;
    for(const ActionDescription &a : roots)
    {
      if(nodeBudget <= 0)
      {
        tree[lit("truncated")] = true;
        break;
      }
      nodeBudget--;
      arr.append(actionNodeJson(a, sdfile, 0, maxDepth, nodeBudget));
    }
    tree[lit("totalActions")] = totalActions;
    tree[lit("maxDepth")] = maxDepth;
    tree[lit("actions")] = arr;
  });

  QString outPath, perr;
  if(!resolveOutputPath(args, lit("event_tree"), lit("json"), outPath, perr))
  {
    isError = true;
    return errorObj(perr);
  }

  const QByteArray bytes = QJsonDocument(tree).toJson(QJsonDocument::Indented);
  QJsonObject o = finishFileExport(outPath, bytes, lit("json"), isError);
  if(!isError)
    o[lit("totalActions")] = totalActions;
  return o;
}

// Recursively collect an event-id -> action-name map for annotating the frame report.
static void collectActionNames(const rdcarray<ActionDescription> &actions, const SDFile &sdfile,
                               QMap<uint32_t, QString> &out)
{
  for(const ActionDescription &a : actions)
  {
    out[a.eventId] = qs(a.GetName(sdfile));
    collectActionNames(a.children, sdfile, out);
  }
}

static QJsonObject tool_export_frame_report(ICaptureContext &ctx, QObject *anchor,
                                            const QJsonObject &args, bool &isError)
{
  QString why;
  if(!captureReady(ctx, anchor, why))
  {
    isError = true;
    return errorObj(why);
  }

  int topN = args.value(lit("topDraws")).toInt(15);
  if(topN < 1)
    topN = 1;
  if(topN > 200)
    topN = 200;
  int maxMessages = args.value(lit("maxMessages")).toInt(50);
  if(maxMessages < 0)
    maxMessages = 0;
  if(maxMessages > 1000)
    maxMessages = 1000;

  // gather the pieces from existing read-only handlers
  bool e = false;
  const QJsonObject capInfo = tool_get_capture_info(ctx, anchor, e);

  QJsonObject ctrArgs;
  ctrArgs[lit("limit")] = topN;
  e = false;
  const QJsonObject counters = tool_sample_counters(ctx, anchor, ctrArgs, e);

  QJsonObject msgArgs;
  msgArgs[lit("limit")] = maxMessages;
  e = false;
  const QJsonObject msgs = tool_get_debug_messages(ctx, anchor, msgArgs, e);

  QMap<uint32_t, QString> actionNames;
  GUIInvoke::blockcall(
      anchor, [&]() { collectActionNames(ctx.CurRootActions(), ctx.GetStructuredFile(), actionNames); });

  // assemble the Markdown
  QString md;
  md += lit("# RenderDoc frame report\n\n");
  md += lit("- **Capture:** ") + capInfo.value(lit("filename")).toString() + lit("\n");
  md += lit("- **API:** ") + capInfo.value(lit("api")).toString() + lit("\n");
  md += lit("- **Frame:** ") +
        QString::number((qint64)capInfo.value(lit("frameNumber")).toDouble()) + lit("\n");
  md += lit("- **Current event:** ") +
        QString::number((qint64)capInfo.value(lit("currentEventId")).toDouble()) + lit("\n");
  md += lit("- **Resources:** ") +
        QString::number((qint64)capInfo.value(lit("textureCount")).toDouble()) + lit(" textures, ") +
        QString::number((qint64)capInfo.value(lit("bufferCount")).toDouble()) + lit(" buffers\n");
  md += lit("- **Debug messages:** ") +
        QString::number((qint64)capInfo.value(lit("debugMessageCount")).toDouble()) + lit("\n");

  md += lit("\n## Slowest draws\n\n");
  if(counters.contains(lit("note")))
  {
    md += counters.value(lit("note")).toString() + lit("\n");
  }
  else
  {
    const QString primary = counters.value(lit("primaryCounter")).toString();
    QString unit;
    for(const QJsonValue &cv : counters.value(lit("counters")).toArray())
    {
      const QJsonObject co = cv.toObject();
      if(co.value(lit("name")).toString() == primary)
        unit = co.value(lit("unit")).toString();
    }
    const bool seconds = (unit == lit("seconds"));
    const QString valHeader = primary + (seconds ? lit(" (ms)") : QString());
    md += lit("Ranked by ") + primary + lit(" (most expensive first).\n\n");
    md += lit("| Event | ") + valHeader + lit(" | Action |\n");
    md += lit("|---|---|---|\n");
    for(const QJsonValue &rv : counters.value(lit("rows")).toArray())
    {
      const QJsonObject row = rv.toObject();
      const uint32_t eid = (uint32_t)row.value(lit("eventId")).toDouble();
      const double v = row.value(lit("values")).toObject().value(primary).toDouble();
      const QString vstr =
          seconds ? QString::number(v * 1000.0, 'f', 4) : QString::number(v, 'g', 6);
      QString name = actionNames.value(eid);
      name.replace(QLatin1Char('|'), QLatin1Char('/'));    // keep the table intact
      md += lit("| ") + QString::number(eid) + lit(" | ") + vstr + lit(" | ") + name + lit(" |\n");
    }
  }

  md += lit("\n## Validation / debug messages\n\n");
  const QJsonArray marr = msgs.value(lit("messages")).toArray();
  const qint64 totalMsgs = (qint64)msgs.value(lit("total")).toDouble();
  if(marr.isEmpty())
  {
    md += lit("None recorded.\n");
  }
  else
  {
    md += QString::number(totalMsgs) + lit(" message(s) recorded");
    if((qint64)marr.size() < totalMsgs)
      md += QFormatStr(" (showing first %1)").arg(marr.size());
    md += lit(".\n\n");
    for(const QJsonValue &mv : marr)
    {
      const QJsonObject m = mv.toObject();
      md += lit("- **eid ") + QString::number((qint64)m.value(lit("eventId")).toDouble()) +
            lit("** [") + m.value(lit("severity")).toString() + lit("/") +
            m.value(lit("category")).toString() + lit("] ") +
            m.value(lit("description")).toString() + lit("\n");
    }
  }

  QString outPath, perr;
  if(!resolveOutputPath(args, lit("frame_report"), lit("md"), outPath, perr))
  {
    isError = true;
    return errorObj(perr);
  }

  QJsonObject o = finishFileExport(outPath, md.toUtf8(), lit("md"), isError);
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

  // richer event / action queries

  {
    QJsonObject props;
    props[lit("eventId")] = prop(lit("integer"), lit("The event ID to describe (defaults to the "
                                                     "current event)."));
    tools.append(toolDef(
        lit("get_event_details"),
        lit("Get full detail for a single action/event: name, flags, parent/previous/next event "
            "ids, marker colour, draw parameters (indexed/instanced/indirect, index & vertex "
            "offsets, counts), dispatch dimensions, copy/resolve source & destination, colour/depth "
            "outputs, child event ids, and the list of API calls (structured-file chunks) recorded "
            "at this event."),
        props));
  }

  {
    QJsonObject props = pagingProps(lit("matching actions"));
    props[lit("query")] = prop(lit("string"), lit("Case-insensitive substring matched against the "
                                                  "action name."));
    props[lit("flags")] = prop(lit("string"), lit("Optional action-type filter: drawcall, "
                                                  "dispatch, meshdispatch, dispatchray, clear, "
                                                  "copy, resolve, genmips, present, marker, "
                                                  "indexed, instanced, indirect, multiaction, "
                                                  "passboundary."));
    tools.append(toolDef(
        lit("search_actions"),
        lit("Search the whole action/event tree server-side by name substring and/or action-type "
            "flag, returning matches as a flattened, paginated, depth-annotated list (same shape as "
            "get_action_tree). Provide 'query' and/or 'flags'."),
        props));
  }

  {
    QJsonObject props = pagingProps(lit("usages"));
    props[lit("resourceId")] = prop(lit("string"), lit("The resource id to query (from a list_* "
                                                       "tool)."));
    tools.append(toolDef(
        lit("get_resource_usage"),
        lit("List the events where a resource (texture or buffer) is read or written across the "
            "frame: per event the event id, the kind of usage (e.g. vertex buffer, PS resource, "
            "colour target, copy source) and the action name. Paginated."),
        props, QStringList() << lit("resourceId")));
  }

  {
    QJsonObject props;
    props[lit("eventA")] = prop(lit("integer"), lit("The first event ID to compare."));
    props[lit("eventB")] = prop(lit("integer"), lit("The second event ID to compare."));
    tools.append(toolDef(
        lit("diff_pipeline_state"),
        lit("Compare the pipeline-state summary (bound shaders per stage, primitive topology, "
            "render targets and depth target) between two events and report the fields that "
            "differ, with each field's value at eventA and eventB (null where unbound). Navigates "
            "the live UI internally to sample each event, then restores the original event."),
        props, QStringList() << lit("eventA") << lit("eventB")));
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

  // data readback tools (actual GPU data, not metadata)

  {
    QJsonObject props;
    props[lit("resourceId")] = prop(lit("string"), lit("The buffer resource id (e.g. from "
                                                       "list_buffers / get_vertex_input)."));
    props[lit("offset")] = prop(lit("integer"), lit("Byte offset to start reading from (default 0)."));
    props[lit("length")] = prop(lit("integer"), lit("Number of bytes to read (default 256, max "
                                                    "65536)."));
    tools.append(toolDef(
        lit("get_buffer_data"),
        lit("Read raw bytes from a buffer resource and return them as a hex string. This reads "
            "actual GPU data (vertex/index/storage/constant buffer backing). Length-capped; reports "
            "the total buffer size and whether the result was truncated."),
        props, QStringList() << lit("resourceId")));
  }

  {
    QJsonObject props;
    props[lit("resourceId")] = prop(lit("string"), lit("The texture resource id (from list_textures "
                                                       "/ get_pipeline_state)."));
    props[lit("x")] = prop(lit("integer"), lit("Pixel x coordinate (top-left origin)."));
    props[lit("y")] = prop(lit("integer"), lit("Pixel y coordinate (top-left origin)."));
    props[lit("mip")] = prop(lit("integer"), lit("Mip level (default 0)."));
    props[lit("slice")] = prop(lit("integer"), lit("Array slice / 3D depth slice / cubemap face "
                                                   "(default 0)."));
    props[lit("sample")] = prop(lit("integer"), lit("Sample index for an MSAA texture (default 0)."));
    tools.append(toolDef(
        lit("pick_pixel"),
        lit("Read the value of a single pixel in a texture at the current event (top-left origin). "
            "Returns the RGBA value interpreted per the texture's component type."),
        props, QStringList() << lit("resourceId") << lit("x") << lit("y")));
  }

  {
    QJsonObject props;
    props[lit("resourceId")] = prop(lit("string"), lit("The texture resource id (from "
                                                       "list_textures)."));
    props[lit("mip")] = prop(lit("integer"), lit("Mip level (default 0)."));
    props[lit("slice")] = prop(lit("integer"), lit("Array/3D/cubemap slice (default 0)."));
    props[lit("sample")] = prop(lit("integer"), lit("Sample index for an MSAA texture (default 0)."));
    tools.append(toolDef(
        lit("get_texture_minmax"),
        lit("Compute the minimum and maximum RGBA values across a texture subresource at the "
            "current event (useful for inspecting value ranges of render targets / data textures)."),
        props, QStringList() << lit("resourceId")));
  }

  {
    QJsonObject props;
    props[lit("stage")] = prop(lit("string"), lit("Shader stage: vertex, hull, domain, geometry, "
                                                  "pixel, or compute."));
    props[lit("slot")] = prop(lit("integer"), lit("The constant block index (from get_shader / "
                                                  "get_constant_buffers), default 0."));
    props[lit("arrayIndex")] = prop(lit("integer"), lit("For an arrayed constant block binding, the "
                                                        "array element (default 0)."));
    tools.append(toolDef(
        lit("get_constant_buffer_contents"),
        lit("Read the live, decoded values of a constant block bound at a shader stage and event: "
            "the named, typed variable tree (scalars/vectors/matrices/structs/arrays). Works for "
            "buffer-backed constant buffers as well as push constants / root constants / uniforms."),
        props, QStringList() << lit("stage")));
  }

  {
    QJsonObject props;
    props[lit("resourceId")] = prop(lit("string"), lit("The texture resource id (from "
                                                       "list_textures)."));
    props[lit("x")] = prop(lit("integer"), lit("Region origin x (top-left origin, default 0)."));
    props[lit("y")] = prop(lit("integer"), lit("Region origin y (top-left origin, default 0)."));
    props[lit("width")] = prop(lit("integer"), lit("Region width in pixels (default 8)."));
    props[lit("height")] = prop(lit("integer"), lit("Region height in pixels (default 8)."));
    props[lit("mip")] = prop(lit("integer"), lit("Mip level (default 0)."));
    props[lit("slice")] = prop(lit("integer"), lit("Array/3D/cubemap slice (default 0)."));
    props[lit("sample")] = prop(lit("integer"), lit("Sample index for an MSAA texture (default 0)."));
    tools.append(toolDef(
        lit("read_texture_region"),
        lit("Read decoded RGBA pixel values over a rectangular texture region at the current event, "
            "returned as rows of pixels. width*height must be <= 1024 (each pixel is a separate "
            "readback). Use pick_pixel for a single pixel."),
        props, QStringList() << lit("resourceId")));
  }

  {
    QJsonObject props;
    props[lit("resourceId")] = prop(lit("string"), lit("The texture resource id (from "
                                                       "list_textures)."));
    props[lit("mip")] = prop(lit("integer"), lit("Mip level (default 0)."));
    props[lit("slice")] = prop(lit("integer"), lit("Array/3D/cubemap slice (default 0)."));
    props[lit("sample")] = prop(lit("integer"), lit("Sample index for an MSAA texture (default 0)."));
    props[lit("minValue")] = prop(lit("number"), lit("Lower end of the histogram range (default: "
                                                     "auto from the texture min/max)."));
    props[lit("maxValue")] = prop(lit("number"), lit("Upper end of the histogram range (default: "
                                                     "auto from the texture min/max)."));
    props[lit("channels")] = prop(lit("array"), lit("Optional array of up to 4 booleans selecting "
                                                    "R,G,B,A (default [true,true,true,false])."));
    tools.append(toolDef(
        lit("get_texture_histogram"),
        lit("Compute a value histogram for a texture subresource at the current event: a list of "
            "bucket counts over the value range (auto-derived from min/max unless minValue/maxValue "
            "are given), for the selected channels."),
        props, QStringList() << lit("resourceId")));
  }

  {
    QJsonObject props;
    props[lit("resourceId")] = prop(lit("string"), lit("The texture resource id (from "
                                                       "list_textures / get_pipeline_state)."));
    props[lit("x")] = prop(lit("integer"), lit("Pixel x coordinate (top-left origin)."));
    props[lit("y")] = prop(lit("integer"), lit("Pixel y coordinate (top-left origin)."));
    props[lit("mip")] = prop(lit("integer"), lit("Mip level (default 0)."));
    props[lit("slice")] = prop(lit("integer"), lit("Array/3D/cubemap slice (default 0)."));
    props[lit("sample")] = prop(lit("integer"), lit("Sample index for an MSAA texture (default 0)."));
    tools.append(toolDef(
        lit("get_pixel_history"),
        lit("Get the history of modifications to a single pixel up to the current event: per "
            "fragment the event id, primitive, pass/fail reasons (depth/stencil/scissor/discard/"
            "etc.) and the pre/shader-out/post colour, depth and stencil. Requires the replay to "
            "support pixel history (see get_api_properties.pixelHistory)."),
        props, QStringList() << lit("resourceId") << lit("x") << lit("y")));
  }

  {
    QJsonObject props;
    props[lit("resourceId")] = prop(lit("string"), lit("The buffer resource id (from list_buffers "
                                                       "/ get_vertex_input)."));
    props[lit("format")] = prop(lit("string"), lit("Element format: float, float2..float4, half, "
                                                   "int, uint, short, ushort, byte, ubyte (with an "
                                                   "optional 1-4 component suffix)."));
    props[lit("offset")] = prop(lit("integer"), lit("Byte offset to start decoding from (default 0)."));
    props[lit("count")] = prop(lit("integer"), lit("Number of elements to decode (default: as many "
                                                   "as fit, capped at 4096)."));
    tools.append(toolDef(
        lit("decode_buffer"),
        lit("Read a buffer and decode it as an array of typed elements (e.g. float3 vertex "
            "positions, uint indices). Returns numeric values, not raw hex. Element count is "
            "capped; reports total buffer size and whether the result was truncated."),
        props, QStringList() << lit("resourceId") << lit("format")));
  }

  {
    QJsonObject props;
    props[lit("stage")] = prop(lit("string"), lit("Which post-transform output: 'vsout' (vertex "
                                                  "shader output, default) or 'gsout' "
                                                  "(geometry/tessellation output)."));
    props[lit("instance")] = prop(lit("integer"), lit("Instance to fetch for instanced draws "
                                                      "(default 0)."));
    props[lit("view")] = prop(lit("integer"), lit("Multiview view index (default 0)."));
    props[lit("offset")] = prop(lit("integer"), lit("First output vertex/index to return (default "
                                                    "0)."));
    props[lit("count")] = prop(lit("integer"), lit("Number of output vertices to return (default "
                                                   "64, max 1024)."));
    tools.append(toolDef(
        lit("get_postvs_data"),
        lit("Read the post-transform (post-vertex/geometry-shader) mesh output at the current draw: "
            "the decoded position stream the shader produced (clip-space SV_Position, in draw "
            "order, resolving the output index buffer), plus topology, output vertex count, stride "
            "and position format. This is the data behind the Mesh Viewer's VS Out / GS Out. Vertex "
            "count is capped; reports whether the result was truncated. For ALL per-vertex varyings "
            "(TEXCOORD, NORMAL, COLOR, ...) use get_postvs_outputs instead."),
        props));
  }

  {
    QJsonObject props;
    props[lit("stage")] = prop(lit("string"), lit("Which post-transform output: 'vsout' (vertex "
                                                  "shader output, default) or 'gsout' "
                                                  "(geometry/tessellation output)."));
    props[lit("instance")] = prop(lit("integer"), lit("Instance to fetch for instanced draws "
                                                      "(default 0)."));
    props[lit("view")] = prop(lit("integer"), lit("Multiview view index (default 0)."));
    props[lit("offset")] = prop(lit("integer"), lit("First output vertex/index to return (default "
                                                    "0)."));
    props[lit("count")] = prop(lit("integer"), lit("Number of output vertices to return (default "
                                                   "32, max 1024)."));
    tools.append(toolDef(
        lit("get_postvs_outputs"),
        lit("Read the FULL per-vertex post-transform output at the current draw - every varying the "
            "shader produced (SV_Position plus TEXCOORD/NORMAL/COLOR/etc.), not just position. The "
            "interleaved output layout is derived from the shader's output signature (this is the "
            "Mesh Viewer's VS Out / GS Out grid). Returns an 'outputs' layout descriptor and, per "
            "output vertex (in draw order, resolving the output index buffer), a 'values' object "
            "mapping each output name to its decoded numeric components. Vertex count is capped; "
            "reports whether the result was truncated. Use get_postvs_data for just the position "
            "stream."),
        props));
  }

  {
    QJsonObject props;
    props[lit("resourceId")] = prop(lit("string"), lit("The texture resource id (from "
                                                       "list_textures)."));
    props[lit("mip")] = prop(lit("integer"), lit("Mip level (default 0)."));
    props[lit("slice")] = prop(lit("integer"), lit("Array/3D/cubemap slice (default 0)."));
    props[lit("sample")] = prop(lit("integer"), lit("Sample index for an MSAA texture (default 0)."));
    props[lit("offset")] = prop(lit("integer"), lit("Byte offset within the subresource to start "
                                                    "reading (default 0)."));
    props[lit("length")] = prop(lit("integer"), lit("Number of bytes to return (default 4096, max "
                                                    "131072)."));
    tools.append(toolDef(
        lit("get_texture_data"),
        lit("Read the raw bytes of a whole texture subresource (one mip/slice/sample) as hex, in a "
            "single bulk readback, plus metadata: mip dimensions, format, and (for regular formats) "
            "bytes-per-pixel and row pitch so the bytes can be decoded. Length-capped with "
            "offset/length paging and a truncated flag. Unlike read_texture_region (which is capped "
            "at 1024 pixels via per-pixel picks) this returns the full subresource efficiently."),
        props, QStringList() << lit("resourceId")));
  }

  {
    QJsonObject props;
    props[lit("resourceId")] = prop(lit("string"), lit("The texture resource id (from "
                                                       "list_textures)."));
    props[lit("mip")] = prop(lit("integer"), lit("Mip level (default 0)."));
    props[lit("slice")] = prop(lit("integer"), lit("Array/3D/cubemap slice (default 0)."));
    props[lit("sample")] = prop(lit("integer"), lit("Sample index for an MSAA texture (default 0)."));
    props[lit("maxPixels")] = prop(lit("integer"), lit("Cap on texels to process (default 1000000, "
                                                       "max 16000000). If the subresource is larger "
                                                       "it is stride-sampled across the whole "
                                                       "image."));
    tools.append(toolDef(
        lit("get_texture_stats"),
        lit("Compute per-channel summary statistics over a texture subresource (one mip/slice/"
            "sample): min, max, mean, stddev plus counts of NaN, Inf, exactly-0 and exactly-1 "
            "values - a fast sanity check for whether a texture/render target is broken (all "
            "black/white, full of NaNs, uninitialised, etc.). Decodes regular (uncompressed) "
            "formats; rejects block-compressed/packed formats (use get_texture_minmax / "
            "get_texture_histogram for those). Texel count is capped; larger subresources are "
            "stride-sampled across the whole image (reports sampleStride and pixelsSampled)."),
        props, QStringList() << lit("resourceId")));
  }

  {
    QJsonObject props;
    props[lit("resourceId")] = prop(lit("string"), lit("The texture resource id (from "
                                                       "list_textures)."));
    props[lit("format")] = prop(lit("string"), lit("Image file format: png (default), jpg, bmp, "
                                                   "tga, hdr, exr or dds. PNG/JPG/BMP/TGA are 8-bit "
                                                   "LDR; HDR/EXR/DDS preserve float/HDR data. The "
                                                   "file extension is forced to match."));
    props[lit("mip")] = prop(lit("integer"), lit("Mip level to save (default 0)."));
    props[lit("slice")] = prop(lit("integer"), lit("Array/3D/cubemap slice to save (default 0; -1 "
                                                   "writes all slices in formats that support it)."));
    props[lit("sample")] = prop(lit("integer"), lit("MSAA sample index to save. Omit to "
                                                    "resolve-average all samples (the default)."));
    props[lit("jpegQuality")] = prop(lit("integer"), lit("JPG quality 1-100 (default 90); only used "
                                                         "for format=jpg."));
    props[lit("filename")] = prop(lit("string"), lit("Optional output file name (basename only, no "
                                                     "path separators). Written into the temp "
                                                     "directory %TEMP%/renderdoc_mcp. If omitted, a "
                                                     "name is auto-generated from the resource, "
                                                     "event and mip/slice."));
    props[lit("path")] = prop(lit("string"), lit("Optional explicit ABSOLUTE output path (escape "
                                                 "hatch). Allowed only if its parent directory "
                                                 "already exists. Overrides 'filename'."));
    props[lit("overwrite")] = prop(lit("boolean"), lit("Allow replacing an existing file at the "
                                                       "target path (default false: existing files "
                                                       "are never overwritten)."));
    tools.append(toolDef(
        lit("save_texture"),
        lit("Save a texture subresource (one mip/slice/sample) to an image FILE on disk and return "
            "its path - the way to produce a VIEWABLE image of a render target / texture (unlike "
            "get_texture_data which returns raw bytes). Encodes via RenderDoc's SaveTexture with the "
            "Texture Viewer's default mapping. WRITES A FILE: by default into the temp directory "
            "%TEMP%/renderdoc_mcp; an existing file is never overwritten unless overwrite:true. The "
            "MCP server returns the path only - it does not display the image; the calling agent "
            "should surface the file to the user itself (e.g. SendUserFile). Returns path, byte "
            "size, format and dimensions."),
        props, QStringList() << lit("resourceId")));
  }

  {
    QJsonObject props;
    props[lit("filename")] = prop(lit("string"), lit("Optional output file name (basename only, no "
                                                     "path separators) written into "
                                                     "%TEMP%/renderdoc_mcp. Auto-named if omitted. "
                                                     "Extension forced to .json."));
    props[lit("path")] = prop(lit("string"), lit("Optional explicit ABSOLUTE output path (parent "
                                                 "dir must exist). Overrides 'filename'."));
    props[lit("overwrite")] = prop(lit("boolean"), lit("Allow replacing an existing file (default "
                                                       "false)."));
    tools.append(toolDef(
        lit("export_pipeline_state"),
        lit("Export the full pipeline state at the CURRENT event to a JSON file (for diff/archival/"
            "attaching to a bug): the summary, vertex input, viewports/scissors, rasterizer, blend, "
            "depth-stencil, multisample, push/root constants and root signature, plus per-stage "
            "resource bindings and constant-buffer metadata. WRITES A FILE under the same path "
            "policy as save_texture (temp dir by default, no blind overwrite); returns the path. "
            "Use set_event first to choose the event."),
        props));
  }

  {
    QJsonObject props;
    props[lit("maxDepth")] = prop(lit("integer"), lit("Maximum nesting depth to serialise (default "
                                                      "-1 = unlimited). Deeper children are omitted "
                                                      "with a childrenOmitted flag."));
    props[lit("filename")] = prop(lit("string"), lit("Optional output file name (basename only) "
                                                     "written into %TEMP%/renderdoc_mcp. Auto-named "
                                                     "if omitted. Extension forced to .json."));
    props[lit("path")] = prop(lit("string"), lit("Optional explicit ABSOLUTE output path (parent "
                                                 "dir must exist). Overrides 'filename'."));
    props[lit("overwrite")] = prop(lit("boolean"), lit("Allow replacing an existing file (default "
                                                       "false)."));
    tools.append(toolDef(
        lit("export_event_tree"),
        lit("Export the frame's action/event tree to a JSON file as a NESTED tree (each node: "
            "eventId, actionId, name, flags, index/instance counts, and children). Unlike "
            "get_action_tree (flattened + paginated) this writes the whole hierarchy in one file "
            "for archival/diffing. WRITES A FILE under the same path policy as save_texture; returns "
            "the path. Bounded by maxDepth and a node cap (reports truncation)."),
        props));
  }

  {
    QJsonObject props;
    props[lit("topDraws")] = prop(lit("integer"), lit("How many slowest draws (by GPU duration) to "
                                                      "include (default 15, max 200)."));
    props[lit("maxMessages")] = prop(lit("integer"), lit("How many validation/debug messages to "
                                                         "include (default 50, max 1000)."));
    props[lit("filename")] = prop(lit("string"), lit("Optional output file name (basename only) "
                                                     "written into %TEMP%/renderdoc_mcp. Auto-named "
                                                     "if omitted. Extension forced to .md."));
    props[lit("path")] = prop(lit("string"), lit("Optional explicit ABSOLUTE output path (parent "
                                                 "dir must exist). Overrides 'filename'."));
    props[lit("overwrite")] = prop(lit("boolean"), lit("Allow replacing an existing file (default "
                                                       "false)."));
    tools.append(toolDef(
        lit("export_frame_report"),
        lit("Generate a Markdown frame report and write it to a file - a human-readable summary an "
            "agent can attach to a bug. Composes capture info (file, API, frame, resource counts), "
            "the slowest draws by GPU duration (one FetchCounters pass, annotated with action "
            "names), and the validation/debug messages. WRITES A FILE under the same path policy as "
            "save_texture; returns the path. Note: sampling counters re-runs the frame, so GPU "
            "durations vary slightly run to run."),
        props));
  }

  tools.append(toolDef(
      lit("list_counters"),
      lit("List the GPU performance counters available for this capture/replay (e.g. GPU duration, "
          "primitives, shader invocations, samples). Returns each counter's id, name, category, "
          "description, unit and result type. Use the ids/names with sample_counters. Returns an "
          "empty list with a note if the replay backend exposes no counters."),
      QJsonObject()));

  {
    QJsonObject props;
    props[lit("counters")] = prop(lit("array"), lit("Counters to sample: an array of counter ids "
                                                    "(integers) and/or names (strings, "
                                                    "case-insensitive) from list_counters. Defaults "
                                                    "to GPU duration per event."));
    props[lit("sort")] = prop(lit("string"), lit("'value' (default: descending by the first "
                                                 "counter, i.e. most expensive first) or 'eventId' "
                                                 "(ascending)."));
    props[lit("minEventId")] = prop(lit("integer"), lit("Only include events with id >= this "
                                                        "(optional)."));
    props[lit("maxEventId")] = prop(lit("integer"), lit("Only include events with id <= this "
                                                        "(optional)."));
    props[lit("limit")] = prop(lit("integer"), lit("Max rows to return (default 100, max 2000)."));
    tools.append(toolDef(
        lit("sample_counters"),
        lit("Sample GPU performance counters across the frame's events (one FetchCounters pass on "
            "the replay thread) and return per-event values. By default returns GPU duration per "
            "event sorted most-expensive-first - the direct way to find the slowest draws/"
            "dispatches. Pass 'counters' to sample others (e.g. primitives, invocations). Rows are "
            "{eventId, values:{counterName:value}}; result count is capped (reports totalEvents and "
            "truncated). Bound the work with minEventId/maxEventId."),
        props));
  }

  {
    QJsonObject props;
    props[lit("resourceId")] = prop(lit("string"), lit("The buffer resource id (from list_buffers)."));
    props[lit("pattern")] = prop(lit("string"), lit("Byte pattern to find, as a hex string (e.g. "
                                                    "\"deadbeef\" or \"00 00 80 3f\")."));
    props[lit("value")] = prop(lit("number"), lit("Alternatively, a numeric value to find (encoded "
                                                  "to bytes via 'valueFormat')."));
    props[lit("valueFormat")] = prop(lit("string"), lit("Format for 'value': float, int, uint, "
                                                        "short, ushort, byte or ubyte."));
    props[lit("offset")] = prop(lit("integer"), lit("Byte offset to start searching from (default 0)."));
    props[lit("length")] = prop(lit("integer"), lit("Number of bytes to search (default: to end of "
                                                    "buffer; capped at 16 MiB)."));
    tools.append(toolDef(
        lit("search_buffer"),
        lit("Search a buffer for a byte pattern - either a hex 'pattern' or a typed 'value' + "
            "'valueFormat' (useful for finding a magic number, a specific index/id, or a known "
            "float). Returns the matching byte offsets (capped) plus total match count. The scanned "
            "region is bounded."),
        props, QStringList() << lit("resourceId")));
  }

  {
    QJsonObject props;
    props[lit("resourceId")] = prop(lit("string"), lit("The buffer resource id (from list_buffers)."));
    props[lit("fields")] = prop(lit("array"), lit("Struct layout: an array of {name, format, "
                                                  "byteOffset?} objects. format is float, "
                                                  "float2..4, int, uint, short, ushort, byte, ubyte. "
                                                  "byteOffset defaults to tightly-packed order."));
    props[lit("stride")] = prop(lit("integer"), lit("Bytes between consecutive structs (default: "
                                                    "the end of the last field)."));
    props[lit("offset")] = prop(lit("integer"), lit("Byte offset to start decoding from (default 0)."));
    props[lit("count")] = prop(lit("integer"), lit("Number of structs to decode (default: as many "
                                                   "as fit, capped at 1024)."));
    tools.append(toolDef(
        lit("decode_structured_buffer"),
        lit("Decode a buffer as an array of structs given a field layout (name/format/optional "
            "byteOffset per field, plus a stride) - for StructuredBuffers / SSBOs / interleaved "
            "vertex data. Each element is returned as a named object. Use decode_buffer for a flat "
            "array of one element format. Element count capped; reports truncation."),
        props, QStringList() << lit("resourceId") << lit("fields")));
  }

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

  {
    QJsonObject props;
    props[lit("stage")] = prop(lit("string"), lit("Shader stage: vertex, hull, domain, geometry, "
                                                  "pixel, or compute."));
    tools.append(toolDef(
        lit("get_shader_source"),
        lit("Get the high-level source for the shader bound at a stage at the current event (when "
            "the capture embeds debug info): the source file(s) and contents, entry point, source "
            "encoding/compiler, compile flags, whether the shader is debuggable (and why not), and "
            "any shader messages (printf/validation) emitted by this stage. Source is length-capped. "
            "Use disassemble_shader for the low-level disassembly."),
        props, QStringList() << lit("stage")));
  }

  // shader debugging (run-to-completion trace)

  {
    QJsonObject props;
    props[lit("vertex")] = prop(lit("integer"), lit("0-based vertex index within the draw."));
    props[lit("instance")] = prop(lit("integer"), lit("Instance index (default 0)."));
    props[lit("index")] = prop(lit("integer"), lit("The actual index used to look up vertex inputs "
                                                   "(from the index buffer, with draw offsets "
                                                   "applied). Defaults to 'vertex'; pass explicitly "
                                                   "for indexed draws."));
    props[lit("view")] = prop(lit("integer"), lit("Multiview viewport index (default 0)."));
    tools.append(toolDef(
        lit("debug_vertex"),
        lit("Debug the vertex shader for one vertex at the current draw, running the trace to "
            "completion. Returns the input variables, a bounded per-step trace (instruction index "
            "and changed registers) and the final variable state (which includes the shader "
            "outputs). Requires the capture/replay to support shader debugging."),
        props, QStringList() << lit("vertex")));
  }

  {
    QJsonObject props;
    props[lit("x")] = prop(lit("integer"), lit("Pixel x coordinate (top-left origin)."));
    props[lit("y")] = prop(lit("integer"), lit("Pixel y coordinate (top-left origin)."));
    props[lit("sample")] = prop(lit("integer"), lit("MSAA sample index (default 0)."));
    props[lit("view")] = prop(lit("integer"), lit("Layered/multiview view index (default 0)."));
    props[lit("primitive")] = prop(lit("integer"), lit("Disambiguate which primitive's fragment to "
                                                       "debug if several cover the pixel (default: "
                                                       "any)."));
    tools.append(toolDef(
        lit("debug_pixel"),
        lit("Debug the pixel/fragment shader for one pixel at the current draw, running the trace "
            "to completion. Returns the input variables, a bounded per-step trace and the final "
            "variable state (which includes the output colour). The pixel must be covered by the "
            "draw. Requires the capture/replay to support shader debugging."),
        props, QStringList() << lit("x") << lit("y")));
  }

  {
    QJsonObject props;
    props[lit("group")] = prop(lit("array"), lit("3-element [x,y,z] workgroup index."));
    props[lit("thread")] = prop(lit("array"), lit("3-element [x,y,z] thread index within the "
                                                  "workgroup."));
    tools.append(toolDef(
        lit("debug_thread"),
        lit("Debug the compute shader for one thread at the current dispatch, running the trace to "
            "completion. Returns the input variables (thread/group ids), a bounded per-step trace "
            "and the final variable state. Requires the capture/replay to support shader debugging."),
        props, QStringList() << lit("group") << lit("thread")));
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

  // shader edit & replace (mutating, replay-only, reversible)
  {
    QJsonObject props;
    props[lit("stage")] = prop(lit("string"), lit("Pipeline stage of the bound shader to replace "
                                                  "(vertex|hull|domain|geometry|pixel|compute)."));
    props[lit("source")] = prop(lit("string"), lit("The full replacement shader source. Must be "
                                                   "self-contained - resolve #includes yourself; "
                                                   "the replay compiler has no filesystem."));
    props[lit("encoding")] = prop(lit("string"), lit("Source encoding: glsl|hlsl|spirv|spirv-asm|"
                                                     "slang. Defaults to the shader's original "
                                                     "source encoding (see availableEncodings in "
                                                     "the result)."));
    props[lit("entryPoint")] =
        prop(lit("string"), lit("Entry point name. Defaults to the original."));
    tools.append(toolDef(
        lit("replace_shader"),
        lit("Compile 'source' and replace the shader bound at 'stage' in the live replay, then "
            "re-replay the current event so subsequent reads (post-VS, debug, pixel/depth) reflect "
            "the edit - no recapture. Replay-only: the .rdc file is not modified, and the change is "
            "reversible with revert_shader. On a compile failure nothing is replaced and the errors "
            "are returned. Gated behind the MCP_Server_AllowShaderEdit setting."),
        props, QStringList() << lit("stage") << lit("source")));
  }

  {
    QJsonObject props;
    props[lit("resourceId")] = prop(lit("string"), lit("Revert only this shader (its original "
                                                       "resource id, as returned by replace_shader "
                                                       "or list_shader_replacements). Omit to "
                                                       "revert all active replacements."));
    tools.append(toolDef(
        lit("revert_shader"),
        lit("Undo shader replacements from replace_shader, restoring the captured shader(s) and "
            "re-replaying the current event. Reverts all unless 'resourceId' is given."),
        props));
  }

  tools.append(toolDef(lit("list_shader_replacements"),
                       lit("List the shader replacements currently active in the replay (each with "
                           "the original resource id/name and the built replacement id)."),
                       QJsonObject()));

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
  else if(name == lit("get_event_details"))
    payload = tool_get_event_details(m_Ctx, this, args, isError);
  else if(name == lit("search_actions"))
    payload = tool_search_actions(m_Ctx, this, args, isError);
  else if(name == lit("get_resource_usage"))
    payload = tool_get_resource_usage(m_Ctx, this, args, isError);
  else if(name == lit("diff_pipeline_state"))
    payload = tool_diff_pipeline_state(m_Ctx, this, args, isError);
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
  else if(name == lit("get_buffer_data"))
    payload = tool_get_buffer_data(m_Ctx, this, args, isError);
  else if(name == lit("pick_pixel"))
    payload = tool_pick_pixel(m_Ctx, this, args, isError);
  else if(name == lit("get_texture_minmax"))
    payload = tool_get_texture_minmax(m_Ctx, this, args, isError);
  else if(name == lit("get_constant_buffer_contents"))
    payload = tool_get_constant_buffer_contents(m_Ctx, this, args, isError);
  else if(name == lit("read_texture_region"))
    payload = tool_read_texture_region(m_Ctx, this, args, isError);
  else if(name == lit("get_texture_histogram"))
    payload = tool_get_texture_histogram(m_Ctx, this, args, isError);
  else if(name == lit("get_pixel_history"))
    payload = tool_get_pixel_history(m_Ctx, this, args, isError);
  else if(name == lit("decode_buffer"))
    payload = tool_decode_buffer(m_Ctx, this, args, isError);
  else if(name == lit("get_postvs_data"))
    payload = tool_get_postvs_data(m_Ctx, this, args, isError);
  else if(name == lit("get_postvs_outputs"))
    payload = tool_get_postvs_outputs(m_Ctx, this, args, isError);
  else if(name == lit("get_texture_data"))
    payload = tool_get_texture_data(m_Ctx, this, args, isError);
  else if(name == lit("get_texture_stats"))
    payload = tool_get_texture_stats(m_Ctx, this, args, isError);
  else if(name == lit("save_texture"))
    payload = tool_save_texture(m_Ctx, this, args, isError);
  else if(name == lit("export_pipeline_state"))
    payload = tool_export_pipeline_state(m_Ctx, this, args, isError);
  else if(name == lit("export_event_tree"))
    payload = tool_export_event_tree(m_Ctx, this, args, isError);
  else if(name == lit("export_frame_report"))
    payload = tool_export_frame_report(m_Ctx, this, args, isError);
  else if(name == lit("list_counters"))
    payload = tool_list_counters(m_Ctx, this, isError);
  else if(name == lit("sample_counters"))
    payload = tool_sample_counters(m_Ctx, this, args, isError);
  else if(name == lit("search_buffer"))
    payload = tool_search_buffer(m_Ctx, this, args, isError);
  else if(name == lit("decode_structured_buffer"))
    payload = tool_decode_structured_buffer(m_Ctx, this, args, isError);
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
  else if(name == lit("get_shader_source"))
    payload = tool_get_shader_source(m_Ctx, this, args, isError);
  else if(name == lit("debug_vertex"))
    payload = tool_debug_vertex(m_Ctx, this, args, isError);
  else if(name == lit("debug_pixel"))
    payload = tool_debug_pixel(m_Ctx, this, args, isError);
  else if(name == lit("debug_thread"))
    payload = tool_debug_thread(m_Ctx, this, args, isError);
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
  else if(name == lit("replace_shader"))
    payload = tool_replace_shader(this, m_Ctx, args, isError);
  else if(name == lit("revert_shader"))
    payload = tool_revert_shader(this, m_Ctx, args, isError);
  else if(name == lit("list_shader_replacements"))
    payload = tool_list_shader_replacements(this, m_Ctx, isError);
  else
    return false;

  return true;
}
