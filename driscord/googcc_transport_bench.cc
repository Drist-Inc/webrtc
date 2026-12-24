// Copyright 2026 Driscord contributors. All Rights Reserved.
//
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file in the root of the source
// tree. An additional intellectual property rights grant can be found
// in the file PATENTS.  All contributing project authors may
// be found in the AUTHORS file in the root of the source tree.

#include <malloc.h>
#include <time.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/strings/string_view.h"
#include "api/environment/environment.h"
#include "api/environment/environment_factory.h"
#include "api/field_trials_view.h"
#include "api/rtp_headers.h"
#include "api/rtp_parameters.h"
#include "api/scoped_refptr.h"
#include "api/transport/bandwidth_usage.h"
#include "api/transport/network_control.h"
#include "api/transport/network_types.h"
#include "api/units/data_rate.h"
#include "api/units/data_size.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "api/video/encoded_image.h"
#include "api/video/i420_buffer.h"
#include "api/video/video_bitrate_allocation.h"
#include "api/video/video_codec_type.h"
#include "api/video/video_frame.h"
#include "api/video/video_frame_type.h"
#include "api/video_codecs/scalability_mode.h"
#include "api/video_codecs/video_codec.h"
#include "api/video_codecs/video_decoder.h"
#include "api/video_codecs/video_encoder.h"
#include "call/rtp_demuxer.h"
#include "call/rtp_packet_sink_interface.h"
#include "modules/congestion_controller/goog_cc/delay_based_bwe.h"
#include "modules/congestion_controller/goog_cc/goog_cc_network_control.h"
#include "modules/rtp_rtcp/source/rtp_packet_received.h"
#include "modules/video_coding/codecs/av1/dav1d_decoder.h"
#include "modules/video_coding/codecs/av1/libaom_av1_encoder.h"
#include "modules/video_coding/codecs/vp8/include/vp8.h"
#include "modules/video_coding/include/video_codec_interface.h"
#include "modules/video_coding/include/video_error_codes.h"
#include "p2p/base/packet_transport_internal.h"
#include "pc/srtp_session.h"
#include "pc/srtp_transport.h"
#include "rtc_base/async_packet_socket.h"
#include "rtc_base/buffer.h"
#include "rtc_base/byte_order.h"
#include "rtc_base/checks.h"
#include "rtc_base/copy_on_write_buffer.h"
#include "rtc_base/network/received_packet.h"
#include "rtc_base/socket.h"
#include "rtc_base/socket_address.h"
#include "rtc_base/ssl_stream_adapter.h"
#include "system_wrappers/include/clock.h"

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

size_t HeapUsedBytes() {
  struct mallinfo2 mi = mallinfo2();
  return mi.uordblks + mi.hblkhd;
}

uint64_t Fnv1a64(std::span<const uint8_t> data, uint64_t seed = 14695981039346656037ULL) {
  uint64_t h = seed;
  for (uint8_t b : data) {
    h ^= b;
    h *= 1099511628211ULL;
  }
  return h;
}

class CustomTrials final : public FieldTrialsView {
 public:
  explicit CustomTrials(bool low_latency_screen_pacing,
                        bool separate_audio = false)
      : low_latency_screen_pacing_(low_latency_screen_pacing),
        separate_audio_(separate_audio) {}

  std::string Lookup(absl::string_view key) const override {
    if (low_latency_screen_pacing_ && key == "WebRTC-LowLatencyScreenPacing") {
      return "Enabled";
    }
    if (separate_audio_ && key == "WebRTC-Bwe-SeparateAudioPackets") {
      return "enabled:true,packet_threshold:5,time_threshold:500ms";
    }
    return "";
  }

  std::unique_ptr<FieldTrialsView> CreateCopy() const override {
    return std::make_unique<CustomTrials>(low_latency_screen_pacing_,
                                          separate_audio_);
  }

 private:
  const bool low_latency_screen_pacing_;
  const bool separate_audio_;
};

// Minimal loopback PacketTransportInternal for SrtpTransport testing.
class LoopbackPacketTransport final : public PacketTransportInternal {
 public:
  LoopbackPacketTransport() : name_("loopback") {}

  void SetPeer(LoopbackPacketTransport* peer) { peer_ = peer; }
  void SetWritable(bool w) {
    writable_ = w;
    NotifyWritableState(this);
    if (w)
      NotifyReadyToSend(this);
  }

  const std::string& transport_name() const override { return name_; }
  bool writable() const override { return writable_; }
  bool receiving() const override { return true; }

  int SendPacket(const char* data,
                 size_t len,
                 const AsyncSocketPacketOptions& /*options*/,
                 int /*flags*/) override {
    if (!writable_)
      return -1;
    if (record_last_) {
      last_sent_.Set(
          std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(data), len));
    }
    ++sent_count_;
    if (peer_) {
      ReceivedIpPacket pkt(
          std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(data), len),
          SocketAddress("127.0.0.1", 5000), Timestamp::Millis(12345));
      peer_->Deliver(pkt);
    }
    return static_cast<int>(len);
  }

  void Deliver(const ReceivedIpPacket& packet) {
    NotifyPacketReceived(packet);
  }

  int SetOption(Socket::Option /*opt*/, int /*value*/) override { return 0; }
  int GetError() override { return 0; }

  void set_record_last(bool v) { record_last_ = v; }
  const CopyOnWriteBuffer& last_sent() const { return last_sent_; }
  int sent_count() const { return sent_count_; }

 private:
  std::string name_;
  bool writable_ = true;
  bool record_last_ = true;
  LoopbackPacketTransport* peer_ = nullptr;
  CopyOnWriteBuffer last_sent_;
  int sent_count_ = 0;
};

class CollectingRtpSink final : public RtpPacketSinkInterface {
 public:
  void OnRtpPacket(const RtpPacketReceived& packet) override {
    ++count;
    last_ssrc = packet.Ssrc();
    last_seq = packet.SequenceNumber();
    last_ts = packet.Timestamp();
    last_payload_size = packet.payload_size();
    payload_hash = Fnv1a64(packet.payload(), payload_hash);
  }

