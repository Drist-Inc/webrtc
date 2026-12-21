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
#include <string_view>
#include <vector>

#include "modules/rtp_rtcp/source/rtp_format.h"
#include "modules/rtp_rtcp/source/rtp_format_h264.h"
#include "modules/rtp_rtcp/source/rtp_packet_to_send.h"
#include "modules/video_coding/codecs/h264/include/h264_globals.h"
#include "rtc_base/checks.h"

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

void AppendNalu(std::vector<uint8_t>& buf,
                uint8_t header,
                size_t body_len,
                uint8_t seed) {
  buf.push_back(0);
  buf.push_back(0);
  buf.push_back(0);
  buf.push_back(1);
  buf.push_back(header);
  for (size_t i = 0; i < body_len; ++i) {
    // Avoid accidental 0x00 0x00 0x01 start-code emulation.
    buf.push_back(static_cast<uint8_t>(0x10 + ((seed + i * 37) % 200)));
  }
}

uint64_t Fnv1a(const uint8_t* data, size_t len) {
  uint64_t h = 1469598103934665603ULL;
  for (size_t i = 0; i < len; ++i) {
    h ^= data[i];
    h *= 1099511628211ULL;
  }
  return h;
}

void VerifyCase(const char* name,
                const std::vector<uint8_t>& frame,
                RtpPacketizer::PayloadSizeLimits limits,
                H264PacketizationMode mode) {
  RtpPacketizerH264 pktz(frame, limits, mode);
  printf("%s num=%zu\n", name, pktz.NumPackets());
  RtpPacketToSend pkt(nullptr, 1500);
  while (pktz.NextPacket(&pkt)) {
    auto pl = pkt.payload();
    printf("  len=%zu m=%d h=%016llx\n", pl.size(), pkt.Marker() ? 1 : 0,
           static_cast<unsigned long long>(Fnv1a(pl.data(), pl.size())));
    pkt.Clear();
  }
  RTC_CHECK_EQ(pktz.NumPackets(), 0u);
}

void Verify() {
  RtpPacketizer::PayloadSizeLimits limits;
  limits.max_payload_len = 1200;
  limits.first_packet_reduction_len = 20;
  limits.last_packet_reduction_len = 16;
  limits.single_packet_reduction_len = 36;

  // 1. Single small NALU
  std::vector<uint8_t> small;
  AppendNalu(small, 0x41, 300, 1);
  VerifyCase("single_noninterleaved", small, limits,
             H264PacketizationMode::NonInterleaved);
  VerifyCase("single_mode0", small, limits,
             H264PacketizationMode::SingleNalUnit);

  // 2. STAP-A aggregation (SPS + PPS + SEI + small slice)
  std::vector<uint8_t> stap;
  AppendNalu(stap, 0x67, 24, 2);
  AppendNalu(stap, 0x68, 8, 3);
  AppendNalu(stap, 0x06, 16, 4);
  AppendNalu(stap, 0x41, 400, 5);
  VerifyCase("stap_a", stap, limits, H264PacketizationMode::NonInterleaved);

  // 3. Keyframe: SPS + PPS (STAP-A) + large IDR (FU-A across 15 packets)
  std::vector<uint8_t> keyframe;
  AppendNalu(keyframe, 0x67, 28, 6);
  AppendNalu(keyframe, 0x68, 10, 7);
  AppendNalu(keyframe, 0x65, 17500, 8);
  VerifyCase("keyframe_fua", keyframe, limits,
             H264PacketizationMode::NonInterleaved);

  // 4. Multi-slice P-frame (several FU-A + STAP-A)
  std::vector<uint8_t> pframe;
  AppendNalu(pframe, 0x41, 3200, 9);
  AppendNalu(pframe, 0x41, 450, 10);
  AppendNalu(pframe, 0x41, 450, 11);
  AppendNalu(pframe, 0x41, 5100, 12);
  VerifyCase("multislice", pframe, limits,
             H264PacketizationMode::NonInterleaved);
}

void Benchmark() {
  RtpPacketizer::PayloadSizeLimits limits;
  limits.max_payload_len = 1200;
  limits.first_packet_reduction_len = 20;
  limits.last_packet_reduction_len = 16;
  limits.single_packet_reduction_len = 36;

  // Typical 1080p60 P-frame (~10 KB) + every 60th frame IDR (~32 KB with SPS/PPS)
  std::vector<uint8_t> pframe;
  AppendNalu(pframe, 0x41, 10500, 1);
  std::vector<uint8_t> keyframe;
  AppendNalu(keyframe, 0x67, 28, 2);
  AppendNalu(keyframe, 0x68, 10, 3);
  AppendNalu(keyframe, 0x65, 32000, 4);

  RtpPacketToSend pkt(nullptr, 1500);
  auto run = [&](int frames) {
    size_t total_pkts = 0;
    for (int f = 0; f < frames; ++f) {
      const auto& buf = (f % 60 == 0) ? keyframe : pframe;
      RtpPacketizerH264 pktz(buf, limits, H264PacketizationMode::NonInterleaved);
      while (pktz.NextPacket(&pkt)) {
        ++total_pkts;
        pkt.Clear();
      }
    }
    return total_pkts;
  };

  RTC_CHECK_GT(run(500), 0u);

  constexpr int kFrames = 20000;
  g_alloc_count.store(0, std::memory_order_relaxed);
  g_alloc_bytes.store(0, std::memory_order_relaxed);
  g_track_allocs = true;
  const int64_t t0 = ThreadTimeNs();
  const size_t total_pkts = run(kFrames);
  const int64_t elapsed = ThreadTimeNs() - t0;
  g_track_allocs = false;

  printf("h264_20k_frames,pkts=%zu,%.1f ns/frame,allocs=%llu,bytes=%llu\n",
         total_pkts, static_cast<double>(elapsed) / kFrames,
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
