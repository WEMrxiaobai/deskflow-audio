// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
#include "deskflow/ClipboardFiles.h"
#include "deskflow/ProtocolTypes.h"
#include "deskflow/Clipboard.h"
#include "deskflow/ProtocolUtil.h"
#include "base/Log.h"
#include "base/IEventQueue.h"
#include <QDateTime>
#include <QDir>
#include <algorithm>
#include <QFileInfo>
#include <QRegularExpression>
#include <QStorageInfo>
#include <QUuid>
#include <QtEndian>

namespace deskflow {
namespace {
// 仅由核心事件线程访问。切换剪贴板时替换来源，正在发送的连接单独持有目录。
struct Source
{
  std::string manifest;
  QStringList paths;
  QList<qint64> sizes;
  QList<qint64> modified;
  std::shared_ptr<QTemporaryDir> dir;
};
Source source;
constexpr int block = 128 * 1024;
constexpr size_t tokenSize = 20;
enum : uint8_t { Request = 10, Data, Abort, Done };
constexpr unsigned window = 4;

qint64 blocks(qint64 length)
{
  // 空文件也占一帧，保证接收端创建文件。
  return length == 0 ? 1 : 1 + (length - 1) / block;
}

void send(IStream *stream, uint8_t type, const std::string &payload)
{
  ProtocolUtil::writef(stream, kMsgDFileTransfer, type, &payload);
}
}

std::string ClipboardFiles::manifest(const std::string &wire)
{
  // 文件清单必须是唯一格式；普通文本和内联文件无需反序列化或复制。
  if (wire.size() < 16 || wire.compare(12, 4, "DFO1") != 0 ||
      qFromBigEndian<quint32>(wire.data()) != 1 ||
      qFromBigEndian<quint32>(wire.data() + 4) != static_cast<quint32>(IClipboard::Format::Files) ||
      qFromBigEndian<quint32>(wire.data() + 8) != wire.size() - 12) {
    return {};
  }
  return wire.substr(12);
}

std::string ClipboardFiles::wrap(const std::string &offer)
{
  Clipboard clipboard;
  clipboard.open(0);
  clipboard.empty();
  clipboard.add(IClipboard::Format::Files, offer);
  clipboard.close();
  return clipboard.marshall();
}

bool ClipboardFiles::safeName(const QString &name)
{
  static const QRegularExpression forbidden(
      QStringLiteral(R"([<>:"/\\|?*\x00-\x1f]|[. ]$|^(CON|PRN|AUX|NUL|CONIN\$|CONOUT\$|COM[0-9¹²³]|LPT[0-9¹²³]) *(?:\.|$))"),
      QRegularExpression::CaseInsensitiveOption
  );
  return !name.isEmpty() && name.size() <= 255 && !forbidden.match(name).hasMatch();
}

std::string ClipboardFiles::offer(const QStringList &paths, std::shared_ptr<QTemporaryDir> dir)
{
  Source next;
  next.manifest = "DFO1" + QUuid::createUuid().toRfc4122().toStdString();
  next.dir = std::move(dir);
  if (paths.isEmpty() || paths.size() > 128) {
    return {};
  }
  for (const auto &path : paths) {
    QFileInfo info(path);
    if (!info.isFile() || info.isSymLink() || !safeName(info.fileName())) {
      return {};
    }
    const auto bytes = info.fileName().toUtf8();
    const auto length = qToBigEndian<quint32>(bytes.size());
    const auto size = qToBigEndian<quint64>(info.size());
    next.manifest.append(reinterpret_cast<const char *>(&length), 4);
    next.manifest.append(reinterpret_cast<const char *>(&size), 8);
    next.manifest.append(bytes.constData(), bytes.size());
    next.paths.append(path);
    next.sizes.append(info.size());
    next.modified.append(info.lastModified().toMSecsSinceEpoch());
  }
  source = std::move(next);
  return source.manifest;
}

QStringList ClipboardFiles::localPaths(const std::string &offer, std::shared_ptr<QTemporaryDir> &dir)
{
  if (offer != source.manifest || !source.dir) {
    return {};
  }
  dir = source.dir;
  return source.paths;
}

void ClipboardFiles::advertise(const std::string &offer)
{
  m_out.reset();
  if (!offer.empty() && source.manifest == offer) {
    m_out = std::make_shared<Transfer>();
    m_out->token = offer.substr(0, tokenSize);
    m_out->paths = source.paths;
    m_out->sizes = source.sizes;
    m_out->dir = source.dir;
    m_out->modified = source.modified;
    for (const auto size : m_out->sizes) {
      m_out->remainingBlocks += blocks(size);
    }
  }
}

