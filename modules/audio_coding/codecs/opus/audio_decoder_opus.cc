/*
 *  Copyright (c) 2015 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/audio_coding/codecs/opus/audio_decoder_opus.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "api/audio_codecs/audio_decoder.h"
#include "api/field_trials_view.h"
#include "modules/audio_coding/codecs/opus/audio_coder_opus_common.h"
#include "modules/audio_coding/codecs/opus/opus_interface.h"
#include "modules/include/module_common_types_public.h"
#include "rtc_base/buffer.h"
#include "rtc_base/checks.h"
#include "rtc_base/logging.h"

namespace webrtc {
#if defined(WEBRTC_USE_OPUS_DRED)
namespace {

// Keep recovery opportunistic: expose only the last 100 ms already present in
// an arrived packet, without changing NetEq's playout or buffering policy.
constexpr int kMaxDredDurationMs = 100;
constexpr int kMinDredFrameDurationMs = 10;

class DredFrame final : public AudioDecoder::EncodedAudioFrame {
 public:
  DredFrame(OpusDecInst* decoder,
            OpusDREDDecoder* dred_decoder,
            std::shared_ptr<OpusDRED> dred,
            int offset,
            int duration)
      : decoder_(decoder),
        dred_decoder_(dred_decoder),
        dred_(std::move(dred)),
        offset_(offset),
        duration_(duration) {}

  size_t Duration() const override { return duration_; }

  std::optional<DecodeResult> Decode(
      std::span<int16_t> decoded) const override {
    if (decoded.size() < static_cast<size_t>(duration_) * decoder_->channels ||
        opus_dred_process(dred_decoder_, dred_.get(), dred_.get()) != OPUS_OK) {
      return std::nullopt;
    }
    // opus_dred_process is idempotent for a processed DRED object. All slices
    // share one object, and the neural network runs only if recovery is used.
    const int samples = opus_decoder_dred_decode(
        decoder_->decoder, dred_.get(), offset_, decoded.data(), duration_);
    if (samples != duration_) {
      return std::nullopt;
    }
    decoder_->in_dtx_mode = 0;
    decoder_->last_packet_num_channels = 1;
    return DecodeResult{.num_decoded_samples =
                            static_cast<size_t>(samples) * decoder_->channels,
                        .speech_type = AudioDecoder::kSpeech};
  }

 private:
  OpusDecInst* const decoder_;
  OpusDREDDecoder* const dred_decoder_;
  const std::shared_ptr<OpusDRED> dred_;
  const int offset_;
  const int duration_;
};

}  // namespace
#endif

#if defined(WEBRTC_USE_OPUS_DRED)
// This decoder is independent of the primary Opus state. It only renders into
// already-scheduled concealment output, never NetEq's buffers or controller.
struct AudioDecoderOpusImpl::OutputRecovery {
  enum class ModelState { kUninitialized, kReady, kUnavailable };
  struct Carrier {
    uint32_t timestamp;
    int begin;
    int end;
    std::shared_ptr<OpusDRED> dred;
  };

  OutputRecovery(int sample_rate, size_t channels)
      : sample_rate_(sample_rate),
        channels_(channels),
        frame_samples_(sample_rate / 100) {}
  ~OutputRecovery() {
    opus_decoder_destroy(shadow_);
    opus_dred_decoder_destroy(model_);
  }

  void ClearPrediction() {
    if (shadow_)
      opus_decoder_destroy(shadow_);
    shadow_ = nullptr;
    next_shadow_timestamp_.reset();
    rendered_.clear();
  }

  void Reset() {
    ++generation_;
    ClearPrediction();
    history_.clear();
    newest_packet_.reset();
    newest_dred_.reset();
  }

  uint64_t generation() const { return generation_; }

  bool Eligible(uint32_t timestamp) const {
    if (!newest_dred_)
      return false;
    const int32_t delta = static_cast<int32_t>(timestamp - *newest_dred_);
    return delta >= -sample_rate_ / 10 && delta <= sample_rate_ / 10;
  }

  void Observe(const Buffer& payload, uint32_t timestamp, int duration) {
    if (duration <= 0 || payload.empty() ||
        payload.size() >
            static_cast<size_t>(std::numeric_limits<opus_int32>::max()))
      return;
    if (opus_packet_get_nb_channels(payload.data()) != 1) {
      Reset();
      return;
    }
    if (newest_packet_) {
      const int32_t delta = static_cast<int32_t>(timestamp - *newest_packet_);
      if (delta > sample_rate_ / 10 || delta < -sample_rate_ / 10)
        Reset();
    }
    if (!newest_packet_ ||
        static_cast<int32_t>(timestamp - *newest_packet_) > 0)
      newest_packet_ = timestamp;
    while (!history_.empty() && *newest_packet_ - history_.front().timestamp >
                                    static_cast<uint32_t>(sample_rate_ / 10))
      history_.pop_front();
    for (const auto& carrier : history_)
      if (carrier.timestamp == timestamp)
        return;

    if (model_state_ == ModelState::kUninitialized) {
      int error = OPUS_OK;
      model_ = opus_dred_decoder_create(&error);
      if (!model_ || error != OPUS_OK) {
        opus_dred_decoder_destroy(model_);
        model_ = nullptr;
        model_state_ = ModelState::kUnavailable;
        return;
      }
      model_state_ = ModelState::kReady;
    }
    if (model_state_ != ModelState::kReady)
      return;
    int error = OPUS_OK;
    std::shared_ptr<OpusDRED> dred(opus_dred_alloc(&error), opus_dred_free);
    if (!dred || error != OPUS_OK)
      return;
    int end = 0;
    const int begin = opus_dred_parse(model_, dred.get(), payload.data(),
                                      static_cast<opus_int32>(payload.size()),
                                      sample_rate_ / 10, sample_rate_, &end, 1);
    if (begin <= 0)
      return;
    if (!newest_dred_ || static_cast<int32_t>(timestamp - *newest_dred_) > 0)
      newest_dred_ = timestamp;
    history_.push_back(
        {timestamp, std::min(begin, sample_rate_ / 10), end, std::move(dred)});
    while (history_.size() > 10)
      history_.pop_front();
  }

  void Decoded(uint64_t generation,
               uint32_t timestamp_end,
               size_t samples,
               bool speech,
               const Buffer& payload,
               bool fec) {
    if (generation != generation_)
      return;
    rendered_.clear();
    if (!speech || !Eligible(timestamp_end)) {
      ClearPrediction();
      return;
    }
    if (!shadow_) {
      int error = OPUS_OK;
      shadow_ = opus_decoder_create(sample_rate_, channels_, &error);
      if (!shadow_ || error != OPUS_OK ||
          opus_decoder_ctl(shadow_, OPUS_SET_COMPLEXITY(5)) != OPUS_OK) {
        ClearPrediction();
        return;
      }
      scratch_.resize(sample_rate_ * 120 / 1000 * channels_);
      rendered_.reserve(4 * frame_samples_ * channels_);
    }
    // Warm neural PLC from real, already-decoded past packets. Its primary PCM
    // is discarded; the original decoder and its output stay untouched.
    const int decoded_samples = static_cast<int>(samples);
    if (opus_decode(shadow_, payload.data(), payload.size(), scratch_.data(),
                    fec ? decoded_samples : sample_rate_ * 120 / 1000,
                    fec ? 1 : 0) != decoded_samples) {
      ClearPrediction();
      return;
    }
    next_shadow_timestamp_ = timestamp_end;
  }

  bool Recover(uint32_t timestamp, std::span<int16_t> output) {
    if (!shadow_ || !next_shadow_timestamp_ || !Eligible(timestamp) ||
        output.empty() || output.size() % channels_ ||
        output.size() > static_cast<size_t>(frame_samples_) * channels_)
      return false;
    if (!rendered_.empty() &&
        static_cast<int32_t>(timestamp - rendered_timestamp_) < 0)
      return false;
    const int32_t gap =
        static_cast<int32_t>(timestamp - *next_shadow_timestamp_);
    if ((rendered_.empty() && gap < 0) || gap > 2 * frame_samples_)
      return false;
    const uint32_t wanted_end = timestamp + output.size() / channels_;
    if (rendered_.empty())
      rendered_timestamp_ = *next_shadow_timestamp_;

    while (static_cast<int32_t>(wanted_end - *next_shadow_timestamp_) > 0) {
      // Even a timestamp jump with a partial cached tick cannot grow this
      // render-only cache beyond four ticks.
      if (rendered_.size() + frame_samples_ * channels_ >
          4 * frame_samples_ * channels_) {
        ClearPrediction();
        return false;
      }
      auto carrier = history_.rend();
      for (auto it = history_.rbegin(); it != history_.rend(); ++it) {
        const int32_t offset =
            static_cast<int32_t>(it->timestamp - *next_shadow_timestamp_);
        if (offset >= frame_samples_ && offset <= it->begin &&
            offset - frame_samples_ >= it->end) {
          carrier = it;
          break;
        }
      }
      int decoded = 0;
      if (carrier != history_.rend()) {
        const int32_t offset =
            static_cast<int32_t>(carrier->timestamp - *next_shadow_timestamp_);
        if (opus_dred_process(model_, carrier->dred.get(),
                              carrier->dred.get()) != OPUS_OK)
          return false;
        decoded = opus_decoder_dred_decode(shadow_, carrier->dred.get(), offset,
                                           scratch_.data(), frame_samples_);
      } else {
        decoded = opus_decode(shadow_, nullptr, 0, scratch_.data(),
                              frame_samples_, 0);
      }
      if (decoded != frame_samples_) {
        ClearPrediction();
        return false;
      }
      // A mono wire packet must remain dual mono at a stereo output, just as
      // in WebRtcOpus_Decode's postprocessing.
      if (channels_ == 2)
        for (int sample = 0; sample < frame_samples_ * 2; sample += 2)
          scratch_[sample + 1] = scratch_[sample];
      rendered_.insert(rendered_.end(), scratch_.begin(),
                       scratch_.begin() + frame_samples_ * channels_);
      *next_shadow_timestamp_ += frame_samples_;
    }

    const size_t skip =
        static_cast<uint32_t>(timestamp - rendered_timestamp_) * channels_;
    if (skip > rendered_.size() || output.size() > rendered_.size() - skip)
      return false;
    const size_t samples = output.size() / channels_;
    const size_t fade =
        std::min(samples / 2, static_cast<size_t>(sample_rate_ * 2 / 1000));
    bool changed = false;
    for (size_t sample = 0; sample < samples; ++sample) {
      const size_t edge = std::min(sample, samples - 1 - sample);
      const double weight =
          fade && edge < fade
              ? 0.5 * (1.0 - std::cos(3.14159265358979323846 * edge / fade))
              : 1.0;
      for (size_t channel = 0; channel < channels_; ++channel) {
        const size_t index = sample * channels_ + channel;
        const int16_t value = static_cast<int16_t>(std::lrint(
            output[index] * (1.0 - weight) + rendered_[skip + index] * weight));
        changed |= value != output[index];
        output[index] = value;
      }
    }
    rendered_.erase(rendered_.begin(),
                    rendered_.begin() + skip + output.size());
    rendered_timestamp_ = wanted_end;
    return changed;
  }

 private:
  const int sample_rate_;
  const size_t channels_;
  const int frame_samples_;
  ModelState model_state_ = ModelState::kUninitialized;
  OpusDREDDecoder* model_ = nullptr;
  OpusDecoder* shadow_ = nullptr;
  std::deque<Carrier> history_;
  std::optional<uint32_t> newest_packet_, newest_dred_, next_shadow_timestamp_;
  uint32_t rendered_timestamp_ = 0;
  uint64_t generation_ = 0;
  std::vector<int16_t> scratch_, rendered_;
};

class AudioDecoderOpusImpl::OutputRecoveryFrame final
    : public AudioDecoder::EncodedAudioFrame {
 public:
  OutputRecoveryFrame(AudioDecoderOpusImpl* owner,
                      std::unique_ptr<EncodedAudioFrame> frame,
                      uint32_t timestamp,
                      Buffer payload,
                      bool fec,
                      uint64_t generation)
      : owner_(owner),
        frame_(std::move(frame)),
        timestamp_(timestamp),
        payload_(std::move(payload)),
        fec_(fec),
        generation_(generation) {}
  size_t Duration() const override { return frame_->Duration(); }
  bool IsDtxPacket() const override { return frame_->IsDtxPacket(); }
  std::optional<DecodeResult> Decode(std::span<int16_t> output) const override {
    auto result = frame_->Decode(output);
    if (result && owner_->output_recovery_)
      owner_->output_recovery_->Decoded(
          generation_,
          timestamp_ + result->num_decoded_samples / owner_->channels_,
          result->num_decoded_samples / owner_->channels_,
          result->speech_type == AudioDecoder::kSpeech &&
              !frame_->IsDtxPacket(),
          payload_, fec_);
    return result;
  }

 private:
  AudioDecoderOpusImpl* const owner_;
  const std::unique_ptr<EncodedAudioFrame> frame_;
  const uint32_t timestamp_;
  const Buffer payload_;
  const bool fec_;
  const uint64_t generation_;
};
#endif

AudioDecoderOpusImpl::AudioDecoderOpusImpl(const FieldTrialsView& field_trials,
                                           size_t num_channels,
                                           int sample_rate_hz)
    : channels_(num_channels),
      sample_rate_hz_(sample_rate_hz),
      generate_plc_(field_trials.IsEnabled("WebRTC-Audio-OpusGeneratePlc")) {
  RTC_DCHECK(num_channels == 1 || num_channels == 2);
  RTC_DCHECK(sample_rate_hz == 16000 || sample_rate_hz == 48000);
  RTC_CHECK_EQ(
      WebRtcOpus_DecoderCreate(&dec_state_, channels_, sample_rate_hz_), 0);
  WebRtcOpus_DecoderInit(dec_state_);
#if defined(WEBRTC_USE_OPUS_DRED)
  output_recovery_enabled_ =
      channels_ == 2 && field_trials.IsEnabled("WebRTC-Audio-OpusDred");
  if (channels_ == 1 && field_trials.IsEnabled("WebRTC-Audio-OpusDred")) {
    int dred_error = OPUS_OK;
    dred_decoder_ = opus_dred_decoder_create(&dred_error);
    if (dred_error != OPUS_OK || !dred_decoder_) {
      opus_dred_decoder_destroy(dred_decoder_);
      dred_decoder_ = nullptr;
      RTC_LOG(LS_WARNING) << "Opus DRED decoder unavailable: " << dred_error;
    }
  }
#endif
}

AudioDecoderOpusImpl::~AudioDecoderOpusImpl() {
#if defined(WEBRTC_USE_OPUS_DRED)
  opus_dred_decoder_destroy(dred_decoder_);
#endif
  WebRtcOpus_DecoderFree(dec_state_);
}

std::vector<AudioDecoder::ParseResult> AudioDecoderOpusImpl::ParsePayload(
    Buffer&& payload,
    uint32_t timestamp) {
  std::vector<ParseResult> results;

#if defined(WEBRTC_USE_OPUS_DRED)
  const int primary_duration =
      !payload.empty() &&
              payload.size() <=
                  static_cast<size_t>(std::numeric_limits<opus_int32>::max())
          ? PacketDuration(payload.data(), payload.size())
          : 0;
  const auto gap_start = next_primary_timestamp_;
  const bool has_gap = gap_start && IsNewerTimestamp(timestamp, *gap_start);
  if (primary_duration > 0) {
    const uint32_t packet_end = timestamp + primary_duration;
    if (!next_primary_timestamp_ ||
        IsNewerTimestamp(packet_end, *next_primary_timestamp_)) {
      next_primary_timestamp_ = packet_end;
    }
  }
  // Queue recovery only for an observed gap, never speculative history for
  // contiguous or reordered primary packets. Do not rewind stream startup.
  if (dred_decoder_ && has_decoded_packet_ && has_gap &&
      primary_duration >= sample_rate_hz_ * kMinDredFrameDurationMs / 1000 &&
      opus_packet_get_nb_channels(payload.data()) == 1) {
    int dred_error = OPUS_OK;
    std::shared_ptr<OpusDRED> dred(opus_dred_alloc(&dred_error),
                                   opus_dred_free);
    if (dred && dred_error == OPUS_OK) {
      const int max_samples = sample_rate_hz_ * kMaxDredDurationMs / 1000;
      // PacketDuration uses this decoder's sample rate and returns samples
      // per channel, as required for both ParseResult timestamps and DRED.
      // Match the carrier duration so recovery does not split the fixed
      // 20 ms voice frames and change NetEq's no-loss packet extraction.
      const int frame_samples = primary_duration;
      int dred_end = 0;
      const int dred_begin =
          opus_dred_parse(dred_decoder_, dred.get(), payload.data(),
                          static_cast<opus_int32>(payload.size()), max_samples,
                          sample_rate_hz_, &dred_end, /*defer_processing=*/1);
      // Parse may round up to a 40 ms latent block. Cap the exposed history
      // explicitly and emit only complete carrier-sized frames covered by DRED.
      for (int offset = std::min(dred_begin, max_samples) / frame_samples *
                        frame_samples;
           offset >= frame_samples && offset - frame_samples >= dred_end;
           offset -= frame_samples) {
        if (static_cast<uint32_t>(offset) > timestamp - *gap_start) {
          continue;
        }
        results.emplace_back(
            timestamp - offset, 2,
            std::make_unique<DredFrame>(dec_state_, dred_decoder_, dred, offset,
                                        frame_samples));
      }
    }
  }
