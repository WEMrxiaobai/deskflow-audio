/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2015 - 2016 Synergy App Ltd
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "server/ClientProxy1_6.h"

#include "base/Log.h"
#include "deskflow/ClipboardChunk.h"
#include "deskflow/ProtocolUtil.h"
#include "deskflow/StreamChunker.h"
#include "io/IStream.h"
#include "server/Server.h"

//
// ClientProxy1_6
//

ClientProxy1_6::ClientProxy1_6(const std::string &name, deskflow::IStream *stream, Server *server, IEventQueue *events)
    : ClientProxy1_5(name, stream, server, events),
      m_events(events)
{
  m_files.attach(events, getStream(), [this](const std::string &ready, uint32_t seq) {
    if (m_server->acceptClipboard(this, kClipboardClipboard, seq)) {
      finishClipboard(kClipboardClipboard, seq, deskflow::ClipboardFiles::wrap(ready));
    }
  }, [this] { setClipboardDirty(kClipboardClipboard, true); });
  m_events->addHandler(EventTypes::ClipboardSending, this, [this](const auto &e) {
    if (!m_server->clipboardEnabled()) {
      return;
    }
    ClipboardChunk::send(getStream(), e.getDataObject());
  });
}

ClientProxy1_6::~ClientProxy1_6()
{
  m_events->removeHandler(EventTypes::ClipboardSending, this);
}

void ClientProxy1_6::setClipboard(ClipboardID id, const IClipboard *clipboard)
{
  deliverClipboard(id, clipboard, IClipboard::marshall(clipboard));
}

void ClientProxy1_6::deliverClipboard(ClipboardID id, const IClipboard *, const std::string &data)
{
  if (!m_clipboard[id].m_dirty) {
    return;
  }
  m_clipboard[id].m_dirty = false;
  if (id == kClipboardClipboard) {
    m_files.advertise(deskflow::ClipboardFiles::manifest(data));
  }
  StreamChunker::sendClipboard(data, data.size(), id, 0, m_events, this);
}

bool ClientProxy1_6::parseMessage(const uint8_t *code)
{
  if (memcmp(code, kMsgDFileTransfer, 4) != 0) {
    return ClientProxy1_5::parseMessage(code);
  }
  m_files.receive();
  return true;
}

void ClientProxy1_6::finishClipboard(ClipboardID id, uint32_t seq, const std::string &data)
{
  m_clipboard[id].m_clipboard.unmarshall(data, 0);
  m_clipboard[id].m_sequenceNumber = seq;
  auto *info = new ClipboardInfo;
  info->m_id = id;
  info->m_sequenceNumber = seq;
  m_events->addEvent(Event(EventTypes::ClipboardChanged, getEventTarget(), info, Event::EventFlags::DeliverImmediately));
}

bool ClientProxy1_6::recvClipboard()
{
  // parse message
  ClipboardID id;
  uint32_t seq;

  auto r = ClipboardChunk::assemble(
      getStream(), m_clipboardDataCached, id, seq, m_clipboardChunkState, m_server->getMaximumClipboardSizeBytes()
  );

  if (r == TransferState::Started) {
    size_t size = ClipboardChunk::getExpectedSize(m_clipboardChunkState);
    LOG_DEBUG("receiving clipboard %d size=%zu", id, size);
  } else if (r == TransferState::Finished) {
    LOG(
        (CLOG_DEBUG "received client \"%s\" clipboard %d seqnum=%d, size=%zu", getName().c_str(), id, seq,
         m_clipboardDataCached.size())
    );
    if (m_server->acceptClipboard(this, id, seq) &&
        (id != kClipboardClipboard ||
         !m_files.begin(getStream(), deskflow::ClipboardFiles::manifest(m_clipboardDataCached), seq))) {
      finishClipboard(id, seq, m_clipboardDataCached);
    }
    m_clipboardDataCached.clear();
    m_clipboardDataCached.shrink_to_fit();
  } else if (r == TransferState::Error) {
    return false;
  }

  return true;
}
