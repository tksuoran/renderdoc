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

#include "MCPTargetControl.h"
#include <QDateTime>
#include <QElapsedTimer>
#include "Code/Interface/QRDInterface.h"

MCPTargetControl::~MCPTargetControl()
{
  disconnect();
}

bool MCPTargetControl::connect(uint32_t ident, const QString &clientName, QString &error)
{
  if(m_Thread.joinable())
  {
    // if a previous connection is still live, refuse; otherwise the pump thread has already exited
    // (e.g. the target process closed) so reap it before starting a new one
    bool stillConnected = false;
    {
      QMutexLocker lock(&m_Lock);
      stillConnected = m_Connected;
    }

    if(stillConnected)
    {
      error = QStringLiteral("Already attached; detach first.");
      return false;
    }

    m_Thread.join();
  }

  m_Ident = ident;
  m_ClientName = clientName;
  m_DisconnectRequested = false;
  m_ConnectError = QString();

  // Start each connection from a clean slate: a capture list or pending trigger left over from a
  // previous connect/detach cycle must not bleed into this one. Otherwise it inflates captureCount
  // and - worse - an old capture can be mistaken for a freshly triggered one (see triggerCapture).
  {
    QMutexLocker lock(&m_Lock);
    m_Captures.clear();
    m_PendingTriggerFrames = 0;
    m_APIPresenting = false;
    m_APISupported = false;
  }

  m_Thread = std::thread(&MCPTargetControl::pumpThreadEntry, this);

  // wait for the initial connect attempt to resolve so we can report success/failure synchronously
  if(!m_ConnectAttempted.tryAcquire(1, 15000))
  {
    error = QStringLiteral("Timed out establishing the target control connection.");
    disconnect();
    return false;
  }

  QMutexLocker lock(&m_Lock);
  if(!m_Connected)
  {
    error = m_ConnectError.isEmpty() ? QStringLiteral("Failed to connect to the injected target.")
                                     : m_ConnectError;
    lock.unlock();
    disconnect();
    return false;
  }

  return true;
}

void MCPTargetControl::disconnect()
{
  {
    QMutexLocker lock(&m_Lock);
    m_DisconnectRequested = true;
  }

  // the pump wakes from ReceiveMessage at least every poll interval, sees the request and exits
  if(m_Thread.joinable())
    m_Thread.join();
}

bool MCPTargetControl::isConnected() const
{
  QMutexLocker lock(&m_Lock);
  return m_Connected;
}

MCPTargetControl::Status MCPTargetControl::status() const
{
  QMutexLocker lock(&m_Lock);

  Status s;
  s.connected = m_Connected;
  s.pid = m_PID;
  s.target = m_Target;
  s.api = m_API;
  s.apiPresenting = m_APIPresenting;
  s.apiSupported = m_APISupported;
  s.captureCount = m_Captures.count();
  return s;
}

bool MCPTargetControl::triggerCapture(uint32_t numFrames, int timeoutMs, QList<Capture> &newCaptures,
                                      bool &timedOut, QString &error)
{
  timedOut = false;

  QMutexLocker lock(&m_Lock);

  if(!m_Connected)
  {
    error = QStringLiteral("Not attached to any process.");
    return false;
  }

  // A capture is "ours" only if it was created at or after we issue this trigger. That causal test
  // is what correctly separates the triggered capture from ones we must NOT return: on connect the
  // target streams its PRE-EXISTING captures to the client as NewCapture messages (each preceded by
  // a slow thumbnail read), so a stale capture can land in m_Captures while we wait here - but it
  // carries its original, older creation time. Capture creation time is a Unix timestamp in seconds
  // (RenderDoc's Timing::GetUnixTimestamp); capture and replay are co-located for a local capture,
  // so it is directly comparable to our own wall clock. (Matching by list position or frame number
  // instead races those re-sends and returns the wrong capture - the bug this fixes.)
  const quint64 triggerUnixSec = (quint64)(QDateTime::currentMSecsSinceEpoch() / 1000);

  m_PendingTriggerFrames = numFrames < 1 ? 1 : numFrames;

  QElapsedTimer timer;
  timer.start();

  // Only consider captures appended from here on (skipping pre-existing captures already received and
  // any earlier triggered capture still in the list), and among those only ones created no earlier
  // than our trigger - i.e. not a slow pre-existing re-send arriving mid-wait.
  int scanned = m_Captures.count();
  auto collectNew = [&]() {
    for(; scanned < m_Captures.count(); scanned++)
      if(m_Captures[scanned].timestamp >= triggerUnixSec)
        newCaptures.append(m_Captures[scanned]);
  };

  // block (releasing m_Lock) until our triggered capture arrives, the connection drops, or we time out
  while(m_Connected && newCaptures.isEmpty())
  {
    const qint64 remaining = (qint64)timeoutMs - timer.elapsed();
    if(remaining <= 0)
    {
      timedOut = true;
      break;
    }

    m_NewCaptureCond.wait(&m_Lock, (unsigned long)remaining);

    collectNew();
  }

  return true;
}

