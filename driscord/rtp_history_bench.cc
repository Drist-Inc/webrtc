// Copyright 2026 Driscord contributors. All Rights Reserved.
//
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file in the root of the source
// tree. An additional intellectual property rights grant can be found
// in the file PATENTS. All contributing project authors may
// be found in the AUTHORS file in the root of the source tree.

#include <time.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>
#include <string_view>
#include <utility>
#include <vector>

#include "api/environment/environment_factory.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "modules/rtp_rtcp/include/rtp_rtcp_defines.h"
#include "modules/rtp_rtcp/source/rtp_packet_history.h"
#include "modules/rtp_rtcp/source/rtp_packet_to_send.h"
#include "rtc_base/checks.h"
#include "system_wrappers/include/clock.h"

namespace {
std::atomic<uint64_t> g_alloc_count{0};
std::atomic<uint64_t> g_alloc_bytes{0};
std::atomic<bool> g_track_allocs{false};
}  // namespace

void* operator new(std::size_t size) {
  if (g_track_allocs.load(std::memory_order_relaxed)) {
    g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    g_alloc_bytes.fetch_add(size, std::memory_order_relaxed);
  }
  void* ptr = std::malloc(size == 0 ? 1 : size);
  if (!ptr) {
    std::abort();
  }
  return ptr;
}

void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }

