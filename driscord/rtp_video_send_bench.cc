// Copyright 2026 Driscord contributors. All Rights Reserved.
//
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file in the root of the source
// tree. An additional intellectual property rights grant can be found
// in the file PATENTS. All contributing project authors may
// be found in the AUTHORS file in the root of the source tree.

// Standalone SDK benchmark. Compare --verify stdout with cmp. Define
// SEND_TIMING_ONLY to time the same workload with the native allocator.
#if defined(_WIN32)
#include "rtc_base/win32.h"
#else
#include <time.h>
#endif

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "api/call/transport.h"
#include "api/environment/environment_factory.h"
#include "api/rtp_header_extension_id.h"
#include "api/rtp_packet_sender.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "api/video/video_codec_type.h"
#include "modules/rtp_rtcp/source/packet_sequencer.h"
#include "modules/rtp_rtcp/source/rtp_header_extensions.h"
#include "modules/rtp_rtcp/source/rtp_packet_history.h"
#include "modules/rtp_rtcp/source/rtp_packet_to_send.h"
#include "modules/rtp_rtcp/source/rtp_rtcp_interface.h"
#include "modules/rtp_rtcp/source/rtp_sender.h"
#include "modules/rtp_rtcp/source/rtp_sender_audio.h"
#include "modules/rtp_rtcp/source/rtp_sender_egress.h"
#include "modules/rtp_rtcp/source/rtp_sender_video.h"
#include "modules/rtp_rtcp/source/rtp_video_header.h"
#include "modules/rtp_rtcp/source/ulpfec_generator.h"
#include "rtc_base/checks.h"
#include "rtc_base/thread.h"
#include "system_wrappers/include/clock.h"

namespace {
struct Stats {
  uint64_t allocs = 0;
  uint64_t bytes = 0;
  uint64_t peak = 0;
};
Stats stats;
std::atomic<uint64_t> live{0};
// Only the benchmark thread records allocations. Deletion may happen elsewhere.
thread_local bool tracking = false;
}  // namespace

#ifndef SEND_TIMING_ONLY
namespace {
struct alignas(std::max_align_t) Header {
  size_t tracked_size;
};
}  // namespace

void* operator new(size_t size) {
  if (size > SIZE_MAX - sizeof(Header))
    std::abort();
  auto* h = static_cast<Header*>(std::malloc(sizeof(Header) + size));
  if (!h)
    std::abort();
  h->tracked_size = tracking ? size : 0;
  if (tracking) {
    ++stats.allocs;
    stats.bytes += size;
    stats.peak = std::max(stats.peak, live.fetch_add(size) + size);
  }
  return h + 1;
}

void operator delete(void* ptr) noexcept {
  if (!ptr)
    return;
  auto* h = static_cast<Header*>(ptr) - 1;
  if (h->tracked_size)
    live.fetch_sub(h->tracked_size);
  std::free(h);
}

void* operator new[](size_t size) {
  return ::operator new(size);
}
void operator delete[](void* p) noexcept {
  ::operator delete(p);
}
void operator delete(void* p, size_t) noexcept {
  ::operator delete(p);
}
void operator delete[](void* p, size_t) noexcept {
  ::operator delete(p);
}
#endif

namespace webrtc {
namespace {
using Batch = std::vector<std::unique_ptr<RtpPacketToSend>>;

int64_t CpuNs() {
#if defined(_WIN32)
  FILETIME created, exited, kernel, user;
  RTC_CHECK(
      GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user));
  auto ticks = [](FILETIME time) {
    return (static_cast<int64_t>(time.dwHighDateTime) << 32) +
           time.dwLowDateTime;
  };
  return (ticks(kernel) + ticks(user)) * 100;
#else
  timespec now;
  RTC_CHECK_EQ(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now), 0);
  return now.tv_sec * 1000000000LL + now.tv_nsec;
#endif
}

