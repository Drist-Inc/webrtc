/*
 *  Copyright (c) 2020 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef CALL_AUDIO_SENDER_H_
#define CALL_AUDIO_SENDER_H_

#include <array>
#include <cstddef>
#include <memory>
#include <utility>

#include "api/audio/audio_frame.h"
#include "api/ref_counted_base.h"
#include "api/scoped_refptr.h"
#include "rtc_base/synchronization/mutex.h"
#include "rtc_base/thread_annotations.h"

namespace webrtc {

class AudioFramePool;

struct PooledAudioFrameSlot {
  AudioFrame frame;
  scoped_refptr<AudioFramePool> pool;
};

// Move-only 8-byte handle to an AudioFrame recycled into an AudioFramePool on
// destruction. Safe to pass across threads (e.g. capture -> encoder queue).
class PooledAudioFrame {
 public:
  PooledAudioFrame() = default;
  explicit PooledAudioFrame(PooledAudioFrameSlot* slot) noexcept
      : slot_(slot) {}

  PooledAudioFrame(const PooledAudioFrame&) = delete;
  PooledAudioFrame& operator=(const PooledAudioFrame&) = delete;

  PooledAudioFrame(PooledAudioFrame&& other) noexcept
      : slot_(std::exchange(other.slot_, nullptr)) {}

  PooledAudioFrame& operator=(PooledAudioFrame&& other) noexcept {
    if (this != &other) {
      reset();
      slot_ = std::exchange(other.slot_, nullptr);
    }
    return *this;
  }

  ~PooledAudioFrame() { reset(); }

  AudioFrame* get() const noexcept { return slot_ ? &slot_->frame : nullptr; }
  AudioFrame* operator->() const noexcept { return &slot_->frame; }
  AudioFrame& operator*() const noexcept { return slot_->frame; }
  explicit operator bool() const noexcept { return slot_ != nullptr; }

  void reset() noexcept;

 private:
  PooledAudioFrameSlot* slot_ = nullptr;
};

// Thread-safe bounded free-list pool for AudioFrame instances on the 10 ms
// audio capture hot path.
class AudioFramePool final : public RefCountedNonVirtual<AudioFramePool> {
 public:
  static constexpr size_t kMaxPooledFrames = 8;

  AudioFramePool() = default;
  ~AudioFramePool() {
    MutexLock lock(&mutex_);
    for (size_t i = 0; i < free_count_; ++i) {
      delete free_list_[i];
    }
    free_count_ = 0;
  }

  PooledAudioFrame Acquire() {
    PooledAudioFrameSlot* slot = nullptr;
    {
      MutexLock lock(&mutex_);
      if (free_count_ > 0) {
        slot = free_list_[--free_count_];
      }
    }
    if (slot == nullptr) {
      slot = new PooledAudioFrameSlot();
    } else {
      slot->frame.ResetWithoutMuting();
    }
    slot->pool = scoped_refptr<AudioFramePool>(this);
    return PooledAudioFrame(slot);
  }

  void ReleaseSlot(PooledAudioFrameSlot* slot) noexcept {
    slot->frame.packet_infos_ = RtpPacketInfos();
    {
      MutexLock lock(&mutex_);
      if (free_count_ < kMaxPooledFrames) {
        free_list_[free_count_++] = slot;
        return;
      }
    }
    delete slot;
  }

 private:
  Mutex mutex_;
  std::array<PooledAudioFrameSlot*, kMaxPooledFrames> free_list_
      RTC_GUARDED_BY(mutex_) = {};
  size_t free_count_ RTC_GUARDED_BY(mutex_) = 0;
};

inline void PooledAudioFrame::reset() noexcept {
  if (slot_ == nullptr) {
    return;
  }
  PooledAudioFrameSlot* slot = slot_;
  slot_ = nullptr;
  scoped_refptr<AudioFramePool> pool = std::move(slot->pool);
  if (pool) {
    pool->ReleaseSlot(slot);
  } else {
    delete slot;
  }
}

class AudioSender {
 public:
  // Encode and send audio.
  virtual void SendAudioData(std::unique_ptr<AudioFrame> audio_frame) = 0;

  // Optional pooled zero-allocation path. Returns true if the sender consumed
  // `audio_frame`, or false if the caller should fall back to SendAudioData().
  virtual bool SendPooledAudioData(PooledAudioFrame& /*audio_frame*/) {
    return false;
  }

  virtual ~AudioSender() = default;
};

}  // namespace webrtc

#endif  // CALL_AUDIO_SENDER_H_