  int count = 0;
  uint32_t last_ssrc = 0;
  uint16_t last_seq = 0;
  uint32_t last_ts = 0;
  size_t last_payload_size = 0;
  uint64_t payload_hash = 14695981039346656037ULL;
};

CopyOnWriteBuffer MakeRtpPacket(uint32_t ssrc,
                                uint16_t seq,
                                uint32_t ts,
                                size_t payload_bytes,
                                size_t trailer_reserve) {
  CopyOnWriteBuffer buf(12 + payload_bytes, 12 + payload_bytes + trailer_reserve);
  uint8_t* p = buf.MutableData();
  p[0] = 0x80;  // V=2, no padding, no ext, CC=0
  p[1] = 96;    // PT=96 (video)
  SetBE16(std::span<uint8_t>(p + 2, 2), seq);
  SetBE32(std::span<uint8_t>(p + 4, 4), ts);
  SetBE32(std::span<uint8_t>(p + 8, 4), ssrc);
  for (size_t i = 0; i < payload_bytes; ++i) {
    p[12 + i] = static_cast<uint8_t>((seq * 31u + i * 17u) & 0xFFu);
  }
  return buf;
}

void PrintUpdate(const char* tag, const NetworkControlUpdate& u) {
  printf("%s tr=%lld pc=%lld pad=%lld cwnd=%lld probes=%zu\n", tag,
         u.target_rate ? u.target_rate->target_rate.bps<long long>() : -1LL,
         u.pacer_config ? u.pacer_config->data_rate().bps<long long>() : -1LL,
         u.pacer_config ? u.pacer_config->pad_rate().bps<long long>() : -1LL,
         u.congestion_window ? u.congestion_window->bytes<long long>() : -1LL,
         u.probe_cluster_configs.size());
}

void VerifyGoogCc(bool low_latency_screen) {
  SimulatedClock clock(Timestamp::Seconds(100));
  Environment env =
      CreateEnvironment(&clock, std::make_unique<CustomTrials>(low_latency_screen));

  NetworkControllerConfig cfg(env);
  cfg.constraints.at_time = clock.CurrentTime();
  cfg.constraints.min_data_rate = DataRate::KilobitsPerSec(100);
  cfg.constraints.max_data_rate = DataRate::KilobitsPerSec(25000);
  cfg.constraints.starting_rate = DataRate::KilobitsPerSec(2000);
  cfg.stream_based_config.requests_alr_probing = true;
  cfg.stream_based_config.max_total_allocated_bitrate =
      DataRate::KilobitsPerSec(20000);

  GoogCcNetworkController cc(
      cfg, {.feedback_type = RtcpFeedbackType::TRANSPORT_CC});

  PrintUpdate("init_proc", cc.OnProcessInterval({.at_time = clock.CurrentTime()}));
  cc.OnNetworkAvailability(
      {.at_time = clock.CurrentTime(), .network_available = true});
  cc.OnRoundTripTimeUpdate(
      {.receive_time = clock.CurrentTime(), .round_trip_time = TimeDelta::Millis(8)});

  int64_t seq = 1;
  auto send_feedback_round = [&](int count,
                                 int send_step_us,
                                 int recv_step_us,
                                 int loss_mod,
                                 bool reorder_pair,
                                 int probe_cluster_id,
                                 bool include_ambiguous) {
    TransportPacketsFeedback report;
    report.packet_feedbacks.reserve(count);
    Timestamp base = clock.CurrentTime();
    int64_t in_flight = 0;
    for (int i = 0; i < count; ++i) {
      clock.AdvanceTimeMicroseconds(send_step_us);
      PacketResult pr;
      pr.sent_packet.sequence_number = seq++;
      pr.sent_packet.send_time = clock.CurrentTime();
      pr.sent_packet.size = DataSize::Bytes((i % 7 == 0) ? 160 : 1200);
      pr.sent_packet.audio = (i % 7 == 0);
      pr.sent_packet.prior_unacked_data = DataSize::Bytes(in_flight);
      if (probe_cluster_id != PacedPacketInfo::kNotAProbe) {
        pr.sent_packet.pacing_info =
            PacedPacketInfo(probe_cluster_id, 5, 4000);
      }
      in_flight += pr.sent_packet.size.bytes();
      pr.sent_packet.data_in_flight = DataSize::Bytes(in_flight);
      cc.OnSentPacket(pr.sent_packet);

      if (loss_mod > 0 && (i % loss_mod) == 3) {
        pr.receive_time = Timestamp::PlusInfinity();
      } else {
        pr.receive_time =
            base + TimeDelta::Millis(4) + TimeDelta::Micros(i * recv_step_us);
        if (include_ambiguous && i == count - 1) {
          pr.ambiguous_receive_time = true;
        }
      }
      report.packet_feedbacks.push_back(pr);
    }
    if (reorder_pair && report.packet_feedbacks.size() >= 4 &&
        report.packet_feedbacks[1].IsReceived() &&
        report.packet_feedbacks[2].IsReceived()) {
      std::swap(report.packet_feedbacks[1].receive_time,
                report.packet_feedbacks[2].receive_time);
    }
    clock.AdvanceTimeMilliseconds(5);
    report.feedback_time = clock.CurrentTime();
    report.data_in_flight = DataSize::Bytes(in_flight / 2);
    return cc.OnTransportPacketsFeedback(report);
  };

  // Phase 1: Healthy steady ramp-up (triggers low-latency screen pacing if on).
  for (int r = 0; r < 25; ++r) {
    auto u = send_feedback_round(20, 1000, 1000, 0, r % 5 == 0,
                                 r == 2 ? 1 : PacedPacketInfo::kNotAProbe,
                                 r == 10);
    if (r == 0 || r == 2 || r == 10 || r == 24) {
      char tag[48];
      snprintf(tag, sizeof(tag), "ll%d_clean_%d", low_latency_screen, r);
      PrintUpdate(tag, u);
    }
    if (r % 5 == 4) {
      cc.OnProcessInterval({.at_time = clock.CurrentTime()});
    }
  }

  // Phase 2: Overuse (queue buildup: recv_step > send_step).
  for (int r = 0; r < 20; ++r) {
    auto u = send_feedback_round(20, 800, 1700, 0, false,
                                 PacedPacketInfo::kNotAProbe, false);
    if (r == 5 || r == 12 || r == 19) {
      char tag[48];
      snprintf(tag, sizeof(tag), "ll%d_over_%d", low_latency_screen, r);
      PrintUpdate(tag, u);
    }
  }

  // Phase 3: Queue drain (underuse -> normal recovery + probe request).
  for (int r = 0; r < 20; ++r) {
    auto u = send_feedback_round(20, 1400, 900, 0, false,
                                 PacedPacketInfo::kNotAProbe, false);
    if (r == 5 || r == 19) {
      char tag[48];
      snprintf(tag, sizeof(tag), "ll%d_drain_%d", low_latency_screen, r);
      PrintUpdate(tag, u);
    }
  }

  // Phase 4: Loss burst (exercises LossBasedBweV2 observations, Newton, HOLD).
  for (int r = 0; r < 30; ++r) {
    auto u = send_feedback_round(25, 1000, 1000, 6, r % 4 == 0,
                                 PacedPacketInfo::kNotAProbe, r % 7 == 0);
    if (r == 5 || r == 15 || r == 29) {
      char tag[48];
      snprintf(tag, sizeof(tag), "ll%d_loss_%d", low_latency_screen, r);
      PrintUpdate(tag, u);
    }
    if (r % 4 == 3) {
      cc.OnProcessInterval({.at_time = clock.CurrentTime()});
    }
  }

  // Phase 5: ALR idle pause then resume.
  clock.AdvanceTimeMilliseconds(800);
  PrintUpdate("alr_proc", cc.OnProcessInterval({.at_time = clock.CurrentTime()}));
  auto u_after_alr = send_feedback_round(15, 1000, 1000, 0, false,
                                         PacedPacketInfo::kNotAProbe, false);
  PrintUpdate("after_alr", u_after_alr);

  // Phase 6: Route change (preserve & restart).
  for (bool restart : {false, true}) {
    NetworkRouteChange rc;
    rc.at_time = clock.CurrentTime();
    rc.constraints = cfg.constraints;
    rc.constraints.at_time = rc.at_time;
    rc.restart_bwe = restart;
    auto u = cc.OnNetworkRouteChange(rc);
    char tag[48];
    snprintf(tag, sizeof(tag), "ll%d_route_%d", low_latency_screen, restart);
    PrintUpdate(tag, u);
  }

  auto final_state = cc.GetNetworkState(clock.CurrentTime());
  char tag[48];
  snprintf(tag, sizeof(tag), "ll%d_final", low_latency_screen);
  PrintUpdate(tag, final_state);
}

