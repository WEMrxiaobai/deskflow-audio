// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
#pragma once

#include "platform/MSWindowsClipboard.h"

#include <QTemporaryDir>
#include <QStringList>
#include <memory>

class MSWindowsFileClipboard
{
public:
  void setLimitKiB(size_t limit);
  bool capture(MSWindowsClipboard &source, IClipboard *dst) const;
  bool publish(HWND window, const std::string &data);

  // 传输层只包含基础文件名和字节，不传本机目录、快捷方式目标或剪切操作。
  std::string pack(const QStringList &paths) const;
  QStringList unpack(const std::string &data, const QTemporaryDir &directory) const;

private:
  size_t m_limit = 3 * 1024 * 1024;
  // Explorer 在用户粘贴时才读取路径，保留当前和上一批，避免连续复制打断刚开始的粘贴。
  std::shared_ptr<QTemporaryDir> m_current;
  std::shared_ptr<QTemporaryDir> m_previous;
};
