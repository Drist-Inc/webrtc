/*
 *  Copyright (c) 2016 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/video_coding/nack_requester.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <utility>
#include <vector>

#include "api/field_trials_view.h"
#include "api/sequence_checker.h"
#include "api/task_queue/task_queue_base.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "modules/include/module_common_types.h"
#include "rtc_base/checks.h"
#include "rtc_base/logging.h"
#include "rtc_base/numerics/mod_ops.h"
#include "rtc_base/numerics/sequence_number_util.h"
#include "rtc_base/task_utils/repeating_task.h"
#include "system_wrappers/include/clock.h"

namespace webrtc {

namespace {
constexpr int kMaxPacketAge = 10'000;
constexpr int kMaxNackPackets = 1000;
constexpr TimeDelta kDefaultRtt = TimeDelta::Millis(100);
// Number of times a packet can be nacked before giving up. Nack is sent at most
// every RTT.
constexpr int kMaxNackRetries = 100;
constexpr int kMaxReorderedPackets = 128;
constexpr int kNumReorderingBuckets = 10;
constexpr size_t kCompactHeadThreshold = 64;
constexpr size_t kMaxRetainedCapacity = 64;
constexpr size_t kShrinkCapacityThreshold = 128;
constexpr size_t kShrinkActiveThreshold = 32;

}  // namespace

NackPeriodicProcessor::NackPeriodicProcessor(TimeDelta update_interval)
    : update_interval_(update_interval) {}

NackPeriodicProcessor::~NackPeriodicProcessor() {}

void NackPeriodicProcessor::RegisterNackModule(NackRequesterBase* module) {
  RTC_DCHECK_RUN_ON(&sequence_);
  modules_.push_back(module);
  if (modules_.size() != 1)
    return;
  repeating_task_ = RepeatingTaskHandle::DelayedStart(
      TaskQueueBase::Current(), update_interval_, [this] {
        RTC_DCHECK_RUN_ON(&sequence_);
        ProcessNackModules();
        return update_interval_;
      });
}

void NackPeriodicProcessor::UnregisterNackModule(NackRequesterBase* module) {
  RTC_DCHECK_RUN_ON(&sequence_);
  auto it = std::find(modules_.begin(), modules_.end(), module);
  RTC_DCHECK(it != modules_.end());
  modules_.erase(it);
  if (modules_.empty())
    repeating_task_.Stop();
}

void NackPeriodicProcessor::ProcessNackModules() {
  RTC_DCHECK_RUN_ON(&sequence_);
  for (NackRequesterBase* module : modules_)
    module->ProcessNacks();
}

ScopedNackPeriodicProcessorRegistration::
    ScopedNackPeriodicProcessorRegistration(NackRequesterBase* module,
                                            NackPeriodicProcessor* processor)
    : module_(module), processor_(processor) {
  processor_->RegisterNackModule(module_);
}

ScopedNackPeriodicProcessorRegistration::
    ~ScopedNackPeriodicProcessorRegistration() {
  processor_->UnregisterNackModule(module_);
}

NackRequester::NackRequester(TaskQueueBase* current_queue,
                             NackPeriodicProcessor* periodic_processor,
                             Clock* clock,
                             NackSender* nack_sender,
                             KeyFrameRequestSender* keyframe_request_sender,
                             const FieldTrialsView& field_trials)
    : worker_thread_(current_queue),
      clock_(clock),
      nack_sender_(nack_sender),
      keyframe_request_sender_(keyframe_request_sender),
      reordering_histogram_(kNumReorderingBuckets, kMaxReorderedPackets),
      initialized_(false),
      newest_seq_num_(0),
      rtt_(kDefaultRtt),
      processor_registration_(this, periodic_processor) {
  RTC_DCHECK(clock_);
  RTC_DCHECK(nack_sender_);
  RTC_DCHECK(keyframe_request_sender_);
  RTC_DCHECK(worker_thread_);
  RTC_DCHECK(worker_thread_->IsCurrent());
}

NackRequester::~NackRequester() {
  RTC_DCHECK_RUN_ON(worker_thread_);
}

void NackRequester::ProcessNacks() {
  RTC_DCHECK_RUN_ON(worker_thread_);
  if (NackListEmpty()) {
    return;
  }
  std::vector<uint16_t> nack_batch = std::move(nack_batch_scratch_);
  nack_batch.clear();
  FillNackBatch(kTimeOnly, &nack_batch);
  if (!nack_batch.empty()) {
    // This batch of NACKs is triggered externally; there is no external
    // initiator who can batch them with other feedback messages.
    nack_sender_->SendNack(nack_batch, /*buffering_allowed=*/false);
  }
  if (nack_batch.capacity() <= kMaxRetainedCapacity) {
    nack_batch_scratch_ = std::move(nack_batch);
  }
}