void VerifyDelayBasedBweDirect() {
  CustomTrials trials(/*low_latency_screen_pacing=*/false,
                      /*separate_audio=*/true);
  RtcEventLogNull event_log;
  DelayBasedBwe bwe(&trials, &event_log, nullptr);
  bwe.SetStartBitrate(DataRate::KilobitsPerSec(1500));
  bwe.SetMinBitrate(DataRate::KilobitsPerSec(100));
  bwe.OnRttUpdate(TimeDelta::Millis(20));

  Timestamp now = Timestamp::Seconds(50);
  int64_t seq = 1;
  for (int r = 0; r < 30; ++r) {
    TransportPacketsFeedback fb;
    int recv_step = (r >= 10 && r < 20) ? 1800 : 1000;
    for (int i = 0; i < 16; ++i) {
      PacketResult pr;
      pr.sent_packet.sequence_number = seq++;
      pr.sent_packet.send_time = now + TimeDelta::Micros(i * 1000);
      pr.sent_packet.size = DataSize::Bytes((i % 4 == 0) ? 150 : 1100);
      pr.sent_packet.audio = (i % 4 == 0);
      pr.receive_time = now + TimeDelta::Millis(10) +
                        TimeDelta::Micros(i * recv_step);
      fb.packet_feedbacks.push_back(pr);
    }
    now += TimeDelta::Millis(25);
    fb.feedback_time = now;
    auto res = bwe.IncomingPacketFeedbackVector(
        fb, DataRate::KilobitsPerSec(1800), std::nullopt, std::nullopt, false);
    if (r == 0 || r == 14 || r == 29) {
      printf("dbwe_%d upd=%d bps=%lld state=%d rec=%d\n", r, res.updated ? 1 : 0,
             res.target_bitrate.bps<long long>(),
             static_cast<int>(res.delay_detector_state),
             res.recovered_from_overuse ? 1 : 0);
    }
  }
}

