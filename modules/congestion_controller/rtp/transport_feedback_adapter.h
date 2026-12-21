/*
 *  Copyright (c) 2015 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_CONGESTION_CONTROLLER_RTP_TRANSPORT_FEEDBACK_ADAPTER_H_
#define MODULES_CONGESTION_CONTROLLER_RTP_TRANSPORT_FEEDBACK_ADAPTER_H_

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/inlined_vector.h"
#include "api/transport/network_types.h"
#include "api/units/data_size.h"
#include "api/units/timestamp.h"
#include "modules/rtp_rtcp/include/rtp_rtcp_defines.h"
#include "modules/rtp_rtcp/source/rtcp_packet/congestion_control_feedback.h"
#include "modules/rtp_rtcp/source/rtp_packet_to_send.h"
#include "rtc_base/network/sent_packet.h"
#include "rtc_base/network_route.h"
#include "rtc_base/numerics/sequence_number_unwrapper.h"

namespace webrtc {

struct PacketFeedback {
  PacketFeedback() = default;
  // Time corresponding to when this object was created.
  Timestamp creation_time = Timestamp::MinusInfinity();
  SentPacket sent;

  // The network route that this packet is associated with.
  NetworkRoute network_route;

  uint32_t ssrc = 0;
  uint16_t rtp_sequence_number = 0;
  bool is_retransmission = false;
  bool sent_with_ect1 = false;
  bool previously_reported_lost = false;
  bool ambiguous_receive_time = false;
};

class InFlightBytesTracker {
 public:
  void AddInFlightPacketBytes(const PacketFeedback& packet);
  void RemoveInFlightPacketBytes(const PacketFeedback& packet);
  DataSize GetOutstandingData(const NetworkRoute& network_route) const;

 private:
  static bool RoutesMatch(const NetworkRoute& a, const NetworkRoute& b);
  absl::InlinedVector<std::pair<NetworkRoute, DataSize>, 2> in_flight_data_;
};

// TransportFeedbackAdapter converts RTCP feedback packets to RTCP agnostic per
// packet send/receive information.
// It supports rtcp::CongestionControlFeedback according to RFC 8888 and
// rtcp::TransportFeedback according to
// https://datatracker.ietf.org/doc/html/draft-holmer-rmcat-transport-wide-cc-extensions-01
class TransportFeedbackAdapter {
 public:
  TransportFeedbackAdapter();

  // `packet.transport_sequence_number()` must be set to a monotonically
  // increasing 64-bit sequence number for newly sent packets (non-RTX
  // retransmissions may reuse the original packet's sequence number).
  void AddPacket(const RtpPacketToSend& packet,
                 const PacedPacketInfo& pacing_info,
                 size_t overhead_bytes,
                 Timestamp creation_time);

  std::optional<SentPacket> ProcessSentPacket(
      const SentPacketInfo& sent_packet);

  std::optional<TransportPacketsFeedback> ProcessTransportFeedback(
      const rtcp::TransportFeedback& feedback,
      Timestamp feedback_receive_time);

  std::optional<TransportPacketsFeedback> ProcessCongestionControlFeedback(
      const rtcp::CongestionControlFeedback& feedback,
      Timestamp feedback_receive_time);

  void SetNetworkRoute(const NetworkRoute& network_route);

  DataSize GetOutstandingData() const;

 private:
  enum class SendTimeHistoryStatus { kNotAdded, kOk, kDuplicate };

  struct SsrcAndRtpSequencenumber {
    uint32_t ssrc;
    uint16_t rtp_sequence_number;
  };

  static uint64_t MakeRtpKey(uint32_t ssrc, uint16_t rtp_sequence_number) {
    return (static_cast<uint64_t>(ssrc) << 16) | rtp_sequence_number;
  }

  // Bounded power-of-two ring buffer (up to kMaxRingCap slots) indexed by
  // monotonically increasing 64-bit transport sequence numbers, with a cold
  // std::map spill for rare long-lived lost packets older than kMaxRingCap.
  // Eliminates per-packet RB-tree allocations on the 99%+ normal path while
  // keeping peak memory strictly bounded even under sustained packet loss.
  class FeedbackRing {
   public:
    static constexpr size_t kInitialRingCap = 256;
    static constexpr size_t kMaxRingCap = 2048;

    bool empty() const { return ring_count_ == 0 && cold_.empty(); }

    const PacketFeedback& Oldest() const {
      if (!cold_.empty()) {
        if (ring_count_ == 0 || cold_.begin()->first < ring_min_seq_) {
          return cold_.begin()->second;
        }
      }
      return slots_[static_cast<size_t>(ring_min_seq_) & mask_].feedback;
    }

    void PopOldest() {
      if (!cold_.empty() &&
          (ring_count_ == 0 || cold_.begin()->first < ring_min_seq_)) {
        cold_.erase(cold_.begin());
        return;
      }
      EraseFromRing(ring_min_seq_);
    }

    PacketFeedback* Find(int64_t seq) {
      if (ring_count_ > 0 && seq >= ring_min_seq_ && seq <= ring_max_seq_) {
        Slot& slot = slots_[static_cast<size_t>(seq) & mask_];
        if (slot.occupied && slot.seq == seq) {
          return &slot.feedback;
        }
      }
      if (!cold_.empty()) {
        auto it = cold_.find(seq);
        if (it != cold_.end()) {
          return &it->second;
        }
      }
      return nullptr;
    }

    void InsertMonotonic(int64_t seq, PacketFeedback feedback) {
      if (slots_.empty()) {
        slots_.resize(kInitialRingCap);
        mask_ = slots_.size() - 1;
      }
      if (ring_count_ == 0) {
        ring_min_seq_ = seq;
        ring_max_seq_ = seq;
      } else if (static_cast<uint64_t>(seq - ring_min_seq_) >= slots_.size()) {
        if (slots_.size() < kMaxRingCap) {
          GrowUpToMax(seq);
        }
        // Spill any still-occupied ring entries that collide with the new
        // window [seq - slots_.size() + 1, seq] into `cold_`.
        const int64_t new_floor =
            seq - static_cast<int64_t>(slots_.size()) + 1;
        if (ring_min_seq_ < new_floor) {
          int64_t spill_hi = std::min(ring_max_seq_, new_floor - 1);
          for (int64_t s = ring_min_seq_; s <= spill_hi; ++s) {
            Slot& old = slots_[static_cast<size_t>(s) & mask_];
            if (old.occupied && old.seq == s) {
              cold_.emplace(s, std::move(old.feedback));
              old.occupied = false;
              --ring_count_;
            }
          }
          if (ring_count_ == 0) {
            ring_min_seq_ = seq;
          } else {
            ring_min_seq_ = new_floor;
            AdvanceRingMin();
          }
        }
      }
      Slot& dst = slots_[static_cast<size_t>(seq) & mask_];
      dst.seq = seq;
      dst.occupied = true;
      dst.feedback = std::move(feedback);
      ring_max_seq_ = seq;
      ++ring_count_;
    }

    void Erase(int64_t seq) {
      if (ring_count_ > 0 && seq >= ring_min_seq_ && seq <= ring_max_seq_) {
        Slot& slot = slots_[static_cast<size_t>(seq) & mask_];
        if (slot.occupied && slot.seq == seq) {
          EraseFromRing(seq);
          return;
        }
      }
      if (!cold_.empty()) {
        cold_.erase(seq);
      }
    }

    template <typename Fn>
    void ForEachInRange(int64_t lo, int64_t hi, Fn&& fn) {
      if (lo > hi) {
        return;
      }
      if (!cold_.empty()) {
        auto it = cold_.lower_bound(lo);
        auto end = cold_.upper_bound(hi);
        for (; it != end; ++it) {
          fn(it->second);
        }
      }
      if (ring_count_ > 0) {
        int64_t rlo = std::max(lo, ring_min_seq_);
        int64_t rhi = std::min(hi, ring_max_seq_);
        for (int64_t s = rlo; s <= rhi; ++s) {
          Slot& slot = slots_[static_cast<size_t>(s) & mask_];
          if (slot.occupied && slot.seq == s) {
            fn(slot.feedback);
          }
        }
      }
    }

   private:
    struct Slot {
      int64_t seq = -1;
      bool occupied = false;
      PacketFeedback feedback;
    };

    void AdvanceRingMin() {
      while (ring_min_seq_ <= ring_max_seq_ &&
             !slots_[static_cast<size_t>(ring_min_seq_) & mask_].occupied) {
        ++ring_min_seq_;
      }
    }

    void EraseFromRing(int64_t seq) {
      Slot& slot = slots_[static_cast<size_t>(seq) & mask_];
      slot.occupied = false;
      --ring_count_;
      if (ring_count_ > 0 && seq == ring_min_seq_) {
        ++ring_min_seq_;
        AdvanceRingMin();
      }
    }

    void GrowUpToMax(int64_t seq) {
      size_t needed = static_cast<size_t>(seq - ring_min_seq_) + 1;
      size_t new_cap = slots_.size() * 2;
      while (new_cap < needed && new_cap < kMaxRingCap) {
        new_cap *= 2;
      }
      if (new_cap > kMaxRingCap) {
        new_cap = kMaxRingCap;
      }
      size_t new_mask = new_cap - 1;
      std::vector<Slot> grown(new_cap);
      // Spill entries older than what the grown ring can hold together with
      // `seq` before copying the remaining entries into `grown`.
      int64_t new_floor = seq - static_cast<int64_t>(new_cap) + 1;
      int64_t new_min = -1;
      for (int64_t s = ring_min_seq_; s <= ring_max_seq_; ++s) {
        Slot& old = slots_[static_cast<size_t>(s) & mask_];
        if (!old.occupied || old.seq != s) {
          continue;
        }
        if (s < new_floor) {
          cold_.emplace(s, std::move(old.feedback));
          --ring_count_;
        } else {
          if (new_min < 0) {
            new_min = s;
          }
          grown[static_cast<size_t>(s) & new_mask] = std::move(old);
        }
      }
      slots_ = std::move(grown);
      mask_ = new_mask;
      if (ring_count_ == 0) {
        ring_min_seq_ = seq;
      } else {
        ring_min_seq_ = new_min;
      }
    }

    std::vector<Slot> slots_;
    size_t mask_ = 0;
    size_t ring_count_ = 0;
    int64_t ring_min_seq_ = 0;
    int64_t ring_max_seq_ = -1;
    std::map<int64_t, PacketFeedback> cold_;
  };

  std::optional<PacketFeedback> RetrievePacketFeedback(
      int64_t transport_seq_num,
      bool received);
  std::optional<PacketFeedback> RetrievePacketFeedback(
      const SsrcAndRtpSequencenumber& key,
      bool received);
  std::optional<TransportPacketsFeedback> ToTransportFeedback(
      std::vector<PacketResult> packet_results,
      Timestamp feedback_receive_time,
      bool supports_ecn);

  DataSize pending_untracked_size_ = DataSize::Zero();
  Timestamp last_send_time_ = Timestamp::MinusInfinity();
  Timestamp last_untracked_send_time_ = Timestamp::MinusInfinity();
  RtpSequenceNumberUnwrapper seq_num_unwrapper_;

  // Sequence numbers are never negative, using -1 as it always < a real
  // sequence number.
  int64_t last_ack_seq_num_ = -1;
  std::optional<int64_t> highest_added_seq_num_;
  InFlightBytesTracker in_flight_;
  NetworkRoute network_route_;

  Timestamp current_offset_ = Timestamp::MinusInfinity();

  // `last_transport_feedback_base_time` is only used for transport feedback to

  Timestamp last_transport_feedback_base_time_ = Timestamp::MinusInfinity();
  // Used by RFC 8888 congestion control feedback to track base time.
  std::optional<uint32_t> last_feedback_compact_ntp_time_;

  // Map packed (SSRC, RTP sequence number) to transport sequence number.
  absl::flat_hash_map<uint64_t, int64_t /*transport_sequence_number*/>
      rtp_to_transport_sequence_number_;
  FeedbackRing history_;
};

}  // namespace webrtc

#endif  // MODULES_CONGESTION_CONTROLLER_RTP_TRANSPORT_FEEDBACK_ADAPTER_H_
