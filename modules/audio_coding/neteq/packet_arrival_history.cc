/*
 *  Copyright (c) 2022 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/audio_coding/neteq/packet_arrival_history.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <iterator>

#include "api/neteq/tick_timer.h"
#include "rtc_base/checks.h"

namespace webrtc {

PacketArrivalHistory::PacketArrivalHistory(const TickTimer* tick_timer,
                                           int window_size_ms)
    : tick_timer_(tick_timer), window_size_ms_(window_size_ms) {}

void PacketArrivalHistory::PacketQueue::CompactIfFull() {
  // Amortize compaction over at least one eighth of the live window.
  if (packets.size() == packets.capacity() && first > size() / 8) {
    packets.erase(packets.begin(), packets.begin() + first);
    first = 0;
  }
}

bool PacketArrivalHistory::Insert(uint32_t rtp_timestamp,
                                  int packet_length_samples) {
  int64_t arrival_timestamp =
      tick_timer_->ticks() * tick_timer_->ms_per_tick() * sample_rate_khz_;
  PacketArrival packet(timestamp_unwrapper_.Unwrap(rtp_timestamp),
                       arrival_timestamp, packet_length_samples);
  const int64_t window_samples = window_size_ms_ * sample_rate_khz_;
  history_.CompactIfFull();
  const bool advances_window =
      history_.empty() || packet.rtp_timestamp > history_.back().rtp_timestamp;
  if (!advances_window &&
      packet.rtp_timestamp + window_samples < history_.back().rtp_timestamp) {
    return false;
  }

  auto first = history_.packets.begin() + history_.first;
  auto next = history_.packets.end();
  if (!advances_window) {
    next = std::ranges::upper_bound(first, next, packet.rtp_timestamp, {},
                                    &PacketArrival::rtp_timestamp);
  }
  if (next != first) {
    const auto& prev = *std::prev(next);
    if (prev.contains(packet)) {
      return false;
    }
    // Preserve the original length when a longer duplicate is reported.
    if (prev.rtp_timestamp == packet.rtp_timestamp) {
      return true;
    }
  }
  if (!advances_window) {
    // Reordered packets don't affect delay extrema.
    history_.packets.insert(next, packet);
    return true;
  }

  const int64_t oldest = packet.rtp_timestamp - window_samples;
  auto expire = [oldest](PacketQueue& queue) {
    while (!queue.empty() && queue.front().rtp_timestamp < oldest) {
      ++queue.first;
    }
  };
  expire(history_);
  history_.packets.push_back(packet);

  auto update = [&](PacketQueue& queue, auto dominates) {
    expire(queue);
    while (!queue.empty() && dominates(packet, queue.back())) {
      queue.packets.pop_back();
    }
    queue.CompactIfFull();
    queue.packets.push_back(packet);
  };
  update(min_packet_arrivals_, std::less_equal<>());
  update(max_packet_arrivals_, std::greater_equal<>());
  return true;
}

void PacketArrivalHistory::Reset() {
  history_.Clear();
  min_packet_arrivals_.Clear();
  max_packet_arrivals_.Clear();
  timestamp_unwrapper_.Reset();
}

int PacketArrivalHistory::GetDelayMs(uint32_t rtp_timestamp) const {
  int64_t unwrapped_rtp_timestamp =
      timestamp_unwrapper_.PeekUnwrap(rtp_timestamp);
  int64_t current_timestamp =
      tick_timer_->ticks() * tick_timer_->ms_per_tick() * sample_rate_khz_;
  PacketArrival packet(unwrapped_rtp_timestamp, current_timestamp,
                       /*duration_ms=*/0);
  return GetPacketArrivalDelayMs(packet);
}

int PacketArrivalHistory::GetMaxDelayMs() const {
  if (max_packet_arrivals_.empty()) {
    return 0;
  }
  return GetPacketArrivalDelayMs(max_packet_arrivals_.front());
}

bool PacketArrivalHistory::IsNewestRtpTimestamp(uint32_t rtp_timestamp) const {
  if (history_.empty()) {
    return true;
  }
  int64_t unwrapped_rtp_timestamp =
      timestamp_unwrapper_.PeekUnwrap(rtp_timestamp);
  return unwrapped_rtp_timestamp == history_.back().rtp_timestamp;
}

int PacketArrivalHistory::GetPacketArrivalDelayMs(
    const PacketArrival& packet_arrival) const {
  if (min_packet_arrivals_.empty()) {
    return 0;
  }
  RTC_DCHECK_NE(sample_rate_khz_, 0);
  // TODO(jakobi): Timestamps are first converted to millis for bit-exactness.
  return std::max<int>(
      packet_arrival.arrival_timestamp / sample_rate_khz_ -
          min_packet_arrivals_.front().arrival_timestamp / sample_rate_khz_ -
          (packet_arrival.rtp_timestamp / sample_rate_khz_ -
           min_packet_arrivals_.front().rtp_timestamp / sample_rate_khz_),
      0);
}

}  // namespace webrtc