void VerifySrtp() {
  CustomTrials trials(false);
  // Test both AES-CM-128-HMAC-SHA1-80 (30-byte key) and AEAD-AES-128-GCM (28-byte key).
  struct SuiteCase {
    const char* name;
    int suite;
    size_t key_len;
  };
  const SuiteCase suites[] = {
      {"aes128_sha1_80", kSrtpAes128CmSha1_80, 30},
      {"aead_aes128_gcm", kSrtpAeadAes128Gcm, 28},
  };

  for (const auto& sc : suites) {
    auto key = ZeroOnFreeBuffer<uint8_t>::CreateUninitializedWithSize(sc.key_len);
    for (size_t i = 0; i < sc.key_len; ++i) {
      key[i] = static_cast<uint8_t>(0xA5u ^ (i * 13u + sc.suite));
    }

    // 1. Direct SrtpSession protect + unprotect
    SrtpSession send_s(trials);
    SrtpSession recv_s(trials);
    RTC_CHECK(send_s.SetSend(sc.suite, key, {}));
    RTC_CHECK(recv_s.SetReceive(sc.suite, key, {}));

    uint64_t cipher_hash = 14695981039346656037ULL;
    uint64_t plain_hash = 14695981039346656037ULL;
    for (uint16_t seq = 1; seq <= 20; ++seq) {
      CopyOnWriteBuffer orig = MakeRtpPacket(0x11223344, seq, seq * 3000u, 200, 32);
      CopyOnWriteBuffer work(
          std::span<const uint8_t>(orig.data(), orig.size()), orig.size() + 32);
      RTC_CHECK(send_s.ProtectRtp(work));
      cipher_hash = Fnv1a64(std::span<const uint8_t>(work.data(), work.size()),
                            cipher_hash);
      RTC_CHECK(recv_s.UnprotectRtp(work));
      RTC_CHECK_EQ(work.size(), orig.size());
      RTC_CHECK_EQ(memcmp(work.data(), orig.data(), orig.size()), 0);
      plain_hash = Fnv1a64(std::span<const uint8_t>(work.data(), work.size()),
                           plain_hash);
    }

    // Verify failure on insufficient capacity.
    CopyOnWriteBuffer tight(12 + 40, 12 + 40);
    tight.MutableData()[0] = 0x80;
    tight.MutableData()[1] = 96;
    SetBE16(std::span<uint8_t>(tight.MutableData() + 2, 2), 100);
    SetBE32(std::span<uint8_t>(tight.MutableData() + 8, 4), 0x11223344);
    bool tight_ok = send_s.ProtectRtp(tight);
    RTC_CHECK(!tight_ok);

    // 2. Full SrtpTransport send -> loopback -> receive -> demux sink
    LoopbackPacketTransport tx_raw, rx_raw;
    tx_raw.SetPeer(&rx_raw);
    SrtpTransport tx_srtp(/*rtcp_mux_enabled=*/true, trials);
    SrtpTransport rx_srtp(/*rtcp_mux_enabled=*/true, trials);
    tx_srtp.SetRtpPacketTransport(&tx_raw);
    rx_srtp.SetRtpPacketTransport(&rx_raw);
    RTC_CHECK(tx_srtp.SetRtpParams(sc.suite, key, {}, sc.suite, key, {}));
    RTC_CHECK(rx_srtp.SetRtpParams(sc.suite, key, {}, sc.suite, key, {}));

    CollectingRtpSink sink;
    RtpDemuxerCriteria criteria;
    criteria.ssrcs().insert(0x55667788);
    RTC_CHECK(rx_srtp.RegisterRtpDemuxerSink(criteria, &sink));

    AsyncSocketPacketOptions opts;
    for (uint16_t seq = 1; seq <= 10; ++seq) {
      CopyOnWriteBuffer pkt = MakeRtpPacket(0x55667788, seq, seq * 3000u, 300, 32);
      RTC_CHECK(tx_srtp.SendRtpPacket(&pkt, opts, 0));
    }
    RTC_CHECK_EQ(sink.count, 10);
    RTC_CHECK_EQ(sink.last_ssrc, 0x55667788u);
    RTC_CHECK_EQ(sink.last_seq, 10u);
    RTC_CHECK_EQ(sink.last_payload_size, 300u);

    // Exercise malformed RTP packet through RtpTransport::DemuxPacket (must not crash).
    {
      // Valid 12-byte RTP header + P=1 (0xA0) with padding byte 250 > payload length:
      // passes libsrtp protect/unprotect and triggers RtpPacket::ParseBuffer failure.
      uint8_t bad_rtp[16] = {0xA0, 96, 0, 99, 0, 0, 0, 0, 0x55, 0x66, 0x77, 0x88,
                             0, 0, 0, 250};
      CopyOnWriteBuffer bad_buf(std::span<const uint8_t>(bad_rtp), 64);
      RTC_CHECK(tx_srtp.SendRtpPacket(&bad_buf, opts, 0));
      RTC_CHECK_EQ(sink.count, 10);
    }

    printf("srtp_%s oh=%d ch=%016llx ph=%016llx sink_n=%d sink_h=%016llx\n",
           sc.name, send_s.GetSrtpOverhead(),
           static_cast<unsigned long long>(cipher_hash),
           static_cast<unsigned long long>(plain_hash), sink.count,
           static_cast<unsigned long long>(sink.payload_hash));
  }
}

scoped_refptr<I420Buffer> MakeSyntheticI420(int w, int h, int frame_idx) {
  auto buf = I420Buffer::Create(w, h);
  for (int y = 0; y < h; ++y) {
    uint8_t* row = buf->MutableDataY() + y * buf->StrideY();
    for (int x = 0; x < w; ++x) {
      row[x] = static_cast<uint8_t>((x + y * 3 + frame_idx * 17) & 0xFF);
    }
  }
  const int cw = (w + 1) / 2;
  const int ch = (h + 1) / 2;
  for (int y = 0; y < ch; ++y) {
    uint8_t* u = buf->MutableDataU() + y * buf->StrideU();
    uint8_t* v = buf->MutableDataV() + y * buf->StrideV();
    for (int x = 0; x < cw; ++x) {
      u[x] = static_cast<uint8_t>((128 + x + frame_idx * 5) & 0xFF);
      v[x] = static_cast<uint8_t>((128 + y - frame_idx * 3) & 0xFF);
    }
  }
  return buf;
}