void ClipboardFiles::cancel()
{
  m_in.reset();
  m_out.reset();
  m_io.clear();
}

bool ClipboardFiles::begin(IStream *stream, const std::string &offer, uint32_t sequence)
{
  m_in.reset();
  if (!offer.starts_with("DFO1")) {
    return false;
  }
  const auto reject = [&] {
    // 清单无法接收时立即告知来源端，下一次切入可以重新尝试，不必等待超时。
    if (offer.size() >= tokenSize) {
      send(stream, Abort, offer.substr(0, tokenSize));
    }
    LOG_WARN("file clipboard rejected: check free space, file names and temporary directory");
    return true;
  };
  // 先验证整份清单，预留磁盘空间。无效清单只丢弃，绝不作为本地文件路径处理。
  auto next = std::make_shared<Transfer>();
  next->dir = std::make_shared<QTemporaryDir>(QDir::tempPath() + "/deskflow-XXXXXX");
  if (!next->dir->isValid()) {
    return reject();
  }
  auto free = QStorageInfo(next->dir->path()).bytesAvailable() - 64 * 1024 * 1024;
  size_t pos = tokenSize;
  while (pos < offer.size()) {
    if (offer.size() - pos < 12 || next->paths.size() >= 128) {
      return reject();
    }
    const auto len = qFromBigEndian<quint32>(offer.data() + pos);
    const auto size = qFromBigEndian<qint64>(offer.data() + pos + 4);
    pos += 12;
    if (len > 1020 || len > offer.size() - pos || size < 0 || size > free) {
      LOG_WARN("file clipboard manifest invalid or insufficient disk space");
      return reject();
    }
    const auto name = QString::fromUtf8(offer.data() + pos, len);
    const auto path = QDir::toNativeSeparators(next->dir->filePath(name));
    if (!safeName(name) || name.toUtf8() != QByteArrayView(offer.data() + pos, len) ||
        next->paths.contains(path, Qt::CaseInsensitive)) {
      return reject();
    }
    next->paths.append(path);
    next->sizes.append(size);
    next->remainingBlocks += blocks(size);
    free -= size;
    pos += len;
  }
  if (next->paths.isEmpty()) {
    return reject();
  }
  LOG_INFO("receiving clipboard files: %d", static_cast<int>(next->paths.size()));
  next->sequence = sequence;
  next->token = offer.substr(0, tokenSize);
  m_in = std::move(next);
  // 窗口最多占用四个块，最后一批不多发请求，避免越过文件末尾。
  for (int i = 0; i < std::min<qint64>(window, m_in->remainingBlocks); ++i) {
    send(stream, Request, m_in->token);
  }
  return true;
}


struct ClipboardFiles::Result : EventData
{
  std::weak_ptr<Transfer> job;
  bool reading = false;
  bool ok = false;
  std::string packet;
};

void ClipboardFiles::attach(IEventQueue *events, IStream *stream, Ready ready, std::function<void()> retry)
{
  m_events = events;
  m_stream = stream;
  m_ready = std::move(ready);
  m_retry = std::move(retry);
  // 每条连接按顺序读写，不让磁盘线程碰网络或剪贴板，避免分块乱序和跨线程调用。
  m_io.setMaxThreadCount(1);
  m_events->addHandler(EventTypes::ClipboardFileReady, this, [this](const Event &event) {
    finish(*static_cast<Result *>(event.getDataObject()));
  });
  m_timer = events->newTimer(1.0, this);
  events->addHandler(EventTypes::Timer, this, [this](const Event &) { expire(Clock::now()); });
}

ClipboardFiles::~ClipboardFiles()
{
  cancel();
  if (m_events) {
    m_events->removeHandler(EventTypes::Timer, this);
    m_events->removeHandler(EventTypes::ClipboardFileReady, this);
    m_events->deleteTimer(m_timer);
    m_io.waitForDone();
  }
}

void ClipboardFiles::fail(bool reading, bool notify)
{
  auto &job = reading ? m_out : m_in;
  if (!job) {
    return;
  }
  const auto token = job->token;
  job.reset();
  if (notify) {
    send(m_stream, Abort, token);
  }
  LOG_WARN("file clipboard transfer interrupted; copy again or re-enter the destination");
  if (reading && m_retry) {
    m_retry();
  }
}

