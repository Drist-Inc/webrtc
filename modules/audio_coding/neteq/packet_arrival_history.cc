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
#include <iterator>
#include <utility>

#include "api/neteq/tick_timer.h"
#include "rtc_base/checks.h"

namespace webrtc {

PacketArrivalHistory::PacketArrivalHistory(const TickTimer* tick_timer,
                                           int window_size_ms)
    : tick_timer_(tick_timer), window_size_ms_(window_size_ms) {}

bool PacketArrivalHistory::Insert(uint32_t rtp_timestamp,
                                  int packet_length_samples) {
  int64_t arrival_timestamp =
      tick_timer_->ticks() * tick_timer_->ms_per_tick() * sample_rate_khz_;
  PacketArrival packet(timestamp_unwrapper_.Unwrap(rtp_timestamp),
                       arrival_timestamp, packet_length_samples);
  const int64_t window_samples = window_size_ms_ * sample_rate_khz_;
  const bool advances_window =
      history_.empty() || packet.rtp_timestamp > history_.rbegin()->first;
  if (!advances_window &&
      packet.rtp_timestamp + window_samples < history_.rbegin()->first) {
    return false;
  }

  // Even a newer timestamp can fall inside the last packet.
  auto next = advances_window ? history_.end()
                              : history_.upper_bound(packet.rtp_timestamp);
  if (next != history_.begin() && std::prev(next)->second.contains(packet)) {
    return false;
  }
  if (!advances_window) {
    // Reordered packets don't affect delay extrema.
    history_.emplace_hint(next, packet.rtp_timestamp, packet);
    return true;
  }

  // Reuse an expired node instead of allocating one per in-order packet.
  decltype(history_)::node_type expired;
  while (!history_.empty() &&
         history_.begin()->first + window_samples < packet.rtp_timestamp) {
    if (history_.begin()->second == min_packet_arrivals_.front()) {
      min_packet_arrivals_.pop_front();
    }
    if (history_.begin()->second == max_packet_arrivals_.front()) {
      max_packet_arrivals_.pop_front();
    }
    expired = history_.extract(history_.begin());
  }
  if (expired.empty()) {
    history_.emplace_hint(history_.end(), packet.rtp_timestamp, packet);
  } else {
    expired.key() = packet.rtp_timestamp;
    expired.mapped() = packet;
    history_.insert(history_.end(), std::move(expired));
  }

  // Ensure ordering constraints.
  while (!min_packet_arrivals_.empty() &&
         packet <= min_packet_arrivals_.back()) {
    min_packet_arrivals_.pop_back();
  }
  while (!max_packet_arrivals_.empty() &&
         packet >= max_packet_arrivals_.back()) {
    max_packet_arrivals_.pop_back();
  }
  min_packet_arrivals_.push_back(packet);
  max_packet_arrivals_.push_back(packet);
  return true;
}

void PacketArrivalHistory::Reset() {
  history_.clear();
  min_packet_arrivals_.clear();
  max_packet_arrivals_.clear();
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
  return unwrapped_rtp_timestamp == history_.rbegin()->second.rtp_timestamp;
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
