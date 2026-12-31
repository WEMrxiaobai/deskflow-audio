// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
#pragma once

#include <QFile>
#include <QStringList>
#include <QTemporaryDir>
#include <QThreadPool>
#include <chrono>
#include <functional>
#include <memory>
#include <string>

class IEventQueue;
class EventQueueTimer;

namespace deskflow {
class IStream;

// 每条连接独立限制在途数据。对端只能索取本连接已经公开的随机编号，不能指定源路径。
class ClipboardFiles
{
public:
  static std::string manifest(const std::string &wire);
  static std::string wrap(const std::string &offer);
  static bool safeName(const QString &name);
  static std::string offer(const QStringList &paths, std::shared_ptr<QTemporaryDir> dir = {});
  static QStringList localPaths(const std::string &offer, std::shared_ptr<QTemporaryDir> &dir);
  using Clock = std::chrono::steady_clock;
  using Ready = std::function<void(const std::string &, uint32_t)>;
  ~ClipboardFiles();
  void attach(IEventQueue *events, IStream *stream, Ready ready, std::function<void()> retry);
  void advertise(const std::string &offer);
  bool begin(IStream *stream, const std::string &offer, uint32_t sequence);
  void receive();
  void expire(Clock::time_point now);
  void stopSending();
  void cancel();
  bool sending() const { return m_out != nullptr; }

private:
  struct Transfer
  {
    std::string token;
    QStringList paths;
    QList<qint64> sizes;
    int index = 0;
    std::shared_ptr<QTemporaryDir> dir;
    QList<qint64> modified;
    qint64 offset = 0;
    qint64 remainingBlocks = 0;
    unsigned pending = 0;
    Clock::time_point progress = Clock::now();
    uint32_t sequence = 0;
  };
  struct Result;
  void schedule(const std::shared_ptr<Transfer> &job, bool reading, std::string packet);
  void finish(Result &result);
  void fail(bool reading, bool notify = true);
  std::shared_ptr<Transfer> m_out;
  std::shared_ptr<Transfer> m_in;
  IEventQueue *m_events = nullptr;
  IStream *m_stream = nullptr;
  EventQueueTimer *m_timer = nullptr;
  Ready m_ready;
  std::function<void()> m_retry;
  QThreadPool m_io;
};
}