class Sink final : public Transport {
 public:
  explicit Sink(bool verify) : verify_(verify) {}
  bool SendRtp(std::span<const uint8_t> data, const PacketOptions& o) override {
    ++packets;
    if (verify_) {
      std::printf("wire %zu %lld %d%d%d%d%d%d ", data.size(),
                  static_cast<long long>(o.packet_id), o.is_media,
                  o.included_in_feedback, o.included_in_allocation,
                  o.send_as_ect1, o.batchable, o.last_packet_in_batch);
      for (uint8_t b : data)
        std::printf("%02x", static_cast<unsigned>(b));
      std::puts("");
    }
    return true;
  }
  bool SendRtcp(std::span<const uint8_t>, const PacketOptions&) override {
    return false;
  }
  int packets = 0;

 private:
  const bool verify_;
};

class TraceSender final : public RtpSenderEgress::NonPacedPacketSender {
 public:
  using NonPacedPacketSender::NonPacedPacketSender;
  bool verify = false;
  bool defer = false;
  Batch pending;
  void EnqueuePackets(Batch packets) override {
    if (defer) {
      for (auto& p : packets)
        pending.push_back(std::move(p));
      return;
    }
    if (verify) {
      for (const auto& p : packets) {
        std::printf("meta %u %u %lld %zu %zu %d %d %d %d %d%d%d%d%d%d%d%d\n",
                    p->Ssrc(), p->Timestamp(),
                    p->capture_time().us<long long>(), p->headers_size(),
                    p->payload_size(), static_cast<int>(*p->packet_type()),
                    p->original_packet_type()
                        ? static_cast<int>(*p->original_packet_type())
                        : -1,
                    p->retransmitted_sequence_number()
                        ? static_cast<int>(*p->retransmitted_sequence_number())
                        : -1,
                    p->PayloadType(), p->is_first_packet_of_frame(),
                    p->is_last_packet_of_frame(), p->is_key_frame(),
                    p->fec_protect_packet(), p->is_red(),
                    p->allow_retransmission(), p->allow_sending(),
                    p->is_sealed());
      }
    }
    NonPacedPacketSender::EnqueuePackets(std::move(packets));
  }
};

void Stress(Batch packets) {
  RTC_CHECK_GT(packets.size(), 1000u);
  Batch copies;
  for (const auto& p : packets)
    copies.push_back(std::make_unique<RtpPacketToSend>(*p));
  auto drain = [](Batch batch, uint16_t seq) {
    for (auto& p : batch) {
      auto snapshot = p->Buffer();
      p->SetSequenceNumber(seq);
      RTC_CHECK_EQ(p->SequenceNumber(), seq);
      RTC_CHECK_EQ(snapshot[2], 0);
      RTC_CHECK_EQ(snapshot[3], 0);
      RTC_CHECK(std::ranges::equal(p->payload(),
                                   std::span(snapshot.cdata(), snapshot.size())
                                       .subspan(p->headers_size())));
      p.reset();
    }
  };
  std::thread a(drain, std::move(packets), 123);
  std::thread b(drain, std::move(copies), 456);
  a.join();
  b.join();
}