int NackRequester::OnReceivedPacket(uint16_t seq_num) {
  RTC_DCHECK_RUN_ON(worker_thread_);
  return OnReceivedPacket(seq_num, false);
}

int NackRequester::OnReceivedPacket(uint16_t seq_num, bool is_recovered) {
  RTC_DCHECK_RUN_ON(worker_thread_);
  // Fast path: in-order zero-loss packet avoids lower_bound, erase,
  // GetNackBatch, and clock_->CurrentTime().
  if (initialized_ && !is_recovered && NackListEmpty() &&
      seq_num == static_cast<uint16_t>(newest_seq_num_ + 1)) {
    newest_seq_num_ = seq_num;
    return 0;
  }

  // TODO(philipel): When the packet includes information whether it is
  //                 retransmitted or not, use that value instead. For
  //                 now set it to true, which will cause the reordering
  //                 statistics to never be updated.
  bool is_retransmitted = true;

  if (!initialized_) {
    newest_seq_num_ = seq_num;
    initialized_ = true;
    return 0;
  }

  // Since the `newest_seq_num_` is a packet we have actually received we know
  // that packet has never been Nacked.
  if (seq_num == newest_seq_num_)
    return 0;

  if (AheadOf(newest_seq_num_, seq_num)) {
    // An out of order packet has been received.
    int nacks_sent_for_packet = 0;
    if (!NackListEmpty()) {
      auto nack_list_it = NackListLowerBound(seq_num);
      if (nack_list_it != nack_list_.end() &&
          nack_list_it->seq_num == seq_num) {
        nacks_sent_for_packet = nack_list_it->retries;
        if (nack_list_it->sent_at_time.IsInfinite()) {
          --pending_seq_num_nacks_;
        }
        if (nack_list_it == nack_list_.begin() + nack_list_head_) {
          ++nack_list_head_;
          if (nack_list_head_ == nack_list_.size()) {
            nack_list_.clear();
            nack_list_head_ = 0;
            if (nack_list_.capacity() > kMaxRetainedCapacity) {
              NackList().swap(nack_list_);
            }
          } else if (nack_list_head_ >= kCompactHeadThreshold &&
                     nack_list_head_ * 2 >= nack_list_.size()) {
            CompactNackList();
          }
        } else {
          nack_list_.erase(nack_list_it);
          if (NackListEmpty()) {
            nack_list_.clear();
            nack_list_head_ = 0;
            if (nack_list_.capacity() > kMaxRetainedCapacity) {
              NackList().swap(nack_list_);
            }
          }
        }
      }
    }
    if (!is_retransmitted)
      UpdateReorderingStatistics(seq_num);
    return nacks_sent_for_packet;
  }

  if (is_recovered) {
    if (RecoveredListEmpty() || AheadOf(seq_num, recovered_list_.back())) {
      if (recovered_list_head_ > 0 &&
          recovered_list_.size() == recovered_list_.capacity()) {
        CompactRecoveredList();
      }
      recovered_list_.push_back(seq_num);
    } else {
      auto pos = RecoveredListLowerBound(seq_num);
      if (pos == recovered_list_.end() || *pos != seq_num) {
        if (recovered_list_head_ > 0 &&
            recovered_list_.size() == recovered_list_.capacity()) {
          CompactRecoveredList();
          pos = RecoveredListLowerBound(seq_num);
        }
        recovered_list_.insert(pos, seq_num);
      }
    }

    // Remove old ones so we don't accumulate recovered packets.
    auto it =
        RecoveredListLowerBound(static_cast<uint16_t>(seq_num - kMaxPacketAge));
    EraseRecoveredPrefix(static_cast<size_t>(
        it - (recovered_list_.begin() + recovered_list_head_)));

    // Do not send nack for packets recovered by FEC or RTX.
    return 0;
  }

  AddPacketsToNack(static_cast<uint16_t>(newest_seq_num_ + 1), seq_num);
  newest_seq_num_ = seq_num;

  // Are there any nacks that are waiting for this seq_num.
  if (pending_seq_num_nacks_ > 0) {
    std::vector<uint16_t> nack_batch = std::move(nack_batch_scratch_);
    nack_batch.clear();
    FillNackBatch(kSeqNumOnly, &nack_batch);
    if (!nack_batch.empty()) {
      // This batch of NACKs is triggered externally; the initiator can
      // batch them with other feedback messages.
      nack_sender_->SendNack(nack_batch, /*buffering_allowed=*/true);
    }
    if (nack_batch.capacity() <= kMaxRetainedCapacity) {
      nack_batch_scratch_ = std::move(nack_batch);
    }
  }

  return 0;
}