void MCPTargetControl::pumpThreadEntry()
{
  // host is empty for a target on the local machine (QString -> rdcstr converts implicitly)
  ITargetControl *conn = RENDERDOC_CreateTargetControl(rdcstr(), m_Ident, m_ClientName, true);

  if(!conn || !conn->Connected())
  {
    if(conn)
      conn->Shutdown();

    {
      QMutexLocker lock(&m_Lock);
      m_Connected = false;
      if(conn)
        m_ConnectError = QStringLiteral("The injected target rejected or closed the connection.");
      else
        m_ConnectError = QStringLiteral("Could not reach the injected target's control port.");
    }

    m_ConnectAttempted.release();
    return;
  }

  {
    QMutexLocker lock(&m_Lock);
    m_Connected = true;
    m_PID = conn->GetPID();
    m_Target = conn->GetTarget();
    m_API = conn->GetAPI();
  }

  m_ConnectAttempted.release();

  while(true)
  {
    uint32_t triggerFrames = 0;
    bool disconnectNow = false;
    {
      QMutexLocker lock(&m_Lock);
      if(m_PendingTriggerFrames > 0)
      {
        triggerFrames = m_PendingTriggerFrames;
        m_PendingTriggerFrames = 0;
      }
      disconnectNow = m_DisconnectRequested;
    }

    if(triggerFrames > 0)
      conn->TriggerCapture(triggerFrames);

    if(disconnectNow || !conn->Connected())
      break;

    // ReceiveMessage pumps the connection. It blocks only briefly, returning a No-op when nothing
    // is waiting, so this loop keeps checking the command flags above.
    TargetControlMessage msg = conn->ReceiveMessage(NULL);

    if(msg.type == TargetControlMessageType::RegisterAPI)
    {
      QMutexLocker lock(&m_Lock);
      m_API = msg.apiUse.name;
      m_APIPresenting = msg.apiUse.presenting;
      m_APISupported = msg.apiUse.supported;
    }
    else if(msg.type == TargetControlMessageType::NewCapture)
    {
      Capture cap;
      cap.captureId = msg.newCapture.captureId;
      cap.frameNumber = msg.newCapture.frameNumber;
      cap.timestamp = msg.newCapture.timestamp;
      cap.byteSize = msg.newCapture.byteSize;
      cap.path = msg.newCapture.path;
      cap.api = msg.newCapture.api.isEmpty() ? QString(conn->GetAPI()) : QString(msg.newCapture.api);
      cap.local = msg.newCapture.local;

      QMutexLocker lock(&m_Lock);
      m_Captures.append(cap);
      m_NewCaptureCond.wakeAll();
    }
  }

  conn->Shutdown();

  QMutexLocker lock(&m_Lock);
  m_Connected = false;
  // wake any trigger waiter so it doesn't block for its full timeout after a disconnect
  m_NewCaptureCond.wakeAll();
}
