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

#pragma once

#include <QByteArray>
#include <QMap>
#include <QMutex>
#include <QObject>
#include <QString>

struct ICaptureContext;
class MCPServerThread;
class MCPTargetControl;
class QJsonObject;
class QJsonArray;
class QJsonValue;

// MCPServer exposes the currently-open RenderDoc capture to AI tools over a localhost
// HTTP endpoint speaking the Model Context Protocol (JSON-RPC 2.0).
//
// Threading model:
//  - The QTcpServer accept/parse loop lives on a dedicated worker thread (MCPServerThread)
//    so listening never blocks the UI while a capture loads.
//  - The MCPServer QObject itself stays on the UI thread (it is created in main() and never
//    moved), so it can be used as the anchor for GUIInvoke marshalling onto the UI thread.
//  - Tool handlers (MCPTools.cpp) run on the worker thread and marshal into the UI thread via
//    GUIInvoke::blockcall(this, ...) to read CaptureContext cached data, and into the replay
//    thread via m_Ctx.Replay().BlockInvoke(...) for replay-controller queries.
class MCPServer : public QObject
{
  Q_OBJECT
public:
  MCPServer(ICaptureContext &ctx, int port, QObject *parent = NULL);
  ~MCPServer();

  // Starts the worker thread and binds 127.0.0.1:port. Returns true on a successful bind.
  bool start();
  // Stops listening and joins the worker thread. Safe to call multiple times.
  void stop();

  bool isListening() const;
  int port() const { return m_Port; }

  // The headless target-control connection used by the process attach / capture tools. Owned by
  // the server for its whole lifetime; not connected until an attach_to_process call succeeds.
  MCPTargetControl *targetControl() { return m_Target; }

  // Shader edit-and-replace bookkeeping: maps an original shader's id string to the built
  // replacement's id string for the live replay (set by replace_shader, cleared by revert_shader).
  // Replay-only and reversible; access is serialised with tool execution (m_ToolMutex).
  void trackShaderReplacement(const QString &fromId, const QString &toId)
  {
    m_ShaderReplacements[fromId] = toId;
  }
  void untrackShaderReplacement(const QString &fromId) { m_ShaderReplacements.remove(fromId); }
  QMap<QString, QString> shaderReplacements() const { return m_ShaderReplacements; }

  // Returns true if an Authorization header is required (a bearer token was loaded).
  bool authRequired() const { return !m_AuthToken.isEmpty(); }
  // Constant-time check of a presented bearer token against the configured one.
  bool checkAuth(const QString &bearerToken) const;

  // Parse a single JSON-RPC message body and return the serialized response. Returns an empty
  // array for notifications (which expect no response). Called on the worker thread.
  QByteArray handleJsonRpc(const QByteArray &body);

private:
  // JSON-RPC method handlers.
  QByteArray handleInitialize(const QJsonValue &id, const QJsonObject &params);
  QByteArray handleToolsList(const QJsonValue &id);
  QByteArray handleToolsCall(const QJsonValue &id, const QString &name, const QJsonObject &args);

  // Implemented in MCPTools.cpp.
  QJsonArray toolDefinitions();
  // Dispatch a tool by name. Returns false if the tool name is unknown. On a recognised tool,
  // fills 'payload' (a JSON object to embed in the MCP content) and sets 'isError' if the tool
  // could not complete (e.g. no capture loaded).
  bool callTool(const QString &name, const QJsonObject &args, QJsonObject &payload, bool &isError);

  ICaptureContext &m_Ctx;
  int m_Port;
  QString m_AuthToken;
  MCPServerThread *m_Thread = NULL;
  MCPTargetControl *m_Target = NULL;

  // Active shader replacements (original shader id string -> built replacement id string).
  QMap<QString, QString> m_ShaderReplacements;

  // Serialises tool execution so concurrent requests don't race the shared replay controller.
  QMutex m_ToolMutex;
};