void NackRequester::ClearUpTo(uint16_t seq_num) {
  // TODO(bugs.webrtc.org/11993): This method is actually called on the worker
  // thread even though the caller stack to this call passes thread checkers
  // indicating they belong to the network thread. The inline execution below
  // needs to be posted to the worker thread if callers migrate to the network
  // thread.
  RTC_DCHECK_RUN_ON(worker_thread_);
  if (!NackListEmpty()) {
    auto it = NackListLowerBound(seq_num);
    EraseNackPrefix(
        static_cast<size_t>(it - (nack_list_.begin() + nack_list_head_)));
  }
  MaybeReclaimNackCapacity();

  if (!RecoveredListEmpty()) {
    auto it = RecoveredListLowerBound(seq_num);
    EraseRecoveredPrefix(static_cast<size_t>(
        it - (recovered_list_.begin() + recovered_list_head_)));
  }
  MaybeReclaimRecoveredCapacity();
}

void NackRequester::UpdateRtt(int64_t rtt_ms) {
  RTC_DCHECK_RUN_ON(worker_thread_);
  rtt_ = TimeDelta::Millis(rtt_ms);
}

std::optional<NackRequester::NackStatus> NackRequester::OldestNack() const {
  RTC_DCHECK_RUN_ON(worker_thread_);
  if (NackListEmpty()) {
    return std::nullopt;
  }
  const NackInfo& oldest = nack_list_[nack_list_head_];
  return NackStatus{oldest.seq_num, oldest.retries};
}

NackRequester::NackList::iterator NackRequester::NackListLowerBound(
    uint16_t seq_num) {
  return std::lower_bound(nack_list_.begin() + nack_list_head_,
                          nack_list_.end(), seq_num,
                          [](const NackInfo& info, uint16_t s) {
                            return AheadOf(s, info.seq_num);
                          });
}

void NackRequester::EraseNackPrefix(size_t count) {
  if (count == 0) {
    return;
  }
  if (pending_seq_num_nacks_ > 0) {
    for (size_t i = nack_list_head_; i < nack_list_head_ + count; ++i) {
      if (nack_list_[i].sent_at_time.IsInfinite()) {
        --pending_seq_num_nacks_;
      }
    }
  }
  nack_list_head_ += count;
  if (nack_list_head_ == nack_list_.size()) {
    nack_list_.clear();
    nack_list_head_ = 0;
    RTC_DCHECK_EQ(pending_seq_num_nacks_, 0u);
  } else if (nack_list_head_ >= kCompactHeadThreshold &&
             nack_list_head_ * 2 >= nack_list_.size()) {
    CompactNackList();
  }
}