#endif

#if defined(WEBRTC_USE_OPUS_DRED)
  bool output_recovery = false;
  if (output_recovery_enabled_) {
    const bool mono =
        !payload.empty() && opus_packet_get_nb_channels(payload.data()) == 1;
    if (mono && primary_duration > 0) {
      if (!output_recovery_)
        output_recovery_ =
            std::make_unique<OutputRecovery>(sample_rate_hz_, channels_);
      output_recovery_->Observe(payload, timestamp, primary_duration);
      output_recovery = output_recovery_->Eligible(timestamp);
    } else if (output_recovery_) {
      output_recovery_->Reset();
    }
  }
#endif

  if (PacketHasFec(payload.data(), payload.size())) {
    const int duration =
        PacketDurationRedundant(payload.data(), payload.size());
    RTC_DCHECK_GE(duration, 0);
    Buffer payload_copy(payload.data(), payload.size());
    std::unique_ptr<EncodedAudioFrame> fec_frame(
        new OpusFrame(this, std::move(payload_copy), false));
#if defined(WEBRTC_USE_OPUS_DRED)
    if (output_recovery)
      fec_frame = std::make_unique<OutputRecoveryFrame>(
          this, std::move(fec_frame), timestamp - duration,
          Buffer(payload.data(), payload.size()), true,
          output_recovery_->generation());
#endif
    results.emplace_back(timestamp - duration, 1, std::move(fec_frame));
  }
