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

#include <QList>
#include <QMutex>
#include <QSemaphore>
#include <QString>
#include <QWaitCondition>
#include <thread>

// MCPTargetControl owns a single, headless RenderDoc target-control connection to an application
// that has RenderDoc injected (see MCPServer's attach_to_process tool). It mirrors the connection
// pump that the LiveCapture window runs, but without any UI: a dedicated worker thread owns the
// ITargetControl and continuously pumps it (ReceiveMessage must be called regularly to keep the
// connection alive), while the MCP tool handlers drive it from the network worker threads.
//
// All ITargetControl access happens on the pump thread only. Cross-thread state (connection
// status, received captures) and commands (trigger a capture, disconnect) are exchanged under
// m_Lock; new captures are signalled via m_NewCaptureCond so trigger_capture can block for a
// result.
class MCPTargetControl
{
public:
  MCPTargetControl() = default;
  ~MCPTargetControl();

  // Connect to a target listening for control on the local machine at the given ident (returned
  // by RENDERDOC_InjectIntoProcess). Starts the pump thread and blocks until the initial connect
  // attempt resolves. Returns true on success; on failure 'error' explains why.
  bool connect(uint32_t ident, const QString &clientName, QString &error);

  // Request the pump thread to shut the connection down (leaving the target application running)
  // and join it. Safe to call when never connected or already disconnected.
  void disconnect();

  bool isConnected() const;

  // A capture produced by the target while attached.
  struct Capture
  {
    uint32_t captureId = 0;
    uint32_t frameNumber = 0;
    quint64 timestamp = 0;
    quint64 byteSize = 0;
    QString path;
    QString api;
    bool local = true;
  };

  // A snapshot of the connection's current state.
  struct Status
  {
    bool connected = false;
    uint32_t pid = 0;
    QString target;
    QString api;
    bool apiPresenting = false;
    bool apiSupported = false;
    int captureCount = 0;
  };

  Status status() const;

  // Trigger a capture of numFrames on the target, then block up to timeoutMs for the resulting
  // capture(s) to arrive. Returns false (with 'error' set) only if not connected; an empty
  // 'newCaptures' with timedOut==true means the trigger was sent but no capture arrived in time
  // (e.g. the target never presented a frame).
  bool triggerCapture(uint32_t numFrames, int timeoutMs, QList<Capture> &newCaptures, bool &timedOut,
                      QString &error);

private:
  void pumpThreadEntry();

  std::thread m_Thread;

  // identifies the target; only read by the pump thread after connect() sets them
  uint32_t m_Ident = 0;
  QString m_ClientName;

  // released once after the initial connect attempt has resolved, so connect() can report the result
  QSemaphore m_ConnectAttempted;

  mutable QMutex m_Lock;
  QWaitCondition m_NewCaptureCond;

  // all of the following are guarded by m_Lock
  bool m_Connected = false;
  QString m_ConnectError;
  uint32_t m_PID = 0;
  QString m_Target;
  QString m_API;
  bool m_APIPresenting = false;
  bool m_APISupported = false;
  QList<Capture> m_Captures;

  // commands from tool threads to the pump thread
  uint32_t m_PendingTriggerFrames = 0;
  bool m_DisconnectRequested = false;
};