VideoCodec MakeVp8Simulcast1080pCodec() {
  VideoCodec codec{};
  codec.codecType = kVideoCodecVP8;
  codec.width = 1920;
  codec.height = 1080;
  codec.startBitrate = 2500;
  codec.minBitrate = 100;
  codec.maxBitrate = 4000;
  codec.maxFramerate = 30;
  codec.qpMax = 56;
  codec.active = true;
  codec.VP8()->numberOfTemporalLayers = 1;
  codec.VP8()->denoisingOn = false;
  codec.VP8()->automaticResizeOn = false;
  codec.VP8()->keyFrameInterval = 3000;
  codec.numberOfSimulcastStreams = 3;

  // Stream 0: 480x270, Stream 1: 960x540, Stream 2: 1920x1080
  const int widths[3] = {480, 960, 1920};
  const int heights[3] = {270, 540, 1080};
  const unsigned int min_b[3] = {50, 150, 600};
  const unsigned int target_b[3] = {150, 500, 1800};
  const unsigned int max_b[3] = {200, 700, 2500};
  for (int i = 0; i < 3; ++i) {
    codec.simulcastStream[i].width = widths[i];
    codec.simulcastStream[i].height = heights[i];
    codec.simulcastStream[i].maxFramerate = 30;
    codec.simulcastStream[i].numberOfTemporalLayers = 1;
    codec.simulcastStream[i].minBitrate = min_b[i];
    codec.simulcastStream[i].targetBitrate = target_b[i];
    codec.simulcastStream[i].maxBitrate = max_b[i];
    codec.simulcastStream[i].qpMax = 56;
    codec.simulcastStream[i].active = true;
  }
  return codec;
}

class EncodedCollector final : public EncodedImageCallback {
 public:
  Result OnEncodedImage(const EncodedImage& encoded_image,
                        const CodecSpecificInfo* /*codec_specific_info*/) override {
    int sid = encoded_image.SimulcastIndex().value_or(0);
    ++count;
    total_bytes += encoded_image.size();
    hash = Fnv1a64(std::span<const uint8_t>(encoded_image.data(),
                                            encoded_image.size()),
                   hash ^ static_cast<uint64_t>(sid));
    if (store_last) {
      last_encoded = encoded_image;
      last_encoded.SetEncodedData(
          EncodedImageBuffer::Create(encoded_image.data(), encoded_image.size()));
    }
    return Result(Result::OK);
  }
  void OnFrameDropped(uint32_t /*rtp_timestamp*/,
                      int /*spatial_id*/,
                      bool /*is_end_of_temporal_unit*/) override {}

  int count = 0;
  size_t total_bytes = 0;
  uint64_t hash = 14695981039346656037ULL;
  bool store_last = false;
  EncodedImage last_encoded;
};

class DecodedCollector final : public DecodedImageCallback {
 public:
  int32_t Decoded(VideoFrame& decoded_image) override {
    Decoded(decoded_image, std::nullopt, std::nullopt);
    return 0;
  }
  void Decoded(VideoFrame& decoded_image,
               std::optional<int32_t> /*decode_time_ms*/,
               std::optional<uint8_t> /*qp*/) override {
    ++count;
    last_w = decoded_image.width();
    last_h = decoded_image.height();
    if (hash_pixels) {
      auto i420 = decoded_image.video_frame_buffer()->ToI420();
      for (int y = 0; y < i420->height(); ++y) {
        hash = Fnv1a64(
            std::span<const uint8_t>(i420->DataY() + y * i420->StrideY(),
                                     i420->width()),
            hash);
      }
    }
  }

  int count = 0;
  int last_w = 0;
  int last_h = 0;
  bool hash_pixels = true;
  uint64_t hash = 14695981039346656037ULL;
};

void VerifyVp8Simulcast() {
  SimulatedClock clock(Timestamp::Seconds(1));
  Environment env = CreateEnvironment(&clock);
  auto encoder = CreateVp8Encoder(env);
  EncodedCollector collector;
  encoder->RegisterEncodeCompleteCallback(&collector);

  VideoCodec codec = MakeVp8Simulcast1080pCodec();
  VideoEncoder::Settings settings(VideoEncoder::Capabilities(false), 4, 1200);

  auto encode_cycle = [&](int cycle) {
    RTC_CHECK_EQ(encoder->InitEncode(&codec, settings), WEBRTC_VIDEO_CODEC_OK);
    VideoEncoder::RateControlParameters rates;
    rates.framerate_fps = 30.0;
    rates.bitrate.SetBitrate(0, 0, 150000);
    rates.bitrate.SetBitrate(1, 0, 500000);
    rates.bitrate.SetBitrate(2, 0, 1800000);
    encoder->SetRates(rates);

    for (int f = 0; f < 3; ++f) {
      auto buf = MakeSyntheticI420(1920, 1080, cycle * 10 + f);
      VideoFrame frame = VideoFrame::Builder()
                             .set_video_frame_buffer(buf)
                             .set_rtp_timestamp((cycle * 10 + f) * 3000u)
                             .set_timestamp_us((cycle * 10 + f) * 33333LL)
                             .build();
      std::vector<VideoFrameType> ft(3, f == 0 ? VideoFrameType::kVideoFrameKey
                                               : VideoFrameType::kVideoFrameDelta);
      RTC_CHECK_EQ(encoder->Encode(frame, &ft), WEBRTC_VIDEO_CODEC_OK);
    }
    RTC_CHECK_EQ(encoder->Release(), WEBRTC_VIDEO_CODEC_OK);
  };

  encode_cycle(0);
  encode_cycle(1);
  printf("vp8_sim n=%d bytes=%zu hash=%016llx\n", collector.count,
         collector.total_bytes, static_cast<unsigned long long>(collector.hash));
}

