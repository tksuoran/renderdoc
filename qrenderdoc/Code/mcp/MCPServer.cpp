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

#include "MCPServer.h"
#include "MCPTargetControl.h"
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QSemaphore>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>
#include <atomic>
#include <thread>
#include "Code/Interface/QRDInterface.h"
#include "Code/QRDUtils.h"

// the MCP protocol version we advertise if the client doesn't request one
static const char *DefaultProtocolVersion = "2025-06-18";

// maximum size of a single request body we'll accept (bodies larger than this are rejected)
static const int MaxRequestBody = 8 * 1024 * 1024;
// maximum size of the HTTP header block
static const int MaxHeaderBytes = 64 * 1024;

/////////////////////////////////////////////////////////////////////////////////////////////
// JSON-RPC envelope helpers

static QByteArray serialiseJson(const QJsonObject &obj)
{
  return QJsonDocument(obj).toJson(QJsonDocument::Compact);
}

static QByteArray jsonRpcResult(const QJsonValue &id, const QJsonValue &result)
{
  QJsonObject resp;
  resp[lit("jsonrpc")] = lit("2.0");
  resp[lit("id")] = id.isUndefined() ? QJsonValue(QJsonValue::Null) : id;
  resp[lit("result")] = result;
  return serialiseJson(resp);
}

static QByteArray jsonRpcError(const QJsonValue &id, int code, const QString &message)
{
  QJsonObject err;
  err[lit("code")] = code;
  err[lit("message")] = message;
  QJsonObject resp;
  resp[lit("jsonrpc")] = lit("2.0");
  resp[lit("id")] = id.isUndefined() ? QJsonValue(QJsonValue::Null) : id;
  resp[lit("error")] = err;
  return serialiseJson(resp);
}

/////////////////////////////////////////////////////////////////////////////////////////////
// HTTP helpers

// case-insensitive lookup of an HTTP header value from the parsed header lines
static QString findHeader(const QList<QByteArray> &headerLines, const char *name)
{
  const QByteArray needle = QByteArray(name).toLower();
  for(const QByteArray &line : headerLines)
  {
    int colon = line.indexOf(':');
    if(colon < 0)
      continue;
    if(line.left(colon).trimmed().toLower() == needle)
      return QString::fromUtf8(line.mid(colon + 1).trimmed());
  }
  return QString();
}

static void writeHttpResponse(QTcpSocket *sock, int statusCode, const char *statusText,
                              const QByteArray &body, const char *contentType)
{
  QByteArray resp;
  resp += QByteArray("HTTP/1.1 ") + QByteArray::number(statusCode) + " " + statusText + "\r\n";
  resp += QByteArray("Content-Type: ") + contentType + "\r\n";
  resp += QByteArray("Content-Length: ") + QByteArray::number((qlonglong)body.size()) + "\r\n";
  resp += "Connection: close\r\n";
  resp += "\r\n";
  resp += body;

  sock->write(resp);
  sock->waitForBytesWritten(5000);
}

// Handles a single client connection to completion on its own dedicated thread (one per
// connection). This is required because MCP HTTP clients keep multiple connections open at once
// (e.g. a request channel plus a long-lived stream); a single-threaded accept loop would let one
// connection starve the others and stall the initialize handshake.
static void handleClientConnection(MCPServer *server, qintptr socketDescriptor)
{
  QTcpSocket sock;
  if(!sock.setSocketDescriptor(socketDescriptor, QAbstractSocket::ConnectedState))
    return;

  QByteArray buffer;

  // read until we have the full header block
  int headerEnd = -1;
  while(true)
  {
    headerEnd = buffer.indexOf("\r\n\r\n");
    if(headerEnd >= 0)
      break;

    if(buffer.size() > MaxHeaderBytes)
    {
      writeHttpResponse(&sock, 431, "Request Header Fields Too Large", QByteArray(), "text/plain");
      return;
    }

    if(sock.bytesAvailable() == 0 && !sock.waitForReadyRead(15000))
      return;
    buffer += sock.readAll();
  }

  const QByteArray headerBlock = buffer.left(headerEnd);
  QByteArray body = buffer.mid(headerEnd + 4);

  QList<QByteArray> lines = headerBlock.split('\n');
  for(QByteArray &l : lines)
    l = l.trimmed();

  if(lines.isEmpty())
    return;

  const QByteArray requestLine = lines.takeFirst();
  const QList<QByteArray> requestParts = requestLine.split(' ');
  const QByteArray method = requestParts.isEmpty() ? QByteArray() : requestParts[0].toUpper();

  // auth check
  if(server->authRequired())
  {
    QString authValue = findHeader(lines, "Authorization");
    QString token;
    if(authValue.startsWith(lit("Bearer "), Qt::CaseInsensitive))
      token = authValue.mid(7).trimmed();

    if(!server->checkAuth(token))
    {
      writeHttpResponse(&sock, 401, "Unauthorized", QByteArray("Unauthorized"), "text/plain");
      return;
    }
  }

  // a GET is used by the MCP Streamable HTTP transport to (optionally) open a server->client SSE
  // stream. We don't push server-initiated messages, so report that only POST is supported;
  // compliant clients fall back to plain request/response over POST.
  if(method != "POST")
  {
    writeHttpResponse(&sock, 405, "Method Not Allowed", QByteArray(), "text/plain");
    return;
  }

  // read the rest of the body according to Content-Length
  bool lengthOk = false;
  const int contentLength = findHeader(lines, "Content-Length").toInt(&lengthOk);

  if(lengthOk && contentLength > MaxRequestBody)
  {
    writeHttpResponse(&sock, 413, "Payload Too Large", QByteArray(), "text/plain");
    return;
  }

  if(lengthOk)
  {
    while(body.size() < contentLength)
    {
      if(sock.bytesAvailable() == 0 && !sock.waitForReadyRead(15000))
        break;
      body += sock.readAll();
    }
  }

  const QByteArray response = server->handleJsonRpc(body);

  if(response.isEmpty())
    writeHttpResponse(&sock, 202, "Accepted", QByteArray(), "text/plain");    // notification
  else
    writeHttpResponse(&sock, 200, "OK", response, "application/json");

  sock.disconnectFromHost();
  if(sock.state() != QAbstractSocket::UnconnectedState)
    sock.waitForDisconnected(1000);
}