void NackRequester::CompactNackList() {
  if (nack_list_head_ == 0) {
    return;
  }
  const size_t active = NackListSize();
  if (active == 0) {
    nack_list_.clear();
  } else {
    std::move(nack_list_.begin() + nack_list_head_, nack_list_.end(),
              nack_list_.begin());
    nack_list_.resize(active);
  }
  nack_list_head_ = 0;
}

void NackRequester::MaybeReclaimNackCapacity() {
  if (NackListEmpty()) {
    nack_list_.clear();
    nack_list_head_ = 0;
    if (nack_list_.capacity() > kMaxRetainedCapacity) {
      NackList().swap(nack_list_);
    }
  } else if (nack_list_.capacity() > kShrinkCapacityThreshold &&
             NackListSize() <= kShrinkActiveThreshold) {
    NackList(nack_list_.begin() + nack_list_head_, nack_list_.end())
        .swap(nack_list_);
    nack_list_head_ = 0;
  }
}

NackRequester::RecoveredList::iterator NackRequester::RecoveredListLowerBound(
    uint16_t seq_num) {
  return std::lower_bound(recovered_list_.begin() + recovered_list_head_,
                          recovered_list_.end(), seq_num,
                          DescendingSeqNumComp<uint16_t>());
}

bool NackRequester::RecoveredListContains(uint16_t seq_num) const {
  auto it = std::lower_bound(recovered_list_.begin() + recovered_list_head_,
                             recovered_list_.end(), seq_num,
                             DescendingSeqNumComp<uint16_t>());
  return it != recovered_list_.end() && *it == seq_num;
}

void NackRequester::EraseRecoveredPrefix(size_t count) {
  if (count == 0) {
    return;
  }
  recovered_list_head_ += count;
  if (recovered_list_head_ == recovered_list_.size()) {
    recovered_list_.clear();
    recovered_list_head_ = 0;
  } else if (recovered_list_head_ >= kCompactHeadThreshold &&
             recovered_list_head_ * 2 >= recovered_list_.size()) {
    CompactRecoveredList();
  }
}

void NackRequester::CompactRecoveredList() {
  if (recovered_list_head_ == 0) {
    return;
  }
  const size_t active = RecoveredListSize();
  if (active == 0) {
    recovered_list_.clear();
  } else {
    std::move(recovered_list_.begin() + recovered_list_head_,
              recovered_list_.end(), recovered_list_.begin());
    recovered_list_.resize(active);
  }
  recovered_list_head_ = 0;
}

void NackRequester::MaybeReclaimRecoveredCapacity() {
  if (RecoveredListEmpty()) {
    recovered_list_.clear();
    recovered_list_head_ = 0;
    if (recovered_list_.capacity() > kMaxRetainedCapacity) {
      RecoveredList().swap(recovered_list_);
    }
  } else if (recovered_list_.capacity() > kShrinkCapacityThreshold &&
             RecoveredListSize() <= kShrinkActiveThreshold) {
    RecoveredList(recovered_list_.begin() + recovered_list_head_,
                  recovered_list_.end())
        .swap(recovered_list_);
    recovered_list_head_ = 0;
  }
}

