// Copyright 2026 Driscord contributors. All Rights Reserved.
//
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file in the root of the source
// tree. An additional intellectual property rights grant can be found
// in the file PATENTS.  All contributing project authors may
// be found in the AUTHORS file in the root of the source tree.

#include <time.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <optional>
#include <string_view>
#include <vector>

#include "api/transport/ecn_marking.h"
#include "api/transport/network_types.h"
#include "api/units/data_size.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "modules/congestion_controller/rtp/transport_feedback_adapter.h"
#include "modules/rtp_rtcp/include/rtp_rtcp_defines.h"
#include "modules/rtp_rtcp/source/ntp_time_util.h"
#include "modules/rtp_rtcp/source/rtcp_packet/congestion_control_feedback.h"
#include "modules/rtp_rtcp/source/rtcp_packet/transport_feedback.h"
#include "modules/rtp_rtcp/source/rtp_packet_to_send.h"
#include "rtc_base/checks.h"
#include "rtc_base/network/sent_packet.h"
#include "rtc_base/network_route.h"

namespace {
std::atomic<uint64_t> g_alloc_count{0};
std::atomic<uint64_t> g_alloc_bytes{0};
bool g_track_allocs = false;
}  // namespace

void* operator new(std::size_t size) {
  if (g_track_allocs) {
    g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    g_alloc_bytes.fetch_add(size, std::memory_order_relaxed);
  }
  void* ptr = std::malloc(size ? size : 1);
  if (!ptr)
    throw std::bad_alloc();
  return ptr;
}

