// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
#pragma once

#include "base/Log.h"
#include <chrono>

namespace deskflow {
// 逐阶段统计事件数量，不记录坐标。长时间静止后重新开窗，避免空闲期拉低读数。
class MotionRate
{
public:
  void count(const char *stage, bool success = true)
  {
    const auto now = Clock::now();
    if (now - m_last > std::chrono::milliseconds(250)) {
      m_start = now;
      m_count = m_failed = 0;
    }
    m_last = now;
    success ? ++m_count : ++m_failed;
    const auto elapsed = std::chrono::duration<double>(now - m_start).count();
    if (elapsed >= 1.0) {
      LOG_DEBUG("mouse rate %s %.1f Hz, failed=%u", stage, m_count / elapsed, m_failed);
      m_count = m_failed = 0;
      m_start = now;
    }
  }

private:
  using Clock = std::chrono::steady_clock;
  Clock::time_point m_start = Clock::now();
  Clock::time_point m_last = m_start;
  unsigned m_count = 0;
  unsigned m_failed = 0;
};
}
