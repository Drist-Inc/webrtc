// Copyright 2026 Driscord contributors. All Rights Reserved.
//
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file in the root of the source
// tree. An additional intellectual property rights grant can be found
// in the file PATENTS. All contributing project authors may
// be found in the AUTHORS file in the root of the source tree.

// Run once per sample, alternating SDK and candidate on the same pinned CPU.
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "api/environment/environment_factory.h"
#include "api/rtp_header_extension_id.h"
#include "api/task_queue/task_queue_base.h"
#include "api/units/data_rate.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "api/video/encoded_frame.h"
#include "api/video/frame_buffer.h"
#include "call/rtp_demuxer.h"
#include "call/rtp_packet_sink_interface.h"
#include "modules/include/module_common_types.h"
#include "modules/rtp_rtcp/include/report_block_data.h"
#include "modules/rtp_rtcp/include/rtp_header_extension_map.h"
#include "modules/rtp_rtcp/include/rtp_rtcp_defines.h"
#include "modules/rtp_rtcp/source/ntp_time_util.h"
#include "modules/rtp_rtcp/source/rtcp_packet/bye.h"
#include "modules/rtp_rtcp/source/rtcp_packet/compound_packet.h"
#include "modules/rtp_rtcp/source/rtcp_packet/dlrr.h"
#include "modules/rtp_rtcp/source/rtcp_packet/extended_reports.h"
#include "modules/rtp_rtcp/source/rtcp_packet/fir.h"
#include "modules/rtp_rtcp/source/rtcp_packet/nack.h"
#include "modules/rtp_rtcp/source/rtcp_packet/pli.h"
#include "modules/rtp_rtcp/source/rtcp_packet/receiver_report.h"
#include "modules/rtp_rtcp/source/rtcp_packet/remb.h"
#include "modules/rtp_rtcp/source/rtcp_packet/report_block.h"
#include "modules/rtp_rtcp/source/rtcp_packet/rrtr.h"
#include "modules/rtp_rtcp/source/rtcp_packet/sdes.h"
#include "modules/rtp_rtcp/source/rtcp_packet/sender_report.h"
#include "modules/rtp_rtcp/source/rtcp_packet/transport_feedback.h"
#include "modules/rtp_rtcp/source/rtcp_receiver.h"
#include "modules/rtp_rtcp/source/rtp_header_extensions.h"
#include "modules/rtp_rtcp/source/rtp_packet_received.h"
#include "modules/rtp_rtcp/source/rtp_rtcp_interface.h"
#include "modules/video_coding/nack_requester.h"
#include "rtc_base/buffer.h"
#include "rtc_base/checks.h"
#include "rtc_base/thread.h"
#include "system_wrappers/include/clock.h"

