/*
 *  Copyright (c) 2016 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "video/send_delay_stats.h"

#include <cstddef>
#include <cstdint>
#include <utility>

#include "api/sequence_checker.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "call/video_send_stream.h"
#include "rtc_base/logging.h"
#include "system_wrappers/include/clock.h"
#include "system_wrappers/include/metrics.h"
#include "video/stats_counter.h"

namespace webrtc {
namespace {
// Packet with a larger delay are removed and excluded from the delay stats.
// Set to larger than max histogram delay which is 10 seconds.
constexpr TimeDelta kMaxSentPacketDelay = TimeDelta::Seconds(11);
constexpr size_t kMaxPacketMapSize = 2000;

// Limit for the maximum number of streams to calculate stats for.
constexpr size_t kMaxSsrcMapSize = 50;
constexpr int kMinRequiredPeriodicSamples = 5;
}  // namespace

SendDelayStats::SendDelayStats(Clock* clock)
    : clock_(clock), num_old_packets_(0), num_skipped_packets_(0) {}

SendDelayStats::~SendDelayStats() {
  if (num_old_packets_ > 0 || num_skipped_packets_ > 0) {
    RTC_LOG(LS_WARNING) << "Delay stats: number of old packets "
                        << num_old_packets_ << ", skipped packets "
                        << num_skipped_packets_ << ". Number of streams "
                        << send_delay_counters_.size();
  }
  UpdateHistograms();
}

void SendDelayStats::UpdateHistograms() {
  RTC_DCHECK_RUN_ON(&worker_sequence_checker_);
  for (auto& [unused, counter] : send_delay_counters_) {
    AggregatedStats stats = counter.GetStats();
    if (stats.num_samples >= kMinRequiredPeriodicSamples) {
      RTC_HISTOGRAM_COUNTS_10000("WebRTC.Video.SendDelayInMs", stats.average);
      RTC_LOG(LS_INFO) << "WebRTC.Video.SendDelayInMs, " << stats.ToString();
    }
  }
}

void SendDelayStats::AddSsrcs(const VideoSendStream::Config& config) {
  RTC_DCHECK_RUN_ON(&worker_sequence_checker_);
  if (send_delay_counters_.size() + config.rtp.ssrcs.size() > kMaxSsrcMapSize)
    return;
  for (uint32_t ssrc : config.rtp.ssrcs) {
    send_delay_counters_.try_emplace(ssrc, clock_, nullptr, false);
  }
}

void SendDelayStats::OnSendPacket(uint16_t packet_id,
                                  Timestamp capture_time,
                                  uint32_t ssrc) {
  // Packet sent to transport.
  RTC_DCHECK_RUN_ON(&worker_sequence_checker_);
  auto it = send_delay_counters_.find(ssrc);
  if (it == send_delay_counters_.end())
    return;

  Timestamp now = clock_->CurrentTime();
  RemoveOld(now);

  if (live_packets_ > kMaxPacketMapSize) {
    ++num_skipped_packets_;
    return;
  }
  if (packets_.empty()) {
    packets_.resize(32);
    head_ = 0;
    tail_ = 0;
  }
  // If an existing entry has the same `packet_id`, keep the original entry
  // (matching std::map::emplace semantics).
  const size_t mask = packets_.size() - 1;
  for (size_t i = head_; i != tail_; i = (i + 1) & mask) {
    if (packets_[i].occupied && packets_[i].packet_id == packet_id) {
      return;
    }
  }
  size_t next_tail = (tail_ + 1) & mask;
  if (next_tail == head_) {
    // Compact live entries; grow only if live_packets_ fills more than half.
    size_t new_cap =
        (live_packets_ * 2 >= packets_.size()) ? packets_.size() * 2 : packets_.size();
    std::vector<Packet> compacted(new_cap);
    size_t dst = 0;
    for (size_t i = head_; i != tail_; i = (i + 1) & mask) {
      if (packets_[i].occupied) {
        compacted[dst++] = packets_[i];
      }
    }
    packets_ = std::move(compacted);
    head_ = 0;
    tail_ = dst;
    next_tail = (tail_ + 1) & (packets_.size() - 1);
  }
  // `send_delay_counters_` is an std::map - adding new entries doesn't
  // invalidate existent iterators, and it has pointer stability for values.
  // Entries are never removed from `send_delay_counters_`.
  packets_[tail_] = Packet{.packet_id = packet_id,
                           .occupied = true,
                           .send_delay = &it->second,
                           .capture_time = capture_time,
                           .send_time = now};
  tail_ = next_tail;
  ++live_packets_;
}

bool SendDelayStats::OnSentPacket(int packet_id, Timestamp time) {
  RTC_DCHECK_RUN_ON(&worker_sequence_checker_);
  // Packet leaving socket.
  if (packet_id == -1 || live_packets_ == 0)
    return false;

  const uint16_t id = static_cast<uint16_t>(packet_id);
  const size_t mask = packets_.size() - 1;
  for (size_t i = head_; i != tail_; i = (i + 1) & mask) {
    Packet& p = packets_[i];
    if (p.occupied && p.packet_id == id) {
      // TODO(asapersson): Remove SendSideDelayUpdated(), use capture -> sent.
      // Elapsed time from send (to transport) -> sent (leaving socket).
      TimeDelta diff = time - p.send_time;
      p.send_delay->Add(diff.ms());
      p.occupied = false;
      --live_packets_;
      if (i == head_) {
        AdvanceHead();
      }
      return true;
    }
  }
  return false;
}

void SendDelayStats::AdvanceHead() {
  if (live_packets_ == 0) {
    head_ = 0;
    tail_ = 0;
    return;
  }
  const size_t mask = packets_.size() - 1;
  while (head_ != tail_ && !packets_[head_].occupied) {
    head_ = (head_ + 1) & mask;
  }
}

void SendDelayStats::RemoveOld(Timestamp now) {
  RTC_DCHECK_RUN_ON(&worker_sequence_checker_);
  if (live_packets_ == 0)
    return;
  const size_t mask = packets_.size() - 1;
  while (head_ != tail_) {
    Packet& p = packets_[head_];
    if (!p.occupied) {
      head_ = (head_ + 1) & mask;
      continue;
    }
    if (now - p.capture_time < kMaxSentPacketDelay)
      break;
    p.occupied = false;
    --live_packets_;
    ++num_old_packets_;
    head_ = (head_ + 1) & mask;
  }
  if (live_packets_ == 0) {
    head_ = 0;
    tail_ = 0;
  }
}

}  // namespace webrtc