/////////////////////////////////////////////////////////////////////////////////////////////
// MCPTcpServer - dispatches each incoming connection to its own thread

class MCPTcpServer : public QTcpServer
{
public:
  MCPServer *owner = NULL;

protected:
  void incomingConnection(qintptr socketDescriptor) override
  {
    // hand the accepted descriptor to a dedicated detached thread; that thread creates its own
    // QTcpSocket from the descriptor and closes it when done.
    std::thread(handleClientConnection, owner, socketDescriptor).detach();
  }
};

/////////////////////////////////////////////////////////////////////////////////////////////
// MCPServerThread - owns the QTcpServer and runs the accept loop on its own thread

class MCPServerThread : public QThread
{
public:
  MCPServerThread(MCPServer *server, int port) : m_Server(server), m_Port(port) {}

  void requestStop() { m_Running.store(false); }
  bool listening() const { return m_Listening.load(); }
  bool bindOk() const { return m_BindOk.load(); }

  // released once after the initial bind has been attempted
  QSemaphore bindAttempted;

protected:
  void run() override;

private:
  MCPServer *m_Server;
  int m_Port;
  std::atomic<bool> m_Running{true};
  std::atomic<bool> m_Listening{false};
  std::atomic<bool> m_BindOk{false};
};

void MCPServerThread::run()
{
  MCPTcpServer server;
  server.owner = m_Server;

  if(!server.listen(QHostAddress::LocalHost, (quint16)m_Port))
  {
    qWarning() << "MCP server: failed to listen on 127.0.0.1:" << m_Port << "-"
               << server.errorString();
    m_BindOk.store(false);
    bindAttempted.release();
    return;
  }

  m_Listening.store(true);
  m_BindOk.store(true);
  qInfo() << "MCP server: listening on 127.0.0.1:" << m_Port;
  bindAttempted.release();

  // waitForNewConnection drives incomingConnection(), which dispatches each connection to its own
  // thread, so this loop never blocks on request handling.
  while(m_Running.load())
    server.waitForNewConnection(200);

  server.close();
  m_Listening.store(false);
}

/////////////////////////////////////////////////////////////////////////////////////////////
// auth token loading

static QString loadAuthToken()
{
  const QString path = QDir::homePath() + lit("/.claude/renderdoc_mcp_token");

  QFile f(path);
  if(!f.open(QIODevice::ReadOnly | QIODevice::Text))
    return QString();

  QString token = QString::fromUtf8(f.readAll()).trimmed();
  return token;
}

static bool constantTimeEquals(const QByteArray &a, const QByteArray &b)
{
  if(a.size() != b.size())
    return false;

  unsigned char diff = 0;
  for(int i = 0; i < a.size(); i++)
    diff = (unsigned char)(diff | (unsigned char)(a[i] ^ b[i]));
  return diff == 0;
}

/////////////////////////////////////////////////////////////////////////////////////////////
// MCPServer

MCPServer::MCPServer(ICaptureContext &ctx, int port, QObject *parent)
    : QObject(parent), m_Ctx(ctx), m_Port(port)
{
  m_AuthToken = loadAuthToken();

  if(m_AuthToken.isEmpty())
    qInfo() << "MCP server: no bearer token found at ~/.claude/renderdoc_mcp_token - "
               "authentication disabled (localhost only)";
  else
    qInfo() << "MCP server: bearer-token authentication enabled";

  m_Target = new MCPTargetControl();
}

MCPServer::~MCPServer()
{
  stop();

  // disconnects any attached process and joins the pump thread
  delete m_Target;
  m_Target = NULL;
}

