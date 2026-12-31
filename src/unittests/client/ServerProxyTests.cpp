/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Deskflow Developers
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "ServerProxyTests.h"

#include "base/Event.h"
#include "base/IEventQueue.h"
#include "client/Client.h"
#include "client/ServerProxy.h"
#include "deskflow/AppUtil.h"
#include "deskflow/ProtocolTypes.h"
#include "io/IStream.h"

#include <QTest>
#ifdef Q_OS_WIN
#include "platform/MSWindowsFileClipboard.h"
#include <QFileInfo>
#endif

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <deque>
#include <condition_variable>
#include <mutex>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace {

class TestAppUtil : public AppUtil
{
public:
  int run() override
  {
    return 0;
  }

  std::vector<std::string> getKeyboardLayoutList() override
  {
    return {"en"};
  }

  std::string getCurrentLanguageCode() override
  {
    return "en";
  }
};

class FakeStream : public deskflow::IStream
{
public:
  void push(const std::string &bytes)
  {
    m_chunks.push_back(bytes);
  }

  void close() override
  {
    m_chunks.clear();
    m_inputShutdown = true;
  }

  uint32_t read(void *buffer, uint32_t size) override
  {
    if (m_inputShutdown || m_chunks.empty() || size == 0) {
      return 0;
    }

    auto &front = m_chunks.front();
    const size_t bytesToRead = std::min(static_cast<size_t>(size), front.size());
    if (buffer != nullptr) {
      std::memcpy(buffer, front.data(), bytesToRead);
    }

    front.erase(0, bytesToRead);
    if (front.empty()) {
      m_chunks.pop_front();
    }
    return static_cast<uint32_t>(bytesToRead);
  }

  void write(const void *data, uint32_t size) override
  {
    outgoing.emplace_back(static_cast<const char *>(data), size);
  }

  std::deque<std::string> outgoing;

  void flush() override
  {
  }

  void shutdownInput() override
  {
    close();
  }

  void shutdownOutput() override
  {
  }

  void *getEventTarget() const override
  {
    return const_cast<FakeStream *>(this);
  }

  bool isReady() const override
  {
    return !m_inputShutdown && !m_chunks.empty();
  }

  uint32_t getSize() const override
  {
    size_t total = 0;
    for (const auto &chunk : m_chunks) {
      total += chunk.size();
    }
    return static_cast<uint32_t>(std::min<size_t>(total, UINT32_MAX));
  }

private:
  std::deque<std::string> m_chunks;
  bool m_inputShutdown = false;
};

class RecordingEventQueue : public IEventQueue
{
public:
  ~RecordingEventQueue() override
  {
    for (const auto &event : m_addedEvents) {
      Event::deleteData(event);
    }
  }

  int loop() override
  {
    return 0;
  }

  void adoptBuffer(IEventQueueBuffer *) override
  {
  }

  bool getEvent(Event &, double = -1.0) override
  {
    return false;
  }

  bool dispatchEvent(const Event &event) override
  {
    const auto handler = m_handlers.find(HandlerKey{event.getType(), event.getTarget()});
    if (handler == m_handlers.end()) {
      return false;
    }

    const auto callback = handler->second;
    callback(event);
    return true;
  }

  void addEvent(Event &&event) override
  {
    std::lock_guard lock(m_mutex);
    m_addedEvents.emplace_back(std::move(event));
    m_wakeup.notify_one();
  }

  bool dispatchNext()
  {
    std::unique_lock lock(m_mutex);
    if (!m_wakeup.wait_for(lock, std::chrono::seconds(5), [&] { return !m_addedEvents.empty(); })) {
      return false;
    }
    auto event = std::move(m_addedEvents.front());
    m_addedEvents.erase(m_addedEvents.begin());
    lock.unlock();
    const bool handled = dispatchEvent(event);
    Event::deleteData(event);
    return handled;
  }

  EventQueueTimer *newTimer(double, void *) override
  {
    return timer();
  }

  EventQueueTimer *newOneShotTimer(double, void *) override
  {
    return timer();
  }

  void deleteTimer(EventQueueTimer *) override
  {
  }

  void addHandler(EventTypes type, void *target, const EventHandler &handler) override
  {
    m_handlers[HandlerKey{type, target}] = handler;
  }

  void removeHandler(EventTypes type, void *target) override
  {
    m_handlers.erase(HandlerKey{type, target});
  }

  void removeHandlers(void *target) override
  {
    for (auto it = m_handlers.begin(); it != m_handlers.end();) {
      if (it->first.target == target) {
        it = m_handlers.erase(it);
      } else {
        ++it;
      }
    }
  }