void SendFrame(RTPSenderVideo& video,
               SimulatedClock& clock,
               int i,
               std::vector<uint8_t>& data) {
  constexpr VideoCodecType codecs[] = {kVideoCodecH264, kVideoCodecVP8,
                                       kVideoCodecAV1};
  const bool key = i % 60 == 0;
  RTPVideoHeader h;
  h.codec = codecs[(i / 60) % 3];
  h.frame_type =
      key ? VideoFrameType::kVideoFrameKey : VideoFrameType::kVideoFrameDelta;
  h.rotation = (i / 15) % 2 ? kVideoRotation_90 : kVideoRotation_0;
  if (h.codec == kVideoCodecH264) {
    h.video_type_header.emplace<RTPVideoHeaderH264>();
    data[0] = data[1] = data[2] = 0;
    data[3] = 1;
    data[4] = key ? 0x65 : 0x41;
  } else if (h.codec == kVideoCodecVP8) {
    auto& vp8 = h.video_type_header.emplace<RTPVideoHeaderVP8>();
    vp8.InitRTPVideoHeaderVP8();
    vp8.pictureId = i & 0x7fff;
    data[0] = key ? 0 : 1;
  } else {
    data[0] = 0x30;  // One frame OBU without a size field.
  }
  size_t size = key ? data.size() : 24000 + i * 997 % 18000;
  if (i % 20 >= 17)
    size = 450 + (i % 20 - 17) * 1200;  // One, two and three packets.
  RTC_CHECK(video.SendVideo(96, h.codec, 0xffff0000u + i * 1500,
                            clock.CurrentTime() - TimeDelta::Millis(6),
                            std::span(data).first(size), size, h,
                            TimeDelta::Millis(30), {}));
  clock.AdvanceTime(TimeDelta::Micros(16667));
}

enum class Stream { kMedia, kRed, kAudio };

int Run(Stream stream, bool verify, int frames) {
  const bool red = stream == Stream::kRed;
  SimulatedClock clock(Timestamp::Seconds(10));
  EnvironmentFactory factory;
  factory.Set(&clock);
  auto env = factory.Create();
  Sink sink(verify);
  RtpPacketHistory history(env,
                           RtpPacketHistory::PaddingMode::kRecentLargePacket);
  history.SetStorePacketsStatus(RtpPacketHistory::StorageMode::kStoreAndCull,
                                1000);
  history.SetRtt(TimeDelta::Millis(30));
  std::optional<UlpfecGenerator> fec;
  RtpRtcpInterface::Configuration config;
  config.audio = stream == Stream::kAudio;
  config.local_media_ssrc = 1234;
  config.rtx_send_ssrc = 5678;
  if (!config.audio)
    config.rtx_mode = kRtxRetransmitted | kRtxRedundantPayloads;
  config.rtx_payload_types = {{96, 97}, {98, 99}};
  config.outgoing_transport = &sink;
  config.mid = config.audio ? "audio" : "video";
  config.rid = "hi";
  config.enable_send_packet_batching = verify;
  if (red) {
    fec.emplace(env, 98, 100);
    config.fec_generator = &*fec;
    FecProtectionParams params{.fec_rate = 32, .max_fec_frames = 1};
    fec->SetProtectionParameters(params, params);
  }
  RtpSenderEgress egress(env, config, &history);
  PacketSequencer seq(config.local_media_ssrc, config.rtx_send_ssrc, true,
                      &clock);
  seq.set_media_sequence_number(65520);
  seq.set_rtx_sequence_number(65530);
  TraceSender trace(*TaskQueueBase::Current(), &egress, &seq);
  trace.verify = verify;
  // Vary every byte without introducing extra Annex B start codes.
  std::vector<uint8_t> data(config.audio ? 160 : 96000);
  for (size_t i = 0; i < data.size(); ++i)
    data[i] = 1 + i % 255;
  {
    RTPSender sender(env, config, &history, &trace);
    sender.SetMaxRtpPacketSize(1200);
    int id = 0;
    for (auto uri :
         {TransportSequenceNumber::Uri(), AbsoluteSendTime::Uri(),
          TransmissionOffset::Uri(), VideoOrientation::Uri(), RtpMid::Uri(),
          RtpStreamId::Uri(), RepairedRtpStreamId::Uri(),
          AbsoluteCaptureTimeExtension::Uri()}) {
      RTC_CHECK(
          sender.RegisterRtpHeaderExtension(uri, RtpHeaderExtensionId(++id)));
    }
    if (config.audio) {
      RTC_CHECK(sender.RegisterRtpHeaderExtension(AudioLevelExtension::Uri(),
                                                  RtpHeaderExtensionId(++id)));
      RTPSenderAudio audio(&clock, &sender);
      RTC_CHECK_EQ(audio.RegisterAudioPayload("audio", 111, 48000, 2, 64000),
                   0);
      for (int i = 0; i < frames; ++i) {
        uint16_t first = seq.media_sequence_number();
        RTC_CHECK(
            audio.SendAudio({.payload = data,
                             .payload_id = 111,
                             .rtp_timestamp = static_cast<uint32_t>(i * 960),
                             .capture_time = clock.CurrentTime(),
                             .audio_level_dbov = i % 128}));
        clock.AdvanceTime(TimeDelta::Millis(20));
        if (i % 37 == 0)
          RTC_CHECK_GT(sender.ReSendPacket(first), 0);
        if (i == 32)
          sender.OnReceivedAckOnSsrc(first);
      }
      return sink.packets;
    }
    RTPSenderVideo::Config cfg;
    cfg.clock = &clock;
    cfg.rtp_sender = &sender;
    cfg.field_trials = &env.field_trials();
    if (red) {
      cfg.fec_type = fec->GetFecType();
      cfg.fec_overhead_bytes = fec->MaxPacketOverhead();
      cfg.red_payload_type = 98;
    }
    RTPSenderVideo video(cfg);
    for (int i = 0; i < frames; ++i) {
      uint16_t first = seq.media_sequence_number();
      SendFrame(video, clock, i, data);
      egress.OnBatchComplete();
      if (i % 7 == 0)
        RTC_CHECK_GT(sender.ReSendPacket(first), 0);
      if (i % 31 == 0)
        sender.EnqueuePackets(sender.GeneratePadding(1050, true, true));
      egress.OnBatchComplete();
      if (i == 32)
        sender.OnReceivedAckOnSsrc(first);
      if (i == 64)
        sender.OnReceivedAckOnRtxSsrc(seq.rtx_sequence_number());
    }
    if (verify) {
      // Keep whole frame batches alive beyond both sender destructors.
      trace.defer = true;
      for (int i = 0; i < 180; ++i)
        SendFrame(video, clock, frames + i, data);
    }
  }
  if (verify) {
    Stress(std::move(trace.pending));
    std::thread clear([&] { history.Clear(); });
    clear.join();
  }
  return sink.packets;
}

