/*
  Copyright (c) 2026, Oracle and/or its affiliates.

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU General Public License, version 2.0,
  as published by the Free Software Foundation.

  This program is designed to work with certain software (including
  but not limited to OpenSSL) that is licensed under separate terms,
  as designated in a particular file or component or in included license
  documentation.  The authors of MySQL hereby grant you an additional
  permission to link the program and your derivative works with the
  separately licensed software that they have either included with
  the program or referenced in the documentation.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program; if not, write to the Free Software
  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
*/

#include "classic_frame.h"

#include <algorithm>
#include <cstdint>
#include <span>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "mysql/harness/net_ts/buffer.h"
#include "mysqlrouter/channel.h"
#include "mysqlrouter/classic_protocol_message.h"
#include "mysqlrouter/classic_protocol_state.h"
#include "stdx_expected_no_error.h"

namespace {

using recv_buffer_type = Channel::recv_buffer_type;

// largest payload a single classic-protocol frame can carry.
constexpr size_t kMaxFramePayload{0xffffff};

void append_frame_header(recv_buffer_type &buf, size_t payload_size,
                         uint8_t seq_id) {
  buf.push_back(static_cast<uint8_t>(payload_size & 0xff));
  buf.push_back(static_cast<uint8_t>((payload_size >> 8) & 0xff));
  buf.push_back(static_cast<uint8_t>((payload_size >> 16) & 0xff));
  buf.push_back(seq_id);
}

/**
 * append 'payload' as a frame-sequence.
 *
 * the payload is split into frames of at most 0xffffff bytes. if its size is a
 * multiple of 0xffffff, the sequence is terminated by a zero-length frame.
 */
void append_frame_sequence(recv_buffer_type &buf,
                           std::span<const uint8_t> payload, uint8_t seq_id) {
  for (;;) {
    const auto frame_payload_size = std::min(payload.size(), kMaxFramePayload);

    append_frame_header(buf, frame_payload_size, seq_id++);
    buf.insert(buf.end(), payload.begin(),
               payload.begin() + frame_payload_size);

    payload = payload.subspan(frame_payload_size);

    if (frame_payload_size != kMaxFramePayload) break;
  }
}

// a COM_QUERY message of 'size' bytes: the cmd-byte plus a filler statement.
recv_buffer_type make_query_payload(size_t size) {
  recv_buffer_type payload;
  payload.reserve(size);

  payload.push_back(0x03);  // COM_QUERY
  payload.insert(payload.end(), size - 1, 'a');

  return payload;
}

// a complete, single-frame COM_QUIT message.
const recv_buffer_type kQuitMsg{0x01, 0x00, 0x00, 0x02, 0x01};

}  // namespace

/**
 * a multi-frame message must not swallow what follows it in the receive buffer.
 *
 * the client is allowed to pipeline the next command right behind the
 * frame-sequence. on a plaintext connection recv_plain_view() is the whole
 * receive buffer, so reassembly has to stop after the frames that
 * recv_frame_sequence() counted.
 */
TEST(ClassicFrameRecvMsg, multi_frame_ignores_pipelined_msg) {
  // one byte more than a single frame can carry: frame 0 holds 0xffffff bytes,
  // frame 1 the remaining 5.
  const auto payload = make_query_payload(kMaxFramePayload + 5);

  Channel channel;
  ClassicProtocolState protocol;

  auto &recv_buf = channel.recv_buffer();
  append_frame_sequence(recv_buf, payload, 0);

  const auto frame_sequence_size = recv_buf.size();

  recv_buf.insert(recv_buf.end(), kQuitMsg.begin(), kQuitMsg.end());

  // the inserts above may have reallocated.
  channel.view_sync_raw();

  auto recv_res = ClassicFrame::recv_msg<
      classic_protocol::borrowed::message::client::Query>(channel, protocol,
                                                          {});
  ASSERT_NO_ERROR(recv_res);

  // the reassembled payload is the frame-sequence's payload and nothing of the
  // message behind it.
  ASSERT_EQ(channel.payload_buffer().size(), payload.size());
  EXPECT_TRUE(std::equal(channel.payload_buffer().begin(),
                         channel.payload_buffer().end(), payload.begin()));
  EXPECT_EQ(recv_res->statement().size(), payload.size() - 1);

  // ... and the pipelined message is still in the receive buffer, unchanged.
  ASSERT_EQ(recv_buf.size(), frame_sequence_size + kQuitMsg.size());
  EXPECT_THAT(
      recv_buffer_type(recv_buf.begin() + frame_sequence_size, recv_buf.end()),
      ::testing::ElementsAreArray(kQuitMsg));
}

