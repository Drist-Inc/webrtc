/*
 *  Copyright (c) 2015 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/rtp_rtcp/source/packet_loss_stats.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace webrtc {

PacketLossStats::PacketLossStats()
    : single_loss_historic_count_(0),
      multiple_loss_historic_event_count_(0),
      multiple_loss_historic_packet_count_(0) {}

PacketLossStats::~PacketLossStats() = default;

void PacketLossStats::AddLostPacket(uint16_t sequence_number) {
  const bool wrapped =
      wrap_index_ > 0 &&
      lost_packets_[wrap_index_ - 1] - sequence_number > 0x8000;
  auto first = lost_packets_.begin() + (wrapped ? wrap_index_ : 0);
  auto last = lost_packets_.begin() + (wrapped ? size_ : wrap_index_);
  auto pos = last;
  if (first != last && sequence_number <= last[-1]) {
    pos = std::lower_bound(first, last, sequence_number);
    if (*pos == sequence_number) {
      return;
    }
  }
  auto end = lost_packets_.begin() + size_;
  std::move_backward(pos, end, end + 1);
  *pos = sequence_number;
  ++size_;
  if (!wrapped) {
    ++wrap_index_;
  }
  while (size_ > kBufferSize ||
         (wrap_index_ < size_ && lost_packets_[size_ - 1] > 0x4000)) {
    PruneBuffer();
  }
}

int PacketLossStats::GetSingleLossCount() const {
  int single_loss_count, unused1, unused2;
  ComputeLossCounts(&single_loss_count, &unused1, &unused2);
  return single_loss_count;
}

int PacketLossStats::GetMultipleLossEventCount() const {
  int event_count, unused1, unused2;
  ComputeLossCounts(&unused1, &event_count, &unused2);
  return event_count;
}

int PacketLossStats::GetMultipleLossPacketCount() const {
  int packet_count, unused1, unused2;
  ComputeLossCounts(&unused1, &unused2, &packet_count);
  return packet_count;
}

void PacketLossStats::ComputeLossCounts(
    int* out_single_loss_count,
    int* out_multiple_loss_event_count,
    int* out_multiple_loss_packet_count) const {
  *out_single_loss_count = single_loss_historic_count_;
  *out_multiple_loss_event_count = multiple_loss_historic_event_count_;
  *out_multiple_loss_packet_count = multiple_loss_historic_packet_count_;
  for (size_t i = 0; i < size_;) {
    const size_t count = RunLength(i);
    if (count == 1) {
      ++*out_single_loss_count;
    } else {
      ++*out_multiple_loss_event_count;
      *out_multiple_loss_packet_count += static_cast<int>(count);
    }
    i += count;
  }
}

// A run can continue across the split from 65535 to 0.
size_t PacketLossStats::RunLength(size_t start) const {
  size_t end = start + 1;
  while (end < size_ && lost_packets_[end] ==
                            static_cast<uint16_t>(lost_packets_[end - 1] + 1)) {
    ++end;
  }
  return end - start;
}

void PacketLossStats::PruneBuffer() {
  const size_t count = RunLength(0);
  std::move(lost_packets_.begin() + count, lost_packets_.begin() + size_,
            lost_packets_.begin());
  size_ -= count;
  wrap_index_ = count < wrap_index_ ? wrap_index_ - count : size_;
  if (count > 1) {
    ++multiple_loss_historic_event_count_;
    multiple_loss_historic_packet_count_ += static_cast<int>(count);
  } else {
    ++single_loss_historic_count_;
  }
}

}  // namespace webrtc
