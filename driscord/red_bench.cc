// Copyright 2026 Driscord contributors. All Rights Reserved.
//
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file in the root of the source
// tree. An additional intellectual property rights grant can be found
// in the file PATENTS. All contributing project authors may
// be found in the AUTHORS file in the root of the source tree.

#include <time.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "absl/strings/string_view.h"
#include "api/audio_codecs/audio_encoder.h"
#include "api/field_trials_view.h"
#include "api/units/time_delta.h"
#include "modules/audio_coding/codecs/red/audio_encoder_copy_red.h"
#include "rtc_base/buffer.h"
#include "rtc_base/byte_order.h"
#include "rtc_base/checks.h"

namespace webrtc {
namespace {

constexpr uint32_t kStep = 480;  // 10 ms at 48 kHz.
constexpr std::array<int16_t, 2 * kStep> kAudio{};
constexpr int kPackets = 500000;

class RedTrials final : public FieldTrialsView {
 public:
  explicit RedTrials(bool adaptive = false) : adaptive_(adaptive) {}

  std::string Lookup(absl::string_view key) const override {
    if (key == "WebRTC-Audio-StereoFullRed")
      return adaptive_ ? "Enabled-Adaptive" : "Enabled";
    return key == "WebRTC-Audio-Red-For-Opus" ? "Enabled-2" : "";
  }

 private:
  const bool adaptive_;
};

class FakeEncoder final : public AudioEncoder {
 public:
  explicit FakeEncoder(size_t payload_size) : bytes(payload_size) {
    for (size_t i = 0; i < payload_.size(); ++i)
      payload_[i] = static_cast<uint8_t>(i * 73 + i / 256);
  }

  int SampleRateHz() const override { return 48000; }
  size_t NumChannels() const override { return 2; }
  size_t Num10MsFramesInNextPacket() const override { return 1; }
  size_t Max10MsFramesInAPacket() const override { return 1; }
  int GetTargetBitrate() const override { return 384000; }
  void Reset() override { frame_ = 0; }
  std::optional<std::pair<TimeDelta, TimeDelta>> GetFrameLengthRange()
      const override {
    return std::nullopt;
  }

  size_t bytes;
  bool speech = true;

 private:
  EncodedInfo EncodeImpl(uint32_t timestamp,
                         std::span<const int16_t>,
                         Buffer* encoded) override {
    // Adjacent packets use different slices of the precomputed payload.
    const std::span<const uint8_t> payload(payload_);
    encoded->AppendData(payload.subspan(frame_++ % 16, bytes));
    EncodedInfo info;
    info.encoded_bytes = bytes;
    info.encoded_timestamp = timestamp;
    info.payload_type = 111;
    info.send_even_if_empty = true;
    info.speech = speech;
    info.encoder_type = CodecType::kOpus;
    return info;
  }