void operator delete(void* ptr) noexcept {
  std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept {
  std::free(ptr);
}

namespace webrtc {
namespace {

int64_t ThreadTimeNs() {
  timespec now;
  RTC_CHECK_EQ(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now), 0);
  return now.tv_sec * 1000000000LL + now.tv_nsec;
}

RtpPacketToSend MakePacket(uint32_t ssrc,
                           uint16_t rtp_seq,
                           int64_t transport_seq,
                           RtpPacketMediaType type,
                           size_t payload_bytes,
                           bool ect1 = false) {
  RtpPacketToSend pkt(nullptr);
  pkt.SetSsrc(ssrc);
  pkt.SetSequenceNumber(rtp_seq);
  pkt.set_packet_type(type);
  pkt.set_transport_sequence_number(transport_seq);
  pkt.SetPayloadSize(payload_bytes);
  if (ect1)
    pkt.set_send_as_ect1();
  return pkt;
}

SentPacketInfo MakeSentInfo(int64_t transport_seq, int64_t send_time_ms) {
  SentPacketInfo info;
  info.packet_id = static_cast<int64_t>(static_cast<uint16_t>(transport_seq));
  info.send_time_ms = send_time_ms;
  info.info.included_in_feedback = true;
  info.info.included_in_allocation = true;
  return info;
}

void PrintFeedback(const char* tag,
                   const std::optional<TransportPacketsFeedback>& fb) {
  if (!fb) {
    printf("%s none\n", tag);
    return;
  }
  printf("%s t=%lld inflight=%lld n=%zu\n", tag,
         fb->feedback_time.us<long long>(),
         fb->data_in_flight.bytes<long long>(), fb->packet_feedbacks.size());
  for (const auto& r : fb->packet_feedbacks) {
    printf("  seq=%lld send=%lld recv=%lld sz=%lld ssrc=%u rtp=%u rtx=%d "
           "amb=%d lost1=%d rec1=%d ecn=%d ect1=%d\n",
           static_cast<long long>(r.sent_packet.sequence_number),
           r.sent_packet.send_time.IsFinite()
               ? r.sent_packet.send_time.us<long long>()
               : -1LL,
           r.receive_time.IsFinite() ? r.receive_time.us<long long>() : -1LL,
           r.sent_packet.size.bytes<long long>(),
           r.rtp_packet_info ? r.rtp_packet_info->ssrc : 0u,
           r.rtp_packet_info ? r.rtp_packet_info->rtp_sequence_number : 0u,
           (r.rtp_packet_info && r.rtp_packet_info->is_retransmission) ? 1 : 0,
           r.ambiguous_receive_time ? 1 : 0,
           r.reported_lost_for_the_first_time ? 1 : 0,
           r.reported_recovered_for_the_first_time ? 1 : 0,
           static_cast<int>(r.ecn), r.sent_with_ect1 ? 1 : 0);
  }
}

void Verify() {
  // 1. TWCC with loss, late recovery, non-RTX retransmission, route change,
  //    and 60s window eviction.
  TransportFeedbackAdapter adapter;
  NetworkRoute r1;
  r1.connected = true;
  r1.local = RouteEndpoint::CreateWithNetworkId(1);
  r1.remote = RouteEndpoint::CreateWithNetworkId(2);
  adapter.SetNetworkRoute(r1);

  PacedPacketInfo pacing;
  pacing.probe_cluster_id = 3;

  Timestamp now = Timestamp::Seconds(100);
  int64_t tseq = 1;
  uint16_t vseq = 1000;
  uint16_t aseq = 500;

  // Send 40 packets, drop seq 5 and 12 initially.
  for (int i = 0; i < 40; ++i) {
    bool is_audio = (i % 8 == 0);
    auto pkt = MakePacket(is_audio ? 0xAAA1 : 0xBBB2,
                          is_audio ? aseq++ : vseq++, tseq,
                          is_audio ? RtpPacketMediaType::kAudio
                                   : RtpPacketMediaType::kVideo,
                          is_audio ? 120 : 1100);
    adapter.AddPacket(pkt, pacing, 28, now);
    auto sent = adapter.ProcessSentPacket(MakeSentInfo(tseq, now.ms()));
    RTC_CHECK(sent.has_value());
    if (i < 5 || i == 39) {
      printf("sent %lld inflight=%lld\n",
             static_cast<long long>(sent->sequence_number),
             sent->data_in_flight.bytes<long long>());
    }
    ++tseq;
    now += TimeDelta::Millis(2);
  }

  // Non-RTX retransmission reusing transport_seq=7 (same ssrc & rtp_seq).
  {
    auto dup = MakePacket(0xBBB2, 1005, 7, RtpPacketMediaType::kRetransmission,
                          1100);
    adapter.AddPacket(dup, pacing, 28, now);
    auto sent_dup = adapter.ProcessSentPacket(MakeSentInfo(7, now.ms()));
    printf("dup_reuse_sent=%d\n", sent_dup.has_value() ? 1 : 0);
  }

  // Non-RTX retransmission with NEW transport_seq but same (ssrc, rtp_seq).
  {
    auto dup2 = MakePacket(0xBBB2, 1006, tseq,
                           RtpPacketMediaType::kRetransmission, 1100);
    adapter.AddPacket(dup2, pacing, 28, now);
    auto sent_dup2 = adapter.ProcessSentPacket(MakeSentInfo(tseq, now.ms()));
    printf("dup_new_sent=%d\n", sent_dup2.has_value() ? 1 : 0);
    ++tseq;
  }

  // TWCC feedback #1 covering 1..20, with 5 and 12 missing.
  {
    rtcp::TransportFeedback fb;
    fb.SetBase(1, Timestamp::Millis(5000));
    fb.SetFeedbackSequenceNumber(1);
    for (uint16_t s = 1; s <= 20; ++s) {
      if (s == 5 || s == 12)
        continue;
      RTC_CHECK(fb.AddReceivedPacket(
          s, Timestamp::Millis(5000 + static_cast<int64_t>(s) * 2)));
    }
    PrintFeedback("twcc1", adapter.ProcessTransportFeedback(fb, now));
  }

  // TWCC feedback #2 covering 12 (late recovery!) and 21..41.
  now += TimeDelta::Millis(30);
  {
    rtcp::TransportFeedback fb;
    fb.SetBase(12, Timestamp::Millis(5060));
    fb.SetFeedbackSequenceNumber(2);
    RTC_CHECK(fb.AddReceivedPacket(12, Timestamp::Millis(5060)));
    for (uint16_t s = 21; s <= 41; ++s) {
      RTC_CHECK(fb.AddReceivedPacket(
          s, Timestamp::Millis(5060 + static_cast<int64_t>(s - 20) * 2)));
    }
    PrintFeedback("twcc2", adapter.ProcessTransportFeedback(fb, now));
  }

  // Switch network route and send packet on new route, plus expire old lost
  // packet 5 after > 60s.
  NetworkRoute r2 = r1;
  r2.local = RouteEndpoint::CreateWithNetworkId(9);
  adapter.SetNetworkRoute(r2);
  now += TimeDelta::Seconds(65);
  {
    auto pkt = MakePacket(0xBBB2, vseq++, tseq, RtpPacketMediaType::kVideo, 900);
    adapter.AddPacket(pkt, pacing, 28, now);
    auto sent = adapter.ProcessSentPacket(MakeSentInfo(tseq, now.ms()));
    printf("post_expiry inflight=%lld outstanding=%lld\n",
           sent ? sent->data_in_flight.bytes<long long>() : -1LL,
           adapter.GetOutstandingData().bytes<long long>());
    ++tseq;
  }

  // 2. RFC 8888 CongestionControlFeedback test (including unreported-in-range
  //    loss and ECN).
  TransportFeedbackAdapter ccfb_adapter;
  ccfb_adapter.SetNetworkRoute(r1);
  Timestamp t0 = Timestamp::Seconds(200);
  for (int i = 0; i < 12; ++i) {
    auto pkt = MakePacket(0xCCC3, static_cast<uint16_t>(2000 + i), 100 + i,
                          RtpPacketMediaType::kVideo, 1000, /*ect1=*/true);
    ccfb_adapter.AddPacket(pkt, pacing, 28, t0 + TimeDelta::Millis(i * 3));
    RTC_CHECK(ccfb_adapter
                  .ProcessSentPacket(MakeSentInfo(100 + i, t0.ms() + i * 3))
                  .has_value());
  }
  {
    std::vector<rtcp::CongestionControlFeedback::PacketInfo> infos;
    // Report 2000..2003 received, skip 2004 (unreported in range!), report
    // 2005 lost explicitly, report 2006..2009 received.
    for (int i = 0; i < 10; ++i) {
      if (i == 4)
        continue;
      rtcp::CongestionControlFeedback::PacketInfo pi;
      pi.ssrc = 0xCCC3;
      pi.sequence_number = static_cast<uint16_t>(2000 + i);
      if (i == 5) {
        pi.arrival_time_offset = TimeDelta::MinusInfinity();
        pi.ecn = EcnMarking::kNotEct;
      } else {
        pi.arrival_time_offset = TimeDelta::Millis(30 - i * 2);
        pi.ecn = (i == 7) ? EcnMarking::kCe : EcnMarking::kEct1;
      }
      infos.push_back(pi);
    }
    Timestamp report_t = t0 + TimeDelta::Millis(50);
    rtcp::CongestionControlFeedback ccfb(
        std::move(infos), CompactNtp(NtpTime(report_t.us() / 1000000, 0)));
    PrintFeedback("ccfb1",
                  ccfb_adapter.ProcessCongestionControlFeedback(ccfb, report_t));
  }

  // 3. Spill > 2048 packets test: drop seq 1, ack 2..2600 in batches, then
  //    late-recover seq 1 and verify outstanding bytes & feedback match.
  {
    TransportFeedbackAdapter spill;
    spill.SetNetworkRoute(r1);
    Timestamp t = Timestamp::Seconds(300);
    uint16_t rseq = 1;
    for (int64_t s = 1; s <= 2600; ++s) {
      auto pkt = MakePacket(0xDDD4, rseq++, s, RtpPacketMediaType::kVideo, 800);
      spill.AddPacket(pkt, pacing, 28, t);
      RTC_CHECK(spill.ProcessSentPacket(MakeSentInfo(s, t.ms())).has_value());
      t += TimeDelta::Millis(1);
      if (s % 50 == 0) {
        rtcp::TransportFeedback fb;
        int64_t b = s - 49;
        fb.SetBase(static_cast<uint16_t>(b), t);
        fb.SetFeedbackSequenceNumber(static_cast<uint32_t>(s / 50));
        for (int64_t k = b; k <= s; ++k) {
          if (k == 1 || k == 500)
            continue;
          RTC_CHECK(fb.AddReceivedPacket(static_cast<uint16_t>(k), t));
        }
        RTC_CHECK(spill.ProcessTransportFeedback(fb, t).has_value());
      }
    }
    // Late recovery of spilled seq=1 and seq=500.
    rtcp::TransportFeedback late;
    late.SetBase(1, t + TimeDelta::Millis(5));
    late.SetFeedbackSequenceNumber(99);
    RTC_CHECK(late.AddReceivedPacket(1, t + TimeDelta::Millis(5)));
    RTC_CHECK(late.AddReceivedPacket(500, t + TimeDelta::Millis(6)));
    PrintFeedback("spill_late",
                  spill.ProcessTransportFeedback(late, t + TimeDelta::Millis(10)));
    printf("spill_outstanding=%lld\n",
           spill.GetOutstandingData().bytes<long long>());
  }
}

void Benchmark() {
  TransportFeedbackAdapter adapter;
  NetworkRoute route;
  route.connected = true;
  route.local = RouteEndpoint::CreateWithNetworkId(1);
  route.remote = RouteEndpoint::CreateWithNetworkId(2);
  adapter.SetNetworkRoute(route);

  constexpr int kWarmupPackets = 5000;
  constexpr int kBenchPackets = 100000;
  constexpr int kBatch = 25;
  PacedPacketInfo pacing;

  Timestamp now = Timestamp::Seconds(10);
  int64_t tseq = 1;
  uint16_t rtp_seq = 1;
  uint32_t fb_seq = 1;

  // Pre-build reusable packets so RTP construction doesn't pollute alloc/CPU.
  std::vector<RtpPacketToSend> batch_pkts;
  batch_pkts.reserve(kBatch);
  for (int i = 0; i < kBatch; ++i) {
    batch_pkts.push_back(
        MakePacket(0x12345678, 0, 0, RtpPacketMediaType::kVideo, 1100));
  }

  auto run_batches = [&](int total_packets) {
    int done = 0;
    while (done < total_packets) {
      int64_t base_seq = tseq;
      Timestamp base_time = now;
      for (int i = 0; i < kBatch; ++i) {
        auto& p = batch_pkts[i];
        p.SetSequenceNumber(rtp_seq++);
        p.set_transport_sequence_number(tseq);
        adapter.AddPacket(p, pacing, 28, now);
        auto sent = adapter.ProcessSentPacket(MakeSentInfo(tseq, now.ms()));
        RTC_CHECK(sent.has_value());
        ++tseq;
        now += TimeDelta::Micros(600);
      }
      rtcp::TransportFeedback fb;
      fb.SetBase(static_cast<uint16_t>(base_seq), base_time);
      fb.SetFeedbackSequenceNumber(fb_seq++);
      for (int i = 0; i < kBatch; ++i) {
        // 2% simulated loss to exercise both erase and retained-lost paths.
        if ((base_seq + i) % 50 == 0)
          continue;
        RTC_CHECK(fb.AddReceivedPacket(
            static_cast<uint16_t>(base_seq + i),
            base_time + TimeDelta::Micros(i * 600 + 2000)));
      }
      auto res = adapter.ProcessTransportFeedback(fb, now + TimeDelta::Millis(5));
      RTC_CHECK(res.has_value());
      done += kBatch;
    }
  };

  run_batches(kWarmupPackets);

  g_alloc_count.store(0, std::memory_order_relaxed);
  g_alloc_bytes.store(0, std::memory_order_relaxed);
  g_track_allocs = true;
  const int64_t t0 = ThreadTimeNs();
  run_batches(kBenchPackets);
  const int64_t elapsed = ThreadTimeNs() - t0;
  g_track_allocs = false;

  printf("twcc_100k,%.2f ns/pkt,allocs=%llu,bytes=%llu\n",
         static_cast<double>(elapsed) / kBenchPackets,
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