  void waitForReady() const override
  {
  }

  void *getSystemTarget() override
  {
    return this;
  }

  EventQueueTimer *timer()
  {
    return reinterpret_cast<EventQueueTimer *>(&m_timerStorage);
  }

  const std::vector<Event> &addedEvents() const
  {
    return m_addedEvents;
  }

private:
  struct HandlerKey
  {
    EventTypes type;
    void *target;

    bool operator<(const HandlerKey &other) const
    {
      if (type != other.type) {
        return static_cast<uint32_t>(type) < static_cast<uint32_t>(other.type);
      }
      return std::less<void *>{}(target, other.target);
    }
  };

  std::mutex m_mutex;
  std::condition_variable m_wakeup;
  int m_timerStorage = 0;
  std::map<HandlerKey, EventHandler> m_handlers;
  std::vector<Event> m_addedEvents;
};

class TestServerProxy : public ServerProxy
{
public:
  using ServerProxy::ServerProxy;

  bool parseHandshakeMessageReturnsDisconnect(const uint8_t *code)
  {
    return parseHandshakeMessage(code) == ConnectionResult::Disconnect;
  }
};

Client *undereferenceableClient()
{
  // These paths must queue cleanup without calling through to Client.
  return reinterpret_cast<Client *>(0x1);
}

TestAppUtil &testAppUtil()
{
  static TestAppUtil util;
  return util;
}

const Client::DisconnectRequest *disconnectRequest(const RecordingEventQueue &events)
{
  if (events.addedEvents().size() != 1) {
    return nullptr;
  }
  return static_cast<const Client::DisconnectRequest *>(events.addedEvents().front().getDataObject());
}

} // namespace

void ServerProxyTests::initTestCase()
{
  (void)testAppUtil();
  m_log.setFilter(LogLevel::Level::Debug);
}

void ServerProxyTests::handleKeepAliveAlarm_timeout_queuesDisconnectRequest()
{
  RecordingEventQueue events;
  FakeStream stream;
  ServerProxy proxy(undereferenceableClient(), &stream, &events);

  QVERIFY(events.dispatchEvent(Event(EventTypes::Timer, events.timer())));

  QCOMPARE(events.addedEvents().size(), static_cast<size_t>(1));
  const auto &event = events.addedEvents().front();
  QVERIFY(event.getType() == EventTypes::ClientDisconnectRequested);
  QCOMPARE(event.getTarget(), stream.getEventTarget());

  const auto *request = disconnectRequest(events);
  QVERIFY(request != nullptr);
  QVERIFY(request->kind() == Client::DisconnectRequest::Kind::Disconnect);
  QCOMPARE(QString::fromUtf8(request->message()), QStringLiteral("server is not responding"));
}

void ServerProxyTests::handleData_incompleteMessage_queuesDisconnectRequest()
{
  RecordingEventQueue events;
  FakeStream stream;
  stream.push("DF");
  ServerProxy proxy(undereferenceableClient(), &stream, &events);

  QVERIFY(events.dispatchEvent(Event(EventTypes::StreamInputReady, stream.getEventTarget())));

  QCOMPARE(events.addedEvents().size(), static_cast<size_t>(1));
  const auto &event = events.addedEvents().front();
  QVERIFY(event.getType() == EventTypes::ClientDisconnectRequested);
  QCOMPARE(event.getTarget(), stream.getEventTarget());

  const auto *request = disconnectRequest(events);
  QVERIFY(request != nullptr);
  QVERIFY(request->kind() == Client::DisconnectRequest::Kind::Disconnect);
  QCOMPARE(QString::fromUtf8(request->message()), QStringLiteral("incomplete message from server"));
}

void ServerProxyTests::parseHandshakeMessage_protocolError_queuesRefusalRequest()
{
  RecordingEventQueue events;
  FakeStream stream;
  TestServerProxy proxy(undereferenceableClient(), &stream, &events);

  QVERIFY(proxy.parseHandshakeMessageReturnsDisconnect(reinterpret_cast<const uint8_t *>(kMsgEBad)));
  QCOMPARE(events.addedEvents().size(), static_cast<size_t>(1));
  const auto *request = disconnectRequest(events);
  QVERIFY(request != nullptr);
  QVERIFY(request->kind() == Client::DisconnectRequest::Kind::Refuse);
  QVERIFY(request->refusalReason() == deskflow::core::ConnectionRefusal::ProtocolError);
  QCOMPARE(QString::fromUtf8(request->message()), QStringLiteral("server reported a protocol error"));
}

