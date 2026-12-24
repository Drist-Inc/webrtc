/*
 *  Copyright (c) 2019 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/congestion_controller/goog_cc/robust_throughput_estimator.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

#include "api/transport/network_types.h"
#include "api/units/data_rate.h"
#include "api/units/data_size.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "modules/congestion_controller/goog_cc/acknowledged_bitrate_estimator_interface.h"
#include "rtc_base/checks.h"
#include "rtc_base/logging.h"

namespace webrtc {

RobustThroughputEstimator::RobustThroughputEstimator(
    const RobustThroughputEstimatorSettings& settings)
    : settings_(settings),
      latest_discarded_send_time_(Timestamp::MinusInfinity()) {
  RTC_DCHECK(settings.enabled);
}

RobustThroughputEstimator::~RobustThroughputEstimator() {}

bool RobustThroughputEstimator::FirstPacketOutsideWindow() const {
  if (window_size_ == 0)
    return false;
  if (window_size_ > settings_.max_window_packets)
    return true;
  TimeDelta current_window_duration =
      WindowAt(window_size_ - 1).receive_time - WindowAt(0).receive_time;
  if (current_window_duration > settings_.max_window_duration)
    return true;
  if (window_size_ > settings_.window_packets &&
      current_window_duration > settings_.min_window_duration) {
    return true;
  }
  return false;
}

void RobustThroughputEstimator::PushBack(const WindowPacket& packet) {
  if (window_size_ == window_.size()) {
    size_t new_cap = window_.empty() ? 64 : window_.size() * 2;
    std::vector<WindowPacket> next(new_cap);
    for (size_t i = 0; i < window_size_; ++i) {
      next[i] = WindowAt(i);
    }
    window_ = std::move(next);
    window_head_ = 0;
    window_mask_ = new_cap - 1;
  }
  window_[(window_head_ + window_size_) & window_mask_] = packet;
  ++window_size_;
}

void RobustThroughputEstimator::PopFront() {
  window_head_ = (window_head_ + 1) & window_mask_;
  --window_size_;
}

void RobustThroughputEstimator::ClearWindow() {
  window_head_ = 0;
  window_size_ = 0;
}

void RobustThroughputEstimator::IncomingPacketFeedbackVector(
    const std::vector<PacketResult>& packet_feedback_vector) {
  RTC_DCHECK(std::is_sorted(packet_feedback_vector.begin(),
                            packet_feedback_vector.end(),
                            PacketResult::ReceiveTimeOrder()));
  for (const auto& packet : packet_feedback_vector) {
    // Ignore packets without valid send or receive times.
    // (This should not happen in production since lost packets are filtered
    // out before passing the feedback vector to the throughput estimator.
    // However, explicitly handling this case makes the estimator more robust
    // and avoids a hard-to-detect bad state.)
    if (packet.receive_time.IsInfinite() ||
        packet.sent_packet.send_time.IsInfinite()) {
      continue;
    }

    // Insert the new packet (preserve exact prior_unacked_data rounding).
    DataSize weighted_unacked =
        packet.sent_packet.prior_unacked_data * settings_.unacked_weight;
    PushBack({.receive_time = packet.receive_time,
              .send_time = packet.sent_packet.send_time,
              .total_size = packet.sent_packet.size + weighted_unacked});
    // In most cases, receive timestamps should already be in order, but in the
    // rare case where feedback packets have been reordered, we do some swaps to
    // ensure that the window is sorted.
    for (size_t i = window_size_ - 1;
         i > 0 && WindowAt(i).receive_time < WindowAt(i - 1).receive_time;
         i--) {
      std::swap(WindowAt(i), WindowAt(i - 1));
    }
    constexpr TimeDelta kMaxReorderingTime = TimeDelta::Seconds(1);
    const TimeDelta receive_delta =
        (WindowAt(window_size_ - 1).receive_time - packet.receive_time);
    if (receive_delta > kMaxReorderingTime) {
      RTC_LOG(LS_WARNING)
          << "Severe packet re-ordering or timestamps offset changed: "
          << receive_delta;
      ClearWindow();
      latest_discarded_send_time_ = Timestamp::MinusInfinity();
    }
  }

  // Remove old packets.
  while (FirstPacketOutsideWindow()) {
    latest_discarded_send_time_ =
        std::max(latest_discarded_send_time_, WindowAt(0).send_time);
    PopFront();
  }
}

std::optional<DataRate> RobustThroughputEstimator::bitrate() const {
  if (window_size_ == 0 || window_size_ < settings_.required_packets)
    return std::nullopt;

  // `window_` is maintained sorted in non-decreasing `receive_time` order.
  const WindowPacket& first_pkt = WindowAt(0);
  const Timestamp first_recv_time = first_pkt.receive_time;
  const DataSize first_recv_size = first_pkt.total_size;
  const Timestamp last_recv_time = WindowAt(window_size_ - 1).receive_time;

  TimeDelta largest_recv_gap(TimeDelta::Zero());
  TimeDelta second_largest_recv_gap(TimeDelta::Zero());
  Timestamp first_send_time = Timestamp::PlusInfinity();
  Timestamp last_send_time = Timestamp::MinusInfinity();
  DataSize recv_size = DataSize::Bytes(0);
  DataSize send_size = DataSize::Bytes(0);
  DataSize last_send_size = DataSize::Bytes(0);
  size_t num_sent_packets_in_window = 0;

  Timestamp prev_recv_time = first_recv_time;
  const Timestamp discarded = latest_discarded_send_time_;

  auto process_slice = [&](size_t start, size_t count) {
    for (size_t i = start; i < start + count; ++i) {
      const WindowPacket& packet = window_[i];
      TimeDelta gap = packet.receive_time - prev_recv_time;
      if (gap > largest_recv_gap) {
        second_largest_recv_gap = largest_recv_gap;
        largest_recv_gap = gap;
      } else if (gap > second_largest_recv_gap) {
        second_largest_recv_gap = gap;
      }
      prev_recv_time = packet.receive_time;

      recv_size += packet.total_size;

      if (packet.send_time < discarded) {
        continue;
      }
      if (packet.send_time > last_send_time) {
        last_send_time = packet.send_time;
        last_send_size = packet.total_size;
      }
      if (packet.send_time < first_send_time) {
        first_send_time = packet.send_time;
      }
      send_size += packet.total_size;
      ++num_sent_packets_in_window;
    }
  };

  const size_t cap = window_.size();
  const size_t first_part = std::min(window_size_, cap - window_head_);
  const size_t second_part = window_size_ - first_part;
  process_slice(window_head_, first_part);
  if (second_part > 0) {
    process_slice(0, second_part);
  }

  // Suppose a packet of size S is sent every T milliseconds.
  // A window of N packets would contain N*S bytes, but the time difference
  // between the first and the last packet would only be (N-1)*T. Thus, we
  // need to remove the size of one packet to get the correct rate of S/T.
  // Which packet to remove (if the packets have varying sizes),
  // depends on the network model.
  // Suppose that 2 packets with sizes s1 and s2, are received at times t1
  // and t2, respectively. If the packets were transmitted back to back over
  // a bottleneck with rate capacity r, then we'd expect t2 = t1 + r * s2.
  // Thus, r = (t2-t1) / s2, so the size of the first packet doesn't affect
  // the difference between t1 and t2.
  // Analoguously, if the first packet is sent at time t1 and the sender
  // paces the packets at rate r, then the second packet can be sent at time
  // t2 = t1 + r * s1. Thus, the send rate estimate r = (t2-t1) / s1 doesn't
  // depend on the size of the last packet.
  recv_size -= first_recv_size;
  send_size -= last_send_size;

  // Remove the largest gap by replacing it by the second largest gap.
  // This is to ensure that spurious "delay spikes" (i.e. when the
  // network stops transmitting packets for a short period, followed
  // by a burst of delayed packets), don't cause the estimate to drop.
  // This could cause an overestimation, which we guard against by
  // never returning an estimate above the send rate.
  RTC_DCHECK(first_recv_time.IsFinite());
  RTC_DCHECK(last_recv_time.IsFinite());
  TimeDelta recv_duration = (last_recv_time - first_recv_time) -
                            largest_recv_gap + second_largest_recv_gap;
  recv_duration = std::max(recv_duration, TimeDelta::Millis(1));

  if (num_sent_packets_in_window < settings_.required_packets) {
    // Too few send times to calculate a reliable send rate.
    return recv_size / recv_duration;
  }

  RTC_DCHECK(first_send_time.IsFinite());
  RTC_DCHECK(last_send_time.IsFinite());
  TimeDelta send_duration = last_send_time - first_send_time;
  send_duration = std::max(send_duration, TimeDelta::Millis(1));

  return std::min(send_size / send_duration, recv_size / recv_duration);
}

}  // namespace webrtc
