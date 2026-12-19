// Copyright 2026 Driscord contributors. All Rights Reserved.
//
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file in the root of the source
// tree. An additional intellectual property rights grant can be found
// in the file PATENTS. All contributing project authors may
// be found in the AUTHORS file in the root of the source tree.

#include <time.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/strings/string_view.h"
#include "api/field_trials_view.h"
#include "api/transport/network_types.h"
#include "api/units/data_rate.h"
#include "api/units/data_size.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "modules/pacing/pacing_controller.h"
#include "modules/pacing/prioritized_packet_queue.h"
#include "modules/rtp_rtcp/include/rtp_rtcp_defines.h"
#include "modules/rtp_rtcp/source/rtp_packet_to_send.h"
#include "rtc_base/checks.h"
#include "system_wrappers/include/clock.h"

namespace webrtc {
namespace {

using Packet = std::unique_ptr<RtpPacketToSend>;
using Type = RtpPacketMediaType;

Packet MakePacket(Type type, uint32_t ssrc, uint16_t seq) {
  auto packet = std::make_unique<RtpPacketToSend>(nullptr);
  packet->set_packet_type(type);
  packet->SetSsrc(ssrc);
  packet->SetSequenceNumber(seq);
  packet->SetPayloadSize(type == Type::kAudio ? 160 : 1100);
  return packet;
}

int64_t ThreadTimeNs() {
  timespec now;
  RTC_CHECK_EQ(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now), 0);
  return now.tv_sec * 1000000000LL + now.tv_nsec;
}

// Recycle packets so the measured loop excludes RTP construction.
void MeasureQueue(const char* name, int burst, int streams) {
  Timestamp now = Timestamp::Seconds(1);
  PrioritizedPacketQueue queue(now);
  std::vector<Packet> video;
  for (int i = 0; i < burst; ++i)
    video.push_back(MakePacket(Type::kVideo, 1 + i % streams, i));
  Packet audio = MakePacket(Type::kAudio, 100, 0);
  auto run = [&](int rounds) {
    for (int i = 0; i < rounds; ++i) {
      for (auto& packet : video)
        queue.Push(now, std::move(packet));
      now += TimeDelta::Micros(100);
      queue.Push(now, std::move(audio));
      audio = queue.Pop();
      RTC_CHECK(audio->packet_type() == Type::kAudio);
      for (auto& packet : video)
        packet = queue.Pop();
      now += TimeDelta::Micros(19900);
    }
  };
  run(10000 / (burst + 1));
  const int rounds = 500000 / (burst + 1);
  const int64_t start = ThreadTimeNs();
  run(rounds);
  const int64_t elapsed = ThreadTimeNs() - start;
  RTC_CHECK(queue.Empty());
  const int packets = rounds * (burst + 1);
  printf("%s,%d,%.3f\n", name, packets, static_cast<double>(elapsed) / packets);
}

class Trials final : public FieldTrialsView {
 public:
  explicit Trials(bool paced) : paced_(paced) {}
  std::string Lookup(absl::string_view key) const override {
    return paced_ && key == "WebRTC-Pacer-BlockAudio" ? "Enabled" : "";
  }

 private:
  const bool paced_;
};

class Sender final : public PacingController::PacketSender {
 public:
  explicit Sender(bool trace) : trace_(trace) {
    for (int i = 0; i < 72; ++i)
      video.push_back(MakePacket(Type::kVideo, 1, i));
  }

  void SendPacket(Packet packet, const PacedPacketInfo& info) override {
    const auto now = clock.CurrentTime();
    const auto delay = now - packet->capture_time();
    if (trace_) {
      if (info.probe_cluster_id != PacedPacketInfo::kNotAProbe)
        ++probe_packets;
      printf("send %lld %u %u %zu %lld %lld %d %d\n", now.us<long long>(),
             packet->Ssrc(), packet->SequenceNumber(), packet->payload_size(),
             delay.us<long long>(),
             packet->time_in_send_queue()->us<long long>(),
             info.probe_cluster_id, info.probe_cluster_bytes_sent);
    }
    if (packet->packet_type() == Type::kAudio) {
      max_audio_delay = std::max(max_audio_delay, delay);
      ++audio_sent;
      audio = std::move(packet);
    } else {
      RTC_CHECK(audio);  // Video must not overtake queued audio.
      max_video_delay = std::max(max_video_delay, delay);
      video[packet->SequenceNumber()] = std::move(packet);
    }
  }

  std::vector<Packet> FetchFec() override { return {}; }
  std::vector<Packet> GeneratePadding(DataSize) override { return {}; }