/**
 * same, for a frame-sequence that ends in a zero-length frame.
 *
 * a payload that is an exact multiple of 0xffffff is terminated by an empty
 * frame, which leaves the reassembly loop sitting exactly on the pipelined
 * message's header.
 */
TEST(ClassicFrameRecvMsg, multi_frame_zero_length_terminator) {
  // fills frame 0 exactly, so frame 1 is a zero-length terminator.
  const auto payload = make_query_payload(kMaxFramePayload);

  Channel channel;
  ClassicProtocolState protocol;

  auto &recv_buf = channel.recv_buffer();
  append_frame_sequence(recv_buf, payload, 0);

  const auto frame_sequence_size = recv_buf.size();

  // frame 0 (4 + 0xffffff bytes) and the empty frame 1 (4 bytes).
  ASSERT_EQ(frame_sequence_size, 4 + kMaxFramePayload + 4);

  recv_buf.insert(recv_buf.end(), kQuitMsg.begin(), kQuitMsg.end());

  channel.view_sync_raw();

  auto recv_res = ClassicFrame::recv_msg<
      classic_protocol::borrowed::message::client::Query>(channel, protocol,
                                                          {});
  ASSERT_NO_ERROR(recv_res);

  ASSERT_EQ(channel.payload_buffer().size(), payload.size());
  EXPECT_TRUE(std::equal(channel.payload_buffer().begin(),
                         channel.payload_buffer().end(), payload.begin()));
  EXPECT_EQ(recv_res->statement().size(), payload.size() - 1);

  ASSERT_EQ(recv_buf.size(), frame_sequence_size + kQuitMsg.size());
  EXPECT_THAT(
      recv_buffer_type(recv_buf.begin() + frame_sequence_size, recv_buf.end()),
      ::testing::ElementsAreArray(kQuitMsg));
}

/**
 * a partially arrived message behind the frame-sequence must be left alone.
 *
 * this is the case that read past the end of the receive buffer: the 4 trailing
 * bytes are a frame-header whose payload has not arrived yet, so reassembling
 * them as a further frame copied payload_size() bytes from behind the buffer.
 */
TEST(ClassicFrameRecvMsg, multi_frame_ignores_partial_pipelined_hdr) {
  const auto payload = make_query_payload(kMaxFramePayload + 5);

  // header of the next message, claiming a 16-byte payload that is still on
  // the wire.
  const recv_buffer_type partial_hdr{0x10, 0x00, 0x00, 0x03};

  Channel channel;
  ClassicProtocolState protocol;

  auto &recv_buf = channel.recv_buffer();
  append_frame_sequence(recv_buf, payload, 0);

  const auto frame_sequence_size = recv_buf.size();

  recv_buf.insert(recv_buf.end(), partial_hdr.begin(), partial_hdr.end());

  channel.view_sync_raw();

  auto recv_res = ClassicFrame::recv_msg<
      classic_protocol::borrowed::message::client::Query>(channel, protocol,
                                                          {});
  ASSERT_NO_ERROR(recv_res);

  ASSERT_EQ(channel.payload_buffer().size(), payload.size());
  EXPECT_TRUE(std::equal(channel.payload_buffer().begin(),
                         channel.payload_buffer().end(), payload.begin()));

  ASSERT_EQ(recv_buf.size(), frame_sequence_size + partial_hdr.size());
  EXPECT_THAT(
      recv_buffer_type(recv_buf.begin() + frame_sequence_size, recv_buf.end()),
      ::testing::ElementsAreArray(partial_hdr));
}

int main(int argc, char *argv[]) {
  ::testing::InitGoogleTest(&argc, argv);

  return RUN_ALL_TESTS();
}
