/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2015 - 2016 Synergy App Ltd
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#pragma once

#include "deskflow/ClipboardChunk.h"
#include "deskflow/ClipboardFiles.h"
#include "server/ClientProxy1_5.h"

#include <string>

class Server;
class IEventQueue;

//! Proxy for client implementing protocol version 1.6
class ClientProxy1_6 : public ClientProxy1_5
{
public:
  ClientProxy1_6(const std::string &name, deskflow::IStream *adoptedStream, Server *server, IEventQueue *events);
  ~ClientProxy1_6() override;

  void setClipboard(ClipboardID id, const IClipboard *clipboard) override;
  bool recvClipboard() override;
  bool parseMessage(const uint8_t *code) override;
  void deliverClipboard(ClipboardID id, const IClipboard *, const std::string &data) override;
  void cancelClipboardFiles() override
  {
    m_files.stopSending();
    m_files.cancel();
    // 旧的剪贴板分片仍须按协议读完，不能中途清空组包状态导致连接被断开。
  }
  void stopFileDelivery() override
  {
    // 切走时只停止发往旧设备的下载，来源设备的上传仍由服务器接收。
    if (m_files.sending()) {
      m_files.stopSending();
      setClipboardDirty(kClipboardClipboard, true);
    }
  }

private:
  void finishClipboard(ClipboardID id, uint32_t seq, const std::string &data);
  deskflow::ClipboardFiles m_files;
  IEventQueue *m_events;
  std::string m_clipboardDataCached;
  ClipboardChunkAssemblyState m_clipboardChunkState;
};
