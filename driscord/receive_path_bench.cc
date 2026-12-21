// Copyright 2026 Driscord contributors. All Rights Reserved.
//
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file in the root of the source
// tree. An additional intellectual property rights grant can be found
// in the file PATENTS. All contributing project authors may
// be found in the AUTHORS file in the root of the source tree.

// Run once per sample, alternating SDK and candidate on the same pinned CPU.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <string_view>

#include "api/call/transport.h"
#include "api/environment/environment_factory.h"
#include "api/neteq/tick_timer.h"
#include "api/rtp_header_extension_id.h"
#include "api/task_queue/task_queue_base.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "api/video/encoded_frame.h"
#include "call/video_receive_stream.h"
#include "modules/audio_coding/neteq/packet_arrival_history.h"
#include "modules/rtp_rtcp/include/receive_statistics.h"
#include "modules/rtp_rtcp/include/rtp_header_extension_map.h"
#include "modules/rtp_rtcp/source/packet_loss_stats.h"
#include "modules/rtp_rtcp/source/rtp_generic_frame_descriptor.h"
#include "modules/rtp_rtcp/source/rtp_generic_frame_descriptor_extension.h"
#include "modules/rtp_rtcp/source/rtp_packet_received.h"
#include "modules/video_coding/nack_requester.h"
#include "rtc_base/checks.h"
#include "rtc_base/thread.h"
#include "system_wrappers/include/clock.h"
#include "video/rtp_video_stream_receiver2.h"

namespace {
// Only count allocations made and released on the synchronous replay thread.
// Tag each allocation so teardown from an earlier case cannot reduce live
// bytes.
struct Counters {
  size_t allocs = 0;
  size_t bytes = 0;
  size_t live = 0;
  size_t peak = 0;
};

thread_local Counters counters;
thread_local unsigned sample;

struct Header {
  void* base;
  size_t size;
  unsigned sample;
};

void* Allocate(size_t size, size_t alignment) {
  const size_t overhead = sizeof(Header) + alignment;
  if (size > std::numeric_limits<size_t>::max() - overhead)
    std::abort();
  void* base = std::malloc(size + overhead);
  if (!base)
    std::abort();
  void* data = static_cast<char*>(base) + sizeof(Header);
  size_t space = size + alignment;
  std::align(alignment, size, data, space);
  new (static_cast<char*>(data) - sizeof(Header)) Header{base, size, sample};
  ++counters.allocs;
  counters.bytes += size;
  counters.live += size;
  counters.peak = std::max(counters.peak, counters.live);
  return data;
}
}  // namespace

