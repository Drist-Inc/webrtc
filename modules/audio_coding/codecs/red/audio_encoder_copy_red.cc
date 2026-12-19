/*
 *  Copyright (c) 2014 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/audio_coding/codecs/red/audio_encoder_copy_red.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "absl/strings/string_view.h"
#include "api/audio_codecs/audio_encoder.h"
#include "api/call/bitrate_allocation.h"
#include "api/field_trials_view.h"
#include "api/units/time_delta.h"
#include "rtc_base/buffer.h"
#include "rtc_base/byte_order.h"
#include "rtc_base/checks.h"

namespace webrtc {
static constexpr const int kRedMaxPacketSize =
    1 << 10;  // RED packets must be less than 1024 bytes to fit the 10 bit
              // block length.
static constexpr const size_t kRedMaxTimestampDelta =
    1 << 14;  // RED packets can encode a timestamp delta of 14 bits.
static constexpr const size_t kAudioMaxRtpPacketLen =
    1200;  // The typical MTU is 1200 bytes.

static constexpr size_t kRedHeaderLength = 4;  // 4 bytes RED header.
static constexpr size_t kRedLastHeaderLength =
    1;  // reduced size for last RED header.

static constexpr size_t kRedNumberOfRedundantEncodings =
    1;  // The level of redundancy we support.
constexpr int kCleanReports = 5;
constexpr uint32_t kReportTimeoutSeconds = 3;
constexpr size_t kFullHistoryFrames = 4;  // 40 ms at 10 ms per frame.
constexpr int kFullHistoryBitrateBps = 384000;

AudioEncoderCopyRed::Config::Config() = default;
AudioEncoderCopyRed::Config::Config(Config&&) = default;
AudioEncoderCopyRed::Config::~Config() = default;

size_t GetMaxRedundancyFromFieldTrial(const FieldTrialsView& field_trials) {
  const std::string red_trial =
      field_trials.Lookup("WebRTC-Audio-Red-For-Opus");
  size_t redundancy = 0;
  if (sscanf(red_trial.c_str(), "Enabled-%zu", &redundancy) != 1 ||
      redundancy > 9) {
    return kRedNumberOfRedundantEncodings;
  }
  return redundancy;
}

AudioEncoderCopyRed::AudioEncoderCopyRed(Config&& config,
                                         const FieldTrialsView& field_trials)
    : speech_encoder_(std::move(config.speech_encoder)),
      primary_encoded_(Buffer::CreateWithCapacity(kAudioMaxRtpPacketLen)),
      max_packet_length_(kAudioMaxRtpPacketLen),
      red_payload_type_(config.payload_type),
      normal_history_depth_(GetMaxRedundancyFromFieldTrial(field_trials)),
      stereo_full_history_(config.stereo_full_history &&
                           normal_history_depth_ > 0),
      adaptive_stereo_(stereo_full_history_ &&
                       field_trials.Lookup("WebRTC-Audio-StereoFullRed") ==
                           "Enabled-Adaptive") {
  RTC_CHECK(speech_encoder_) << "Speech encoder not provided.";

  const size_t capacity =
      stereo_full_history_ ? std::max(normal_history_depth_, kFullHistoryFrames)
                           : normal_history_depth_;
  for (size_t i = 0; i < capacity; ++i) {
    redundant_encodings_.emplace_back().second.EnsureCapacity(
        kAudioMaxRtpPacketLen);
  }
  if (stereo_full_history_)
    UpdateFullHistory(speech_encoder_->GetTargetBitrate());
}

AudioEncoderCopyRed::~AudioEncoderCopyRed() = default;

int AudioEncoderCopyRed::SampleRateHz() const {
  return speech_encoder_->SampleRateHz();
}

size_t AudioEncoderCopyRed::NumChannels() const {
  return speech_encoder_->NumChannels();
}

int AudioEncoderCopyRed::RtpTimestampRateHz() const {
  return speech_encoder_->RtpTimestampRateHz();
}

size_t AudioEncoderCopyRed::Num10MsFramesInNextPacket() const {
  return speech_encoder_->Num10MsFramesInNextPacket();
}

size_t AudioEncoderCopyRed::Max10MsFramesInAPacket() const {
  return speech_encoder_->Max10MsFramesInAPacket();
}

int AudioEncoderCopyRed::GetTargetBitrate() const {
  return speech_encoder_->GetTargetBitrate();
}

AudioEncoder::EncodedInfo AudioEncoderCopyRed::EncodeImpl(
    uint32_t rtp_timestamp,
    std::span<const int16_t> audio,
    Buffer* encoded) {
  const bool full_frame =
      full_history_active_ && Num10MsFramesInNextPacket() == 1;
  primary_encoded_.Clear();
  EncodedInfo info =
      speech_encoder_->Encode(rtp_timestamp, audio, &primary_encoded_);
  RTC_CHECK(info.redundant.empty()) << "Cannot use nested redundant encoders.";
  RTC_DCHECK_EQ(primary_encoded_.size(), info.encoded_bytes);

  if (info.encoded_bytes == 0) {
    return info;
  }
  if (info.encoded_bytes >= kRedMaxPacketSize ||
      info.encoded_bytes >= max_packet_length_) {
    // Fallback to the primary encoding if the encoded size is more than
    // what RED can encode as redundancy (1024 bytes). This can happen with
    // Opus stereo at the highest bitrate which consumes up to 1276 bytes.
    encoded->AppendData(primary_encoded_);
    return info;
  }
  RTC_DCHECK_GT(max_packet_length_, info.encoded_bytes);

  size_t header_length_bytes = kRedLastHeaderLength;
  size_t bytes_available =
      max_packet_length_ - info.encoded_bytes - kRedLastHeaderLength;
  auto first = redundant_encodings_.begin();
  auto last = redundant_encodings_.end();
  if (full_history_active_) {
    const uint32_t wanted = info.encoded_timestamp -
                            RtpTimestampRateHz() * kFullHistoryFrames / 100;
    auto matches = [wanted](const auto& frame) {
      return frame.first.encoded_timestamp == wanted &&
             frame.first.encoded_bytes > 0;
    };
    first = full_frame && !SkipStereoCopy(info.encoded_timestamp)
                ? std::find_if(first, last, matches)
                : last;
    if (first != last)
      last = std::next(first);
  } else {
    last = std::next(first, normal_history_depth_);
  }
  auto it = first;

  // Determine how much redundancy we can fit into our packet by
  // iterating forward. This is determined both by the length as well
  // as the timestamp difference. The latter can occur with opus DTX which
  // has timestamp gaps of 400ms which exceeds REDs timestamp delta field size.
  for (; it != last; ++it) {
    if (bytes_available < kRedHeaderLength + it->first.encoded_bytes) {
      break;
    }
    if (it->first.encoded_bytes == 0) {
      break;
    }
    if (info.encoded_timestamp - it->first.encoded_timestamp >=
        kRedMaxTimestampDelta) {
      break;
    }
    bytes_available -= kRedHeaderLength + it->first.encoded_bytes;
    header_length_bytes += kRedHeaderLength;
  }

  // Allocate room for RFC 2198 header.
  encoded->SetSize(header_length_bytes);

  const size_t redundant_blocks =
      (header_length_bytes - kRedLastHeaderLength) / kRedHeaderLength;
  if (redundant_blocks > 0) {
    info.redundant.reserve(redundant_blocks + 1);
  }

  // Iterate backwards and append the data.
  size_t header_offset = 0;
  while (it != first) {
    --it;
    encoded->AppendData(it->second);

    const uint32_t timestamp_delta =
        info.encoded_timestamp - it->first.encoded_timestamp;
    encoded->data()[header_offset] = it->first.payload_type | 0x80;
    SetBE16(std::span<uint8_t>(*encoded).subspan(header_offset + 1, 2),
            (timestamp_delta << 2) | (it->first.encoded_bytes >> 8));
    encoded->data()[header_offset + 3] = it->first.encoded_bytes & 0xff;
    header_offset += kRedHeaderLength;
    info.redundant.push_back(it->first);
  }

  // `info` will be implicitly cast to an EncodedInfoLeaf struct, effectively
  // discarding the (empty) vector of redundant information. This is
  // intentional.
  if (redundant_blocks > 0) {
    info.redundant.push_back(info);
    RTC_DCHECK_EQ(info.speech,
                  info.redundant[info.redundant.size() - 1].speech);
  }

  encoded->AppendData(primary_encoded_);
  RTC_DCHECK_EQ(header_offset, header_length_bytes - 1);
  encoded->data()[header_offset] = info.payload_type;

  if (info.speech && !redundant_encodings_.empty() &&
      (!full_history_active_ || full_frame)) {
    auto oldest = std::prev(redundant_encodings_.end());
    oldest->first = info;
    swap(oldest->second, primary_encoded_);
    redundant_encodings_.splice(redundant_encodings_.begin(),
                                redundant_encodings_, oldest);
  }

  // Update main EncodedInfo.
  info.payload_type = red_payload_type_;
  info.encoded_bytes = encoded->size();
  return info;
}

void AudioEncoderCopyRed::Reset() {
  speech_encoder_->Reset();
  ClearHistory();
}

bool AudioEncoderCopyRed::SkipStereoCopy(uint32_t timestamp) {
  if (!clean_reports_)
    return false;
  if (timestamp - last_report_timestamp_ >
      kReportTimeoutSeconds * RtpTimestampRateHz()) {
    clean_reports_ = 0;
    return false;
  }
  if (clean_reports_ < kCleanReports)
    return false;
  skip_next_copy_ = !skip_next_copy_;
  return skip_next_copy_;
}

void AudioEncoderCopyRed::ClearHistory() {
  clean_reports_ = 0;
  for (auto& frame : redundant_encodings_) {
    frame.first = {};
    frame.second.Clear();
  }
}

void AudioEncoderCopyRed::UpdateFullHistory(int target_audio_bitrate_bps) {
  const bool active = target_audio_bitrate_bps >= kFullHistoryBitrateBps;
  if (active != full_history_active_) {
    full_history_active_ = active;
    speech_encoder_->SetFrameLengthOverride(active ? std::optional<int>(10)
                                                   : std::nullopt);
    ClearHistory();
  }
}

bool AudioEncoderCopyRed::SetFec(bool enable) {
  return speech_encoder_->SetFec(enable);
}

bool AudioEncoderCopyRed::SetDtx(bool enable) {
  return speech_encoder_->SetDtx(enable);
}

bool AudioEncoderCopyRed::GetDtx() const {
  return speech_encoder_->GetDtx();
}

bool AudioEncoderCopyRed::SetApplication(Application application) {
  return speech_encoder_->SetApplication(application);
}

void AudioEncoderCopyRed::SetMaxPlaybackRate(int frequency_hz) {
  speech_encoder_->SetMaxPlaybackRate(frequency_hz);
}

bool AudioEncoderCopyRed::EnableAudioNetworkAdaptor(absl::string_view config) {
  return speech_encoder_->EnableAudioNetworkAdaptor(config);
}

void AudioEncoderCopyRed::DisableAudioNetworkAdaptor() {
  speech_encoder_->DisableAudioNetworkAdaptor();
}

void AudioEncoderCopyRed::OnReceivedUplinkPacketLossFraction(
    float uplink_packet_loss_fraction) {
  speech_encoder_->OnReceivedUplinkPacketLossFraction(
      uplink_packet_loss_fraction);
  // Uplink feedback cannot describe SFU-to-viewer loss. Keep this opt-in.
  if (!adaptive_stereo_ || !full_history_active_)
    return;
  const auto& latest = redundant_encodings_.front().first;
  if (uplink_packet_loss_fraction != 0 || !latest.encoded_bytes) {
    clean_reports_ = 0;
    return;
  }
  const uint32_t elapsed = latest.encoded_timestamp - last_report_timestamp_;
  const uint32_t rate = RtpTimestampRateHz();
  if (clean_reports_ && elapsed < rate / 2)
    return;
  if (!clean_reports_ || elapsed > kReportTimeoutSeconds * rate) {
    clean_reports_ = 0;
    skip_next_copy_ = false;
  }
  last_report_timestamp_ = latest.encoded_timestamp;
  clean_reports_ = std::min(clean_reports_ + 1, kCleanReports);
}

void AudioEncoderCopyRed::OnReceivedUplinkAllocation(
    BitrateAllocationUpdate update) {
  speech_encoder_->OnReceivedUplinkAllocation(update);
}

void AudioEncoderCopyRed::OnReceivedTargetAudioBitrate(
    int target_audio_bitrate_bps) {
  if (stereo_full_history_) {
    speech_encoder_->OnReceivedTargetAudioBitrate(target_audio_bitrate_bps);
    UpdateFullHistory(target_audio_bitrate_bps);
  } else {
    AudioEncoder::OnReceivedTargetAudioBitrate(target_audio_bitrate_bps);
  }
}

std::optional<std::pair<TimeDelta, TimeDelta>>
AudioEncoderCopyRed::GetFrameLengthRange() const {
  return speech_encoder_->GetFrameLengthRange();
}

void AudioEncoderCopyRed::OnReceivedRtt(int rtt_ms) {
  speech_encoder_->OnReceivedRtt(rtt_ms);
}

void AudioEncoderCopyRed::OnReceivedOverhead(size_t overhead_bytes_per_packet) {
  max_packet_length_ =
      kAudioMaxRtpPacketLen -
      std::min(kAudioMaxRtpPacketLen, overhead_bytes_per_packet);
  return speech_encoder_->OnReceivedOverhead(overhead_bytes_per_packet);
}

void AudioEncoderCopyRed::SetReceiverFrameLengthRange(int min_frame_length_ms,
                                                      int max_frame_length_ms) {
  speech_encoder_->SetReceiverFrameLengthRange(min_frame_length_ms,
                                               max_frame_length_ms);
  if (full_history_active_)
    speech_encoder_->SetFrameLengthOverride(10);
}

ANAStats AudioEncoderCopyRed::GetANAStats() const {
  return speech_encoder_->GetANAStats();
}

std::span<std::unique_ptr<AudioEncoder>>
AudioEncoderCopyRed::ReclaimContainedEncoders() {
  if (full_history_active_) {
    speech_encoder_->SetFrameLengthOverride(std::nullopt);
    full_history_active_ = false;
  }
  return std::span<std::unique_ptr<AudioEncoder>>(&speech_encoder_, 1);
}

}  // namespace webrtc
