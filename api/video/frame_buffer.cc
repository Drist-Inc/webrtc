/*
 *  Copyright (c) 2021 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "api/video/frame_buffer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <utility>

#include "absl/container/inlined_vector.h"
#include "api/field_trials_view.h"
#include "api/video/encoded_frame.h"
#include "rtc_base/checks.h"
#include "rtc_base/logging.h"
#include "rtc_base/numerics/sequence_number_util.h"

namespace webrtc {
namespace {
bool ValidReferences(const EncodedFrame& frame) {
  // All references must point backwards, and duplicates are not allowed.
  const size_t num_refs = frame.num_references;
  if (num_refs == 0) {
    return true;
  }
  const int64_t frame_id = frame.Id();
  if (num_refs == 1) {
    return frame.references[0] < frame_id;
  }
  for (size_t i = 0; i < num_refs; ++i) {
    const int64_t ref = frame.references[i];
    if (ref >= frame_id)
      return false;

    for (size_t j = i + 1; j < num_refs; ++j) {
      if (ref == frame.references[j])
        return false;
    }
  }

  return true;
}

// Since FrameBuffer::FrameInfo is private it can't be used in the function
// signature, hence the FrameIteratorT type.
template <typename FrameIteratorT>
std::span<const int64_t> GetReferences(const FrameIteratorT& it) {
  return {it->second.encoded_frame->references,
          std::min<size_t>(it->second.encoded_frame->num_references,
                           EncodedFrame::kMaxFrameReferences)};
}

template <typename FrameIteratorT>
int64_t GetFrameId(const FrameIteratorT& it) {
  return it->first;
}

template <typename FrameIteratorT>
uint32_t GetTimestamp(const FrameIteratorT& it) {
  return it->second.encoded_frame->RtpTimestamp();
}

template <typename FrameIteratorT>
bool IsLastFrameInTemporalUnit(const FrameIteratorT& it) {
  return it->second.encoded_frame->is_last_spatial_layer;
}
}  // namespace

FrameBuffer::FrameBuffer(int max_size,
                         int max_decode_history,
                         const FieldTrialsView& field_trials)
    : max_size_(max_size), decoded_frame_history_(max_decode_history) {}

bool FrameBuffer::InsertFrame(std::unique_ptr<EncodedFrame> frame) {
  new_continuous_temporal_units_.clear();
  if (!ValidReferences(*frame)) {
    RTC_DLOG(LS_WARNING) << "Frame " << frame->Id()
                         << " has invalid references, dropping frame.";
    return false;
  }

  if (frame->Id() <= decoded_frame_history_.GetLastDecodedFrameId()) {
    if (frame->is_keyframe() &&
        AheadOf(frame->RtpTimestamp(),
                *decoded_frame_history_.GetLastDecodedFrameTimestamp())) {
      RTC_DLOG(LS_WARNING)
          << "Keyframe " << frame->Id()
          << " has newer timestamp but older picture id, clearing buffer.";
      Clear();
    } else {
      // Already decoded past this frame.
      return false;
    }
  }

  if (frames_.size() == max_size_) {
    if (frame->is_keyframe()) {
      RTC_DLOG(LS_WARNING) << "Keyframe " << frame->Id()
                           << " inserted into full buffer, clearing buffer.";
      Clear();
    } else {
      // No space for this frame.
      return false;
    }
  }

  const int64_t frame_id = frame->Id();
  const bool append_to_end =
      frames_.empty() || frames_.rbegin()->first < frame_id;
  FrameIterator insert_it;
  if (!spare_nodes_.empty()) {
    FrameMap::node_type nh = std::move(spare_nodes_.back());
    spare_nodes_.pop_back();
    nh.key() = frame_id;
    nh.mapped().encoded_frame = std::move(frame);
    nh.mapped().continuous = false;
    if (append_to_end) {
      insert_it = frames_.insert(frames_.end(), std::move(nh));
    } else {
      auto insert_res = frames_.insert(std::move(nh));
      if (!insert_res.inserted) {
        insert_res.node.mapped().encoded_frame.reset();
        spare_nodes_.push_back(std::move(insert_res.node));
        // Frame has already been inserted.
        return false;
      }
      insert_it = insert_res.position;
    }
  } else if (append_to_end) {
    insert_it = frames_.emplace_hint(
        frames_.end(), frame_id, FrameInfo{.encoded_frame = std::move(frame)});
  } else {
    auto insert_res =
        frames_.emplace(frame_id, FrameInfo{.encoded_frame = std::move(frame)});
    if (!insert_res.second) {
      // Frame has already been inserted.
      return false;
    }
    insert_it = insert_res.first;
  }

  if (frames_.size() == max_size_) {
    RTC_DLOG(LS_WARNING) << "Frame " << frame_id
                         << " inserted, buffer is now full.";
  }

  if (frames_.size() == 1) {
    // Common steady-state fast path: a single frame inserted into an empty
    // buffer cannot reference any other buffered frame (references point
    // strictly backwards), so continuity and decodability depend solely on
    // decoded_frame_history_.
    bool continuous = true;
    for (int64_t reference : GetReferences(insert_it)) {
      if (!decoded_frame_history_.WasDecoded(reference)) {
        continuous = false;
        break;
      }
    }
    if (continuous) {
      insert_it->second.continuous = true;
      if (last_continuous_frame_id_ < frame_id) {
        last_continuous_frame_id_ = frame_id;
      }
      if (IsLastFrameInTemporalUnit(insert_it)) {
        num_continuous_temporal_units_++;
        const uint32_t ts = GetTimestamp(insert_it);
        new_continuous_temporal_units_.push_back(ts);
        if (last_continuous_temporal_unit_frame_id_ < frame_id) {
          last_continuous_temporal_unit_frame_id_ = frame_id;
        }
        next_decodable_temporal_unit_ = {.first_frame = insert_it,
                                         .last_frame = insert_it};
        decodable_temporal_units_info_ = {.next_rtp_timestamp = ts,
                                          .last_rtp_timestamp = ts};
        return true;
      }
    }
    next_decodable_temporal_unit_.reset();
    decodable_temporal_units_info_.reset();
    return true;
  }

  PropagateContinuity(insert_it);
  FindNextAndLastDecodableTemporalUnit();
  return true;
}

absl::InlinedVector<std::unique_ptr<EncodedFrame>, 4>
FrameBuffer::ExtractNextDecodableTemporalUnit() {
  absl::InlinedVector<std::unique_ptr<EncodedFrame>, 4> res;
  if (!next_decodable_temporal_unit_) {
    return res;
  }

  if (frames_.size() == 1) {
    auto it = next_decodable_temporal_unit_->first_frame;
    decoded_frame_history_.InsertDecoded(GetFrameId(it), GetTimestamp(it));
    res.push_back(std::move(it->second.encoded_frame));
    if (spare_nodes_.size() < kMaxSpareNodes) {
      spare_nodes_.push_back(frames_.extract(it));
    } else {
      frames_.erase(it);
    }
    next_decodable_temporal_unit_.reset();
    decodable_temporal_units_info_.reset();
    return res;
  }

  auto end_it = std::next(next_decodable_temporal_unit_->last_frame);
  for (auto it = next_decodable_temporal_unit_->first_frame; it != end_it;
       ++it) {
    decoded_frame_history_.InsertDecoded(GetFrameId(it), GetTimestamp(it));
    res.push_back(std::move(it->second.encoded_frame));
  }

  DropNextDecodableTemporalUnit();
  return res;
}

void FrameBuffer::DropNextDecodableTemporalUnit() {
  if (!next_decodable_temporal_unit_) {
    return;
  }

  auto end_it = std::next(next_decodable_temporal_unit_->last_frame);
  for (auto it = frames_.begin(); it != end_it;) {
    auto next_it = std::next(it);
    if (it->second.encoded_frame != nullptr) {
      ++num_dropped_frames_;
    }
    if (spare_nodes_.size() < kMaxSpareNodes) {
      FrameMap::node_type nh = frames_.extract(it);
      nh.mapped().encoded_frame.reset();
      spare_nodes_.push_back(std::move(nh));
    } else {
      frames_.erase(it);
    }
    it = next_it;
  }

  if (frames_.empty()) {
    next_decodable_temporal_unit_.reset();
    decodable_temporal_units_info_.reset();
    return;
  }

  FindNextAndLastDecodableTemporalUnit();
}

std::optional<int64_t> FrameBuffer::LastContinuousFrameId() const {
  return last_continuous_frame_id_;
}

std::optional<int64_t> FrameBuffer::LastContinuousTemporalUnitFrameId() const {
  return last_continuous_temporal_unit_frame_id_;
}

std::optional<FrameBuffer::DecodabilityInfo>
FrameBuffer::DecodableTemporalUnitsInfo() const {
  return decodable_temporal_units_info_;
}

std::span<const uint32_t> FrameBuffer::NewContinuousTemporalUnits() const {
  return new_continuous_temporal_units_;
}

int FrameBuffer::GetTotalNumberOfContinuousTemporalUnits() const {
  return num_continuous_temporal_units_;
}
int FrameBuffer::GetTotalNumberOfDroppedFrames() const {
  return num_dropped_frames_;
}

size_t FrameBuffer::CurrentSize() const {
  return frames_.size();
}

bool FrameBuffer::IsContinuous(const FrameIterator& it) const {
  for (int64_t reference : GetReferences(it)) {
    if (decoded_frame_history_.WasDecoded(reference)) {
      continue;
    }

    auto reference_frame_it = frames_.find(reference);
    if (reference_frame_it != frames_.end() &&
        reference_frame_it->second.continuous) {
      continue;
    }

    return false;
  }

  return true;
}

void FrameBuffer::PropagateContinuity(const FrameIterator& frame_it) {
  for (auto it = frame_it; it != frames_.end(); ++it) {
    if (!it->second.continuous) {
      if (IsContinuous(it)) {
        it->second.continuous = true;
        if (last_continuous_frame_id_ < GetFrameId(it)) {
          last_continuous_frame_id_ = GetFrameId(it);
        }
        if (IsLastFrameInTemporalUnit(it)) {
          num_continuous_temporal_units_++;
          new_continuous_temporal_units_.push_back(GetTimestamp(it));
          if (last_continuous_temporal_unit_frame_id_ < GetFrameId(it)) {
            last_continuous_temporal_unit_frame_id_ = GetFrameId(it);
          }
        }
      }
    }
  }
}

void FrameBuffer::FindNextAndLastDecodableTemporalUnit() {
  next_decodable_temporal_unit_.reset();
  decodable_temporal_units_info_.reset();

  if (frames_.empty() || !last_continuous_temporal_unit_frame_id_) {
    return;
  }

  FrameIterator first_frame_it = frames_.begin();
  // A frame can only reference earlier frames, so whether the temporal unit is
  // decodable so far can be tracked incrementally.
  bool temporal_unit_decodable = true;
  uint32_t last_decodable_temporal_unit_timestamp;
  for (auto frame_it = frames_.begin(); frame_it != frames_.end(); ++frame_it) {
    if (GetFrameId(frame_it) > *last_continuous_temporal_unit_frame_id_) {
      break;
    }

    if (GetTimestamp(frame_it) != GetTimestamp(first_frame_it)) {
      first_frame_it = frame_it;
      temporal_unit_decodable = true;
    }

    if (temporal_unit_decodable) {
      for (int64_t reference : GetReferences(frame_it)) {
        RTC_DCHECK_LT(reference, GetFrameId(frame_it));
        // References always point to lower frame ids (see ValidReferences()),
        // and every buffered frame from `first_frame_it` up to `frame_it`
        // belongs to the current temporal unit.
        const int64_t first_id = GetFrameId(first_frame_it);
        bool reference_in_temporal_unit =
            reference >= first_id &&
            (reference == first_id || frames_.contains(reference));
        if (!reference_in_temporal_unit &&
            !decoded_frame_history_.WasDecoded(reference)) {
          // A frame in the temporal unit has a non-decoded reference outside
          // the temporal unit, so it's not yet ready to be decoded.
          temporal_unit_decodable = false;
          break;
        }
      }
    }

    if (IsLastFrameInTemporalUnit(frame_it) && temporal_unit_decodable) {
      if (!next_decodable_temporal_unit_) {
        next_decodable_temporal_unit_ = {.first_frame = first_frame_it,
                                         .last_frame = frame_it};
      }
      last_decodable_temporal_unit_timestamp = GetTimestamp(first_frame_it);
    }
  }

  if (next_decodable_temporal_unit_) {
    decodable_temporal_units_info_ = {
        .next_rtp_timestamp =
            GetTimestamp(next_decodable_temporal_unit_->first_frame),
        .last_rtp_timestamp = last_decodable_temporal_unit_timestamp};
  }
}

void FrameBuffer::Clear() {
  frames_.clear();
  spare_nodes_.clear();
  next_decodable_temporal_unit_.reset();
  decodable_temporal_units_info_.reset();
  last_continuous_frame_id_.reset();
  last_continuous_temporal_unit_frame_id_.reset();
  decoded_frame_history_.Clear();
  new_continuous_temporal_units_.clear();
}

}  // namespace webrtc