void ClipboardFiles::stopSending()
{
  if (m_out) {
    send(m_stream, Abort, m_out->token);
    m_out.reset();
  }
}

void ClipboardFiles::expire(Clock::time_point now)
{
  // 只计算无进展时间，不限制大文件的总传输时长。
  if (m_out && now - m_out->progress >= std::chrono::seconds(30)) {
    fail(true);
  }
  if (m_in && now - m_in->progress >= std::chrono::seconds(30)) {
    fail(false);
  }
}

void ClipboardFiles::receive()
{
  uint8_t type = 0;
  std::string packet;
  if (!ProtocolUtil::readf(m_stream, kMsgDFileTransfer + 4, &type, &packet) || packet.size() < tokenSize) {
    return;
  }
  const auto token = packet.substr(0, tokenSize);
  if (m_out && m_out->token == token) {
    if (type == Abort) {
      fail(true, false);
    } else if (type == Done && !m_out->remainingBlocks && !m_out->pending) {
      m_out.reset();
    } else if (type == Request && packet.size() == tokenSize) {
      schedule(m_out, true, std::move(packet));
    }
  } else if (m_in && token == m_in->token) {
    if (type == Data) {
      schedule(m_in, false, std::move(packet));
    } else {
      fail(false, type != Abort);
    }
  }
}

void ClipboardFiles::schedule(const std::shared_ptr<Transfer> &job, bool reading, std::string packet)
{
  if (job->pending >= window || !job->remainingBlocks) {
    fail(reading);
    return;
  }
  const auto index = job->index;
  const auto path = job->paths[index];
  const auto size = job->sizes[index];
  const auto offset = job->offset;
  const auto length = std::min<qint64>(block, size - offset);
  const auto modified = reading ? job->modified[index] : 0;
  if (!reading && packet.size() != tokenSize + length) {
    fail(false);
    return;
  }
  ++job->pending;
  --job->remainingBlocks;
  job->offset += length;
  if (job->offset == size) {
    ++job->index;
    job->offset = 0;
  }

  // 取消时只允许已开始的一块结束。排队工作只持弱引用，完成消息不得复活旧任务。
  m_io.start([this, weak = std::weak_ptr<Transfer>(job), reading, path, offset, length, size, modified,
              packet = std::move(packet)]() mutable {
    const auto live = weak.lock();
    if (!live) {
      return;
    }
    auto result = std::make_unique<Result>();
    result->job = weak;
    result->reading = reading;
    QFile file(path);
    if (reading) {
      const auto unchanged = [&] {
        const QFileInfo info(path);
        return info.isFile() && !info.isSymLink() && info.size() == size &&
               info.lastModified().toMSecsSinceEpoch() == modified;
      };
      if (unchanged() && file.open(QIODevice::ReadOnly) && file.seek(offset)) {
        const auto bytes = file.read(length);
        result->ok = bytes.size() == length && file.error() == QFileDevice::NoError && unchanged();
        result->packet = packet + bytes.toStdString();
      }
    } else {
      const auto mode = offset ? QIODevice::WriteOnly | QIODevice::Append | QIODevice::ExistingOnly
                               : QIODevice::WriteOnly | QIODevice::NewOnly;
      result->ok = !QFileInfo(path).isSymLink() && file.open(mode) && file.size() == offset &&
                   file.write(packet.data() + tokenSize, length) == length && file.flush();
    }
    file.close();
    m_events->addEvent(Event(EventTypes::ClipboardFileReady, this, result.release()));
  });
}

void ClipboardFiles::finish(Result &result)
{
  auto &job = result.reading ? m_out : m_in;
  if (!job || result.job.lock() != job) {
    return;
  }
  if (!result.ok) {
    fail(result.reading);
    return;
  }
  --job->pending;
  job->progress = Clock::now();
  if (result.reading) {
    send(m_stream, Data, result.packet);
    return;
  }
  if (!job->remainingBlocks && !job->pending) {
    // 所有写入均已确认，再交付本地路径。中继重新签发编号，不传源设备路径。
    const auto ready = offer(job->paths, job->dir);
    if (ready.empty()) {
      fail(false);
      return;
    }
    const auto sequence = job->sequence;
    send(m_stream, Done, job->token);
    m_in.reset();
    LOG_INFO("file clipboard transfer complete");
    m_ready(ready, sequence);
  } else if (job->remainingBlocks + job->pending >= window) {
    send(m_stream, Request, job->token);
  }
}
}
