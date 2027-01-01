/*
 *  Copyright (c) 2016 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_VIDEO_CODING_NACK_REQUESTER_H_
#define MODULES_VIDEO_CODING_NACK_REQUESTER_H_

#include <stdint.h>

#include <cstddef>
#include <optional>
#include <vector>

#include "api/field_trials_view.h"
#include "api/sequence_checker.h"
#include "api/task_queue/pending_task_safety_flag.h"
#include "api/task_queue/task_queue_base.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "modules/include/module_common_types.h"
#include "modules/video_coding/histogram.h"
#include "rtc_base/numerics/sequence_number_util.h"
#include "rtc_base/system/no_unique_address.h"
#include "rtc_base/task_utils/repeating_task.h"
#include "rtc_base/thread_annotations.h"
#include "system_wrappers/include/clock.h"

namespace webrtc {

class NackRequesterBase {
 public:
  virtual ~NackRequesterBase() = default;
  virtual void ProcessNacks() = 0;
};

class NackPeriodicProcessor {
 public:
  static constexpr TimeDelta kUpdateInterval = TimeDelta::Millis(20);
  explicit NackPeriodicProcessor(TimeDelta update_interval = kUpdateInterval);
  ~NackPeriodicProcessor();
  void RegisterNackModule(NackRequesterBase* module);
  void UnregisterNackModule(NackRequesterBase* module);

 private:
  void ProcessNackModules() RTC_RUN_ON(sequence_);

  const TimeDelta update_interval_;
  RepeatingTaskHandle repeating_task_ RTC_GUARDED_BY(sequence_);
  std::vector<NackRequesterBase*> modules_ RTC_GUARDED_BY(sequence_);
  RTC_NO_UNIQUE_ADDRESS SequenceChecker sequence_;
};

class ScopedNackPeriodicProcessorRegistration {
 public:
  ScopedNackPeriodicProcessorRegistration(NackRequesterBase* module,
                                          NackPeriodicProcessor* processor);
  ~ScopedNackPeriodicProcessorRegistration();

 private:
  NackRequesterBase* const module_;
  NackPeriodicProcessor* const processor_;
};

class NackRequester final : public NackRequesterBase {
 public:
  NackRequester(TaskQueueBase* current_queue,
                NackPeriodicProcessor* periodic_processor,
                Clock* clock,
                NackSender* nack_sender,
                KeyFrameRequestSender* keyframe_request_sender,
                const FieldTrialsView& field_trials);
  ~NackRequester() override;

  void ProcessNacks() override;

  int OnReceivedPacket(uint16_t seq_num);
  int OnReceivedPacket(uint16_t seq_num, bool is_recovered);

  void ClearUpTo(uint16_t seq_num);
  void UpdateRtt(int64_t rtt_ms);

  struct NackStatus {
    uint16_t seq_num;
    int retries;
  };
  // Snapshot of the oldest outstanding request in sequence number order.
  std::optional<NackStatus> OldestNack() const;

 private:
  // Which fields to consider when deciding which packet to nack in
  // GetNackBatch.
  enum NackFilterOptions { kSeqNumOnly, kTimeOnly };

  // This class holds the sequence number of the packet that is in the nack list
  // as well as the meta data about when it should be nacked and how many times
  // we have tried to nack this packet.
  struct NackInfo {
    Timestamp sent_at_time = Timestamp::MinusInfinity();
    int retries = 0;
    uint16_t seq_num = 0;
    uint16_t send_at_seq_num = 0;
  };

  using NackList = std::vector<NackInfo>;
  using RecoveredList = std::vector<uint16_t>;

  bool NackListEmpty() const RTC_EXCLUSIVE_LOCKS_REQUIRED(worker_thread_) {
    return nack_list_head_ == nack_list_.size();
  }
  size_t NackListSize() const RTC_EXCLUSIVE_LOCKS_REQUIRED(worker_thread_) {
    return nack_list_.size() - nack_list_head_;
  }
  bool RecoveredListEmpty() const RTC_EXCLUSIVE_LOCKS_REQUIRED(worker_thread_) {
    return recovered_list_head_ == recovered_list_.size();
  }
  size_t RecoveredListSize() const
      RTC_EXCLUSIVE_LOCKS_REQUIRED(worker_thread_) {
    return recovered_list_.size() - recovered_list_head_;
  }

  NackList::iterator NackListLowerBound(uint16_t seq_num)
      RTC_EXCLUSIVE_LOCKS_REQUIRED(worker_thread_);
  void EraseNackPrefix(size_t count)
      RTC_EXCLUSIVE_LOCKS_REQUIRED(worker_thread_);
  void CompactNackList() RTC_EXCLUSIVE_LOCKS_REQUIRED(worker_thread_);
  void MaybeReclaimNackCapacity() RTC_EXCLUSIVE_LOCKS_REQUIRED(worker_thread_);

  RecoveredList::iterator RecoveredListLowerBound(uint16_t seq_num)
      RTC_EXCLUSIVE_LOCKS_REQUIRED(worker_thread_);
  bool RecoveredListContains(uint16_t seq_num) const
      RTC_EXCLUSIVE_LOCKS_REQUIRED(worker_thread_);
  void EraseRecoveredPrefix(size_t count)
      RTC_EXCLUSIVE_LOCKS_REQUIRED(worker_thread_);
  void CompactRecoveredList() RTC_EXCLUSIVE_LOCKS_REQUIRED(worker_thread_);
  void MaybeReclaimRecoveredCapacity()
      RTC_EXCLUSIVE_LOCKS_REQUIRED(worker_thread_);

  void AddPacketsToNack(uint16_t seq_num_start, uint16_t seq_num_end)
      RTC_EXCLUSIVE_LOCKS_REQUIRED(worker_thread_);

  void FillNackBatch(NackFilterOptions options,
                     std::vector<uint16_t>* nack_batch)
      RTC_EXCLUSIVE_LOCKS_REQUIRED(worker_thread_);

  // Update the reordering distribution.
  void UpdateReorderingStatistics(uint16_t seq_num)
      RTC_EXCLUSIVE_LOCKS_REQUIRED(worker_thread_);

  // Returns how many packets we have to wait in order to receive the packet
  // with probability `probabilty` or higher.
  int WaitNumberOfPackets(float probability) const
      RTC_EXCLUSIVE_LOCKS_REQUIRED(worker_thread_);

  TaskQueueBase* const worker_thread_;
  Clock* const clock_;
  NackSender* const nack_sender_;
  KeyFrameRequestSender* const keyframe_request_sender_;

  // Contiguous sorted storage ordered by DescendingSeqNumComp<uint16_t>
  // (oldest sequence number at `*_head_`, newest at `back()`).
  NackList nack_list_ RTC_GUARDED_BY(worker_thread_);
  size_t nack_list_head_ RTC_GUARDED_BY(worker_thread_) = 0;
  RecoveredList recovered_list_ RTC_GUARDED_BY(worker_thread_);
  size_t recovered_list_head_ RTC_GUARDED_BY(worker_thread_) = 0;
  std::vector<uint16_t> nack_batch_scratch_ RTC_GUARDED_BY(worker_thread_);
  video_coding::Histogram reordering_histogram_ RTC_GUARDED_BY(worker_thread_);
  bool initialized_ RTC_GUARDED_BY(worker_thread_);
  uint16_t newest_seq_num_ RTC_GUARDED_BY(worker_thread_);
  uint16_t pending_seq_num_nacks_ RTC_GUARDED_BY(worker_thread_) = 0;
  TimeDelta rtt_ RTC_GUARDED_BY(worker_thread_);

  ScopedNackPeriodicProcessorRegistration processor_registration_;

  // Used to signal destruction to potentially pending tasks.
  ScopedTaskSafety task_safety_;
};

}  // namespace webrtc

#endif  // MODULES_VIDEO_CODING_NACK_REQUESTER_H_
