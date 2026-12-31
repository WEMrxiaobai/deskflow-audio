// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
#include "platform/MSWindowsFileClipboard.h"

#include "base/Log.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>
#include <QtEndian>
#include <Shlobj.h>
#include <shellapi.h>
#include "deskflow/ClipboardFiles.h"
#include <algorithm>

namespace {
constexpr unsigned maxFiles = 128;
constexpr size_t envelope = 12; // IClipboard 格式数、格式编号及内容长度

using deskflow::ClipboardFiles;

void appendSize(std::string &out, quint32 length)
{
  const auto value = qToBigEndian(length);
  out.append(reinterpret_cast<const char *>(&value), sizeof(value));
}
} // namespace

void MSWindowsFileClipboard::setLimitKiB(size_t limit)
{
  // 不超过服务端限制，且限制内存剪贴板的单次工作量，避免大传输长期阻塞键鼠通道。
  m_limit = std::min<size_t>(limit, 64 * 1024) * 1024;
}

std::string MSWindowsFileClipboard::pack(const QStringList &paths) const
{
  if (paths.isEmpty() || paths.size() > maxFiles) {
    return {};
  }
  size_t total = envelope + 4;
  QSet<QString> seen;
  for (const auto &path : paths) {
    const auto native = QDir::toNativeSeparators(path);
    const auto name = QFileInfo(path).fileName();
    const auto encoded = name.toUtf8();
    // 只读取本地固定磁盘普通文件。拒绝 UNC、重解析点、目录及离线占位文件。
    if (native.size() < 4 || native[1] != ':' || native[2] != '\\' || native.indexOf(':', 2) >= 0 ||
        GetDriveTypeW(native.left(3).toStdWString().c_str()) != DRIVE_FIXED ||
        !ClipboardFiles::safeName(name) || seen.contains(name.toCaseFolded())) {
      return {};
    }
    seen.insert(name.toCaseFolded());
    const auto attrs = GetFileAttributesW(native.toStdWString().c_str());
    if (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE)) {
      return {};
    }
    const auto size = QFileInfo(path).size();
    if (size < 0) {
      return {};
    }
    total += 8 + encoded.size() + size;
  }
  // 混合选择时先检查全部路径，再决定整批走普通剪贴板或按需分块传输。
  if (total > std::min<size_t>(m_limit, 1024 * 1024)) {
    return m_limit ? ClipboardFiles::offer(paths) : std::string{};
  }
  std::string out("DFF1");
  for (const auto &path : paths) {
    const auto encoded = QFileInfo(path).fileName().toUtf8();
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
      return {};
    }
    const auto length = file.size();
    if (length < 0 || length > qint64(m_limit) || envelope + out.size() + 8 + encoded.size() + length > m_limit) {
      return {};
    }
    appendSize(out, encoded.size());
    appendSize(out, length);
    out.append(encoded.constData(), encoded.size());
    const auto start = out.size();
    out.resize(start + length);
    if (file.read(out.data() + start, length) != length || file.size() != length) {
      return {};
    }
  }
  return out;
}

QStringList MSWindowsFileClipboard::unpack(const std::string &data, const QTemporaryDir &directory) const
{
  if (!directory.isValid() || !data.starts_with("DFF1") || data.size() + envelope > m_limit) {
    return {};
  }
  QStringList paths;
  size_t pos = 4;
  while (pos < data.size()) {
    // 每项按实际剩余字节校验，不能按对端声明的长度直接分配内存。
    if (paths.size() >= maxFiles || data.size() - pos < 8) {
      return {};
    }
    const auto n = qFromBigEndian<quint32>(data.data() + pos);
    const auto size = qFromBigEndian<quint32>(data.data() + pos + 4);
    pos += 8;
    if (!n || n > 1020 || n > data.size() - pos || size > data.size() - pos - n) {
      return {};
    }
    const auto name = QString::fromUtf8(data.data() + pos, n);
    if (!ClipboardFiles::safeName(name) || name.toUtf8() != QByteArrayView(data.data() + pos, n)) {
      return {};
    }
    pos += n;
    QFile file(directory.filePath(name));
    if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly) || file.write(data.data() + pos, size) != size ||
        !file.flush()) {
      return {};
    }
    paths.append(QDir::toNativeSeparators(file.fileName()));
    pos += size;
  }
  return paths;
}

bool MSWindowsFileClipboard::capture(MSWindowsClipboard &source, IClipboard *dst) const
{
  if (!source.open(0)) {
    return false;
  }
  // 只在持有系统剪贴板时提取路径，文件读取必须放到 CloseClipboard 之后。
  const auto sequence = GetClipboardSequenceNumber();
  const auto drop = static_cast<HDROP>(GetClipboardData(CF_HDROP));
  const UINT count = drop ? DragQueryFileW(drop, 0xffffffff, nullptr, 0) : 0;
  QStringList paths;
  if (count <= maxFiles) {
    for (UINT i = 0; i < count; ++i) {
      std::wstring path(DragQueryFileW(drop, i, nullptr, 0) + 1, L'\0');
      const auto length = DragQueryFileW(drop, i, path.data(), static_cast<UINT>(path.size()));
      paths.append(QString::fromWCharArray(path.data(), length));
    }
  }
  source.close();
  auto data = pack(paths);
  if (data.empty() || sequence != GetClipboardSequenceNumber() || !dst->open(sequence)) {
    LOG_WARN("file clipboard skipped: unsupported, changed or exceeds clipboard limit");
    return false;
  }
  dst->empty();
  dst->add(IClipboard::Format::Files, data);
  dst->close();
  return true;
}

bool MSWindowsFileClipboard::publish(HWND window, const std::string &data)
{
  std::shared_ptr<QTemporaryDir> dir;
  QStringList paths;
  if (data.starts_with("DFO1")) {
    paths = ClipboardFiles::localPaths(data, dir);
  } else {
    dir = std::make_shared<QTemporaryDir>(QDir::tempPath() + "/deskflow-XXXXXX");
    paths = unpack(data, *dir);
  }
  if (paths.isEmpty()) {
    LOG_WARN("invalid file clipboard or temporary file write failed");
    return false;
  }
  // CF_HDROP 使用双零结尾的 UTF-16 路径列表。全部写入成功后才替换系统剪贴板。
  auto list = paths.join(QChar(0)).toStdWString();
  list.push_back(0);
  const auto bytes = (list.size() + 1) * sizeof(wchar_t);
  auto handle = GlobalAlloc(GHND, sizeof(DROPFILES) + bytes);
  auto *drop = handle ? static_cast<DROPFILES *>(GlobalLock(handle)) : nullptr;
  if (!drop) {
    GlobalFree(handle);
    return false;
  }
  drop->pFiles = sizeof(DROPFILES);
  drop->fWide = TRUE;
  memcpy(drop + 1, list.c_str(), bytes);
  GlobalUnlock(handle);
  MSWindowsClipboard target(window);
  if (target.open(0)) {
    const bool ok = target.empty() && SetClipboardData(CF_HDROP, handle);
    target.close();
    if (ok) {
      m_previous = std::move(m_current);
      m_current = std::move(dir);
      return true;
    }
  }
  GlobalFree(handle);
  return false;
}