void NackRequester::AddPacketsToNack(uint16_t seq_num_start,
                                     uint16_t seq_num_end) {
  // Called on worker_thread_.
  // Remove old packets.
  if (!NackListEmpty()) {
    auto it =
        NackListLowerBound(static_cast<uint16_t>(seq_num_end - kMaxPacketAge));
    EraseNackPrefix(
        static_cast<size_t>(it - (nack_list_.begin() + nack_list_head_)));
  }

  uint16_t num_new_nacks = ForwardDiff(seq_num_start, seq_num_end);
  if (NackListSize() + num_new_nacks > kMaxNackPackets) {
    nack_list_.clear();
    nack_list_head_ = 0;
    pending_seq_num_nacks_ = 0;
    MaybeReclaimNackCapacity();
    RTC_LOG(LS_WARNING) << "NACK list full, clearing NACK"
                           " list and requesting keyframe.";
    keyframe_request_sender_->RequestKeyFrame();
    return;
  }

  if (num_new_nacks == 0) {
    return;
  }

  if (nack_list_head_ > 0 &&
      nack_list_.size() + num_new_nacks > nack_list_.capacity()) {
    CompactNackList();
  }

  const uint16_t wait_packets = static_cast<uint16_t>(WaitNumberOfPackets(0.5));
  const bool has_recovered = !RecoveredListEmpty();
  for (uint16_t seq_num = seq_num_start; seq_num != seq_num_end; ++seq_num) {
    // Do not send nack for packets that are already recovered by FEC or RTX
    if (has_recovered && RecoveredListContains(seq_num)) {
      continue;
    }
    NackInfo nack_info = {
        .sent_at_time = Timestamp::MinusInfinity(),
        .retries = 0,
        .seq_num = seq_num,
        .send_at_seq_num = static_cast<uint16_t>(seq_num + wait_packets)};
    if (NackListEmpty() || AheadOf(seq_num, nack_list_.back().seq_num)) {
      nack_list_.push_back(nack_info);
    } else {
      auto pos = NackListLowerBound(seq_num);
      RTC_DCHECK(pos == nack_list_.end() || pos->seq_num != seq_num);
      nack_list_.insert(pos, nack_info);
    }
    ++pending_seq_num_nacks_;
  }
}

void NackRequester::FillNackBatch(NackFilterOptions options,
                                  std::vector<uint16_t>* nack_batch) {
  // Called on worker_thread_.
  if (NackListEmpty()) {
    return;
  }
  const bool consider_seq_num = options != kTimeOnly;
  const bool consider_timestamp = options != kSeqNumOnly;
  if (!consider_timestamp && pending_seq_num_nacks_ == 0) {
    return;
  }

  std::optional<Timestamp> now;
  if (consider_timestamp) {
    now = clock_->CurrentTime();
  }

  size_t write_idx = nack_list_head_;
  const size_t end_idx = nack_list_.size();
  for (size_t read_idx = nack_list_head_; read_idx < end_idx; ++read_idx) {
    NackInfo& info = nack_list_[read_idx];
    const bool is_infinite = info.sent_at_time.IsInfinite();
    const bool nack_on_seq_num_passed =
        consider_seq_num && is_infinite &&
        AheadOrAt(newest_seq_num_, info.send_at_seq_num);
    const bool nack_on_rtt_passed =
        consider_timestamp && (*now - info.sent_at_time >= rtt_);
    if (nack_on_seq_num_passed || nack_on_rtt_passed) {
      if (!now.has_value()) {
        now = clock_->CurrentTime();
      }
      nack_batch->emplace_back(info.seq_num);
      ++info.retries;
      if (is_infinite) {
        --pending_seq_num_nacks_;
      }
      info.sent_at_time = *now;
      if (info.retries >= kMaxNackRetries) {
        RTC_LOG(LS_WARNING) << "Sequence number " << info.seq_num
                            << " removed from NACK list due to max retries.";
        continue;
      }
    }
    if (write_idx != read_idx) {
      nack_list_[write_idx] = info;
    }
    ++write_idx;
  }

  if (write_idx == nack_list_head_) {
    nack_list_.clear();
    nack_list_head_ = 0;
    RTC_DCHECK_EQ(pending_seq_num_nacks_, 0u);
    if (nack_list_.capacity() > kMaxRetainedCapacity) {
      NackList().swap(nack_list_);
    }
  } else {
    nack_list_.resize(write_idx);
  }
}

void NackRequester::UpdateReorderingStatistics(uint16_t seq_num) {
  // Running on worker_thread_.
  RTC_DCHECK(AheadOf(newest_seq_num_, seq_num));
  uint16_t diff = ReverseDiff(newest_seq_num_, seq_num);
  reordering_histogram_.Add(diff);
}

int NackRequester::WaitNumberOfPackets(float probability) const {
  // Called on worker_thread_;
  if (reordering_histogram_.NumValues() == 0)
    return 0;
  return reordering_histogram_.InverseCdf(probability);
}

}  // namespace webrtc