void* operator new(size_t size) {
  return Allocate(size, __STDCPP_DEFAULT_NEW_ALIGNMENT__);
}
void* operator new[](size_t size) {
  return ::operator new(size);
}
void* operator new(size_t size, std::align_val_t alignment) {
  return Allocate(size, static_cast<size_t>(alignment));
}
void* operator new[](size_t size, std::align_val_t alignment) {
  return ::operator new(size, alignment);
}
void operator delete(void* ptr) noexcept {
  if (!ptr)
    return;
  auto* header =
      reinterpret_cast<Header*>(static_cast<char*>(ptr) - sizeof(Header));
  if (header->sample == sample)
    counters.live -= header->size;
  std::free(header->base);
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
void operator delete(void* p, std::align_val_t) noexcept {
  ::operator delete(p);
}
void operator delete[](void* p, std::align_val_t) noexcept {
  ::operator delete(p);
}
void operator delete(void* p, size_t, std::align_val_t) noexcept {
  ::operator delete(p);
}
void operator delete[](void* p, size_t, std::align_val_t) noexcept {
  ::operator delete(p);
}

namespace webrtc {
namespace {
int64_t NowNs() {
#if defined(CLOCK_THREAD_CPUTIME_ID)
  timespec now;
  RTC_CHECK_EQ(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now), 0);
  return now.tv_sec * 1000000000LL + now.tv_nsec;
#else
  return static_cast<int64_t>(std::clock() * (1e9 / CLOCKS_PER_SEC));
#endif
}

void Write(uint64_t value) {
  RTC_CHECK_EQ(fwrite(&value, sizeof(value), 1, stdout), 1u);
}

void Loss(int packets, bool verify, bool burst) {
  PacketLossStats stats;
  constexpr int offsets[] = {0, 2, 1, 2, 5, 7, 8, 9};
  for (int i = 0; i < packets; ++i) {
    int seq = burst ? (i / 8) * 12 + offsets[i % 8] : i * 2;
    if (verify && i < 128)
      seq = i;
    // Force pruning at the wrapped-buffer threshold before it reaches 100.
    if (verify && i >= 2048)
      seq = (i - 2048) * 991;
    stats.AddLostPacket(static_cast<uint16_t>(65530 + seq));
    if (verify || i % 64 == 63) {
      const int singles = stats.GetSingleLossCount();
      const int events = stats.GetMultipleLossEventCount();
      const int multi = stats.GetMultipleLossPacketCount();
      if (verify) {
        Write(singles);
        Write(events);
        Write(multi);
      }
    }
  }
}

void Arrivals(int packets, bool verify, bool impaired) {
  TickTimer timer;
  PacketArrivalHistory history(&timer, 2000);
  history.set_sample_rate(48000);
  for (int i = 0; i < packets; ++i) {
    timer.Increment(impaired && i % 31 == 0 ? 8 : 2);
    int index = i;
    if (impaired) {
      switch (i % 64) {
        case 15:
          ++index;
          break;
        case 16:
        case 30:
          --index;
          break;
        case 42:
        case 43:
        case 44:
          index -= 120;
          break;
      }
    }
    const uint32_t timestamp = (static_cast<uint32_t>(index) - 16) * 960;
    const bool inserted = history.Insert(timestamp, 960);
    if (verify) {
      Write(inserted);
      Write(history.size());
      Write(history.IsNewestRtpTimestamp(timestamp));
      Write(history.GetDelayMs(timestamp));
      Write(history.GetMaxDelayMs());
      if (i % 257 == 0) {
        Write(history.Insert(timestamp + 480, 480));
        Write(history.Insert(timestamp, 1920));
        Write(history.Insert(timestamp - 96000, 960));
      }
      if (i == packets / 2) {
        history.Reset();
        Write(history.size());
        Write(history.GetMaxDelayMs());
      }
    }
  }
}

struct Sink : Transport, RtpVideoStreamReceiver2::OnCompleteFrameCallback {
  bool SendRtp(std::span<const uint8_t>, const PacketOptions&) override {
    return true;
  }
  bool SendRtcp(std::span<const uint8_t>, const PacketOptions&) override {
    return true;
  }
  void OnCompleteFrame(std::unique_ptr<EncodedFrame> frame) override {
    ++frames;
    id = frame->Id();
  }
  int frames = 0;
  int64_t id = 0;
};

// Compare every retained entry with the two maps in v160-driscord.4.
template <class Receiver>
void WriteHistory(const Receiver& receiver) {
  if constexpr (requires { receiver.frame_history(); }) {
    Write(receiver.frame_history().size());
    for (const auto& [id, info] : receiver.frame_history()) {
      Write(id);
      Write(info.last_seq_num);
      Write(info.rtp_timestamp);
    }
  } else {
    Write(receiver.last_seq_num_for_pic_id().size());
    for (const auto& [id, seq] : receiver.last_seq_num_for_pic_id()) {
      Write(id);
      Write(seq);
      Write(receiver.last_timestamp_for_pic_id().at(id));
    }
  }
}

void Video(int packets, bool verify, bool stalled) {
  SimulatedClock clock(Timestamp::Seconds(1));
  auto env = CreateEnvironment(&clock);
  Sink sink;
  VideoReceiveStreamInterface::Config config(&sink);
  config.rtp.remote_ssrc = 111;
  config.rtp.nack.rtp_history_ms = 1000;
  auto stats = ReceiveStatistics::CreateThreadCompatible(&clock);
  NackPeriodicProcessor nack;
  RtpVideoStreamReceiver2 receiver(
      env, TaskQueueBase::Current(), &sink, nullptr, nullptr, &config,
      TimeDelta::Millis(200), stats.get(), nullptr, nullptr, &nack, &sink,
      nullptr, nullptr, nullptr);
  receiver.SetRtcpMode(RtcpMode::kOff);
  receiver.AddReceiveCodec(100, kVideoCodecGeneric, {}, false);
  receiver.StartReceive();
  RtpHeaderExtensionMap extensions;
  extensions.Register<RtpGenericFrameDescriptorExtension00>(
      RtpHeaderExtensionId(5));
  RtpGenericFrameDescriptor descriptor;
  descriptor.SetFirstPacketInSubFrame(true);
  descriptor.SetLastPacketInSubFrame(true);
  constexpr uint8_t data[] = {3, 1, 2, 3};
  for (int i = 0; i < packets; ++i) {
    RtpPacketReceived packet(&extensions);
    packet.SetPayloadType(100);
    descriptor.SetFrameId(static_cast<uint16_t>(i + 1));
    RTC_CHECK(
        packet.SetExtension<RtpGenericFrameDescriptorExtension00>(descriptor));
    packet.SetPayload(data);
    packet.SetMarker(true);
    // A large backwards jump with newer media resets the frame history.
    const int jump = verify && i >= 3000 ? 5000 : 0;
    packet.SetSequenceNumber(static_cast<uint16_t>(65530 + i - jump));
    packet.SetTimestamp((static_cast<uint32_t>(i) - 6) * 3000);
    packet.SetSsrc(111);
    packet.set_arrival_time(clock.CurrentTime());
    receiver.OnRtpPacket(packet);
    receiver.FrameContinuous(sink.id);
    if (verify && (i == 16 || i == 2048 || i == 3000 || i == packets - 1))
      WriteHistory(receiver);
    if (verify && stalled && i == 2200)
      receiver.FrameDecoded(sink.id - 32);
    if (!stalled || i == packets - 1)
      receiver.FrameDecoded(sink.id);
    clock.AdvanceTimeMilliseconds(33);
  }
  RTC_CHECK_EQ(sink.frames, packets);
  if (verify)
    WriteHistory(receiver);
  receiver.StopReceive();
}

void Run(bool verify) {
  ThreadManager::Instance()->WrapCurrentThread();
  if (!verify)
    printf("case,packets,ns_per_packet,allocs,bytes,peak_live_bytes\n");
  auto measure = [verify](const char* name, auto run, int packets,
                          bool impaired) {
    if (verify) {
      run(4096, true, impaired);
      return;
    }
    ++sample;
    counters = {};
    const int64_t start = NowNs();
    run(packets, false, impaired);
    const int64_t elapsed = NowNs() - start;
    printf("%s,%d,%.2f,%zu,%zu,%zu\n", name, packets,
           static_cast<double>(elapsed) / packets, counters.allocs,
           counters.bytes, counters.peak);
  };
  measure("loss_single", Loss, 640000, false);
  measure("loss_burst", Loss, 640000, true);
  measure("arrival_ordered", Arrivals, 640000, false);
  measure("arrival_impaired", Arrivals, 640000, true);
  measure("video_decoded", Video, 65536, false);
  measure("video_stalled", Video, 65536, true);
  ThreadManager::Instance()->UnwrapCurrentThread();
}
}  // namespace
}  // namespace webrtc

int main(int argc, char** argv) {
  const bool verify = argc == 2 && std::string_view(argv[1]) == "--verify";
  if (argc != 1 && !verify)
    return 1;
  webrtc::Run(verify);
  return fflush(stdout) == 0 && !ferror(stdout) ? 0 : 1;
}