#if defined(WEBRTC_USE_OPUS_DRED)
  Buffer snapshot;
  if (output_recovery)
    snapshot.SetData(payload);
#endif
  std::unique_ptr<EncodedAudioFrame> frame(
      new OpusFrame(this, std::move(payload), true));
#if defined(WEBRTC_USE_OPUS_DRED)
  if (output_recovery)
    frame = std::make_unique<OutputRecoveryFrame>(
        this, std::move(frame), timestamp, std::move(snapshot), false,
        output_recovery_->generation());
#endif
  results.emplace_back(timestamp, 0, std::move(frame));
  return results;
}

int AudioDecoderOpusImpl::DecodeInternal(const uint8_t* encoded,
                                         size_t encoded_len,
                                         int sample_rate_hz,
                                         int16_t* decoded,
                                         SpeechType* speech_type) {
  RTC_DCHECK_EQ(sample_rate_hz, sample_rate_hz_);
  int16_t temp_type = 1;  // Default is speech.
  int ret =
      WebRtcOpus_Decode(dec_state_, encoded, encoded_len, decoded, &temp_type);
#if defined(WEBRTC_USE_OPUS_DRED)
  if (ret > 0 && encoded_len > 0) {
    has_decoded_packet_ = true;
    if (output_recovery_ && opus_packet_get_nb_channels(encoded) != 1) {
      output_recovery_->Reset();
    }
  }
#endif
  if (ret > 0)
    ret *= static_cast<int>(channels_);  // Return total number of samples.
  *speech_type = ConvertSpeechType(temp_type);
  return ret;
}