void VerifyAv1Roundtrip() {
  SimulatedClock clock(Timestamp::Seconds(1));
  Environment env = CreateEnvironment(&clock);
  auto encoder = CreateLibaomAv1Encoder(env);
  auto decoder = CreateDav1dDecoder(env);

  EncodedCollector enc_cb;
  enc_cb.store_last = true;
  encoder->RegisterEncodeCompleteCallback(&enc_cb);

  DecodedCollector dec_cb;
  decoder->RegisterDecodeCompleteCallback(&dec_cb);

  VideoCodec codec{};
  codec.codecType = kVideoCodecAV1;
  codec.width = 320;
  codec.height = 180;
  codec.startBitrate = 500;
  codec.minBitrate = 100;
  codec.maxBitrate = 1000;
  codec.maxFramerate = 30;
  codec.qpMax = 56;
  codec.active = true;
  codec.SetScalabilityMode(ScalabilityMode::kL1T1);

  VideoEncoder::Settings enc_settings(VideoEncoder::Capabilities(false), 1, 1200);
  VideoDecoder::Settings dec_settings;
  dec_settings.set_codec_type(kVideoCodecAV1);
  dec_settings.set_number_of_cores(1);

  for (int cycle = 0; cycle < 2; ++cycle) {
    RTC_CHECK_EQ(encoder->InitEncode(&codec, enc_settings), WEBRTC_VIDEO_CODEC_OK);
    VideoEncoder::RateControlParameters rates;
    rates.framerate_fps = 30.0;
    rates.bitrate.SetBitrate(0, 0, 500000);
    encoder->SetRates(rates);
    RTC_CHECK(decoder->Configure(dec_settings));

    for (int f = 0; f < 3; ++f) {
      auto buf = MakeSyntheticI420(320, 180, cycle * 10 + f);
      VideoFrame frame = VideoFrame::Builder()
                             .set_video_frame_buffer(buf)
                             .set_rtp_timestamp((cycle * 10 + f) * 3000u)
                             .set_timestamp_us((cycle * 10 + f) * 33333LL)
                             .build();
      std::vector<VideoFrameType> ft = {f == 0 ? VideoFrameType::kVideoFrameKey
                                               : VideoFrameType::kVideoFrameDelta};
      RTC_CHECK_EQ(encoder->Encode(frame, &ft), WEBRTC_VIDEO_CODEC_OK);
      RTC_CHECK_EQ(decoder->Decode(enc_cb.last_encoded, 0), WEBRTC_VIDEO_CODEC_OK);
    }
    RTC_CHECK_EQ(encoder->Release(), WEBRTC_VIDEO_CODEC_OK);
    RTC_CHECK_EQ(decoder->Release(), WEBRTC_VIDEO_CODEC_OK);
  }
  printf("av1_rt enc_n=%d dec_n=%d %dx%d hash=%016llx\n", enc_cb.count,
         dec_cb.count, dec_cb.last_w, dec_cb.last_h,
         static_cast<unsigned long long>(dec_cb.hash));
}

void Verify() {
  VerifyGoogCc(/*low_latency_screen=*/false);
  VerifyGoogCc(/*low_latency_screen=*/true);
  VerifyDelayBasedBweDirect();
  VerifySrtp();
  VerifyVp8Simulcast();
  VerifyAv1Roundtrip();
}

void BenchGoogCc(const char* name, bool with_loss) {
  SimulatedClock clock(Timestamp::Seconds(100));
  Environment env =
      CreateEnvironment(&clock, std::make_unique<CustomTrials>(false));

  NetworkControllerConfig cfg(env);
  cfg.constraints.at_time = clock.CurrentTime();
  cfg.constraints.min_data_rate = DataRate::KilobitsPerSec(100);
  cfg.constraints.max_data_rate = DataRate::KilobitsPerSec(25000);
  cfg.constraints.starting_rate = DataRate::KilobitsPerSec(4000);
  GoogCcNetworkController cc(
      cfg, {.feedback_type = RtcpFeedbackType::TRANSPORT_CC});
  cc.OnProcessInterval({.at_time = clock.CurrentTime()});
  cc.OnNetworkAvailability(
      {.at_time = clock.CurrentTime(), .network_available = true});
  cc.OnRoundTripTimeUpdate(
      {.receive_time = clock.CurrentTime(), .round_trip_time = TimeDelta::Millis(12)});

  constexpr int kWarmup = 500;
  constexpr int kRounds = 10000;
  constexpr int kBatch = 25;
  int64_t seq = 1;

  auto make_report = [&](int r) {
    TransportPacketsFeedback report;
    report.packet_feedbacks.resize(kBatch);
    Timestamp base = clock.CurrentTime();
    int64_t in_flight = 0;
    for (int i = 0; i < kBatch; ++i) {
      clock.AdvanceTimeMicroseconds(800);
      PacketResult& pr = report.packet_feedbacks[i];
      pr.sent_packet.sequence_number = seq++;
      pr.sent_packet.send_time = clock.CurrentTime();
      pr.sent_packet.size = DataSize::Bytes(1200);
      pr.sent_packet.prior_unacked_data = DataSize::Bytes(in_flight);
      in_flight += 1200;
      pr.sent_packet.data_in_flight = DataSize::Bytes(in_flight);
      if (with_loss && ((r + i) % 25 == 0)) {
        pr.receive_time = Timestamp::PlusInfinity();
      } else {
        int jitter_us = ((r + i) & 3) * 40;
        pr.receive_time =
            base + TimeDelta::Millis(6) + TimeDelta::Micros(i * 800 + jitter_us);
      }
    }
    clock.AdvanceTimeMilliseconds(4);
    report.feedback_time = clock.CurrentTime();
    report.data_in_flight = DataSize::Bytes(in_flight);
    return report;
  };

  volatile int64_t sink_bps = 0;
  for (int r = 0; r < kWarmup; ++r) {
    auto u = cc.OnTransportPacketsFeedback(make_report(r));
    if (u.target_rate)
      sink_bps = u.target_rate->target_rate.bps();
  }

  // Pre-build reports outside the measured loop (matches production std::move).
  std::vector<TransportPacketsFeedback> reports;
  reports.reserve(kRounds);
  for (int r = 0; r < kRounds; ++r) {
    reports.push_back(make_report(r));
  }

  g_alloc_count.store(0, std::memory_order_relaxed);
  g_alloc_bytes.store(0, std::memory_order_relaxed);
  g_track_allocs = true;
  const int64_t t0 = ThreadTimeNs();
  for (int r = 0; r < kRounds; ++r) {
    auto u = cc.OnTransportPacketsFeedback(std::move(reports[r]));
    if (u.target_rate)
      sink_bps = u.target_rate->target_rate.bps();
  }
  const int64_t elapsed = ThreadTimeNs() - t0;
  g_track_allocs = false;

  printf("%s,%.2f ns/fb,%.2f ns/pkt,allocs=%llu,bytes=%llu,bps=%lld\n", name,
         static_cast<double>(elapsed) / kRounds,
         static_cast<double>(elapsed) / (kRounds * kBatch),
         static_cast<unsigned long long>(g_alloc_count.load()),
         static_cast<unsigned long long>(g_alloc_bytes.load()),
         static_cast<long long>(sink_bps));
}