bool MCPServer::start()
{
  if(m_Thread)
    return true;

  m_Thread = new MCPServerThread(this, m_Port);
  m_Thread->start();

  // wait (briefly) for the initial bind attempt to complete so we can report failures
  if(!m_Thread->bindAttempted.tryAcquire(1, 3000))
    qWarning() << "MCP server: timed out waiting for the listener to start";

  if(!m_Thread->bindOk())
  {
    stop();
    return false;
  }

  return true;
}

void MCPServer::stop()
{
  if(!m_Thread)
    return;

  m_Thread->requestStop();

  // the accept loop wakes at least every 200ms; give it generous time, then fall back to a hard
  // stop so application shutdown can never hang on the listener.
  if(!m_Thread->wait(3000))
  {
    qWarning() << "MCP server: listener thread did not stop in time, terminating";
    m_Thread->terminate();
    m_Thread->wait();
  }

  delete m_Thread;
  m_Thread = NULL;
}

bool MCPServer::isListening() const
{
  return m_Thread && m_Thread->listening();
}

bool MCPServer::checkAuth(const QString &bearerToken) const
{
  if(m_AuthToken.isEmpty())
    return true;

  return constantTimeEquals(bearerToken.toUtf8(), m_AuthToken.toUtf8());
}

QByteArray MCPServer::handleJsonRpc(const QByteArray &body)
{
  QJsonParseError perr;
  QJsonDocument doc = QJsonDocument::fromJson(body, &perr);

  if(perr.error != QJsonParseError::NoError || !doc.isObject())
    return jsonRpcError(QJsonValue(), -32700, lit("Parse error"));

  const QJsonObject req = doc.object();
  const QJsonValue id = req.value(lit("id"));
  const QString method = req.value(lit("method")).toString();
  const bool isNotification = !req.contains(lit("id"));

  if(method.isEmpty())
    return jsonRpcError(id, -32600, lit("Invalid Request: missing method"));

  if(method == lit("initialize"))
    return handleInitialize(id, req.value(lit("params")).toObject());

  // notifications (e.g. notifications/initialized) expect no response
  if(method.startsWith(lit("notifications/")))
    return QByteArray();

  if(method == lit("ping"))
    return jsonRpcResult(id, QJsonObject());

  if(method == lit("tools/list"))
    return handleToolsList(id);

  if(method == lit("tools/call"))
  {
    const QJsonObject params = req.value(lit("params")).toObject();
    return handleToolsCall(id, params.value(lit("name")).toString(),
                           params.value(lit("arguments")).toObject());
  }

  if(isNotification)
    return QByteArray();

  return jsonRpcError(id, -32601, lit("Method not found: ") + method);
}

QByteArray MCPServer::handleInitialize(const QJsonValue &id, const QJsonObject &params)
{
  QString protocolVersion = params.value(lit("protocolVersion")).toString();
  if(protocolVersion.isEmpty())
    protocolVersion = QString::fromUtf8(DefaultProtocolVersion);

  QJsonObject toolsCap;
  toolsCap[lit("listChanged")] = false;

  QJsonObject caps;
  caps[lit("tools")] = toolsCap;

  QJsonObject serverInfo;
  serverInfo[lit("name")] = lit("renderdoc");
  serverInfo[lit("version")] = lit("1.0.0");

  QJsonObject result;
  result[lit("protocolVersion")] = protocolVersion;
  result[lit("capabilities")] = caps;
  result[lit("serverInfo")] = serverInfo;
  result[lit("instructions")] =
      lit("Inspect the graphics capture currently open in RenderDoc. Use list_captures and "
          "get_capture_info to see what is loaded, get_action_tree to browse draws/events, "
          "set_event to navigate, and the get_pipeline_state / list_* / get_shader / "
          "disassemble_shader tools to inspect the state at the current event.");

  return jsonRpcResult(id, result);
}

QByteArray MCPServer::handleToolsList(const QJsonValue &id)
{
  QJsonObject result;
  result[lit("tools")] = toolDefinitions();
  return jsonRpcResult(id, result);
}

QByteArray MCPServer::handleToolsCall(const QJsonValue &id, const QString &name,
                                      const QJsonObject &args)
{
  if(name.isEmpty())
    return jsonRpcError(id, -32602, lit("Missing tool name"));

  // serialise tool execution so a set_event in one request can't race state reads in another
  QMutexLocker lock(&m_ToolMutex);

  QJsonObject payload;
  bool isError = false;

  if(!callTool(name, args, payload, isError))
    return jsonRpcError(id, -32602, lit("Unknown tool: ") + name);

  const QByteArray text = QJsonDocument(payload).toJson(QJsonDocument::Compact);

  QJsonObject block;
  block[lit("type")] = lit("text");
  block[lit("text")] = QString::fromUtf8(text);

  QJsonArray content;
  content.append(block);

  QJsonObject result;
  result[lit("content")] = content;
  if(isError)
    result[lit("isError")] = true;

  return jsonRpcResult(id, result);
}
