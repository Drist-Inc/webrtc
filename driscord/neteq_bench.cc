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
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#include "absl/strings/string_view.h"
#include "api/audio/audio_frame.h"
#include "api/audio_codecs/audio_format.h"
#include "api/audio_codecs/builtin_audio_decoder_factory.h"
#include "api/audio_codecs/opus/audio_encoder_opus.h"
#include "api/audio_codecs/opus/audio_encoder_opus_config.h"
#include "api/environment/environment.h"
#include "api/environment/environment_factory.h"
#include "api/field_trials_view.h"
#include "api/neteq/default_neteq_factory.h"
#include "api/neteq/neteq.h"
#include "api/neteq/tick_timer.h"
#include "api/rtp_headers.h"
#include "api/units/timestamp.h"
#include "modules/audio_coding/neteq/packet_arrival_history.h"
#include "rtc_base/buffer.h"
#include "rtc_base/checks.h"
#include "system_wrappers/include/clock.h"

namespace webrtc {
namespace {

constexpr uint32_t kSamples = 960;  // 20 ms at 48 kHz.
constexpr int kPayloadType = 111;

class DredTrials final : public FieldTrialsView {
 public:
  std::string Lookup(absl::string_view key) const override {
    return key == "WebRTC-Audio-OpusDred" ? "Enabled" : "";
  }
};

int64_t NowNs(clockid_t clock) {
  timespec now;
  RTC_CHECK_EQ(clock_gettime(clock, &now), 0);
  return now.tv_sec * 1000000000LL + now.tv_nsec;
}

void Write(uint64_t value) {
  RTC_CHECK_EQ(fwrite(&value, sizeof(value), 1, stdout), 1u);
}

// Each 64-slot cycle swaps a pair, replaces one packet with a duplicate and
// drops a 60 ms burst. Both RTP counters wrap during the first swap.
int PacketIndex(int slot, bool impaired) {
  if (impaired) {
    switch (slot % 64) {
      case 15:
        return slot + 1;
      case 16:
      case 30:
        return slot - 1;
      case 42:
      case 43:
      case 44:
        return -1;
    }
  }
  return slot;
}

uint32_t TimestampFor(int index) {
  return (static_cast<uint32_t>(index) - 16) * kSamples;
}

void History(bool impaired, bool verify) {
  TickTimer timer;
  PacketArrivalHistory history(&timer, 2000);
  history.set_sample_rate(48000);
  auto run = [&](int first, int slots) {
    int packets = 0;
    for (int i = first; i < first + slots; ++i) {
      timer.Increment(2);
      const int index = PacketIndex(i, impaired);
      if (index < 0)
        continue;
      const uint32_t timestamp = TimestampFor(index);
      const bool inserted = history.Insert(timestamp, kSamples);
      ++packets;
      if (verify) {
        Write(inserted);
        Write(history.size());
        Write(history.IsNewestRtpTimestamp(timestamp));
        Write(history.GetDelayMs(timestamp));
        Write(history.GetMaxDelayMs());
      }
    }
    return packets;
  };
  if (verify) {
    run(0, 1024);
    return;
  }
  run(0, 10240);
  const int64_t start = NowNs(CLOCK_THREAD_CPUTIME_ID);
  const int packets = run(10240, 640000);
  const int64_t elapsed = NowNs(CLOCK_THREAD_CPUTIME_ID) - start;
  printf("history_%s,%d,%.2f\n", impaired ? "impaired" : "ordered", packets,
         static_cast<double>(elapsed) / packets);
}

std::vector<Buffer> MakePackets(const Environment& env) {
  AudioEncoderOpusConfig config;
  config.bitrate_bps = 64000;
  auto encoder = AudioEncoderOpus::MakeAudioEncoder(
      env, config, {.payload_type = kPayloadType});
  RTC_CHECK(encoder);
  std::vector<Buffer> packets(128);
  uint32_t seed = 42;
  uint32_t timestamp = 0;
  for (auto& packet : packets) {
    for (int half = 0; half < 2; ++half) {
      std::array<int16_t, kSamples / 2> pcm;
      for (auto& sample : pcm) {
        seed = 1664525u * seed + 1013904223u;
        sample = static_cast<int>(seed >> 17) - 16384;
      }
      encoder->Encode(timestamp, pcm, &packet);
      timestamp += pcm.size();
    }
    RTC_CHECK(!packet.empty());
  }
  return packets;
}

void WriteAudio(const NetEq& neteq, const AudioFrame& frame) {
  const auto playout = neteq.GetPlayoutTimestamp();
  Write(playout.has_value());
  Write(playout.value_or(0));
  Write(frame.timestamp_);
  Write(frame.speech_type_);
  Write(frame.num_channels());
  Write(frame.samples_per_channel());
  Write(neteq.TargetDelayMs());
  Write(neteq.FilteredCurrentDelayMs());
  Write(neteq.GetOperationsAndState().current_buffer_size_ms);
  Write(frame.packet_infos_.size());
  for (const auto& packet : frame.packet_infos_) {
    Write(packet.sequence_number());
    Write(packet.rtp_timestamp());
  }
  const size_t count = frame.samples_per_channel() * frame.num_channels();
  RTC_CHECK_EQ(fwrite(frame.data(), sizeof(int16_t), count, stdout), count);
}

void Replay(bool impaired, bool stereo, bool verify) {
  SimulatedClock clock(Timestamp::Seconds(1));
  DredTrials trials;
  const auto env = CreateEnvironment(&clock, &trials);
  const auto packets = MakePackets(env);
  auto neteq =
      DefaultNetEqFactory().Create(env, {}, CreateBuiltinAudioDecoderFactory());
  RTC_CHECK(neteq->RegisterPayloadType(
      kPayloadType, {"opus", 48000, 2, {{"stereo", stereo ? "1" : "0"}}}));
  RTPHeader header{};
  header.payloadType = kPayloadType;
  header.ssrc = 1;
  int received = 0;
  int64_t elapsed = 0;
  AudioFrame frame;
  const int slots = verify ? 512 : 8192;
  for (int i = 0; i < slots; ++i) {
    const int index = PacketIndex(i, impaired);
    if (index >= 0) {
      header.sequenceNumber = static_cast<uint16_t>(index - 16);
      header.timestamp = TimestampFor(index);
      const auto& payload = packets[index % packets.size()];
      const auto arrival = clock.CurrentTime();
      const int64_t start = NowNs(CLOCK_MONOTONIC_RAW);
      const int result = neteq->InsertPacket(header, payload, arrival);
      const int64_t duration = NowNs(CLOCK_MONOTONIC_RAW) - start;
      RTC_CHECK_EQ(result, NetEq::kOK);
      if (i >= 256) {
        ++received;
        elapsed += duration;
      }
    }
    for (int tick = 0; tick < 2; ++tick) {
      RTC_CHECK_EQ(neteq->GetAudio(&frame), NetEq::kOK);
      if (verify)
        WriteAudio(*neteq, frame);
      clock.AdvanceTimeMilliseconds(10);
    }
  }
  if (verify) {
    const auto stats = neteq->GetLifetimeStatistics();
    if (impaired && !stereo) {
      // In-band FEC is off, so these secondary frames must come from DRED.
      RTC_CHECK_GT(stats.fec_packets_received, stats.fec_packets_discarded);
    }
    Write(stats.concealed_samples);
    Write(stats.concealment_events);
    Write(stats.relative_packet_arrival_delay_ms);
    Write(stats.jitter_buffer_delay_ms);
    Write(stats.fec_packets_received);
    Write(stats.fec_packets_discarded);
    Write(stats.packets_discarded);
    return;
  }
  printf("opus_%s,%d,%.2f\n", impaired ? "impaired" : "ordered", received,
         static_cast<double>(elapsed) / received);
}

}  // namespace
}  // namespace webrtc

int main(int argc, char** argv) {
  const bool verify = argc == 2 && std::string_view(argv[1]) == "--verify";
  if (argc != 1 && !verify)
    return 1;
  if (!verify)
    printf("case,packets,ns_per_packet\n");
  for (bool impaired : {false, true}) {
    webrtc::History(impaired, verify);
    webrtc::Replay(impaired, false, verify);
    if (verify)
      webrtc::Replay(impaired, true, true);
  }
  return fflush(stdout) == 0 && !ferror(stdout) ? 0 : 1;
}