#ifdef Q_OS_WIN
void ServerProxyTests::mouseBurstPreservesSamples()
{
  // 复用真实消息解析器，仅在注入系统前记录结果，避免测试移动本机鼠标。
  class MotionProxy : public ServerProxy
  {
  public:
    using ServerProxy::ServerProxy;
    ConnectionResult parseHandshakeMessage(const uint8_t *code) override { return parseMessage(code); }
    void forwardMotion(bool relative, int32_t x, int32_t y) override
    {
      if (relative) {
        relativeX += x;
        relativeY += y;
      } else {
        absolute.emplace_back(x, y);
      }
    }
    std::vector<QPoint> absolute;
    int relativeX = 0;
    int relativeY = 0;
  };
  RecordingEventQueue events;
  FakeStream stream;
  MotionProxy proxy(undereferenceableClient(), &stream, &events);
  for (int i = 1; i <= 16; ++i) {
    stream.push(std::string("DMMV") + char(0) + char(i) + char(0) + char(i + 1));
  }
  QVERIFY(events.dispatchEvent(Event(EventTypes::StreamInputReady, stream.getEventTarget())));
  QCOMPARE(proxy.absolute.size(), size_t{16});
  for (int i = 1; i <= 16; ++i) {
    QCOMPARE(proxy.absolute[i - 1], QPoint(i, i + 1));
  }
  for (int i = 1; i <= 128; ++i) {
    stream.push(std::string("DMRM") + char(0) + char(1) + char(255) + char(255));
  }
  QVERIFY(events.dispatchEvent(Event(EventTypes::StreamInputReady, stream.getEventTarget())));
  QCOMPARE(proxy.relativeX, 128);
  QCOMPARE(proxy.relativeY, -128);
}

void ServerProxyTests::fileClipboardRoundTrip()
{
  QTemporaryDir dir;
  QVERIFY(dir.isValid());
  const auto name = dir.filePath(QStringLiteral("测试 数据.bin"));
  const auto empty = dir.filePath(QStringLiteral("空.txt"));
  QFile file(name), zero(empty);
  QVERIFY(file.open(QIODevice::WriteOnly));
  const QByteArray bytes(4 * 1024 * 1024 + 7, '\0');
  QCOMPARE(file.write(bytes), bytes.size());
  file.close();
  QVERIFY(zero.open(QIODevice::WriteOnly));
  zero.close();

  MSWindowsFileClipboard files;
  const auto offer = files.pack({name, empty});
  QVERIFY(offer.starts_with("DFO1"));
  QVERIFY(offer.size() < 256);
  QVERIFY(offer.find(dir.path().toStdString()) == std::string::npos);
  using deskflow::ClipboardFiles;
  QCOMPARE(ClipboardFiles::manifest(ClipboardFiles::wrap(offer)), offer);
  RecordingEventQueue tx, rx;
  FakeStream a, b;
  std::string complete;
  uint32_t sequence = 0;
  ClipboardFiles sender, receiver;
  sender.attach(&tx, &a, {}, {});
  receiver.attach(&rx, &b, [&](const std::string &data, uint32_t seq) { complete = data; sequence = seq; }, {});
  sender.advertise(offer);
  QVERIFY(receiver.begin(&b, offer, 73));
  // 一次派发完整的在途窗口，验证磁盘工作线程的顺序和最后不足四块的尾批。
  int count = 0;
  while (count < 34) {
    const auto batch = b.outgoing.size();
    QCOMPARE(batch, static_cast<size_t>(std::min(4, 34 - count)));
    while (!b.outgoing.empty()) {
      QCOMPARE(b.outgoing.front().substr(0, 4), std::string("DFTR"));
      a.push(b.outgoing.front().substr(4));
      b.outgoing.pop_front();
      sender.receive();
    }
    for (size_t i = 0; i < batch; ++i) {
      QVERIFY(tx.dispatchNext());
      QCOMPARE(a.outgoing.size(), size_t{1});
      QVERIFY(a.outgoing.front().size() < 129 * 1024);
      b.push(a.outgoing.front().substr(4));
      a.outgoing.pop_front();
      receiver.receive();
    }
    for (size_t i = 0; i < batch; ++i) {
      QVERIFY(rx.dispatchNext());
      ++count;
      QCOMPARE(complete.empty(), count < 34);
    }
  }
  QCOMPARE(sequence, 73u);
  QCOMPARE(b.outgoing.size(), size_t{1});
  a.push(b.outgoing.front().substr(4));
  sender.receive();
  QVERIFY(!sender.sending());
  std::shared_ptr<QTemporaryDir> temp;
  const auto received = ClipboardFiles::localPaths(complete, temp);
  QCOMPARE(received.size(), 2);
  QFile copy(received.front());
  QVERIFY(copy.open(QIODevice::ReadOnly));
  QCOMPARE(copy.readAll(), bytes);
  QCOMPARE(QFileInfo(received.back()).size(), 0);
  QVERIFY(QFileInfo::exists(received.back()));

  QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
  QCOMPARE(file.write("abc", 3), 3);
  file.close();
  const auto inlineData = files.pack({name, empty});
  QVERIFY(inlineData.starts_with("DFF1"));
  QTemporaryDir output;
  QCOMPARE(files.unpack(inlineData, output).size(), 2);
  QVERIFY(files.pack({name, name}).empty());
}