int AudioDecoderOpusImpl::DecodeRedundantInternal(const uint8_t* encoded,
                                                  size_t encoded_len,
                                                  int sample_rate_hz,
                                                  int16_t* decoded,
                                                  SpeechType* speech_type) {
  if (!PacketHasFec(encoded, encoded_len)) {
    // This packet is a RED packet.
    return DecodeInternal(encoded, encoded_len, sample_rate_hz, decoded,
                          speech_type);
  }

  RTC_DCHECK_EQ(sample_rate_hz, sample_rate_hz_);
  int16_t temp_type = 1;  // Default is speech.
  int ret = WebRtcOpus_DecodeFec(dec_state_, encoded, encoded_len, decoded,
                                 &temp_type);
#if defined(WEBRTC_USE_OPUS_DRED)
  if (ret > 0 && encoded_len > 0 && output_recovery_ &&
      opus_packet_get_nb_channels(encoded) != 1) {
    output_recovery_->Reset();
  }
#endif
  if (ret > 0)
    ret *= static_cast<int>(channels_);  // Return total number of samples.
  *speech_type = ConvertSpeechType(temp_type);
  return ret;
}

void AudioDecoderOpusImpl::Reset() {
#if defined(WEBRTC_USE_OPUS_DRED)
  has_decoded_packet_ = false;
  next_primary_timestamp_.reset();
  if (output_recovery_)
    output_recovery_->Reset();
#endif
  WebRtcOpus_DecoderInit(dec_state_);
}