namespace webrtc {
namespace {

int64_t ThreadTimeNs() {
  timespec now;
  RTC_CHECK_EQ(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now), 0);
  return now.tv_sec * 1000000000LL + now.tv_nsec;
}

std::unique_ptr<RtpPacketToSend> MakeVideoPacket(uint16_t seq,
                                                 size_t payload_size,
                                                 bool allow_sending = true) {
  auto packet = std::make_unique<RtpPacketToSend>(nullptr);
  packet->set_packet_type(RtpPacketMediaType::kVideo);
  packet->SetSsrc(0x11223344);
  packet->SetSequenceNumber(seq);
  packet->SetTimestamp(static_cast<uint32_t>(seq) * 3000u);
  packet->set_allow_retransmission(true);
  packet->set_allow_sending(allow_sending);
  uint8_t* payload = packet->AllocatePayload(payload_size);
  for (size_t i = 0; i < payload_size; ++i) {
    payload[i] = static_cast<uint8_t>((seq + i) & 0xff);
  }
  return packet;
}

void WriteU32(uint32_t v) { std::fwrite(&v, sizeof(v), 1, stdout); }

void Verify() {
  SimulatedClock clock(Timestamp::Seconds(10));
  EnvironmentFactory env_factory;
  env_factory.Set(&clock);
  Environment env = env_factory.Create();

  for (auto mode : {RtpPacketHistory::PaddingMode::kRecentLargePacket,
                    RtpPacketHistory::PaddingMode::kDefault}) {
    RtpPacketHistory history(env, mode);
    history.SetStorePacketsStatus(RtpPacketHistory::StorageMode::kStoreAndCull,
                                  600);
    history.SetRtt(TimeDelta::Millis(30));

    uint16_t seq = 65520;  // Cross 16-bit wrap boundary.
    for (int step = 0; step < 3000; ++step) {
      size_t size = 1150;
      if (step % 17 == 0) {
        size = 300;  // Smaller than large packet by > hysteresis.
      } else if (step % 23 == 0) {
        size = 1200;
      }
      auto pkt = MakeVideoPacket(seq, size, /*allow_sending=*/(step % 31 != 0));
      if (pkt->allow_sending()) {
        history.OnPacketSent(std::move(pkt), clock.CurrentTime());
      } else {
        history.PutRtpPacket(std::move(pkt), clock.CurrentTime());
      }

      // Duplicate insert test.
      if (step % 97 == 0) {
        auto dup = MakeVideoPacket(seq, size > 400 ? size - 200 : size + 200);
        history.OnPacketSent(std::move(dup), clock.CurrentTime());
      }

      // Retransmission + sealed replacement test.
      if (step > 10 && step % 37 == 0) {
        uint16_t rtx_seq = static_cast<uint16_t>(seq - 5);
        auto rtx = history.GetPacketAndMarkAsPending(rtx_seq);
        WriteU32(rtx ? rtx->SequenceNumber() : 0xffffffffu);
        WriteU32(rtx ? static_cast<uint32_t>(rtx->payload_size()) : 0u);
        if (rtx) {
          rtx->set_packet_type(RtpPacketMediaType::kRetransmission);
          rtx->set_retransmitted_sequence_number(rtx_seq);
          history.OnPacketSent(std::move(rtx), clock.CurrentTime());
        }
      }

      // Periodic padding query (both before and after culling).
      if (step % 29 == 0) {
        auto pad = history.GetPayloadPaddingPacket();
        WriteU32(pad ? pad->SequenceNumber() : 0xffffffffu);
        WriteU32(pad ? static_cast<uint32_t>(pad->payload_size()) : 0u);
        if (pad && pad->payload_size() > 0) {
          WriteU32(pad->payload()[0]);
        }
      }

      // Periodic ack culling.
      if (step % 41 == 0 && step > 50) {
        uint16_t acks[3] = {static_cast<uint16_t>(seq - 40),
                            static_cast<uint16_t>(seq - 39),
                            static_cast<uint16_t>(seq - 38)};
        history.CullAcknowledgedPackets(acks);
      }

      // Time jump to force culling of large packet into materialized copy.
      if (step % 250 == 0) {
        clock.AdvanceTime(TimeDelta::Seconds(5));
        auto pad_after_cull = history.GetPayloadPaddingPacket();
        WriteU32(pad_after_cull ? pad_after_cull->SequenceNumber()
                                : 0xffffffffu);
        WriteU32(pad_after_cull
                     ? static_cast<uint32_t>(pad_after_cull->payload_size())
                     : 0u);
      } else {
        clock.AdvanceTime(TimeDelta::Millis(1));
      }

      if (step == 1500) {
        history.Clear();
        auto pad_after_clear = history.GetPayloadPaddingPacket();
        WriteU32(pad_after_clear ? 1u : 0u);
      }
      ++seq;
    }
  }
}

void Benchmark() {
  SimulatedClock clock(Timestamp::Seconds(10));
  EnvironmentFactory env_factory;
  env_factory.Set(&clock);
  Environment env = env_factory.Create();
  constexpr int kPackets = 100000;

  // Pre-build packets so measurement isolates RtpPacketHistory itself.
  std::vector<std::unique_ptr<RtpPacketToSend>> packets;
  packets.reserve(kPackets);
  for (int i = 0; i < kPackets; ++i) {
    size_t sz = (i % 13 == 0) ? 400 : 1180;
    packets.push_back(MakeVideoPacket(static_cast<uint16_t>(i), sz));
  }

  RtpPacketHistory history(env,
                           RtpPacketHistory::PaddingMode::kRecentLargePacket);
  history.SetStorePacketsStatus(RtpPacketHistory::StorageMode::kStoreAndCull,
                                1000);
  history.SetRtt(TimeDelta::Millis(25));

  g_alloc_count.store(0, std::memory_order_relaxed);
  g_alloc_bytes.store(0, std::memory_order_relaxed);
  g_track_allocs.store(true, std::memory_order_relaxed);
  const int64_t t0 = ThreadTimeNs();
  for (int i = 0; i < kPackets; ++i) {
    history.OnPacketSent(std::move(packets[i]), clock.CurrentTime());
    clock.AdvanceTime(TimeDelta::Micros(500));
  }
  const int64_t t1 = ThreadTimeNs();
  g_track_allocs.store(false, std::memory_order_relaxed);

  std::printf(
      "RtpPacketHistory (kRecentLargePacket, %d video pkts): %.1f ns/pkt, "
      "allocs=%llu, bytes=%llu\n",
      kPackets, static_cast<double>(t1 - t0) / kPackets,
      static_cast<unsigned long long>(g_alloc_count.load()),
      static_cast<unsigned long long>(g_alloc_bytes.load()));
}

}  // namespace
}  // namespace webrtc

int main(int argc, char** argv) {
  if (argc > 1 && std::string_view(argv[1]) == "--verify") {
    webrtc::Verify();
    return 0;
  }
  webrtc::Benchmark();
  return 0;
}