void BenchDelayBasedBwe() {
  CustomTrials trials(false);
  RtcEventLogNull event_log;
  DelayBasedBwe bwe(&trials, &event_log, nullptr);
  bwe.SetStartBitrate(DataRate::KilobitsPerSec(4000));
  bwe.SetMinBitrate(DataRate::KilobitsPerSec(100));
  bwe.OnRttUpdate(TimeDelta::Millis(12));

  constexpr int kWarmup = 500;
  constexpr int kRounds = 10000;
  constexpr int kBatch = 25;
  Timestamp now = Timestamp::Seconds(10);
  int64_t seq = 1;
  TransportPacketsFeedback report;
  report.packet_feedbacks.resize(kBatch);
  volatile int64_t sink_bps = 0;

  auto run = [&](int rounds) {
    for (int r = 0; r < rounds; ++r) {
      for (int i = 0; i < kBatch; ++i) {
        PacketResult& pr = report.packet_feedbacks[i];
        pr = PacketResult();
        pr.sent_packet.sequence_number = seq++;
        pr.sent_packet.send_time = now + TimeDelta::Micros(i * 800);
        pr.sent_packet.size = DataSize::Bytes(1200);
        pr.receive_time = now + TimeDelta::Millis(6) +
                          TimeDelta::Micros(i * 800 + ((r + i) & 3) * 40);
      }
      now += TimeDelta::Millis(24);
      report.feedback_time = now;
      auto res = bwe.IncomingPacketFeedbackVector(
          report, DataRate::KilobitsPerSec(4000), std::nullopt, std::nullopt,
          false);
      sink_bps = res.target_bitrate.bps();
    }
  };

  run(kWarmup);

  g_alloc_count.store(0, std::memory_order_relaxed);
  g_alloc_bytes.store(0, std::memory_order_relaxed);
  g_track_allocs = true;
  const int64_t t0 = ThreadTimeNs();
  run(kRounds);
  const int64_t elapsed = ThreadTimeNs() - t0;
  g_track_allocs = false;

  printf("delay_bwe_direct,%.2f ns/fb,allocs=%llu,bytes=%llu,bps=%lld\n",
         static_cast<double>(elapsed) / kRounds,
         static_cast<unsigned long long>(g_alloc_count.load()),
         static_cast<unsigned long long>(g_alloc_bytes.load()),
         static_cast<long long>(sink_bps));
}

void BenchSrtp() {
  CustomTrials trials(false);
  auto key = ZeroOnFreeBuffer<uint8_t>::CreateUninitializedWithSize(28);
  for (size_t i = 0; i < key.size(); ++i)
    key[i] = static_cast<uint8_t>(i * 7u + 3u);

  LoopbackPacketTransport tx_raw, rx_raw;
  tx_raw.set_record_last(false);
  tx_raw.SetPeer(&rx_raw);
  SrtpTransport tx_srtp(/*rtcp_mux_enabled=*/true, trials);
  SrtpTransport rx_srtp(/*rtcp_mux_enabled=*/true, trials);
  tx_srtp.SetRtpPacketTransport(&tx_raw);
  rx_srtp.SetRtpPacketTransport(&rx_raw);
  RTC_CHECK(tx_srtp.SetRtpParams(kSrtpAeadAes128Gcm, key, {}, kSrtpAeadAes128Gcm,
                                 key, {}));
  RTC_CHECK(rx_srtp.SetRtpParams(kSrtpAeadAes128Gcm, key, {}, kSrtpAeadAes128Gcm,
                                 key, {}));

  CollectingRtpSink sink;
  RtpDemuxerCriteria criteria;
  criteria.ssrcs().insert(0x42424242);
  RTC_CHECK(rx_srtp.RegisterRtpDemuxerSink(criteria, &sink));

  constexpr int kWarmup = 2000;
  constexpr int kPackets = 50000;
  CopyOnWriteBuffer template_pkt = MakeRtpPacket(0x42424242, 0, 0, 1180, 32);
  CopyOnWriteBuffer work(template_pkt.size(), template_pkt.size() + 32);
  AsyncSocketPacketOptions opts;
  uint16_t seq = 1;

  auto run = [&](int n) {
    for (int i = 0; i < n; ++i) {
      work.Set(std::span<const uint8_t>(template_pkt.data(), template_pkt.size()));
      SetBE16(std::span<uint8_t>(work.MutableData() + 2, 2), seq++);
      RTC_CHECK(tx_srtp.SendRtpPacket(&work, opts, 0));
    }
  };

  run(kWarmup);
  sink.count = 0;

  g_alloc_count.store(0, std::memory_order_relaxed);
  g_alloc_bytes.store(0, std::memory_order_relaxed);
  g_track_allocs = true;
  const int64_t t0 = ThreadTimeNs();
  run(kPackets);
  const int64_t elapsed = ThreadTimeNs() - t0;
  g_track_allocs = false;
  RTC_CHECK_EQ(sink.count, kPackets);

  printf("srtp_transport_50k,%.2f ns/pkt,allocs=%llu,bytes=%llu\n",
         static_cast<double>(elapsed) / kPackets,
         static_cast<unsigned long long>(g_alloc_count.load()),
         static_cast<unsigned long long>(g_alloc_bytes.load()));
}