  std::array<uint8_t, 1276 + 16> payload_;
  uint32_t frame_ = 0;
};

// Each record is a primary leaf, a count, that many leaves, then packet bytes.
// Write fields individually in network order to exclude padding and pointers.
void Write(uint64_t value) {
  value = HostToNetwork64(value);
  RTC_CHECK_EQ(fwrite(&value, sizeof(value), 1, stdout), 1u);
}

void WriteLeaf(const AudioEncoder::EncodedInfoLeaf& info) {
  Write(info.encoded_bytes);
  Write(info.encoded_timestamp);
  Write(info.payload_type);
  Write(info.send_even_if_empty);
  Write(info.speech);
  Write(static_cast<uint64_t>(info.encoder_type));
  Write(info.audio_level_dbov_override.has_value());
  if (info.audio_level_dbov_override)
    Write(*info.audio_level_dbov_override);
  Write(info.absolute_capture_timestamp_ms_override.has_value());
  if (info.absolute_capture_timestamp_ms_override)
    Write(*info.absolute_capture_timestamp_ms_override);
  Write(info.csrcs_override.has_value());
  if (info.csrcs_override) {
    Write(info.csrcs_override->size());
    for (uint32_t csrc : *info.csrcs_override)
      Write(csrc);
  }
}

void Verify(AudioEncoderCopyRed& red, FakeEncoder& fake) {
  Buffer packet;
  uint32_t timestamp = 0u - 3 * kStep;
  const size_t size = fake.bytes;
  auto emit = [&](size_t bytes, uint32_t delta = kStep, bool speech = true) {
    timestamp += delta;
    fake.bytes = bytes;
    fake.speech = speech;
    packet.Clear();
    const auto info = red.Encode(timestamp, kAudio, &packet);
    WriteLeaf(info);
    Write(info.redundant.size());
    for (const auto& leaf : info.redundant)
      WriteLeaf(leaf);
    if (!packet.empty()) {
      RTC_CHECK_EQ(fwrite(packet.data(), 1, packet.size(), stdout),
                   packet.size());
    }
  };

  for (int i = 0; i < 10; ++i)
    emit(size);
  red.Reset();
  for (int i = 0; i < 6; ++i)
    emit(160);
  emit(160, 16383);
  emit(160, 16384);
  emit(0);
  emit(1, kStep, false);
  for (int i = 0; i < 4; ++i)
    emit(160);
  emit(160, 40 * kStep);
  for (int rate : {120000, 384000}) {
    red.OnReceivedTargetAudioBitrate(rate);
    for (int i = 0; i < 6; ++i)
      emit(160);
  }

  // With 80 bytes overhead, 1111 payload bytes fit two RED copies,
  // or 1115 fit one. Exercise both sides of each boundary.
  for (int offset : {-1, 0, 1}) {
    for (int i = 0; i < 4; ++i)
      emit(320);
    emit(471 + offset);
    for (int i = 0; i < 4; ++i)
      emit(320);
    emit(795 + offset);
  }
  for (int bytes : {1023, 80, 1024, 1025, 1276, 80})
    emit(bytes);
  red.OnReceivedOverhead(200);
  for (int bytes : {999, 1000, 1001, 80})
    emit(bytes);
}

void CompareAdaptive() {
  auto config = [] {
    AudioEncoderCopyRed::Config c;
    c.payload_type = 63;
    c.stereo_full_history = true;
    c.speech_encoder = std::make_unique<FakeEncoder>(480);
    return c;
  };
  AudioEncoderCopyRed original(config(), RedTrials());
  AudioEncoderCopyRed adaptive(config(), RedTrials(true));
  Buffer a, b;
  uint32_t timestamp = 0u - 600 * kStep;
  size_t baseline_bytes = 0, adaptive_bytes = 0, protected_frames = 0;
  for (int tick = 0; tick < 1800; ++tick) {
    if (tick && tick <= 1400 && tick % 100 == 0) {
      // Repeated reports for a single packet must not accelerate recovery.
      for (int i = 0; i < 6; ++i)
        adaptive.OnReceivedUplinkPacketLossFraction(0);
    }
    if (tick == 900)
      adaptive.OnReceivedUplinkPacketLossFraction(0.01f);
    a.Clear();
    b.Clear();
    original.Encode(timestamp, kAudio, &a);
    const auto sent = adaptive.Encode(timestamp, kAudio, &b);
    const bool reduced =
        ((tick >= 500 && tick < 900) || (tick >= 1400 && tick < 1700)) &&
        tick % 2 == 0;
    RTC_CHECK_GE(a.size(), 480u);
    if (tick >= 500 && tick < 900) {
      baseline_bytes += a.size();
      adaptive_bytes += b.size();
      protected_frames += !sent.redundant.empty();
    }
    RTC_CHECK_EQ(b.size(), reduced ? 481u : a.size());
    RTC_CHECK_EQ(sent.encoded_timestamp, timestamp);
    RTC_CHECK_EQ(
        std::memcmp(a.data() + a.size() - 480, b.data() + b.size() - 480, 480),
        0);
    if (!reduced)
      RTC_CHECK_EQ(std::memcmp(a.data(), b.data(), a.size()), 0);
    timestamp += kStep;
  }
  printf("clean_packets=400 full_bytes=%zu adaptive_bytes=%zu protected=%zu\n",
         baseline_bytes, adaptive_bytes, protected_frames);
}

int64_t ThreadTimeNs() {
  timespec now;
  RTC_CHECK_EQ(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now), 0);
  return now.tv_sec * 1000000000LL + now.tv_nsec;
}

void Run(const char* name, size_t bytes, bool full_history, bool verify) {
  auto encoder = std::make_unique<FakeEncoder>(bytes);
  FakeEncoder& fake = *encoder;
  AudioEncoderCopyRed::Config config;
  config.payload_type = 63;
  config.stereo_full_history = full_history;
  config.speech_encoder = std::move(encoder);
  AudioEncoderCopyRed red(std::move(config), RedTrials());
  red.OnReceivedOverhead(80);
  if (verify)
    return Verify(red, fake);

  Buffer packet = Buffer::CreateWithCapacity(1200);
  uint32_t timestamp = 0;
  auto run = [&](int count) {
    size_t total = 0;
    for (int i = 0; i < count; ++i) {
      packet.Clear();
      const auto info = red.Encode(timestamp, kAudio, &packet);
      total += info.encoded_bytes;
      timestamp += kStep;
    }
    return total;
  };
  run(10000);
  const int64_t start = ThreadTimeNs();
  const size_t total = run(kPackets);
  const int64_t elapsed = ThreadTimeNs() - start;
  printf("%s,%d,%zu,%.2f\n", name, kPackets, total / kPackets,
         static_cast<double>(elapsed) / kPackets);
}

}  // namespace
}  // namespace webrtc

int main(int argc, char** argv) {
  if (argc == 2 && std::string_view(argv[1]) == "--adaptive") {
    webrtc::CompareAdaptive();
    return 0;
  }
  const bool verify = argc == 2 && std::string_view(argv[1]) == "--verify";
  if (argc != 1 && !verify) {
    fprintf(stderr, "Usage: red_bench [--verify|--adaptive]\n");
    return 1;
  }
  if (!verify)
    printf("case,packets,bytes_per_packet,ns_per_packet\n");
  webrtc::Run("stereo_full_480", 480, true, verify);
  webrtc::Run("normal_160", 160, false, verify);
  webrtc::Run("normal_320", 320, false, verify);
  webrtc::Run("no_fit_960", 960, false, verify);
  return fflush(stdout) == 0 && !ferror(stdout) ? 0 : 1;
}