  SimulatedClock clock{Timestamp::Seconds(1)};
  Packet audio = MakePacket(Type::kAudio, 100, 0);
  std::vector<Packet> video;
  TimeDelta max_audio_delay = TimeDelta::Zero();
  TimeDelta max_video_delay = TimeDelta::Zero();
  int audio_sent = 0;
  int probe_packets = 0;

 private:
  const bool trace_;
};

// A burst every 100 ms, with 20 ms audio arriving between 1 ms pacer ticks.
void MeasureController(bool paced, bool trace) {
  Sender sender(trace);
  const Trials trials(paced);
  PacingController pacer(&sender.clock, &sender, trials);
  pacer.SetPacerConfig(PacerConfig::Create(
      sender.clock.CurrentTime(), DataRate::KilobitsPerSec(8000),
      DataRate::Zero(), TimeDelta::Millis(5)));
  pacer.SetAccountForAudioPackets(true);
  pacer.SetIncludeOverhead();
  pacer.SetTransportOverhead(DataSize::Bytes(28));
  auto run = [&](int rounds) {
    for (int i = 0; i < rounds; ++i) {
      for (auto& packet : sender.video) {
        packet->set_capture_time(sender.clock.CurrentTime());
        pacer.EnqueuePacket(std::move(packet));
      }
      for (int ms = 0; ms < 100; ++ms) {
        if (ms % 20 == 3) {
          sender.clock.AdvanceTimeMicroseconds(250);
          sender.audio->set_capture_time(sender.clock.CurrentTime());
          pacer.EnqueuePacket(std::move(sender.audio));
          sender.clock.AdvanceTimeMicroseconds(750);
        } else {
          sender.clock.AdvanceTimeMilliseconds(1);
        }
        if (sender.clock.CurrentTime() >= pacer.NextSendTime())
          pacer.ProcessPackets();
        if (trace) {
          printf("tick %lld %zu %lld %lld %lld %lld\n",
                 pacer.NextSendTime().us<long long>(), pacer.QueueSizePackets(),
                 pacer.QueueSizeData().bytes<long long>(),
                 pacer.CurrentBufferLevel().bytes<long long>(),
                 pacer.ExpectedQueueTime().us<long long>(),
                 pacer.pacing_rate().bps<long long>());
        }
      }
      RTC_CHECK_EQ(pacer.QueueSizePackets(), 0u);
    }
  };
  if (trace) {
    run(10);
    RTC_CHECK_EQ(sender.audio_sent, 50);
    if (!paced)
      RTC_CHECK_EQ(sender.max_audio_delay.us(), 750);
    printf("paced=%d audio_max_us=%lld video_max_us=%lld\n", paced,
           sender.max_audio_delay.us<long long>(),
           sender.max_video_delay.us<long long>());

    sender.max_audio_delay = TimeDelta::Zero();
    pacer.CreateProbeClusters(std::array{ProbeClusterConfig{
        .at_time = sender.clock.CurrentTime(),
        .target_data_rate = DataRate::KilobitsPerSec(12000),
        .target_duration = TimeDelta::Millis(15),
        .target_probe_count = 5,
        .id = 42,
    }});
    run(1);
    RTC_CHECK_GT(sender.probe_packets, 0);
    RTC_CHECK_EQ(sender.audio_sent, 55);
    printf("paced=%d probe_packets=%d audio_max_us=%lld\n", paced,
           sender.probe_packets, sender.max_audio_delay.us<long long>());
    return;
  }
  run(150);
  constexpr int kRounds = 5000;
  const int64_t start = ThreadTimeNs();
  run(kRounds);
  const int64_t elapsed = ThreadTimeNs() - start;
  const size_t packets = kRounds * (sender.video.size() + 5);
  printf("controller_%s,%zu,%.3f\n", paced ? "paced" : "default", packets,
         static_cast<double>(elapsed) / packets);
}

}  // namespace
}  // namespace webrtc

int main(int argc, char** argv) {
  if (argc == 2 && std::string_view(argv[1]) == "--verify") {
    webrtc::MeasureController(false, true);
    webrtc::MeasureController(true, true);
  } else if (argc == 1) {
    printf("case,packets,ns_per_packet\n");
    webrtc::MeasureQueue("voice_only", 0, 1);
    webrtc::MeasureQueue("camera", 8, 1);
    webrtc::MeasureQueue("screen", 96, 1);
    webrtc::MeasureQueue("simulcast", 96, 3);
    webrtc::MeasureController(false, false);
    webrtc::MeasureController(true, false);
  } else {
    fprintf(stderr, "Usage: pacer_bench [--verify]\n");
    return 1;
  }
  return fflush(stdout) == 0 && !ferror(stdout) ? 0 : 1;
}