void BenchVp8SimulcastRam() {
  SimulatedClock clock(Timestamp::Seconds(1));
  Environment env = CreateEnvironment(&clock);
  auto encoder = CreateVp8Encoder(env);
  EncodedCollector collector;
  encoder->RegisterEncodeCompleteCallback(&collector);

  VideoCodec codec = MakeVp8Simulcast1080pCodec();
  VideoEncoder::Settings settings(VideoEncoder::Capabilities(false), 4, 1200);
  auto frame_buf = MakeSyntheticI420(1920, 1080, 1);

  const size_t heap_before_init = HeapUsedBytes();
  RTC_CHECK_EQ(encoder->InitEncode(&codec, settings), WEBRTC_VIDEO_CODEC_OK);
  VideoEncoder::RateControlParameters rates;
  rates.framerate_fps = 30.0;
  rates.bitrate.SetBitrate(0, 0, 150000);
  rates.bitrate.SetBitrate(1, 0, 500000);
  rates.bitrate.SetBitrate(2, 0, 1800000);
  encoder->SetRates(rates);

  for (int f = 0; f < 5; ++f) {
    VideoFrame frame = VideoFrame::Builder()
                           .set_video_frame_buffer(frame_buf)
                           .set_rtp_timestamp(f * 3000u)
                           .set_timestamp_us(f * 33333LL)
                           .build();
    std::vector<VideoFrameType> ft(3, f == 0 ? VideoFrameType::kVideoFrameKey
                                             : VideoFrameType::kVideoFrameDelta);
    RTC_CHECK_EQ(encoder->Encode(frame, &ft), WEBRTC_VIDEO_CODEC_OK);
  }
  const size_t heap_active = HeapUsedBytes();

  RTC_CHECK_EQ(encoder->Release(), WEBRTC_VIDEO_CODEC_OK);
  const size_t heap_after_release = HeapUsedBytes();

  const ptrdiff_t active_delta =
      static_cast<ptrdiff_t>(heap_active) -
      static_cast<ptrdiff_t>(heap_before_init);
  const ptrdiff_t retained_delta =
      static_cast<ptrdiff_t>(heap_after_release) -
      static_cast<ptrdiff_t>(heap_before_init);
  printf("vp8_1080p_sim_ram,active_bytes=%td,post_release_retained_bytes=%td\n",
         active_delta, retained_delta);
}

void BenchDav1dDecode() {
  SimulatedClock clock(Timestamp::Seconds(1));
  Environment env = CreateEnvironment(&clock);
  auto encoder = CreateLibaomAv1Encoder(env);
  auto decoder = CreateDav1dDecoder(env);

  EncodedCollector enc_cb;
  enc_cb.store_last = true;
  encoder->RegisterEncodeCompleteCallback(&enc_cb);

  DecodedCollector dec_cb;
  dec_cb.hash_pixels = false;
  decoder->RegisterDecodeCompleteCallback(&dec_cb);

  VideoCodec codec{};
  codec.codecType = kVideoCodecAV1;
  codec.width = 320;
  codec.height = 180;
  codec.startBitrate = 500;
  codec.minBitrate = 100;
  codec.maxBitrate = 1000;
  codec.maxFramerate = 30;
  codec.qpMax = 56;
  codec.active = true;
  codec.SetScalabilityMode(ScalabilityMode::kL1T1);
  VideoEncoder::Settings enc_settings(VideoEncoder::Capabilities(false), 1, 1200);
  RTC_CHECK_EQ(encoder->InitEncode(&codec, enc_settings), WEBRTC_VIDEO_CODEC_OK);
  VideoEncoder::RateControlParameters rates;
  rates.framerate_fps = 30.0;
  rates.bitrate.SetBitrate(0, 0, 500000);
  encoder->SetRates(rates);

  auto frame_buf = MakeSyntheticI420(320, 180, 1);
  VideoFrame kf = VideoFrame::Builder()
                      .set_video_frame_buffer(frame_buf)
                      .set_rtp_timestamp(3000u)
                      .set_timestamp_us(33333LL)
                      .build();
  std::vector<VideoFrameType> ft = {VideoFrameType::kVideoFrameKey};
  RTC_CHECK_EQ(encoder->Encode(kf, &ft), WEBRTC_VIDEO_CODEC_OK);
  EncodedImage encoded_kf = enc_cb.last_encoded;
  encoder->Release();

  VideoDecoder::Settings dec_settings;
  dec_settings.set_codec_type(kVideoCodecAV1);
  dec_settings.set_number_of_cores(1);
  RTC_CHECK(decoder->Configure(dec_settings));

  constexpr int kWarmup = 50;
  constexpr int kFrames = 1000;
  for (int i = 0; i < kWarmup; ++i) {
    RTC_CHECK_EQ(decoder->Decode(encoded_kf, 0), WEBRTC_VIDEO_CODEC_OK);
  }
  dec_cb.count = 0;

  g_alloc_count.store(0, std::memory_order_relaxed);
  g_alloc_bytes.store(0, std::memory_order_relaxed);
  g_track_allocs = true;
  const int64_t t0 = ThreadTimeNs();
  for (int i = 0; i < kFrames; ++i) {
    RTC_CHECK_EQ(decoder->Decode(encoded_kf, 0), WEBRTC_VIDEO_CODEC_OK);
  }
  const int64_t elapsed = ThreadTimeNs() - t0;
  g_track_allocs = false;
  RTC_CHECK_EQ(dec_cb.count, kFrames);
  decoder->Release();

  printf("dav1d_decode_1k,%.2f ns/frame,allocs=%llu,bytes=%llu\n",
         static_cast<double>(elapsed) / kFrames,
         static_cast<unsigned long long>(g_alloc_count.load()),
         static_cast<unsigned long long>(g_alloc_bytes.load()));
}

void Benchmark() {
  BenchGoogCc("googcc_clean_10k", /*with_loss=*/false);
  BenchGoogCc("googcc_loss_10k", /*with_loss=*/true);
  BenchDelayBasedBwe();
  BenchSrtp();
  BenchVp8SimulcastRam();
  BenchDav1dDecode();
}

}  // namespace
}  // namespace webrtc

int main(int argc, char** argv) {
  if (argc > 1 && std::string_view(argv[1]) == "--verify") {
    webrtc::Verify();
    return fflush(stdout) == 0 && !ferror(stdout) ? 0 : 1;
  }
  webrtc::Benchmark();
  return fflush(stdout) == 0 && !ferror(stdout) ? 0 : 1;
}