namespace {
struct Counters {
  size_t allocs = 0;
  size_t bytes = 0;
  size_t live = 0;
  size_t peak = 0;
};

thread_local Counters counters;
thread_local unsigned sample = 0;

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

void WriteBytes(std::string_view sv) {
  Write(sv.size());
  if (!sv.empty()) {
    RTC_CHECK_EQ(fwrite(sv.data(), 1, sv.size(), stdout), sv.size());
  }
}

void WriteOptInt64(std::optional<int64_t> v) {
  Write(v.has_value() ? 1u : 0u);
  Write(v.has_value() ? static_cast<uint64_t>(*v) : 0u);
}

// ============================================================================
// 1. NackRequester verify & benchmarks
// ============================================================================
struct RecordingNackSender final : NackSender {
  explicit RecordingNackSender(bool record) : record_(record) {}
  void SendNack(const std::vector<uint16_t>& sequence_numbers,
                bool buffering_allowed) override {
    ++calls;
    total_nacks += sequence_numbers.size();
    if (record_) {
      Write(0x4E41434Bu);  // "NACK"
      Write(buffering_allowed ? 1u : 0u);
      Write(sequence_numbers.size());
      for (uint16_t seq : sequence_numbers) {
        Write(seq);
      }
    }
  }
  bool record_;
  uint64_t calls = 0;
  uint64_t total_nacks = 0;
};

struct RecordingKeyFrameSender final : KeyFrameRequestSender {
  explicit RecordingKeyFrameSender(bool record) : record_(record) {}
  void RequestKeyFrame() override {
    ++requests;
    if (record_) {
      Write(0x4B455946u);  // "KEYF"
      Write(requests);
    }
  }
  bool record_;
  uint64_t requests = 0;
};

void VerifyNackRequester() {
  SimulatedClock clock(Timestamp::Seconds(100));
  auto env = CreateEnvironment(&clock);
  RecordingNackSender nack_sender(true);
  RecordingKeyFrameSender kf_sender(true);
  NackPeriodicProcessor processor;
  NackRequester nack(TaskQueueBase::Current(), &processor, &clock, &nack_sender,
                     &kf_sender, env.field_trials());
  nack.UpdateRtt(40);

  auto recv = [&](uint16_t seq, bool recovered = false) {
    int retries = nack.OnReceivedPacket(seq, recovered);
    Write(0x52454356u);
    Write(seq);
    Write(recovered ? 1u : 0u);
    Write(static_cast<uint64_t>(retries));
  };

  // Phase 1: In-order across 65535 -> 0 wrap-around + duplicate.
  for (int i = 0; i < 20; ++i) {
    recv(static_cast<uint16_t>(65528 + i));
  }
  recv(static_cast<uint16_t>(65528 + 19));  // duplicate newest
  nack.ProcessNacks();

  // Phase 2: Single loss, burst loss, out-of-order recovery & RTT retries.
  uint16_t base = static_cast<uint16_t>(65528 + 20);  // 12
  // Skip base, base+1, base+2, arrive base+3.
  recv(static_cast<uint16_t>(base + 3));
  clock.AdvanceTimeMilliseconds(20);
  nack.ProcessNacks();  // < RTT, should not resend yet
  clock.AdvanceTimeMilliseconds(20);
  nack.ProcessNacks();  // == RTT (40ms), should resend all 3
  recv(
      static_cast<uint16_t>(base + 1));  // out-of-order recovery (retries == 2)
  recv(static_cast<uint16_t>(base + 1));  // duplicate recovered (retries == 0)
  clock.AdvanceTimeMilliseconds(40);
  nack.ProcessNacks();                              // resend base and base+2
  nack.ClearUpTo(static_cast<uint16_t>(base + 2));  // clears base, keeps base+2
  clock.AdvanceTimeMilliseconds(40);
  nack.ProcessNacks();                    // only base+2
  recv(static_cast<uint16_t>(base + 2));  // retries == 4

  // Phase 3: FEC/RTX is_recovered out-of-order + wrap + gap skipping.
  uint16_t cur = static_cast<uint16_t>(base + 4);
  recv(static_cast<uint16_t>(cur + 2), /*recovered=*/true);
  recv(static_cast<uint16_t>(cur + 0), /*recovered=*/true);
  recv(static_cast<uint16_t>(cur + 1), /*recovered=*/true);
  recv(static_cast<uint16_t>(cur + 2), /*recovered=*/true);  // duplicate rec
  // Now normal packet at cur + 4 arrives: only cur + 3 should be NACKed!
  recv(static_cast<uint16_t>(cur + 4), /*recovered=*/false);
  nack.ClearUpTo(static_cast<uint16_t>(cur + 5));

  // Phase 4: Max retries (kMaxNackRetries == 100) eviction.
  uint16_t rbase = static_cast<uint16_t>(cur + 5);
  recv(rbase);
  recv(static_cast<uint16_t>(rbase + 2));  // rbase+1 is missing (retry 1 sent)
  for (int i = 0; i < 105; ++i) {
    clock.AdvanceTimeMilliseconds(40);
    nack.ProcessNacks();
  }
  // rbase+1 should have been evicted after 100 retries.
  recv(static_cast<uint16_t>(rbase + 1));

  // Phase 5: Age pruning (kMaxPacketAge == 10000) across wrap-around.
  uint16_t abase = 60000;
  nack.ClearUpTo(abase);
  recv(abase);
  recv(static_cast<uint16_t>(abase + 10));  // 9 packets in nack list
  // Advance in steps of 500 so we stay below kMaxNackPackets while aging out.
  for (int step = 1; step <= 25; ++step) {
    uint16_t next = static_cast<uint16_t>(abase + 10 + step * 500);
    // Feed consecutive packets to advance newest without overflowing nack list.
    for (int k = 1; k <= 500; ++k) {
      recv(static_cast<uint16_t>(abase + 10 + (step - 1) * 500 + k));
    }
    clock.AdvanceTimeMilliseconds(40);
    nack.ProcessNacks();
    (void)next;
  }

  // Phase 6: Large burst (800 packets) + in-order RTX recovery + ClearUpTo.
  uint16_t bbase = static_cast<uint16_t>(abase + 10 + 25 * 500 + 1);
  recv(bbase);
  recv(static_cast<uint16_t>(bbase + 801));  // 800 lost
  for (int k = 1; k <= 600; ++k) {
    recv(static_cast<uint16_t>(bbase + k));  // front-order recovery
  }
  nack.ClearUpTo(static_cast<uint16_t>(bbase + 802));

  // Phase 7: Overflow kMaxNackPackets (> 1000) triggers keyframe & clears list.
  uint16_t obase = static_cast<uint16_t>(bbase + 802);
  recv(obase);
  recv(static_cast<uint16_t>(obase + 1005));
  clock.AdvanceTimeMilliseconds(40);
  nack.ProcessNacks();

  // Phase 8: Recovered list age pruning (> 10000) across wrap-around.
  uint16_t rec_base = static_cast<uint16_t>(obase + 1010);
  recv(rec_base);
  for (int i = 1; i <= 20; ++i) {
    recv(static_cast<uint16_t>(rec_base + i * 700), /*recovered=*/true);
  }
  nack.ClearUpTo(static_cast<uint16_t>(rec_base + 14001));
  Write(nack_sender.calls);
  Write(nack_sender.total_nacks);
  Write(kf_sender.requests);
}

void BenchNackInOrder(int packets) {
  SimulatedClock clock(Timestamp::Seconds(100));
  auto env = CreateEnvironment(&clock);
  RecordingNackSender nack_sender(false);
  RecordingKeyFrameSender kf_sender(false);
  NackPeriodicProcessor processor;
  NackRequester nack(TaskQueueBase::Current(), &processor, &clock, &nack_sender,
                     &kf_sender, env.field_trials());
  nack.UpdateRtt(40);
  // Warm up initialized_ flag before measurement loop.
  nack.OnReceivedPacket(65530);

  ++sample;
  counters = {};
  const int64_t start = NowNs();
  for (int i = 0; i < packets; ++i) {
    nack.OnReceivedPacket(static_cast<uint16_t>(65531 + i));
    if ((i & 63) == 63) {
      clock.AdvanceTimeMilliseconds(20);
      nack.ProcessNacks();
    }
  }
  const int64_t elapsed = NowNs() - start;
  RTC_CHECK_EQ(nack_sender.calls, 0u);
  printf("nack_inorder,%d,%.2f,%zu,%zu,%zu\n", packets,
         static_cast<double>(elapsed) / packets, counters.allocs,
         counters.bytes, counters.peak);
}

void BenchNackLossBurst(int packets) {
  SimulatedClock clock(Timestamp::Seconds(100));
  auto env = CreateEnvironment(&clock);
  RecordingNackSender nack_sender(false);
  RecordingKeyFrameSender kf_sender(false);
  NackPeriodicProcessor processor;
  NackRequester nack(TaskQueueBase::Current(), &processor, &clock, &nack_sender,
                     &kf_sender, env.field_trials());
  nack.UpdateRtt(40);
  nack.OnReceivedPacket(0);

  // Precompute deterministic arrival schedule with ~3% burst loss + delayed
  // retransmits + occasional FEC recovery so benchmark loop has minimal noise.
  struct Event {
    uint16_t seq;
    uint8_t kind;  // 0=normal, 1=recovered, 2=clear_up_to, 3=process_nacks
  };
  std::vector<Event> events;
  events.reserve(static_cast<size_t>(packets) * 5 / 4);
  std::vector<uint16_t> delayed_rtx;
  uint16_t seq = 1;
  uint32_t rng = 0x12345678u;
  auto next_rng = [&]() -> uint32_t {
    rng = rng * 1664525u + 1013904223u;
    return rng;
  };
  for (int i = 0; i < packets; ++i) {
    uint32_t r = next_rng() & 255u;
    if (r < 4) {
      // Loss burst of 1..6 packets.
      int burst = 1 + static_cast<int>((next_rng() >> 8) % 6);
      for (int b = 0; b < burst; ++b) {
        if ((next_rng() & 3u) == 0) {
          events.push_back({seq, 1});  // FEC recovered before gap closes
        } else {
          delayed_rtx.push_back(seq);
        }
        ++seq;
      }
    }
    events.push_back({seq, 0});
    ++seq;
    if ((i & 31) == 31 && !delayed_rtx.empty()) {
      for (uint16_t rtx : delayed_rtx) {
        events.push_back({rtx, 0});
      }
      delayed_rtx.clear();
    }
    if ((i & 63) == 63) {
      events.push_back({0, 3});
    }
    if ((i & 255) == 255) {
      events.push_back({static_cast<uint16_t>(seq - 32), 2});
    }
  }

  ++sample;
  counters = {};
  const int64_t start = NowNs();
  uint64_t sink = 0;
  for (const Event& ev : events) {
    switch (ev.kind) {
      case 0:
        sink += static_cast<uint64_t>(nack.OnReceivedPacket(ev.seq, false));
        break;
      case 1:
        sink += static_cast<uint64_t>(nack.OnReceivedPacket(ev.seq, true));
        break;
      case 2:
        nack.ClearUpTo(ev.seq);
        break;
      case 3:
        clock.AdvanceTimeMilliseconds(20);
        nack.ProcessNacks();
        break;
    }
  }
  const int64_t elapsed = NowNs() - start;
  RTC_CHECK_GT(nack_sender.total_nacks + sink, 0u);
  printf("nack_loss_burst,%d,%.2f,%zu,%zu,%zu\n", packets,
         static_cast<double>(elapsed) / packets, counters.allocs,
         counters.bytes, counters.peak);
}

// ============================================================================
// 2. FrameBuffer verify & benchmarks
// ============================================================================
class BenchEncodedFrame final : public EncodedFrame {
 public:
  int64_t ReceivedTime() const override { return 0; }
};

std::unique_ptr<BenchEncodedFrame> MakeFrame(
    int64_t id,
    uint32_t ts,
    std::initializer_list<int64_t> refs,
    bool is_last = true) {
  auto f = std::make_unique<BenchEncodedFrame>();
  f->SetId(id);
  f->SetRtpTimestamp(ts);
  f->is_last_spatial_layer = is_last;
  f->num_references = refs.size();
  size_t idx = 0;
  for (int64_t r : refs) {
    f->references[idx++] = r;
  }
  return f;
}

void ReuseFrame(EncodedFrame& f,
                int64_t id,
                uint32_t ts,
                std::span<const int64_t> refs,
                bool is_last = true) {
  f.SetId(id);
  f.SetRtpTimestamp(ts);
  f.is_last_spatial_layer = is_last;
  f.num_references = refs.size();
  for (size_t i = 0; i < refs.size(); ++i) {
    f.references[i] = refs[i];
  }
}

void DumpFrameBufferState(const FrameBuffer& fb) {
  Write(fb.CurrentSize());
  WriteOptInt64(fb.LastContinuousFrameId());
  WriteOptInt64(fb.LastContinuousTemporalUnitFrameId());
  auto info = fb.DecodableTemporalUnitsInfo();
  Write(info.has_value() ? 1u : 0u);
  if (info) {
    Write(info->next_rtp_timestamp);
    Write(info->last_rtp_timestamp);
  }
  auto new_tus = fb.NewContinuousTemporalUnits();
  Write(new_tus.size());
  for (uint32_t ts : new_tus) {
    Write(ts);
  }
  Write(static_cast<uint64_t>(fb.GetTotalNumberOfContinuousTemporalUnits()));
  Write(static_cast<uint64_t>(fb.GetTotalNumberOfDroppedFrames()));
}

void VerifyFrameBuffer() {
  SimulatedClock clock(Timestamp::Seconds(1));
  auto env = CreateEnvironment(&clock);
  FrameBuffer fb(/*max_size=*/16, /*max_decode_history=*/64,
                 env.field_trials());

  auto insert_and_dump = [&](std::unique_ptr<EncodedFrame> f) {
    bool ok = fb.InsertFrame(std::move(f));
    Write(0x4642494Eu);  // "FBIN"
    Write(ok ? 1u : 0u);
    DumpFrameBufferState(fb);
  };
  auto extract_and_dump = [&]() {
    auto frames = fb.ExtractNextDecodableTemporalUnit();
    Write(0x46424558u);  // "FBEX"
    Write(frames.size());
    for (const auto& f : frames) {
      Write(static_cast<uint64_t>(f->Id()));
      Write(f->RtpTimestamp());
    }
    DumpFrameBufferState(fb);
  };

  // 1. In-order keyframe + P-frames + duplicate + invalid references.
  insert_and_dump(MakeFrame(10, 9000, {}));
  insert_and_dump(MakeFrame(10, 9000, {}));         // duplicate in buffer
  insert_and_dump(MakeFrame(11, 12000, {11}));      // self-ref invalid
  insert_and_dump(MakeFrame(11, 12000, {12}));      // forward-ref invalid
  insert_and_dump(MakeFrame(11, 12000, {10, 10}));  // dup-ref invalid
  extract_and_dump();
  insert_and_dump(MakeFrame(10, 9000, {}));  // already decoded
  insert_and_dump(MakeFrame(11, 12000, {10}));
  extract_and_dump();

  // 2. Out-of-order P-frames.
  insert_and_dump(MakeFrame(13, 18000, {12}));
  insert_and_dump(MakeFrame(14, 21000, {13}));
  extract_and_dump();  // none decodable yet
  insert_and_dump(MakeFrame(12, 15000, {11}));
  extract_and_dump();  // 12
  extract_and_dump();  // 13
  extract_and_dump();  // 14

  // 3. Multi-layer SVC temporal unit (3 spatial layers, same timestamp).
  insert_and_dump(MakeFrame(17, 24000, {16}, /*is_last=*/true));
  insert_and_dump(MakeFrame(15, 24000, {14}, /*is_last=*/false));
  insert_and_dump(MakeFrame(16, 24000, {15, 14}, /*is_last=*/false));
  extract_and_dump();  // extracts 15, 16, 17 together

  // 4. DropNextDecodableTemporalUnit leaves dependent continuous frame
  // non-decodable!
  insert_and_dump(MakeFrame(18, 27000, {17}));
  insert_and_dump(MakeFrame(19, 30000, {18}));
  fb.DropNextDecodableTemporalUnit();  // drops 18 without decoding
  Write(0x46424452u);                  // "FBDR"
  DumpFrameBufferState(fb);
  extract_and_dump();  // 19 must NOT be decodable!

  // 5. Keyframe with newer timestamp clears buffer and resumes.
  insert_and_dump(MakeFrame(20, 33000, {}));
  extract_and_dump();  // extracts 20 (and drops 19 ahead of it)

  // 6. Keyframe with older picture id but newer timestamp clears buffer.
  insert_and_dump(MakeFrame(5, 36000, {}));
  extract_and_dump();

  // 7. Fill buffer to max_size (16), reject non-keyframe, accept keyframe.
  for (int i = 0; i < 16; ++i) {
    insert_and_dump(MakeFrame(100 + i, 40000 + i * 3000, {99 + i}));
  }
  insert_and_dump(MakeFrame(116, 90000, {115}));  // rejected: full & non-KF
  insert_and_dump(MakeFrame(117, 93000, {}));     // KF clears buffer & inserts
  extract_and_dump();

  // 8. Steady-state loop (100 frames) exercising spare node recycling.
  int64_t prev = 117;
  uint32_t ts = 93000;
  for (int i = 0; i < 100; ++i) {
    ++prev;
    ts += 3000;
    if (i % 30 == 0) {
      insert_and_dump(MakeFrame(prev, ts, {}));
    } else {
      insert_and_dump(MakeFrame(prev, ts, {prev - 1}));
    }
    extract_and_dump();
  }
}

void BenchFrameBufferInOrder(int frames) {
  SimulatedClock clock(Timestamp::Seconds(1));
  auto env = CreateEnvironment(&clock);
  FrameBuffer fb(/*max_size=*/800, /*max_decode_history=*/4096,
                 env.field_trials());

  // Pre-allocate 1 reusable EncodedFrame so we strictly measure FrameBuffer
  // internal allocations and CPU.
  std::unique_ptr<EncodedFrame> reusable = MakeFrame(0, 0, {});
  // Warm up 1 keyframe so history & spare node pool are initialized.
  RTC_CHECK(fb.InsertFrame(std::move(reusable)));
  auto init = fb.ExtractNextDecodableTemporalUnit();
  RTC_CHECK_EQ(init.size(), 1u);
  reusable = std::move(init[0]);

  ++sample;
  counters = {};
  const int64_t start = NowNs();
  uint32_t ts = 3000;
  for (int i = 1; i <= frames; ++i) {
    int64_t ref = i - 1;
    if (i % 300 == 0) {
      ReuseFrame(*reusable, i, ts, {});
    } else {
      ReuseFrame(*reusable, i, ts, std::span<const int64_t>(&ref, 1));
    }
    RTC_CHECK(fb.InsertFrame(std::move(reusable)));
    auto out = fb.ExtractNextDecodableTemporalUnit();
    RTC_CHECK_EQ(out.size(), 1u);
    reusable = std::move(out[0]);
    ts += 3000;
  }
  const int64_t elapsed = NowNs() - start;
  printf("framebuffer_inorder,%d,%.2f,%zu,%zu,%zu\n", frames,
         static_cast<double>(elapsed) / frames, counters.allocs, counters.bytes,
         counters.peak);
}

void BenchFrameBufferSvcOoo(int temporal_units) {
  SimulatedClock clock(Timestamp::Seconds(1));
  auto env = CreateEnvironment(&clock);
  FrameBuffer fb(/*max_size=*/800, /*max_decode_history=*/4096,
                 env.field_trials());

  // Pool of reusable EncodedFrames (no per-frame new/delete noise).
  std::vector<std::unique_ptr<EncodedFrame>> pool;
  pool.reserve(16);
  for (int i = 0; i < 16; ++i) {
    pool.push_back(std::make_unique<BenchEncodedFrame>());
  }
  auto acquire = [&]() -> std::unique_ptr<EncodedFrame> {
    if (pool.empty())
      return std::make_unique<BenchEncodedFrame>();
    auto f = std::move(pool.back());
    pool.pop_back();
    return f;
  };
  auto release = [&](absl::InlinedVector<std::unique_ptr<EncodedFrame>, 4> v) {
    for (auto& f : v) {
      pool.push_back(std::move(f));
    }
  };

  // Warmup initial 2-layer keyframe TU (ids 0, 1).
  {
    auto f0 = acquire();
    ReuseFrame(*f0, 0, 0, {}, false);
    auto f1 = acquire();
    int64_t r0 = 0;
    ReuseFrame(*f1, 1, 0, std::span<const int64_t>(&r0, 1), true);
    RTC_CHECK(fb.InsertFrame(std::move(f0)));
    RTC_CHECK(fb.InsertFrame(std::move(f1)));
    release(fb.ExtractNextDecodableTemporalUnit());
  }

  ++sample;
  counters = {};
  const int64_t start = NowNs();
  int64_t id = 2;
  uint32_t ts = 3000;
  for (int tu = 1; tu <= temporal_units; ++tu) {
    const int64_t l0 = id;
    const int64_t l1 = id + 1;
    id += 2;
    auto f0 = acquire();
    auto f1 = acquire();
    if (tu % 120 == 0) {
      ReuseFrame(*f0, l0, ts, {}, false);
      ReuseFrame(*f1, l1, ts, std::span<const int64_t>(&l0, 1), true);
    } else {
      int64_t prev_l0 = l0 - 2;
      int64_t refs1[2] = {l0, l1 - 2};
      ReuseFrame(*f0, l0, ts, std::span<const int64_t>(&prev_l0, 1), false);
      ReuseFrame(*f1, l1, ts, std::span<const int64_t>(refs1, 2), true);
    }
    if ((tu & 7) == 0) {
      // Out-of-order spatial layers: insert L1 before L0.
      RTC_CHECK(fb.InsertFrame(std::move(f1)));
      RTC_CHECK(fb.InsertFrame(std::move(f0)));
    } else {
      RTC_CHECK(fb.InsertFrame(std::move(f0)));
      RTC_CHECK(fb.InsertFrame(std::move(f1)));
    }
    release(fb.ExtractNextDecodableTemporalUnit());
    ts += 3000;
  }
  const int64_t elapsed = NowNs() - start;
  printf("framebuffer_svc_ooo,%d,%.2f,%zu,%zu,%zu\n", temporal_units,
         static_cast<double>(elapsed) / temporal_units, counters.allocs,
         counters.bytes, counters.peak);
}

// ============================================================================
// 3. RtpDemuxer verify & benchmarks
// ============================================================================
struct RecordingSink final : RtpPacketSinkInterface {
  RecordingSink(uint64_t id, bool record) : id_(id), record_(record) {}
  void OnRtpPacket(const RtpPacketReceived& packet) override {
    ++packets;
    last_seq = packet.SequenceNumber();
    if (record_) {
      Write(0x53494E4Bu);  // "SINK"
      Write(id_);
      Write(packet.Ssrc());
      Write(packet.SequenceNumber());
    }
  }
  uint64_t id_;
  bool record_;
  uint64_t packets = 0;
  uint16_t last_seq = 0;
};

void VerifyRtpDemuxer() {
  RtpHeaderExtensionMap ext_map;
  ext_map.Register<RtpMid>(RtpHeaderExtensionId(1));
  ext_map.Register<RtpStreamId>(RtpHeaderExtensionId(2));
  ext_map.Register<RepairedRtpStreamId>(RtpHeaderExtensionId(3));

  auto make_pkt = [&](uint32_t ssrc, uint8_t pt, uint16_t seq,
                      std::string_view mid, std::string_view rsid,
                      std::string_view rrsid) {
    RtpPacketReceived pkt(&ext_map);
    pkt.SetSsrc(ssrc);
    pkt.SetPayloadType(pt);
    pkt.SetSequenceNumber(seq);
    if (!mid.empty())
      RTC_CHECK(pkt.SetExtension<RtpMid>(std::string(mid)));
    if (!rsid.empty())
      RTC_CHECK(pkt.SetExtension<RtpStreamId>(std::string(rsid)));
    if (!rrsid.empty())
      RTC_CHECK(pkt.SetExtension<RepairedRtpStreamId>(std::string(rrsid)));
    return pkt;
  };

  RtpDemuxer demuxer(/*use_mid=*/true);
  RecordingSink s1(1, true), s2(2, true), s3(3, true), s4(4, true), s5(5, true),
      s6(6, true), s7(7, true);

  // SSRC-only sink.
  RTC_CHECK(demuxer.AddSink(1001, &s1));
  // Bare MID sink (16-byte MID to exercise non-SSO std::string).
  const std::string long_mid = "mid0123456789abc";
  RTC_CHECK(demuxer.AddSink(RtpDemuxerCriteria(long_mid), &s2));
  // Simulcast MID + RSID sinks (16-byte strings).
  const std::string sim_mid = "sim0123456789xyz";
  const std::string rsid_lo = "ridlow0123456789";
  const std::string rsid_hi = "ridhigh012345678";
  RTC_CHECK(demuxer.AddSink(RtpDemuxerCriteria(sim_mid, rsid_lo), &s3));
  RTC_CHECK(demuxer.AddSink(RtpDemuxerCriteria(sim_mid, rsid_hi), &s4));
  // Bare RSID sink.
  demuxer.AddSink("barersid01234567", &s5);
  // Payload-type sinks: PT 96 unique (s6), PT 97 ambiguous (s6 + s7).
  {
    RtpDemuxerCriteria c6;
    c6.payload_types().insert(96);
    c6.payload_types().insert(97);
    RTC_CHECK(demuxer.AddSink(c6, &s6));
    RtpDemuxerCriteria c7;
    c7.payload_types().insert(97);
    RTC_CHECK(demuxer.AddSink(c7, &s7));
  }

  auto route = [&](const RtpPacketReceived& pkt) {
    bool ok = demuxer.OnRtpPacket(pkt);
    Write(0x444D5852u);  // "DMXR"
    Write(ok ? 1u : 0u);
  };

  // 1. SSRC direct routing.
  route(make_pkt(1001, 111, 1, "", "", ""));
  route(make_pkt(1001, 111, 2, "", "", ""));

  // 2. Unknown MID drops even for known SSRC!
  route(make_pkt(1001, 111, 3, "unknownmid012345", "", ""));
  // Known SSRC still works when no MID.
  route(make_pkt(1001, 111, 4, "", "", ""));

  // 3. MID latching + steady-state without MID + repeated MID.
  route(make_pkt(2001, 96, 10, long_mid, "", ""));
  route(make_pkt(2001, 96, 11, "", "", ""));
  route(make_pkt(2001, 96, 12, "", "", ""));
  route(make_pkt(2001, 96, 13, long_mid, "", ""));

  // 4. Simulcast MID+RSID latching + RRID overriding RSID + steady-state.
  route(make_pkt(3001, 96, 20, sim_mid, rsid_lo, ""));
  route(make_pkt(3001, 96, 21, "", "", ""));
  route(make_pkt(3002, 96, 22, sim_mid, rsid_lo, rsid_hi));  // RRID wins -> s4
  route(make_pkt(3002, 96, 23, "", "", ""));
  // Rebind SSRC 3001 from rsid_lo -> rsid_hi!
  route(make_pkt(3001, 96, 24, sim_mid, rsid_hi, ""));
  route(make_pkt(3001, 96, 25, "", "", ""));

  // 5. Bare RSID latching + steady-state.
  route(make_pkt(4001, 98, 30, "", "barersid01234567", ""));
  route(make_pkt(4001, 98, 31, "", "", ""));

  // 6. Payload type routing: unique PT 96 binds SSRC, ambiguous PT 97 drops.
  route(make_pkt(5001, 97, 40, "", "", ""));  // ambiguous -> drop
  route(make_pkt(5001, 96, 41, "", "", ""));  // unique -> s6 + binds SSRC 5001
  route(make_pkt(5001, 97, 42, "", "", ""));  // now SSRC 5001 is bound -> s6!

  // 7. Latched MID with missing RSID overrides signaled SSRC.
  route(make_pkt(6001, 98, 50, sim_mid, "", ""));  // latches sim_mid, drops
  RTC_CHECK(demuxer.AddSink(6001, &s1));
  route(make_pkt(6001, 98, 51, "", "", ""));  // still drops due to latched mid!
  route(make_pkt(6001, 98, 52, "", rsid_lo, ""));  // latches rsid_lo -> s3!
  route(make_pkt(6001, 98, 53, "", "", ""));       // steady-state -> s3!

  // 8. RemoveSink + AddSink preserves mid_by_ssrc_!
  RTC_CHECK(demuxer.RemoveSink(&s2));
  route(make_pkt(2001, 98, 60, "", "", ""));  // s2 removed -> drops
  RTC_CHECK(demuxer.AddSink(RtpDemuxerCriteria(long_mid), &s7));
  route(make_pkt(2001, 98, 61, "", "", ""));  // remembers long_mid -> s7!
  route(make_pkt(2001, 98, 62, "", "", ""));  // steady-state -> s7!

  // 9. GetSsrcsForSink + DescribePacket.
  for (const auto* s : {&s1, &s2, &s3, &s4, &s5, &s6, &s7}) {
    auto ssrcs = demuxer.GetSsrcsForSink(s);
    Write(ssrcs.size());
    for (uint32_t ssrc : ssrcs) {
      Write(ssrc);
    }
  }
  WriteBytes(RtpDemuxer::DescribePacket(
      make_pkt(3002, 96, 22, sim_mid, rsid_lo, rsid_hi)));

  // 10. RemoveAllSinks + match_any.
  demuxer.RemoveAllSinks();
  RTC_CHECK(demuxer.IsEmpty());
  RTC_CHECK(demuxer.AddSink(RtpDemuxerCriteria::MatchAny(), &s1));
  route(make_pkt(9999, 120, 70, "anything", "", ""));
  demuxer.RemoveAllSinks();
}

void BenchDemuxSsrcSteady(int packets) {
  RtpHeaderExtensionMap ext_map;
  ext_map.Register<RtpMid>(RtpHeaderExtensionId(1));
  ext_map.Register<RtpStreamId>(RtpHeaderExtensionId(2));
  ext_map.Register<RepairedRtpStreamId>(RtpHeaderExtensionId(3));

  RtpDemuxer demuxer(/*use_mid=*/true);
  constexpr int kStreams = 8;
  std::vector<std::unique_ptr<RecordingSink>> sinks;
  for (int i = 0; i < kStreams; ++i) {
    sinks.push_back(std::make_unique<RecordingSink>(i + 1, false));
  }
  // 4 bare MID streams + 4 simulcast MID+RSID streams.
  const std::string mids[4] = {"audiomid00000001", "audiomid00000002",
                               "videomid00000003", "screenmid0000004"};
  const std::string sim_mid = "simulcastmid0005";
  const std::string rsids[4] = {"layerq0000000001", "layerh0000000002",
                                "layerf0000000003", "layerr0000000004"};
  for (int i = 0; i < 4; ++i) {
    RTC_CHECK(demuxer.AddSink(RtpDemuxerCriteria(mids[i]), sinks[i].get()));
    RTC_CHECK(demuxer.AddSink(RtpDemuxerCriteria(sim_mid, rsids[i]),
                              sinks[4 + i].get()));
  }
  // Latch all 8 SSRCs via initial packets carrying extensions.
  for (int i = 0; i < kStreams; ++i) {
    RtpPacketReceived init(&ext_map);
    init.SetSsrc(10000u + static_cast<uint32_t>(i));
    init.SetPayloadType(96);
    if (i < 4) {
      RTC_CHECK(init.SetExtension<RtpMid>(mids[i]));
    } else {
      RTC_CHECK(init.SetExtension<RtpMid>(sim_mid));
      RTC_CHECK(init.SetExtension<RtpStreamId>(rsids[i - 4]));
    }
    RTC_CHECK(demuxer.OnRtpPacket(init));
  }
  // Pre-build 8 steady-state packets WITHOUT MID/RSID extensions.
  std::vector<RtpPacketReceived> pkts;
  pkts.reserve(kStreams);
  for (int i = 0; i < kStreams; ++i) {
    RtpPacketReceived pkt(&ext_map);
    pkt.SetSsrc(10000u + static_cast<uint32_t>(i));
    pkt.SetPayloadType(96);
    pkt.SetSequenceNumber(static_cast<uint16_t>(i));
    pkts.push_back(std::move(pkt));
  }
  // Warm up 1 pass of steady-state packets.
  for (int i = 0; i < kStreams; ++i) {
    RTC_CHECK(demuxer.OnRtpPacket(pkts[i]));
  }

  ++sample;
  counters = {};
  const int64_t start = NowNs();
  for (int i = 0; i < packets; ++i) {
    // Video bursts of 4 packets per SSRC, cycling through streams.
    const int idx = (i >> 2) & (kStreams - 1);
    RTC_CHECK(demuxer.OnRtpPacket(pkts[idx]));
  }
  const int64_t elapsed = NowNs() - start;
  demuxer.RemoveAllSinks();
  printf("demux_ssrc_steady,%d,%.2f,%zu,%zu,%zu\n", packets,
         static_cast<double>(elapsed) / packets, counters.allocs,
         counters.bytes, counters.peak);
}

void BenchDemuxMidRsidExt(int packets) {
  RtpHeaderExtensionMap ext_map;
  ext_map.Register<RtpMid>(RtpHeaderExtensionId(1));
  ext_map.Register<RtpStreamId>(RtpHeaderExtensionId(2));
  ext_map.Register<RepairedRtpStreamId>(RtpHeaderExtensionId(3));

  RtpDemuxer demuxer(/*use_mid=*/true);
  constexpr int kStreams = 4;
  std::vector<std::unique_ptr<RecordingSink>> sinks;
  const std::string sim_mid = "simulcastmid0005";
  const std::string rsids[kStreams] = {"layerq0000000001", "layerh0000000002",
                                       "layerf0000000003", "layerr0000000004"};
  std::vector<RtpPacketReceived> pkts;
  pkts.reserve(kStreams);
  for (int i = 0; i < kStreams; ++i) {
    sinks.push_back(std::make_unique<RecordingSink>(i + 1, false));
    RTC_CHECK(
        demuxer.AddSink(RtpDemuxerCriteria(sim_mid, rsids[i]), sinks[i].get()));
    RtpPacketReceived pkt(&ext_map);
    pkt.SetSsrc(20000u + static_cast<uint32_t>(i));
    pkt.SetPayloadType(96);
    RTC_CHECK(pkt.SetExtension<RtpMid>(sim_mid));
    RTC_CHECK(pkt.SetExtension<RtpStreamId>(rsids[i]));
    pkts.push_back(std::move(pkt));
  }
  for (int i = 0; i < kStreams; ++i) {
    RTC_CHECK(demuxer.OnRtpPacket(pkts[i]));  // latch during setup
  }

  ++sample;
  counters = {};
  const int64_t start = NowNs();
  for (int i = 0; i < packets; ++i) {
    RTC_CHECK(demuxer.OnRtpPacket(pkts[i & (kStreams - 1)]));
  }
  const int64_t elapsed = NowNs() - start;
  demuxer.RemoveAllSinks();
  printf("demux_mid_rsid_ext,%d,%.2f,%zu,%zu,%zu\n", packets,
         static_cast<double>(elapsed) / packets, counters.allocs,
         counters.bytes, counters.peak);
}

// ============================================================================
// 4. RTCPReceiver verify & benchmarks
// ============================================================================
struct RecordingModuleRtpRtcp final : RTCPReceiver::ModuleRtpRtcp {
  explicit RecordingModuleRtpRtcp(bool record) : record_(record) {}
  void SetTmmbn(std::vector<rtcp::TmmbItem> bounding_set) override {
    if (record_) {
      Write(0x544D4D42u);
      Write(bounding_set.size());
    }
  }
  void OnRequestSendReport() override {
    ++sr_reqs;
    if (record_)
      Write(0x53525251u);
  }
  void OnReceivedNack(const std::vector<uint16_t>& nack_seq_nums) override {
    nacks += nack_seq_nums.size();
    if (record_) {
      Write(0x524E4143u);
      Write(nack_seq_nums.size());
      for (uint16_t s : nack_seq_nums)
        Write(s);
    }
  }
  void OnReceivedRtcpReportBlocks(
      std::span<const ReportBlockData> report_blocks) override {
    report_block_calls += report_blocks.size();
    if (record_) {
      Write(0x52424C4Bu);
      Write(report_blocks.size());
      for (const auto& rb : report_blocks) {
        Write(rb.sender_ssrc());
        Write(rb.source_ssrc());
        Write(rb.fraction_lost_raw());
        Write(static_cast<uint64_t>(rb.cumulative_lost()));
        Write(rb.extended_highest_sequence_number());
        Write(rb.jitter());
        Write(static_cast<uint64_t>(rb.last_rtt().us()));
      }
    }
  }
  bool record_;
  uint64_t sr_reqs = 0;
  uint64_t nacks = 0;
  uint64_t report_block_calls = 0;
};

struct RecordingNetworkObserver final : NetworkLinkRtcpObserver {
  explicit RecordingNetworkObserver(bool record) : record_(record) {}
  void OnTransportFeedback(Timestamp receive_time,
                           const rtcp::TransportFeedback& feedback) override {
    twcc_packets += feedback.GetPacketStatusCount();
    if (record_) {
      Write(0x54574343u);
      Write(static_cast<uint64_t>(receive_time.us()));
      Write(feedback.GetBaseSequence());
      Write(feedback.GetPacketStatusCount());
      Write(feedback.GetReceivedPackets().size());
    }
  }
  void OnReceiverEstimatedMaxBitrate(Timestamp receive_time,
                                     DataRate bitrate) override {
    if (record_) {
      Write(0x52454D42u);
      Write(static_cast<uint64_t>(receive_time.us()));
      Write(static_cast<uint64_t>(bitrate.bps()));
    }
  }
  void OnReport(Timestamp receive_time,
                std::span<const ReportBlockData> report_blocks) override {
    reports += report_blocks.size();
    if (record_) {
      Write(0x4E525054u);
      Write(static_cast<uint64_t>(receive_time.us()));
      Write(report_blocks.size());
    }
  }
  void OnRttUpdate(Timestamp receive_time, TimeDelta rtt) override {
    ++rtt_updates;
    if (record_) {
      Write(0x52545455u);
      Write(static_cast<uint64_t>(receive_time.us()));
      Write(static_cast<uint64_t>(rtt.us()));
    }
  }
  bool record_;
  uint64_t twcc_packets = 0;
  uint64_t reports = 0;
  uint64_t rtt_updates = 0;
};

struct RecordingIntraObserver final : RtcpIntraFrameObserver {
  explicit RecordingIntraObserver(bool record) : record_(record) {}
  void OnReceivedIntraFrameRequest(uint32_t ssrc) override {
    ++requests;
    if (record_) {
      Write(0x494E5452u);
      Write(ssrc);
    }
  }
  bool record_;
  uint64_t requests = 0;
};

struct RecordingCnameCallback final : RtcpCnameCallback {
  explicit RecordingCnameCallback(bool record) : record_(record) {}
  void OnCname(uint32_t ssrc, absl::string_view cname) override {
    if (record_) {
      Write(0x434E414Du);
      Write(ssrc);
      WriteBytes(std::string_view(cname.data(), cname.size()));
    }
  }
  bool record_;
};

struct RecordingRbObserver final : ReportBlockDataObserver {
  explicit RecordingRbObserver(bool record) : record_(record) {}
  void OnReportBlockDataUpdated(ReportBlockData data) override {
    ++updates;
    if (record_) {
      Write(0x52425550u);
      Write(data.source_ssrc());
      Write(data.extended_highest_sequence_number());
    }
  }
  bool record_;
  uint64_t updates = 0;
};

struct RecordingCounterObserver final : RtcpPacketTypeCounterObserver {
  explicit RecordingCounterObserver(bool record) : record_(record) {}
  void RtcpPacketTypesCounterUpdated(
      uint32_t ssrc,
      const RtcpPacketTypeCounter& counter) override {
    if (record_) {
      Write(0x434E5452u);
      Write(ssrc);
      Write(counter.nack_packets);
      Write(counter.pli_packets);
      Write(counter.fir_packets);
      Write(counter.nack_requests);
      Write(counter.unique_nack_requests);
    }
  }
  bool record_;
};

Buffer BuildCompoundTwccRr(uint32_t remote_ssrc,
                           uint32_t local_ssrc,
                           uint32_t last_sr_ntp,
                           uint16_t base_seq,
                           uint8_t fb_seq,
                           Timestamp base_ts,
                           uint32_t ext_hi_seq) {
  rtcp::CompoundPacket compound;
  auto rr = std::make_unique<rtcp::ReceiverReport>();
  rr->SetSenderSsrc(remote_ssrc);
  rtcp::ReportBlock rb;
  rb.SetMediaSsrc(local_ssrc);
  rb.SetFractionLost(5);
  rb.SetCumulativeLost(12);
  rb.SetExtHighestSeqNum(ext_hi_seq);
  rb.SetJitter(42);
  rb.SetLastSr(last_sr_ntp);
  rb.SetDelayLastSr(0x00001000);  // ~62.5 ms
  rr->AddReportBlock(rb);
  compound.Append(std::move(rr));

  auto twcc = std::make_unique<rtcp::TransportFeedback>();
  twcc->SetSenderSsrc(remote_ssrc);
  twcc->SetMediaSsrc(local_ssrc);
  twcc->SetBase(base_seq, base_ts);
  twcc->SetFeedbackSequenceNumber(fb_seq);
  for (int i = 0; i < 20; ++i) {
    if (i == 7)
      continue;  // 1 missing packet in run
    RTC_CHECK(twcc->AddReceivedPacket(static_cast<uint16_t>(base_seq + i),
                                      base_ts + TimeDelta::Millis(i * 2)));
  }
  compound.Append(std::move(twcc));
  return compound.Build();
}

Buffer BuildCompoundSrNackPliXr(uint32_t remote_ssrc,
                                uint32_t local_ssrc,
                                NtpTime ntp,
                                uint32_t last_sr_ntp,
                                bool include_dlrr,
                                uint16_t nack_base,
                                uint32_t ext_hi_seq) {
  rtcp::CompoundPacket compound;
  auto sr = std::make_unique<rtcp::SenderReport>();
  sr->SetSenderSsrc(remote_ssrc);
  sr->SetNtp(ntp);
  sr->SetRtpTimestamp(90000);
  sr->SetPacketCount(1234);
  sr->SetOctetCount(567890);
  rtcp::ReportBlock rb;
  rb.SetMediaSsrc(local_ssrc);
  rb.SetFractionLost(2);
  rb.SetCumulativeLost(4);
  rb.SetExtHighestSeqNum(ext_hi_seq);
  rb.SetJitter(19);
  rb.SetLastSr(last_sr_ntp);
  rb.SetDelayLastSr(0x00000800);
  sr->AddReportBlock(rb);
  compound.Append(std::move(sr));

  auto nack = std::make_unique<rtcp::Nack>();
  nack->SetSenderSsrc(remote_ssrc);
  nack->SetMediaSsrc(local_ssrc);
  std::vector<uint16_t> ids = {nack_base, static_cast<uint16_t>(nack_base + 1),
                               static_cast<uint16_t>(nack_base + 3),
                               static_cast<uint16_t>(nack_base + 8)};
  nack->SetPacketIds(ids);
  compound.Append(std::move(nack));

  auto pli = std::make_unique<rtcp::Pli>();
  pli->SetSenderSsrc(remote_ssrc);
  pli->SetMediaSsrc(local_ssrc);
  compound.Append(std::move(pli));

  auto xr = std::make_unique<rtcp::ExtendedReports>();
  xr->SetSenderSsrc(remote_ssrc);
  rtcp::Rrtr rrtr;
  rrtr.SetNtp(ntp);
  xr->SetRrtr(rrtr);
  if (include_dlrr) {
    rtcp::ReceiveTimeInfo rti;
    rti.ssrc = local_ssrc;
    rti.last_rr = last_sr_ntp;
    rti.delay_since_last_rr = 0x00000800;
    xr->AddDlrrItem(rti);
  }
  compound.Append(std::move(xr));
  return compound.Build();
}

void VerifyRtcpReceiver() {
  SimulatedClock clock(Timestamp::Seconds(500));
  auto env = CreateEnvironment(&clock);
  RecordingModuleRtpRtcp owner(true);
  RecordingNetworkObserver net_obs(true);
  RecordingIntraObserver intra_obs(true);
  RecordingCnameCallback cname_cb(true);
  RecordingRbObserver rb_obs(true);
  RecordingCounterObserver cnt_obs(true);

  constexpr uint32_t kLocalSsrc = 0x11111111u;
  constexpr uint32_t kRemoteSsrc = 0x22222222u;
  RtpRtcpInterface::Configuration config;
  config.receiver_only = false;
  config.local_media_ssrc = kLocalSsrc;
  config.remote_ssrc = kRemoteSsrc;
  config.non_sender_rtt_measurement = true;
  config.network_link_rtcp_observer = &net_obs;
  config.intra_frame_callback = &intra_obs;
  config.rtcp_cname_callback = &cname_cb;
  config.report_block_data_observer = &rb_obs;
  config.rtcp_packet_type_counter_observer = &cnt_obs;

  RTCPReceiver receiver(env, config, &owner);
  uint32_t last_sr_ntp = CompactNtp(clock.CurrentNtpTime());
  clock.AdvanceTimeMilliseconds(100);

  // 1. Compound SR + NACK + PLI + XR(RRTR + DLRR).
  {
    Buffer pkt = BuildCompoundSrNackPliXr(kRemoteSsrc, kLocalSsrc,
                                          clock.CurrentNtpTime(), last_sr_ntp,
                                          /*include_dlrr=*/true, 500, 1000);
    receiver.IncomingPacket(pkt);
  }
  auto non_sender_rtt = receiver.GetNonSenderRTT();
  Write(non_sender_rtt.round_trip_time().has_value() ? 1u : 0u);
  if (non_sender_rtt.round_trip_time()) {
    Write(static_cast<uint64_t>(non_sender_rtt.round_trip_time()->us()));
  }
  Write(static_cast<uint64_t>(non_sender_rtt.round_trip_time_measurements()));

  // 2. Compound SR WITHOUT DLRR -> must invalidate non_sender_rtts_!
  clock.AdvanceTimeMilliseconds(50);
  {
    Buffer pkt = BuildCompoundSrNackPliXr(kRemoteSsrc, kLocalSsrc,
                                          clock.CurrentNtpTime(), last_sr_ntp,
                                          /*include_dlrr=*/false, 510, 1020);
    receiver.IncomingPacket(pkt);
  }
  non_sender_rtt = receiver.GetNonSenderRTT();
  Write(non_sender_rtt.round_trip_time().has_value() ? 1u : 0u);

  // 3. Compound RR + TWCC (matching SSRC) and TWCC (non-matching SSRC).
  clock.AdvanceTimeMilliseconds(30);
  {
    Buffer pkt = BuildCompoundTwccRr(kRemoteSsrc, kLocalSsrc, last_sr_ntp, 100,
                                     1, clock.CurrentTime(), 1050);
    receiver.IncomingPacket(pkt);
  }
  {
    Buffer pkt = BuildCompoundTwccRr(kRemoteSsrc, 0x99999999u, last_sr_ntp, 200,
                                     2, clock.CurrentTime(), 1060);
    receiver.IncomingPacket(pkt);
  }

  // 4. Compound SDES + FIR + REMB + duplicate FIR.
  clock.AdvanceTimeMilliseconds(50);
  {
    rtcp::CompoundPacket compound;
    auto sdes = std::make_unique<rtcp::Sdes>();
    sdes->AddCName(kRemoteSsrc, "peer@driscord");
    compound.Append(std::move(sdes));
    auto fir = std::make_unique<rtcp::Fir>();
    fir->SetSenderSsrc(kRemoteSsrc);
    fir->AddRequestTo(kLocalSsrc, 7);
    compound.Append(std::move(fir));
    auto remb = std::make_unique<rtcp::Remb>();
    remb->SetSenderSsrc(kRemoteSsrc);
    remb->SetBitrateBps(2500000);
    remb->SetSsrcs({kLocalSsrc});
    compound.Append(std::move(remb));
    Buffer pkt = compound.Build();
    receiver.IncomingPacket(pkt);
    clock.AdvanceTimeMilliseconds(50);
    receiver.IncomingPacket(pkt);  // duplicate FIR seq_nr=7 suppressed
  }

  // 5. Inspect state accessors.
  auto sr_stats = receiver.GetSenderReportStats();
  Write(sr_stats.has_value() ? 1u : 0u);
  if (sr_stats) {
    Write(sr_stats->packets_sent);
    Write(sr_stats->bytes_sent);
    Write(sr_stats->reports_count);
  }
  WriteOptInt64(receiver.AverageRtt()
                    ? std::optional<int64_t>(receiver.AverageRtt()->us())
                    : std::nullopt);
  WriteOptInt64(receiver.LastRtt()
                    ? std::optional<int64_t>(receiver.LastRtt()->us())
                    : std::nullopt);
  auto latest_rbs = receiver.GetLatestReportBlockData();
  Write(latest_rbs.size());
  for (const auto& rb : latest_rbs) {
    Write(rb.source_ssrc());
    Write(rb.extended_highest_sequence_number());
  }
  auto rtis = receiver.ConsumeReceivedXrReferenceTimeInfo();
  Write(rtis.size());
  for (const auto& rti : rtis) {
    Write(rti.ssrc);
    Write(rti.last_rr);
  }

  // 6. Malformed packet & BYE.
  const uint8_t bad_pkt[4] = {0x00, 0x00, 0x00, 0x00};
  receiver.IncomingPacket(bad_pkt);
  {
    rtcp::Bye bye;
    bye.SetSenderSsrc(kRemoteSsrc);
    Buffer pkt = bye.Build();
    receiver.IncomingPacket(pkt);
  }
  WriteOptInt64(receiver.LastRtt()
                    ? std::optional<int64_t>(receiver.LastRtt()->us())
                    : std::nullopt);
}

void BenchRtcpTwccRr(int packets) {
  SimulatedClock clock(Timestamp::Seconds(500));
  auto env = CreateEnvironment(&clock);
  RecordingModuleRtpRtcp owner(false);
  RecordingNetworkObserver net_obs(false);
  constexpr uint32_t kLocalSsrc = 0x11111111u;
  constexpr uint32_t kRemoteSsrc = 0x22222222u;
  RtpRtcpInterface::Configuration config;
  config.receiver_only = false;
  config.local_media_ssrc = kLocalSsrc;
  config.remote_ssrc = kRemoteSsrc;
  config.network_link_rtcp_observer = &net_obs;

  RTCPReceiver receiver(env, config, &owner);
  uint32_t last_sr_ntp = CompactNtp(clock.CurrentNtpTime());
  clock.AdvanceTimeMilliseconds(80);
  Buffer pkt = BuildCompoundTwccRr(kRemoteSsrc, kLocalSsrc, last_sr_ntp, 1000,
                                   1, clock.CurrentTime(), 5000);
  // Warmup so received_report_blocks_ map entry is already created.
  receiver.IncomingPacket(pkt);

  ++sample;
  counters = {};
  const int64_t start = NowNs();
  for (int i = 0; i < packets; ++i) {
    receiver.IncomingPacket(pkt);
  }
  const int64_t elapsed = NowNs() - start;
  RTC_CHECK_GT(net_obs.twcc_packets, 0u);
  printf("rtcp_twcc_rr,%d,%.2f,%zu,%zu,%zu\n", packets,
         static_cast<double>(elapsed) / packets, counters.allocs,
         counters.bytes, counters.peak);
}

void BenchRtcpSrNackPli(int packets) {
  SimulatedClock clock(Timestamp::Seconds(500));
  auto env = CreateEnvironment(&clock);
  RecordingModuleRtpRtcp owner(false);
  RecordingNetworkObserver net_obs(false);
  RecordingIntraObserver intra_obs(false);
  constexpr uint32_t kLocalSsrc = 0x11111111u;
  constexpr uint32_t kRemoteSsrc = 0x22222222u;
  RtpRtcpInterface::Configuration config;
  config.receiver_only = false;
  config.local_media_ssrc = kLocalSsrc;
  config.remote_ssrc = kRemoteSsrc;
  config.non_sender_rtt_measurement = true;
  config.network_link_rtcp_observer = &net_obs;
  config.intra_frame_callback = &intra_obs;

  RTCPReceiver receiver(env, config, &owner);
  uint32_t last_sr_ntp = CompactNtp(clock.CurrentNtpTime());
  clock.AdvanceTimeMilliseconds(80);
  Buffer pkt = BuildCompoundSrNackPliXr(kRemoteSsrc, kLocalSsrc,
                                        clock.CurrentNtpTime(), last_sr_ntp,
                                        /*include_dlrr=*/true, 500, 1000);
  receiver.IncomingPacket(pkt);

  ++sample;
  counters = {};
  const int64_t start = NowNs();
  for (int i = 0; i < packets; ++i) {
    receiver.IncomingPacket(pkt);
  }
  const int64_t elapsed = NowNs() - start;
  RTC_CHECK_GT(owner.nacks, 0u);
  printf("rtcp_sr_nack_pli,%d,%.2f,%zu,%zu,%zu\n", packets,
         static_cast<double>(elapsed) / packets, counters.allocs,
         counters.bytes, counters.peak);
}

void Run(bool verify) {
  ThreadManager::Instance()->WrapCurrentThread();
  if (verify) {
    VerifyNackRequester();
    VerifyFrameBuffer();
    VerifyRtpDemuxer();
    VerifyRtcpReceiver();
  } else {
    printf("case,ops,ns_per_op,allocs,bytes,peak_live_bytes\n");
    BenchNackInOrder(200000);
    BenchNackLossBurst(100000);
    BenchFrameBufferInOrder(100000);
    BenchFrameBufferSvcOoo(50000);
    BenchDemuxSsrcSteady(200000);
    BenchDemuxMidRsidExt(200000);
    BenchRtcpTwccRr(50000);
    BenchRtcpSrNackPli(50000);
  }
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
