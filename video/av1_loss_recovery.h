/*
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS. All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef VIDEO_AV1_LOSS_RECOVERY_H_
#define VIDEO_AV1_LOSS_RECOVERY_H_

#include <cstdint>
#include <optional>

#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "modules/video_coding/nack_requester.h"
#include "rtc_base/numerics/sequence_number_util.h"

namespace webrtc {

// At high packet rates a missing AV1 fragment can block the reference chain
// until the packet buffer wraps. Allow one early request per stalled chain.
class Av1LossRecovery {
 public:
  void OnContinuousFrame(int64_t picture_id) {
    if (!continuous_id_ || picture_id > *continuous_id_) {
      continuous_id_ = picture_id;
      gap_.reset();
      armed_ = true;
    }
  }

  void OnKeyFrameRequest(Timestamp now) {
    armed_ = false;
    next_request_ = now + TimeDelta::Seconds(1);
  }

  // Called on fresh media markers after inserting the packet, so that a
  // repair or a newly continuous frame can cancel a pending request first.
  bool ShouldRequestKeyFrame(Timestamp now,
                             uint16_t seq_num,
                             int frames_seen,
                             std::optional<NackRequester::NackStatus> oldest,
                             bool receiving_keyframe) {
    if (!armed_ || !oldest || oldest->retries == 0) {
      gap_.reset();
      return false;
    }
    if (!gap_ || oldest->seq_num != gap_->seq_num) {
      gap_ = Gap{now, oldest->seq_num, frames_seen};
      return false;
    }
    // Let RTX try at least three round trips. Require both packet pressure
    // and distinct timestamps to exclude a single large or static frame.
    return !receiving_keyframe && now >= next_request_ &&
           now - gap_->since >= TimeDelta::Millis(300) &&
           oldest->retries >= 4 && frames_seen - gap_->frames_seen >= 3 &&
           AheadOf(seq_num, gap_->seq_num) &&
           ForwardDiff(gap_->seq_num, seq_num) >= 256;
  }

 private:
  struct Gap {
    Timestamp since;
    uint16_t seq_num;
    int frames_seen;
  };
  std::optional<int64_t> continuous_id_;
  std::optional<Gap> gap_;
  Timestamp next_request_ = Timestamp::MinusInfinity();
  bool armed_ = false;
};

}  // namespace webrtc

#endif  // VIDEO_AV1_LOSS_RECOVERY_H_