void ServerProxyTests::fileClipboardRejectsInvalidEntries()
{
  using deskflow::ClipboardFiles;
  for (auto name : {"../a", "a\\b", "NUL.txt", "x:stream", "a.", "COM1", "a ", "C:/temp"}) {
    QVERIFY(!ClipboardFiles::safeName(QString::fromUtf8(name)));
  }
  QTemporaryDir dir;
  MSWindowsFileClipboard files;
  QVERIFY(files.unpack("DFF1invalid", dir).empty());
  FakeStream stream;
  RecordingEventQueue events;
  ClipboardFiles transfer;
  transfer.attach(&events, &stream, {}, {});
  QVERIFY(transfer.begin(&stream, "DFO1invalid", 4));
  QVERIFY(stream.outgoing.empty());
  QFile file(dir.filePath("example.bin"));
  QVERIFY(file.open(QIODevice::WriteOnly));
  file.close();
  const auto offer = ClipboardFiles::offer({file.fileName()});
  QVERIFY(transfer.begin(&stream, offer, 5));
  QCOMPARE(stream.outgoing.size(), size_t{1});
  transfer.advertise(offer);
  transfer.cancel();
  stream.push(stream.outgoing.front().substr(4));
  stream.outgoing.clear();
  transfer.receive();
  QVERIFY(stream.outgoing.empty());
}
void ServerProxyTests::fileClipboardTimeoutAndSourceChange()
{
  using deskflow::ClipboardFiles;
  QTemporaryDir dir;
  QFile file(dir.filePath("sample.bin"));
  QVERIFY(file.open(QIODevice::WriteOnly));
  QCOMPARE(file.write("1234", 4), 4);
  file.close();
  const auto offer = ClipboardFiles::offer({file.fileName()});
  RecordingEventQueue events;
  FakeStream a, b;
  int retries = 0;
  ClipboardFiles sender, receiver;
  sender.attach(&events, &a, {}, [&] { ++retries; });
  receiver.attach(&events, &b, {}, {});
  sender.advertise(offer);
  sender.expire(ClipboardFiles::Clock::now() + std::chrono::seconds(31));
  QVERIFY(!sender.sending());
  QCOMPARE(retries, 1);
  QCOMPARE(a.outgoing.size(), size_t{1});
  a.outgoing.clear();

  // 同长度的覆盖写也必须被识别，不能发送复制之后修改的内容。
  sender.advertise(offer);
  QVERIFY(receiver.begin(&b, offer, 1));
  QVERIFY(file.open(QIODevice::WriteOnly));
  QCOMPARE(file.write("abcd", 4), 4);
  QVERIFY(file.setFileTime(QDateTime::currentDateTime().addSecs(-60), QFileDevice::FileModificationTime));
  file.close();
  a.push(b.outgoing.front().substr(4));
  sender.receive();
  QVERIFY(events.dispatchNext());
  QCOMPARE(retries, 2);
  QVERIFY(!sender.sending());
  QCOMPARE(a.outgoing.size(), size_t{1});
  QCOMPARE(int(a.outgoing.front()[4]), 12);

  // 模拟关闭共享时已有磁盘回调在途，旧回调不得再向连接写数据。
  const auto next = ClipboardFiles::offer({file.fileName()});
  sender.advertise(next);
  b.outgoing.clear();
  a.outgoing.clear();
  QVERIFY(receiver.begin(&b, next, 2));
  a.push(b.outgoing.front().substr(4));
  sender.receive();
  sender.cancel();
  QVERIFY(a.outgoing.empty());
  QVERIFY(!sender.sending());
}

#endif

QTEST_MAIN(ServerProxyTests)