int AudioDecoderOpusImpl::PacketDuration(const uint8_t* encoded,
                                         size_t encoded_len) const {
  return WebRtcOpus_DurationEst(dec_state_, encoded, encoded_len);
}

int AudioDecoderOpusImpl::PacketDurationRedundant(const uint8_t* encoded,
                                                  size_t encoded_len) const {
  if (!PacketHasFec(encoded, encoded_len)) {
    // This packet is a RED packet.
    return PacketDuration(encoded, encoded_len);
  }

  return WebRtcOpus_FecDurationEst(encoded, encoded_len, sample_rate_hz_);
}

bool AudioDecoderOpusImpl::PacketHasFec(const uint8_t* encoded,
                                        size_t encoded_len) const {
  return WebRtcOpus_PacketHasFec(encoded, encoded_len) == 1;
}

int AudioDecoderOpusImpl::SampleRateHz() const {
  return sample_rate_hz_;
}

size_t AudioDecoderOpusImpl::Channels() const {
  return channels_;
}

void AudioDecoderOpusImpl::GeneratePlc(
    size_t /* requested_samples_per_channel */,
    BufferT<int16_t>* concealment_audio) {
  if (!generate_plc_) {
    return;
  }
  int plc_size = WebRtcOpus_PlcDuration(dec_state_) * channels_;
  concealment_audio->AppendData(plc_size, [&](std::span<int16_t> decoded) {
    int16_t temp_type = 1;
    int ret =
        WebRtcOpus_Decode(dec_state_, nullptr, 0, decoded.data(), &temp_type);
    if (ret < 0) {
      return 0;
    }
    return ret * static_cast<int>(channels_);
  });
}

bool AudioDecoderOpusImpl::RecoverConcealment(uint32_t timestamp,
                                              std::span<int16_t> output) {
#if defined(WEBRTC_USE_OPUS_DRED)
  return output_recovery_ && output_recovery_->Recover(timestamp, output);
#else
  static_cast<void>(timestamp);
  static_cast<void>(output);
  return false;
#endif
}

}  // namespace webrtc