void Benchmark(Stream stream) {
  Run(stream, false, 180);
  stats = {};
  tracking = true;
  const int64_t start = CpuNs();
  const int packets =
      Run(stream, false, stream == Stream::kAudio ? 135000 : 5400);
  const int64_t elapsed = CpuNs() - start;
  tracking = false;
  // Stream, packets, CPU ns/packet, allocations, requested, peak and live
  // bytes.
  std::printf("%s %d %.3f %llu %llu %llu %llu\n",
              stream == Stream::kAudio ? "audio"
              : stream == Stream::kRed ? "red"
                                       : "media",
              packets, static_cast<double>(elapsed) / packets,
              static_cast<unsigned long long>(stats.allocs),
              static_cast<unsigned long long>(stats.bytes),
              static_cast<unsigned long long>(stats.peak),
              static_cast<unsigned long long>(live.load()));
  RTC_CHECK_EQ(live.load(), 0u);
}
}  // namespace
}  // namespace webrtc

int main(int argc, char** argv) {
  RTC_CHECK(webrtc::ThreadManager::Instance()->WrapCurrentThread());
  const bool verify = argc == 2 && std::string_view(argv[1]) == "--verify";
  RTC_CHECK(argc == 1 || verify);
  using webrtc::Stream;
  for (auto stream : {Stream::kMedia, Stream::kRed, Stream::kAudio}) {
    if (verify)
      webrtc::Run(stream, true, 180);
    else
      webrtc::Benchmark(stream);
  }
  RTC_CHECK_EQ(std::fflush(stdout), 0);
  webrtc::ThreadManager::Instance()->UnwrapCurrentThread();
}
