// Copyright 2026 Driscord contributors. All Rights Reserved.
//
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file in the root of the source
// tree. An additional intellectual property rights grant can be found
// in the file PATENTS.  All contributing project authors may
// be found in the AUTHORS file in the root of the source tree.

// Round 8 Track 3 verification and microbenchmark harness:
//   A. Outgoing UDP burst sends (4, 8, 16, 32 packets x 1200 B) via
//      AsyncUDPSocket + PhysicalSocketServer (SentPacketInfo callbacks, ECN
//      mid-burst toggle, loopback RX hash, CPU ns/pkt, context switches,
//      allocs, plus raw ::sendto vs ::sendmmsg kernel ceiling probe).
//   B. SrtpSession + SrtpTransport AES-GCM (128/256) and AES-CM-SHA1-80
//      protect/unprotect at 1500 pps x 1200 B, including per-packet vs reused
//      CopyOnWriteBuffer overhead, replay rejection, and auth tag checks.
//   C. TaskQueuePacedSender wakeup rate, CPU overhead, and edge-case verifier
//      on idle, voice-only, 1080p60/1440p60 streams (40 ms and 5 ms burst
//      windows), long silence + rate reduction/padding transitions, pause/
//      congested keepalives, failed pre-media/post-media probe recovery,
//      probe-without-media activation, and paused+probing no-spin checks.
//   D. AudioEncoderOpus CPU profiling: DRED on/off x complexity 10/9/6 x
//      packet loss 0%/5% at 64/128/32 kbps (48 kHz mono VoIP).

#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <queue>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/functional/any_invocable.h"
#include "absl/strings/string_view.h"
#include "api/audio_codecs/audio_encoder.h"
#include "api/audio_codecs/opus/audio_encoder_opus.h"
#include "api/audio_codecs/opus/audio_encoder_opus_config.h"
#include "api/environment/environment.h"
#include "api/environment/environment_factory.h"
#include "api/field_trials_view.h"
#include "api/task_queue/task_queue_base.h"
#include "api/transport/ecn_marking.h"
#include "api/transport/network_types.h"
#include "api/units/data_rate.h"
#include "api/units/data_size.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "call/rtp_demuxer.h"
#include "call/rtp_packet_sink_interface.h"
#include "modules/pacing/pacing_controller.h"
#include "modules/pacing/task_queue_paced_sender.h"
#include "modules/rtp_rtcp/include/rtp_rtcp_defines.h"
#include "modules/rtp_rtcp/source/rtp_packet_received.h"
#include "modules/rtp_rtcp/source/rtp_packet_to_send.h"
#include "p2p/base/packet_transport_internal.h"
#include "pc/srtp_session.h"
#include "pc/srtp_transport.h"
#include "rtc_base/async_packet_socket.h"
#include "rtc_base/async_udp_socket.h"
#include "rtc_base/buffer.h"
#include "rtc_base/byte_order.h"
#include "rtc_base/checks.h"
#include "rtc_base/copy_on_write_buffer.h"
#include "rtc_base/dscp.h"
#include "rtc_base/network/received_packet.h"
#include "rtc_base/network/sent_packet.h"
#include "rtc_base/network_route.h"
#include "rtc_base/physical_socket_server.h"
#include "rtc_base/socket.h"
#include "rtc_base/socket_address.h"
#include "rtc_base/ssl_stream_adapter.h"
#include "system_wrappers/include/clock.h"

#if defined(WEBRTC_USE_OPUS_DRED)
#include "third_party/opus/src/include/opus.h"
#endif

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

void ResetAllocs() {
  g_alloc_count.store(0, std::memory_order_relaxed);
  g_alloc_bytes.store(0, std::memory_order_relaxed);
}

int64_t ThreadTimeNs() {
  timespec now;
  RTC_CHECK_EQ(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now), 0);
  return now.tv_sec * 1000000000LL + now.tv_nsec;
}

struct RusageDelta {
  int64_t user_us = 0;
  int64_t sys_us = 0;
  int64_t nvcsw = 0;
  int64_t nivcsw = 0;
};

rusage GetThreadUsage() {
  rusage ru{};
  RTC_CHECK_EQ(getrusage(RUSAGE_THREAD, &ru), 0);
  return ru;
}

RusageDelta DiffUsage(const rusage& a, const rusage& b) {
  RusageDelta d;
  d.user_us = (b.ru_utime.tv_sec - a.ru_utime.tv_sec) * 1000000LL +
              (b.ru_utime.tv_usec - a.ru_utime.tv_usec);
  d.sys_us = (b.ru_stime.tv_sec - a.ru_stime.tv_sec) * 1000000LL +
             (b.ru_stime.tv_usec - a.ru_stime.tv_usec);
  d.nvcsw = b.ru_nvcsw - a.ru_nvcsw;
  d.nivcsw = b.ru_nivcsw - a.ru_nivcsw;
  return d;
}

uint64_t Fnv1a64(std::span<const uint8_t> data,
                 uint64_t seed = 14695981039346656037ULL) {
  uint64_t h = seed;
  for (uint8_t b : data) {
    h ^= b;
    h *= 1099511628211ULL;
  }
  return h;
}

class SimpleFieldTrials final : public FieldTrialsView {
 public:
  explicit SimpleFieldTrials(bool opus_dred = false) : opus_dred_(opus_dred) {}
  std::string Lookup(absl::string_view key) const override {
    if (key == "WebRTC-Audio-OpusDred") {
      return opus_dred_ ? "Enabled" : "Disabled";
    }
    return "";
  }

 private:
  bool opus_dred_;
};

// ============================================================================
// Part A: Outgoing UDP burst sends
// ============================================================================

struct UdpTxMetrics {
  double tx_ns_per_pkt = 0.0;
  int64_t sys_us = 0;
  int64_t user_us = 0;
  int64_t csw = 0;
  uint64_t sent_callbacks = 0;
  uint64_t allocs = 0;
  uint64_t alloc_bytes = 0;
  uint64_t rx_payload_hash = 0;
  uint64_t sent_id_hash = 0;
  uint64_t ect1_seen = 0;
};

UdpTxMetrics RunUdpTxBurst(int burst_size,
                           int num_bursts,
                           int warmup_bursts,
                           size_t payload_bytes,
                           bool mark_batchable,
                           bool toggle_ecn_mid_burst) {
  Environment env = EnvironmentFactory().Create();
  PhysicalSocketServer pss;

  SocketAddress bind_addr("127.0.0.1", 0);
  auto rx = AsyncUDPSocket::Create(env, bind_addr, pss);
  auto tx = AsyncUDPSocket::Create(env, bind_addr, pss);
  RTC_CHECK(rx != nullptr && tx != nullptr);

  rx->SetOption(Socket::OPT_RCVBUF, 4 * 1024 * 1024);
  tx->SetOption(Socket::OPT_SNDBUF, 4 * 1024 * 1024);
  if (toggle_ecn_mid_burst) {
    rx->SetOption(Socket::OPT_RECV_ECN, 1);
  }

  const SocketAddress rx_addr = rx->GetLocalAddress();
  const SocketAddress tx_addr = tx->GetLocalAddress();

  uint64_t received = 0;
  uint64_t payload_hash = 14695981039346656037ULL;
  uint64_t ect1_seen = 0;
  bool record = false;

  rx->RegisterReceivedPacketCallback(
      [&](AsyncPacketSocket*, const ReceivedIpPacket& pkt) {
        RTC_CHECK(pkt.source_address() == tx_addr);
        RTC_CHECK_EQ(pkt.payload().size(), payload_bytes);
        if (record) {
          payload_hash = Fnv1a64(pkt.payload(), payload_hash);
          if (pkt.ecn() == EcnMarking::kEct1) {
            ++ect1_seen;
          }
        }
        ++received;
      });

  uint64_t sent_cb_count = 0;
  uint64_t sent_id_hash = 14695981039346656037ULL;
  int tag = 0;
  tx->SubscribeSentPacket(&tag, [&](AsyncPacketSocket*,
                                    const SentPacketInfo& info) {
    if (record) {
      ++sent_cb_count;
      uint64_t v = static_cast<uint64_t>(info.packet_id) ^
                   (static_cast<uint64_t>(info.info.packet_size_bytes) << 32);
      sent_id_hash =
          Fnv1a64(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&v),
                                           sizeof(v)),
                  sent_id_hash);
      RTC_CHECK_GE(info.send_time_ms, 0);
    }
  });

  // Pre-build distinct per-slot packets so each burst sends distinct bytes.
  std::vector<std::vector<uint8_t>> bufs(burst_size,
                                         std::vector<uint8_t>(payload_bytes));
  for (int p = 0; p < burst_size; ++p) {
    for (size_t i = 0; i < payload_bytes; ++i) {
      bufs[p][i] = static_cast<uint8_t>((i * 73 + p * 29 + 19) & 0xFF);
    }
  }

  auto drain_rx = [&](uint64_t target) {
    int idle_waits = 0;
    while (received < target) {
      const uint64_t before = received;
      RTC_CHECK(pss.Wait(TimeDelta::Zero(), /*process_io=*/true));
      if (received == before) {
        RTC_CHECK(pss.Wait(TimeDelta::Millis(1), /*process_io=*/true));
        if (received == before) {
          RTC_CHECK_LT(++idle_waits, 2000) << "Timed out draining UDP loopback";
        }
      }
    }
  };

  auto run_bursts = [&](int count, bool measure) {
    int64_t tx_ns = 0;
    RusageDelta ru_sum{};
    for (int b = 0; b < count; ++b) {
      if (measure) {
        g_track_allocs.store(true, std::memory_order_relaxed);
      }
      rusage ru0 = measure ? GetThreadUsage() : rusage{};
      int64_t t0 = measure ? ThreadTimeNs() : 0;

      for (int p = 0; p < burst_size; ++p) {
        uint32_t seq = static_cast<uint32_t>(b * burst_size + p);
        std::memcpy(bufs[p].data(), &seq, sizeof(seq));
        AsyncSocketPacketOptions opts;
        opts.packet_id = static_cast<int64_t>(seq & 0xFFFF);
        opts.info_signaled_after_sent.included_in_feedback = true;
        opts.info_signaled_after_sent.included_in_allocation = true;
        opts.info_signaled_after_sent.is_media = true;
        opts.batchable = mark_batchable;
        opts.last_packet_in_batch = mark_batchable && (p == burst_size - 1);
        if (toggle_ecn_mid_burst) {
          opts.ect_1 = (p >= burst_size / 2);
        }
        int sent = tx->SendTo(bufs[p].data(), bufs[p].size(), rx_addr, opts);
        RTC_CHECK_EQ(sent, static_cast<int>(payload_bytes));
      }

      if (measure) {
        tx_ns += ThreadTimeNs() - t0;
        rusage ru1 = GetThreadUsage();
        RusageDelta d = DiffUsage(ru0, ru1);
        ru_sum.user_us += d.user_us;
        ru_sum.sys_us += d.sys_us;
        ru_sum.nvcsw += d.nvcsw;
        ru_sum.nivcsw += d.nivcsw;
        g_track_allocs.store(false, std::memory_order_relaxed);
      }

      drain_rx(received + static_cast<uint64_t>(burst_size));
    }
    return std::make_pair(tx_ns, ru_sum);
  };

  run_bursts(warmup_bursts, /*measure=*/false);

  record = true;
  ResetAllocs();
  auto [tx_ns, ru] = run_bursts(num_bursts, /*measure=*/true);

  tx->UnsubscribeSentPacket(&tag);

  UdpTxMetrics m;
  const uint64_t total_pkts =
      static_cast<uint64_t>(burst_size) * static_cast<uint64_t>(num_bursts);
  m.tx_ns_per_pkt =
      static_cast<double>(tx_ns) / static_cast<double>(total_pkts);
  m.sys_us = ru.sys_us;
  m.user_us = ru.user_us;
  m.csw = ru.nvcsw + ru.nivcsw;
  m.sent_callbacks = sent_cb_count;
  m.allocs = g_alloc_count.load(std::memory_order_relaxed);
  m.alloc_bytes = g_alloc_bytes.load(std::memory_order_relaxed);
  m.rx_payload_hash = payload_hash;
  m.sent_id_hash = sent_id_hash;
  m.ect1_seen = ect1_seen;
  return m;
}

#if defined(WEBRTC_LINUX)
// Raw kernel ceiling probe: compares ::sendto vs ::sendmmsg on the same
// loopback UDP socket pair to establish the exact upper bound for batching.
void ProbeRawSendmmsg(int burst_size, int num_bursts, size_t payload_bytes) {
  int rx_fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
  int tx_fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
  RTC_CHECK_GE(rx_fd, 0);
  RTC_CHECK_GE(tx_fd, 0);

  int buf_sz = 4 * 1024 * 1024;
  setsockopt(rx_fd, SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
  setsockopt(tx_fd, SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  RTC_CHECK_EQ(::bind(rx_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)),
               0);
  socklen_t alen = sizeof(addr);
  RTC_CHECK_EQ(::getsockname(rx_fd, reinterpret_cast<sockaddr*>(&addr), &alen),
               0);

  std::vector<uint8_t> pkt(payload_bytes, 0x5A);
  std::vector<uint8_t> rx_buf(payload_bytes + 64);

  auto drain = [&]() {
    while (::recv(rx_fd, rx_buf.data(), rx_buf.size(), MSG_DONTWAIT) > 0) {
    }
  };

  // 1. Single sendto loop
  for (int b = 0; b < 50; ++b) {
    for (int p = 0; p < burst_size; ++p) {
      RTC_CHECK_EQ(::sendto(tx_fd, pkt.data(), pkt.size(), MSG_NOSIGNAL,
                            reinterpret_cast<sockaddr*>(&addr), sizeof(addr)),
                   static_cast<ssize_t>(payload_bytes));
    }
    drain();
  }
  int64_t single_ns = 0;
  for (int b = 0; b < num_bursts; ++b) {
    int64_t t0 = ThreadTimeNs();
    for (int p = 0; p < burst_size; ++p) {
      RTC_CHECK_EQ(::sendto(tx_fd, pkt.data(), pkt.size(), MSG_NOSIGNAL,
                            reinterpret_cast<sockaddr*>(&addr), sizeof(addr)),
                   static_cast<ssize_t>(payload_bytes));
    }
    single_ns += ThreadTimeNs() - t0;
    drain();
  }

  // 2. Batched sendmmsg
  std::vector<iovec> iovs(burst_size);
  std::vector<mmsghdr> msgs(burst_size);
  for (int p = 0; p < burst_size; ++p) {
    iovs[p].iov_base = pkt.data();
    iovs[p].iov_len = pkt.size();
    msgs[p] = {};
    msgs[p].msg_hdr.msg_name = &addr;
    msgs[p].msg_hdr.msg_namelen = sizeof(addr);
    msgs[p].msg_hdr.msg_iov = &iovs[p];
    msgs[p].msg_hdr.msg_iovlen = 1;
  }
  for (int b = 0; b < 50; ++b) {
    int n = ::sendmmsg(tx_fd, msgs.data(), burst_size, MSG_NOSIGNAL);
    RTC_CHECK_EQ(n, burst_size);
    drain();
  }
  int64_t batch_ns = 0;
  for (int b = 0; b < num_bursts; ++b) {
    int64_t t0 = ThreadTimeNs();
    int n = ::sendmmsg(tx_fd, msgs.data(), burst_size, MSG_NOSIGNAL);
    batch_ns += ThreadTimeNs() - t0;
    RTC_CHECK_EQ(n, burst_size);
    drain();
  }

  ::close(rx_fd);
  ::close(tx_fd);

  const double total =
      static_cast<double>(burst_size) * static_cast<double>(num_bursts);
  const double s_ns = static_cast<double>(single_ns) / total;
  const double b_ns = static_cast<double>(batch_ns) / total;
  std::printf(
      "raw_probe_b%-2d           sendto=%.1f ns/pkt  sendmmsg=%.1f ns/pkt  "
      "delta=%.1f%%\n",
      burst_size, s_ns, b_ns, (b_ns - s_ns) / s_ns * 100.0);
}
#endif

// ============================================================================
// Part B: SrtpSession & SrtpTransport AES-GCM benchmark & verification
// ============================================================================

CopyOnWriteBuffer MakeRtpPacket(uint32_t ssrc,
                                uint16_t seq,
                                uint32_t ts,
                                size_t payload_bytes,
                                size_t extra_capacity) {
  CopyOnWriteBuffer buf(12 + payload_bytes,
                        12 + payload_bytes + extra_capacity);
  uint8_t* p = buf.MutableData();
  p[0] = 0x80;
  p[1] = 96;
  SetBE16(std::span<uint8_t>(p + 2, 2), seq);
  SetBE32(std::span<uint8_t>(p + 4, 4), ts);
  SetBE32(std::span<uint8_t>(p + 8, 4), ssrc);
  for (size_t i = 0; i < payload_bytes; ++i) {
    p[12 + i] = static_cast<uint8_t>((seq * 31u + i * 17u) & 0xFFu);
  }
  return buf;
}

class NullPacketTransport final : public PacketTransportInternal {
 public:
  const std::string& transport_name() const override { return name_; }
  bool writable() const override { return true; }
  bool receiving() const override { return true; }
  int SendPacket(const char* data,
                 size_t len,
                 const AsyncSocketPacketOptions& options,
                 int /*flags*/) override {
    ++sent_count;
    last_len = len;
    if (peer_) {
      ReceivedIpPacket pkt(
          std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(data), len),
          SocketAddress("127.0.0.1", 5000), Timestamp::Millis(1000),
          options.ect_1 ? EcnMarking::kEct1 : EcnMarking::kNotEct);
      peer_->NotifyPacketReceived(pkt);
    }
    return static_cast<int>(len);
  }
  int SetOption(Socket::Option, int) override { return 0; }
  int GetError() override { return 0; }
  std::optional<NetworkRoute> network_route() const override {
    return std::nullopt;
  }
  void SetPeer(NullPacketTransport* peer) { peer_ = peer; }
  uint64_t sent_count = 0;
  size_t last_len = 0;

 private:
  std::string name_ = "null_pt";
  NullPacketTransport* peer_ = nullptr;
};

class CountingRtpSink final : public RtpPacketSinkInterface {
 public:
  void OnRtpPacket(const RtpPacketReceived& packet) override {
    ++count;
    last_seq = packet.SequenceNumber();
    if (hash_enabled) {
      hash = Fnv1a64(packet.payload(), hash);
    }
  }
  uint64_t count = 0;
  uint16_t last_seq = 0;
  bool hash_enabled = false;
  uint64_t hash = 14695981039346656037ULL;
};

struct SrtpBenchResult {
  double protect_ns = 0.0;
  uint64_t protect_allocs = 0;
  double unprotect_ns = 0.0;
  uint64_t unprotect_allocs = 0;
  double transport_send_alloc_ns = 0.0;
  uint64_t transport_send_allocs = 0;
  uint64_t transport_send_bytes = 0;
  double transport_send_reuse_ns = 0.0;
  uint64_t transport_send_reuse_allocs = 0;
  double transport_recv_ns = 0.0;
  uint64_t transport_recv_allocs = 0;
  uint64_t transport_recv_bytes = 0;
  uint64_t cipher_hash = 0;
  uint64_t plain_hash = 0;
};

SrtpBenchResult RunSrtpBench(int suite,
                             size_t key_len,
                             int warmup,
                             int count,
                             bool verify_mode) {
  SimpleFieldTrials trials;
  auto key = ZeroOnFreeBuffer<uint8_t>::CreateUninitializedWithSize(key_len);
  for (size_t i = 0; i < key_len; ++i) {
    key[i] = static_cast<uint8_t>(0x5Au ^ (i * 19u + suite));
  }

  SrtpSession send_s(trials);
  SrtpSession recv_s(trials);
  RTC_CHECK(send_s.SetSend(suite, key, {}));
  RTC_CHECK(recv_s.SetReceive(suite, key, {}));

  constexpr size_t kPayloadBytes = 1188;  // 12 B RTP hdr + 1188 B = 1200 B
  constexpr size_t kMaxBufCap = 2048;

  // Prepare packets with unique sequence numbers so replay protection accepts.
  std::vector<CopyOnWriteBuffer> pkts;
  pkts.reserve(count);
  for (int i = 0; i < count; ++i) {
    pkts.push_back(MakeRtpPacket(
        0x11223344, static_cast<uint16_t>(warmup + i + 1),
        static_cast<uint32_t>((warmup + i + 1) * 3000u), kPayloadBytes, 32));
  }

  // Warmup
  for (int i = 0; i < warmup; ++i) {
    CopyOnWriteBuffer w = MakeRtpPacket(
        0x11223344, static_cast<uint16_t>(i + 1),
        static_cast<uint32_t>((i + 1) * 3000u), kPayloadBytes, 32);
    RTC_CHECK(send_s.ProtectRtp(w));
    RTC_CHECK(recv_s.UnprotectRtp(w));
  }

  SrtpBenchResult res;
  // 1. Direct SrtpSession::ProtectRtp
  ResetAllocs();
  g_track_allocs.store(true, std::memory_order_relaxed);
  int64_t t0 = ThreadTimeNs();
  for (int i = 0; i < count; ++i) {
    RTC_CHECK(send_s.ProtectRtp(pkts[i]));
  }
  int64_t t1 = ThreadTimeNs();
  g_track_allocs.store(false, std::memory_order_relaxed);
  res.protect_ns = static_cast<double>(t1 - t0) / static_cast<double>(count);
  res.protect_allocs = g_alloc_count.load(std::memory_order_relaxed);

  if (verify_mode) {
    uint64_t ch = 14695981039346656037ULL;
    for (int i = 0; i < std::min(count, 50); ++i) {
      ch =
          Fnv1a64(std::span<const uint8_t>(pkts[i].data(), pkts[i].size()), ch);
    }
    res.cipher_hash = ch;
  }

  // 2. Direct SrtpSession::UnprotectRtp
  ResetAllocs();
  g_track_allocs.store(true, std::memory_order_relaxed);
  t0 = ThreadTimeNs();
  for (int i = 0; i < count; ++i) {
    RTC_CHECK(recv_s.UnprotectRtp(pkts[i]));
  }
  t1 = ThreadTimeNs();
  g_track_allocs.store(false, std::memory_order_relaxed);
  res.unprotect_ns = static_cast<double>(t1 - t0) / static_cast<double>(count);
  res.unprotect_allocs = g_alloc_count.load(std::memory_order_relaxed);

  if (verify_mode) {
    uint64_t ph = 14695981039346656037ULL;
    for (int i = 0; i < std::min(count, 50); ++i) {
      RTC_CHECK_EQ(pkts[i].size(), 12 + kPayloadBytes);
      ph =
          Fnv1a64(std::span<const uint8_t>(pkts[i].data(), pkts[i].size()), ph);
    }
    res.plain_hash = ph;

    // Replay & tamper checks.
    CopyOnWriteBuffer dup = MakeRtpPacket(
        0x11223344, static_cast<uint16_t>(warmup + 1),
        static_cast<uint32_t>((warmup + 1) * 3000u), kPayloadBytes, 32);
    RTC_CHECK(send_s.ProtectRtp(dup));
    RTC_CHECK(!recv_s.UnprotectRtp(dup));  // Replay must be rejected!

    CopyOnWriteBuffer fresh =
        MakeRtpPacket(0x11223344, static_cast<uint16_t>(warmup + count + 10),
                      static_cast<uint32_t>((warmup + count + 10) * 3000u),
                      kPayloadBytes, 32);
    RTC_CHECK(send_s.ProtectRtp(fresh));
    fresh.MutableData()[fresh.size() - 1] ^= 0x01;
    RTC_CHECK(!recv_s.UnprotectRtp(fresh));  // Tampered tag must fail!
  }

  // 3. SrtpTransport::SendRtpPacket: per-packet CopyOnWriteBuffer(span, 2048)
  // (mirrors MediaChannelUtil::TransportForMediaChannels::SendRtp) vs reused.
  NullPacketTransport raw_tx;
  SrtpTransport tx_srtp(/*rtcp_mux_enabled=*/true, trials);
  tx_srtp.SetRtpPacketTransport(&raw_tx);
  RTC_CHECK(tx_srtp.SetRtpParams(suite, key, {}, suite, key, {}));

  std::vector<uint8_t> raw_rtp(12 + kPayloadBytes, 0x3C);
  raw_rtp[0] = 0x80;
  raw_rtp[1] = 96;
  SetBE32(std::span<uint8_t>(raw_rtp.data() + 8, 4), 0x22334455);
  AsyncSocketPacketOptions opts;

  ResetAllocs();
  g_track_allocs.store(true, std::memory_order_relaxed);
  t0 = ThreadTimeNs();
  for (int i = 0; i < count; ++i) {
    SetBE16(std::span<uint8_t>(raw_rtp.data() + 2, 2),
            static_cast<uint16_t>(i + 1));
    CopyOnWriteBuffer send_buf(
        std::span<const uint8_t>(raw_rtp.data(), raw_rtp.size()), kMaxBufCap);
    RTC_CHECK(tx_srtp.SendRtpPacket(&send_buf, opts, 0));
  }
  t1 = ThreadTimeNs();
  g_track_allocs.store(false, std::memory_order_relaxed);
  res.transport_send_alloc_ns =
      static_cast<double>(t1 - t0) / static_cast<double>(count);
  res.transport_send_allocs = g_alloc_count.load(std::memory_order_relaxed);
  res.transport_send_bytes = g_alloc_bytes.load(std::memory_order_relaxed);

  // Reused buffer send path comparison:
  CopyOnWriteBuffer reuse_buf(0, kMaxBufCap);
  ResetAllocs();
  g_track_allocs.store(true, std::memory_order_relaxed);
  t0 = ThreadTimeNs();
  for (int i = 0; i < count; ++i) {
    SetBE16(std::span<uint8_t>(raw_rtp.data() + 2, 2),
            static_cast<uint16_t>(count + i + 1));
    reuse_buf.SetData(raw_rtp.data(), raw_rtp.size());
    RTC_CHECK(tx_srtp.SendRtpPacket(&reuse_buf, opts, 0));
  }
  t1 = ThreadTimeNs();
  g_track_allocs.store(false, std::memory_order_relaxed);
  res.transport_send_reuse_ns =
      static_cast<double>(t1 - t0) / static_cast<double>(count);
  res.transport_send_reuse_allocs =
      g_alloc_count.load(std::memory_order_relaxed);

  // 4. SrtpTransport::OnRtpPacketReceived full receive path
  NullPacketTransport rx_pt;
  SrtpTransport rx_srtp(/*rtcp_mux_enabled=*/true, trials);
  rx_srtp.SetRtpPacketTransport(&rx_pt);
  RTC_CHECK(rx_srtp.SetRtpParams(suite, key, {}, suite, key, {}));
  CountingRtpSink sink;
  RtpDemuxerCriteria crit;
  crit.ssrcs().insert(0x33445566);
  RTC_CHECK(rx_srtp.RegisterRtpDemuxerSink(crit, &sink));

  // Pre-encrypt `count` packets for receive test.
  SrtpSession gen_s(trials);
  RTC_CHECK(gen_s.SetSend(suite, key, {}));
  std::vector<CopyOnWriteBuffer> enc_pkts;
  enc_pkts.reserve(count);
  for (int i = 0; i < count; ++i) {
    auto b = MakeRtpPacket(0x33445566, static_cast<uint16_t>(i + 1),
                           static_cast<uint32_t>((i + 1) * 3000u),
                           kPayloadBytes, 32);
    RTC_CHECK(gen_s.ProtectRtp(b));
    enc_pkts.push_back(std::move(b));
  }
  NullPacketTransport feeder;
  feeder.SetPeer(&rx_pt);
  ResetAllocs();
  g_track_allocs.store(true, std::memory_order_relaxed);
  t0 = ThreadTimeNs();
  for (int i = 0; i < count; ++i) {
    feeder.SendPacket(enc_pkts[i].cdata<char>(), enc_pkts[i].size(), opts, 0);
  }
  t1 = ThreadTimeNs();
  g_track_allocs.store(false, std::memory_order_relaxed);
  RTC_CHECK_EQ(sink.count, static_cast<uint64_t>(count));
  res.transport_recv_ns =
      static_cast<double>(t1 - t0) / static_cast<double>(count);
  res.transport_recv_allocs = g_alloc_count.load(std::memory_order_relaxed);
  res.transport_recv_bytes = g_alloc_bytes.load(std::memory_order_relaxed);

  return res;
}

// ============================================================================
// Part C: TaskQueuePacedSender wakeup rate & CPU overhead
// ============================================================================

class SimTimerTaskQueue final : public TaskQueueBase {
 public:
  explicit SimTimerTaskQueue(SimulatedClock* clock) : clock_(clock) {}

  class ScopedCurrent {
   public:
    explicit ScopedCurrent(SimTimerTaskQueue* q) : setter_(q) {}

   private:
    TaskQueueBase::CurrentTaskQueueSetter setter_;
  };

  void Delete() override { delete this; }

  void PostTaskImpl(absl::AnyInvocable<void() &&> task,
                    const PostTaskTraits&,
                    const Location&) override {
    ++immediate_tasks_posted;
    Push(clock_->CurrentTime(), /*delayed=*/false, /*high_prec=*/false,
         std::move(task));
  }

  void PostDelayedTaskImpl(absl::AnyInvocable<void() &&> task,
                           TimeDelta delay,
                           const PostDelayedTaskTraits& traits,
                           const Location&) override {
    ++delayed_tasks_posted;
    if (traits.high_precision) {
      ++high_precision_tasks_posted;
    }
    Push(clock_->CurrentTime() + delay, /*delayed=*/true, traits.high_precision,
         std::move(task));
  }

  void AdvanceTo(Timestamp target, uint64_t max_tasks = 1000000) {
    CurrentTaskQueueSetter setter(this);
    uint64_t executed = 0;
    while (!queue_.empty() && queue_.top().run_at <= target) {
      RTC_CHECK_LT(++executed, max_tasks)
          << "SimTimerTaskQueue exceeded max task limit (possible timer spin)";
      Item item = std::move(const_cast<Item&>(queue_.top()));
      queue_.pop();
      if (item.run_at > clock_->CurrentTime()) {
        clock_->AdvanceTime(item.run_at - clock_->CurrentTime());
      }
      if (item.delayed) {
        ++delayed_wakeups;
      }
      std::move(item.task)();
    }
    if (target > clock_->CurrentTime()) {
      clock_->AdvanceTime(target - clock_->CurrentTime());
    }
  }

  uint64_t immediate_tasks_posted = 0;
  uint64_t delayed_tasks_posted = 0;
  uint64_t high_precision_tasks_posted = 0;
  uint64_t delayed_wakeups = 0;

 private:
  struct Item {
    Timestamp run_at;
    uint64_t seq;
    bool delayed;
    bool high_prec;
    absl::AnyInvocable<void() &&> task;
    bool operator>(const Item& o) const {
      if (run_at != o.run_at)
        return run_at > o.run_at;
      return seq > o.seq;
    }
  };

  void Push(Timestamp at,
            bool delayed,
            bool high_prec,
            absl::AnyInvocable<void() &&> task) {
    queue_.push(Item{at, next_seq_++, delayed, high_prec, std::move(task)});
  }

  SimulatedClock* clock_;
  uint64_t next_seq_ = 0;
  std::priority_queue<Item, std::vector<Item>, std::greater<Item>> queue_;
};

class PacerCountingSender final : public PacingController::PacketSender {
 public:
  explicit PacerCountingSender(Clock* clock) : clock_(clock) {}

  void SendPacket(std::unique_ptr<RtpPacketToSend> packet,
                  const PacedPacketInfo&) override {
    ++packets_sent;
    ++current_batch_pkts;
    uint64_t key = (static_cast<uint64_t>(packet->SequenceNumber()) << 40) ^
                   static_cast<uint64_t>(clock_->CurrentTime().us());
    send_hash =
        Fnv1a64(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&key),
                                         sizeof(key)),
                send_hash);
  }

  std::vector<std::unique_ptr<RtpPacketToSend>> FetchFec() override {
    return {};
  }

  std::vector<std::unique_ptr<RtpPacketToSend>> GeneratePadding(
      DataSize size) override {
    if (!allow_padding) {
      ++padding_failures;
      return {};
    }
    if (fail_next_padding_calls > 0) {
      --fail_next_padding_calls;
      ++padding_failures;
      return {};
    }
    std::vector<std::unique_ptr<RtpPacketToSend>> out;
    size_t remaining = static_cast<size_t>(std::max<int64_t>(1, size.bytes()));
    while (remaining > 0) {
      // RTP padding length is an 8-bit field (max 255); WebRTC uses 224 B.
      size_t chunk = std::min<size_t>(remaining, 224);
      auto pkt = std::make_unique<RtpPacketToSend>(nullptr, chunk + 16);
      pkt->SetSsrc(0x9999);
      pkt->SetSequenceNumber(pad_seq_++);
      RTC_CHECK(pkt->SetPadding(chunk));
      pkt->set_packet_type(RtpPacketMediaType::kPadding);
      pkt->set_capture_time(clock_->CurrentTime());
      out.push_back(std::move(pkt));
      remaining -= chunk;
      ++padding_generated;
    }
    return out;
  }

  void OnBatchComplete() override {
    if (current_batch_pkts > 0) {
      ++nonempty_batches;
      total_batched_pkts += current_batch_pkts;
      max_batch_pkts = std::max(max_batch_pkts, current_batch_pkts);
      if (record_batch_sizes) {
        batch_sizes.push_back(current_batch_pkts);
      }
      current_batch_pkts = 0;
    } else {
      ++empty_batches;
    }
  }

  Clock* clock_;
  bool allow_padding = false;
  bool record_batch_sizes = false;
  int fail_next_padding_calls = 0;
  uint16_t pad_seq_ = 1;
  uint64_t padding_generated = 0;
  uint64_t padding_failures = 0;
  uint64_t packets_sent = 0;
  uint64_t current_batch_pkts = 0;
  uint64_t nonempty_batches = 0;
  uint64_t empty_batches = 0;
  uint64_t total_batched_pkts = 0;
  uint64_t max_batch_pkts = 0;
  std::vector<uint64_t> batch_sizes;
  uint64_t send_hash = 14695981039346656037ULL;
};

std::vector<std::unique_ptr<RtpPacketToSend>> MakeVideoFrameBatch(
    int count,
    size_t bytes,
    uint16_t& seq,
    Timestamp cap_time,
    uint32_t ssrc = 0x2222) {
  std::vector<std::unique_ptr<RtpPacketToSend>> batch;
  batch.reserve(count);
  for (int i = 0; i < count; ++i) {
    auto pkt = std::make_unique<RtpPacketToSend>(nullptr, bytes + 16);
    pkt->SetSsrc(ssrc);
    pkt->SetSequenceNumber(seq++);
    pkt->SetTimestamp(static_cast<uint32_t>(cap_time.ms() * 90));
    pkt->AllocatePayload(bytes);
    pkt->set_packet_type(RtpPacketMediaType::kVideo);
    pkt->set_capture_time(cap_time);
    batch.push_back(std::move(pkt));
  }
  return batch;
}

void VerifyPacerEdgeCases(bool check_wakeup_savings) {
  // 1. Long silence (3 seconds) followed by a full 25-packet 1080p60 frame
  // with 5 ms burst window: must NOT dump all 25 packets in one burst!
  {
    SimulatedClock clock(Timestamp::Seconds(100));
    SimpleFieldTrials trials;
    SimTimerTaskQueue tq(&clock);
    PacerCountingSender sender(&clock);
    sender.record_batch_sizes = true;
    PacerConfig cfg = PacerConfig::Create(
        clock.CurrentTime(), DataRate::KilobitsPerSec(36000), DataRate::Zero(),
        TimeDelta::Millis(5));
    std::unique_ptr<TaskQueuePacedSender> pacer;
    uint16_t seq = 1;
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer = std::make_unique<TaskQueuePacedSender>(
          &clock, &sender, trials, TimeDelta::Millis(5), 3, &tq, cfg);
      pacer->EnsureStarted();
      pacer->EnqueuePackets(
          MakeVideoFrameBatch(25, 1200, seq, clock.CurrentTime()));
    }
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Millis(20));
    RTC_CHECK_EQ(sender.packets_sent, 25u);
    const uint64_t wakeups_before_silence = tq.delayed_wakeups;
    const size_t batches_before_silence = sender.batch_sizes.size();

    // 3 seconds of total silence.
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Seconds(3));
    if (check_wakeup_savings) {
      RTC_CHECK_EQ(tq.delayed_wakeups, wakeups_before_silence);
    }

    // Second 25-packet frame after 3s silence: must pace across 2 bursts
    // (<= 19 packets in first burst), never all 25 at once!
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer->EnqueuePackets(
          MakeVideoFrameBatch(25, 1200, seq, clock.CurrentTime()));
      RTC_CHECK_GT(pacer->QueueSizeData().bytes(), 0);
      RTC_CHECK_GT(pacer->ExpectedQueueTime().us(), 0);
    }
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Millis(20));
    RTC_CHECK_EQ(sender.packets_sent, 50u);
    RTC_CHECK_GE(sender.batch_sizes.size(), batches_before_silence + 2);
    RTC_CHECK_LE(sender.batch_sizes[batches_before_silence], 19u);
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      RTC_CHECK_EQ(pacer->QueueSizeData().bytes(), 0);
      RTC_CHECK_EQ(pacer->ExpectedQueueTime().us(), 0);
      RTC_CHECK(pacer->FirstSentPacketTime().has_value());
      pacer.reset();
    }
    std::printf("pacer_silence3s pkts=%llu hash=%016llx\n",
                static_cast<unsigned long long>(sender.packets_sent),
                static_cast<unsigned long long>(sender.send_hash));
  }

  // 1b. Rate reduction after 3s silence (36 Mbps -> 64 kbps): old media debt
  // must have drained at 36 Mbps, so a new 1200 B packet sends immediately
  // without artificial 850 ms queuing delay.
  {
    SimulatedClock clock(Timestamp::Seconds(150));
    SimpleFieldTrials trials;
    SimTimerTaskQueue tq(&clock);
    PacerCountingSender sender(&clock);
    PacerConfig cfg = PacerConfig::Create(
        clock.CurrentTime(), DataRate::KilobitsPerSec(36000), DataRate::Zero(),
        TimeDelta::Millis(5));
    std::unique_ptr<TaskQueuePacedSender> pacer;
    uint16_t seq = 1;
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer = std::make_unique<TaskQueuePacedSender>(
          &clock, &sender, trials, TimeDelta::Millis(5), 3, &tq, cfg);
      pacer->EnsureStarted();
      pacer->EnqueuePackets(
          MakeVideoFrameBatch(19, 1200, seq, clock.CurrentTime()));
    }
    RTC_CHECK_EQ(sender.packets_sent, 19u);
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Seconds(3));
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer->SetConfig(
          PacerConfig::Create(clock.CurrentTime(), DataRate::KilobitsPerSec(64),
                              DataRate::Zero(), TimeDelta::Millis(5)));
      pacer->EnqueuePackets(
          MakeVideoFrameBatch(1, 1200, seq, clock.CurrentTime()));
      RTC_CHECK_EQ(sender.packets_sent, 20u);
      RTC_CHECK_EQ(pacer->QueueSizeData().bytes(), 0);
      pacer.reset();
    }
    std::printf("pacer_ratedrop  pkts=%llu hash=%016llx\n",
                static_cast<unsigned long long>(sender.packets_sent),
                static_cast<unsigned long long>(sender.send_hash));
  }

  // 1b2. Rate reduction immediately BEFORE silence (full 3s drain AND partial
  // 2.25s drain): debt > kMaxElapsedTime at the reduced rate must still drain
  // accurately across silence and preserve exact partial-drain send timing.
  {
    auto run_pre_silence_drop = [](TimeDelta silence,
                                   uint64_t expected_sync_sent,
                                   TimeDelta expected_wait) {
      SimulatedClock clock(Timestamp::Seconds(160));
      SimpleFieldTrials trials;
      SimTimerTaskQueue tq(&clock);
      PacerCountingSender sender(&clock);
      PacerConfig cfg = PacerConfig::Create(
          clock.CurrentTime(), DataRate::KilobitsPerSec(36000),
          DataRate::Zero(), TimeDelta::Millis(5));
      std::unique_ptr<TaskQueuePacedSender> pacer;
      uint16_t seq = 1;
      {
        SimTimerTaskQueue::ScopedCurrent setter(&tq);
        pacer = std::make_unique<TaskQueuePacedSender>(
            &clock, &sender, trials, TimeDelta::Millis(5), 3, &tq, cfg);
        pacer->EnsureStarted();
        pacer->EnqueuePackets(
            MakeVideoFrameBatch(19, 1200, seq, clock.CurrentTime()));
        // Drop to 64 kbps immediately before silence (22,800 B / 64 kbps = 2.85
        // s).
        pacer->SetConfig(PacerConfig::Create(
            clock.CurrentTime(), DataRate::KilobitsPerSec(64), DataRate::Zero(),
            TimeDelta::Millis(5)));
      }
      RTC_CHECK_EQ(sender.packets_sent, 19u);
      tq.AdvanceTo(clock.CurrentTime() + silence);
      const Timestamp enqueue_ts = clock.CurrentTime();
      {
        SimTimerTaskQueue::ScopedCurrent setter(&tq);
        pacer->EnqueuePackets(
            MakeVideoFrameBatch(1, 1200, seq, clock.CurrentTime()));
      }
      RTC_CHECK_EQ(sender.packets_sent, expected_sync_sent);
      if (expected_wait > TimeDelta::Zero()) {
        tq.AdvanceTo(enqueue_ts + expected_wait - TimeDelta::Millis(50));
        RTC_CHECK_EQ(sender.packets_sent, 19u);
        tq.AdvanceTo(enqueue_ts + expected_wait + TimeDelta::Millis(10));
        RTC_CHECK_EQ(sender.packets_sent, 20u);
      }
      {
        SimTimerTaskQueue::ScopedCurrent setter(&tq);
        RTC_CHECK_EQ(pacer->QueueSizeData().bytes(), 0);
        pacer.reset();
      }
      return sender.send_hash;
    };
    const uint64_t h_full =
        run_pre_silence_drop(TimeDelta::Seconds(3), 20u, TimeDelta::Zero());
    const uint64_t h_partial = run_pre_silence_drop(
        TimeDelta::Millis(2250), 19u, TimeDelta::Millis(600));
    std::printf("pacer_predrop   full=%016llx partial=%016llx\n",
                static_cast<unsigned long long>(h_full),
                static_cast<unsigned long long>(h_partial));
  }

  // 1c. Enabling padding after 3s silence: must NOT replay historical padding
  // budget and must preserve the 19-packet 5 ms burst limit on the next frame.
  if (check_wakeup_savings) {
    // Subcase A: padding enabled without new media -> small target burst only.
    {
      SimulatedClock clock(Timestamp::Seconds(170));
      SimpleFieldTrials trials;
      SimTimerTaskQueue tq(&clock);
      PacerCountingSender sender(&clock);
      sender.allow_padding = true;
      PacerConfig cfg = PacerConfig::Create(
          clock.CurrentTime(), DataRate::KilobitsPerSec(36000),
          DataRate::Zero(), TimeDelta::Millis(5));
      std::unique_ptr<TaskQueuePacedSender> pacer;
      uint16_t seq = 1;
      {
        SimTimerTaskQueue::ScopedCurrent setter(&tq);
        pacer = std::make_unique<TaskQueuePacedSender>(
            &clock, &sender, trials, TimeDelta::Millis(5), 3, &tq, cfg);
        pacer->EnsureStarted();
        pacer->EnqueuePackets(
            MakeVideoFrameBatch(19, 1200, seq, clock.CurrentTime()));
      }
      tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Seconds(3));
      {
        SimTimerTaskQueue::ScopedCurrent setter(&tq);
        pacer->SetConfig(PacerConfig::Create(
            clock.CurrentTime(), DataRate::KilobitsPerSec(36000),
            DataRate::KilobitsPerSec(1000), TimeDelta::Millis(5)));
      }
      // Drain only the immediate task posted by SetConfig (no clock advance).
      tq.AdvanceTo(clock.CurrentTime());
      // 5 ms * 1 Mbps = 625 B -> 3 packets of 224 B (not 30 replayed packets).
      RTC_CHECK_GT(sender.padding_generated, 0u);
      RTC_CHECK_LE(sender.padding_generated, 6u);
      {
        SimTimerTaskQueue::ScopedCurrent setter(&tq);
        pacer.reset();
      }
    }
    // Subcase B: padding enabled then immediate 25-pkt frame -> must send 19
    // media packets and 0 synchronous padding (not 25 + 33).
    {
      SimulatedClock clock(Timestamp::Seconds(180));
      SimpleFieldTrials trials;
      SimTimerTaskQueue tq(&clock);
      PacerCountingSender sender(&clock);
      sender.allow_padding = true;
      PacerConfig cfg = PacerConfig::Create(
          clock.CurrentTime(), DataRate::KilobitsPerSec(36000),
          DataRate::Zero(), TimeDelta::Millis(5));
      std::unique_ptr<TaskQueuePacedSender> pacer;
      uint16_t seq = 1;
      {
        SimTimerTaskQueue::ScopedCurrent setter(&tq);
        pacer = std::make_unique<TaskQueuePacedSender>(
            &clock, &sender, trials, TimeDelta::Millis(5), 3, &tq, cfg);
        pacer->EnsureStarted();
        pacer->EnqueuePackets(
            MakeVideoFrameBatch(19, 1200, seq, clock.CurrentTime()));
      }
      tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Seconds(3));
      {
        SimTimerTaskQueue::ScopedCurrent setter(&tq);
        pacer->SetConfig(PacerConfig::Create(
            clock.CurrentTime(), DataRate::KilobitsPerSec(36000),
            DataRate::KilobitsPerSec(1000), TimeDelta::Millis(5)));
        pacer->EnqueuePackets(
            MakeVideoFrameBatch(25, 1200, seq, clock.CurrentTime()));
        RTC_CHECK_EQ(sender.packets_sent, 19u + 19u);
        RTC_CHECK_EQ(sender.padding_generated, 0u);
        RTC_CHECK_EQ(pacer->QueueSizeData().bytes(), 6 * 1200);
        pacer.reset();
      }
    }
  }

  // 2. Pause & Resume on empty queue after media: keepalive must fire every
  // 500 ms while paused, then stop after resume.
  {
    SimulatedClock clock(Timestamp::Seconds(200));
    SimpleFieldTrials trials;
    SimTimerTaskQueue tq(&clock);
    PacerCountingSender sender(&clock);
    sender.allow_padding = true;
    PacerConfig cfg = PacerConfig::Create(
        clock.CurrentTime(), DataRate::KilobitsPerSec(10000), DataRate::Zero(),
        TimeDelta::Millis(5));
    std::unique_ptr<TaskQueuePacedSender> pacer;
    uint16_t seq = 1;
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer = std::make_unique<TaskQueuePacedSender>(
          &clock, &sender, trials, TimeDelta::Millis(5), 3, &tq, cfg);
      pacer->EnsureStarted();
      pacer->EnqueuePackets(
          MakeVideoFrameBatch(1, 1200, seq, clock.CurrentTime()));
    }
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Millis(20));
    RTC_CHECK_EQ(sender.packets_sent, 1u);
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer->Pause();
    }
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Millis(1600));
    const uint64_t paused_keepalives = sender.padding_generated;
    RTC_CHECK_GE(paused_keepalives, 3u);
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer->Resume();
    }
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Millis(20));
    const uint64_t wakeups_after_resume = tq.delayed_wakeups;
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Seconds(2));
    RTC_CHECK_EQ(sender.padding_generated, paused_keepalives);
    if (check_wakeup_savings) {
      RTC_CHECK_LE(tq.delayed_wakeups, wakeups_after_resume + 1);
    }
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer.reset();
    }
    std::printf("pacer_pause     keepalives=%llu\n",
                static_cast<unsigned long long>(paused_keepalives));
  }

  // 3. Congestion on empty queue after media: keepalive must fire every 500 ms.
  {
    SimulatedClock clock(Timestamp::Seconds(300));
    SimpleFieldTrials trials;
    SimTimerTaskQueue tq(&clock);
    PacerCountingSender sender(&clock);
    sender.allow_padding = true;
    PacerConfig cfg = PacerConfig::Create(
        clock.CurrentTime(), DataRate::KilobitsPerSec(10000), DataRate::Zero(),
        TimeDelta::Millis(5));
    std::unique_ptr<TaskQueuePacedSender> pacer;
    uint16_t seq = 1;
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer = std::make_unique<TaskQueuePacedSender>(
          &clock, &sender, trials, TimeDelta::Millis(5), 3, &tq, cfg);
      pacer->EnsureStarted();
      pacer->EnqueuePackets(
          MakeVideoFrameBatch(1, 1200, seq, clock.CurrentTime()));
    }
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Millis(20));
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer->SetCongested(true);
    }
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Millis(1600));
    const uint64_t cong_keepalives = sender.padding_generated;
    RTC_CHECK_GE(cong_keepalives, 3u);
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer->SetCongested(false);
    }
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Seconds(2));
    RTC_CHECK_EQ(sender.padding_generated, cong_keepalives);
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer.reset();
    }
    std::printf("pacer_congested keepalives=%llu\n",
                static_cast<unsigned long long>(cong_keepalives));
  }

  // 4. Padding activation & deactivation via SetConfig on empty queue.
  {
    SimulatedClock clock(Timestamp::Seconds(400));
    SimpleFieldTrials trials;
    SimTimerTaskQueue tq(&clock);
    PacerCountingSender sender(&clock);
    sender.allow_padding = true;
    PacerConfig cfg = PacerConfig::Create(
        clock.CurrentTime(), DataRate::KilobitsPerSec(10000), DataRate::Zero(),
        TimeDelta::Millis(5));
    std::unique_ptr<TaskQueuePacedSender> pacer;
    uint16_t seq = 1;
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer = std::make_unique<TaskQueuePacedSender>(
          &clock, &sender, trials, TimeDelta::Millis(5), 3, &tq, cfg);
      pacer->EnsureStarted();
      pacer->EnqueuePackets(
          MakeVideoFrameBatch(1, 1200, seq, clock.CurrentTime()));
    }
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Millis(50));
    RTC_CHECK_EQ(sender.padding_generated, 0u);
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer->SetConfig(PacerConfig::Create(
          clock.CurrentTime(), DataRate::KilobitsPerSec(10000),
          DataRate::KilobitsPerSec(1000), TimeDelta::Millis(5)));
    }
    // Before our fix, PostMaybeProcessPackets() skipped QueueSizePackets()==0,
    // so SetConfig(padding_rate > 0) waited up to 500 ms for the idle timer.
    // With check_wakeup_savings, padding must start immediately within 100 ms.
    tq.AdvanceTo(clock.CurrentTime() +
                 TimeDelta::Millis(check_wakeup_savings ? 100 : 600));
    const uint64_t pad_pkts = sender.padding_generated;
    RTC_CHECK_GT(pad_pkts, 0u);
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer->SetConfig(PacerConfig::Create(
          clock.CurrentTime(), DataRate::KilobitsPerSec(10000),
          DataRate::Zero(), TimeDelta::Millis(5)));
    }
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Millis(20));
    const uint64_t wakeups_after_off = tq.delayed_wakeups;
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Seconds(2));
    RTC_CHECK_EQ(sender.padding_generated, pad_pkts);
    if (check_wakeup_savings) {
      RTC_CHECK_EQ(tq.delayed_wakeups, wakeups_after_off);
    }
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer.reset();
    }
    std::printf("pacer_padding   ok=1\n");
  }

  // 5. Genuine failed probe recovery: fail BOTH initial padding requests
  // (GetPendingPacket 1-byte probe + ProcessPackets payload) so
  // probing_send_failure_ actually latches, verify 0 probe packets initially,
  // then verify bounded recovery after 500 ms for post-media AND pre-media.
  {
    SimulatedClock clock(Timestamp::Seconds(500));
    SimpleFieldTrials trials;
    SimTimerTaskQueue tq(&clock);
    PacerCountingSender sender(&clock);
    sender.allow_padding = true;
    sender.fail_next_padding_calls = 2;
    PacerConfig cfg = PacerConfig::Create(
        clock.CurrentTime(), DataRate::KilobitsPerSec(10000), DataRate::Zero(),
        TimeDelta::Millis(5));
    std::unique_ptr<TaskQueuePacedSender> pacer;
    uint16_t seq = 1;
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer = std::make_unique<TaskQueuePacedSender>(
          &clock, &sender, trials, TimeDelta::Millis(5), 3, &tq, cfg);
      pacer->EnsureStarted();
      pacer->EnqueuePackets(
          MakeVideoFrameBatch(1, 1200, seq, clock.CurrentTime()));
    }
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Millis(20));
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      ProbeClusterConfig pcfg;
      pcfg.at_time = clock.CurrentTime();
      pcfg.target_data_rate = DataRate::KilobitsPerSec(4000);
      pcfg.target_duration = TimeDelta::Millis(15);
      pcfg.target_probe_count = 3;
      pcfg.id = 1;
      pcfg.min_probe_delta = TimeDelta::Millis(2);
      pacer->CreateProbeClusters(std::span<const ProbeClusterConfig>(&pcfg, 1));
      pacer->SetAllowProbeWithoutMediaPacket(true);
    }
    // Initial attempt fails both padding calls -> 0 padding sent yet.
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Millis(100));
    RTC_CHECK_EQ(sender.padding_failures, 2u);
    RTC_CHECK_EQ(sender.padding_generated, 0u);
    // After 500 ms fallback deadline, probe retries and completes.
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Millis(1100));
    RTC_CHECK_GT(sender.padding_generated, 0u);
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer.reset();
    }
    std::printf("pacer_probe_rec failures=%llu pad=%llu\n",
                static_cast<unsigned long long>(sender.padding_failures),
                static_cast<unsigned long long>(sender.padding_generated));
  }

  // 5b. Genuine failed pre-media probe recovery (!seen_first_packet_).
  if (check_wakeup_savings) {
    SimulatedClock clock(Timestamp::Seconds(550));
    SimpleFieldTrials trials;
    SimTimerTaskQueue tq(&clock);
    PacerCountingSender sender(&clock);
    sender.allow_padding = true;
    sender.fail_next_padding_calls = 2;
    PacerConfig cfg = PacerConfig::Create(
        clock.CurrentTime(), DataRate::KilobitsPerSec(10000), DataRate::Zero(),
        TimeDelta::Millis(5));
    std::unique_ptr<TaskQueuePacedSender> pacer;
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer = std::make_unique<TaskQueuePacedSender>(
          &clock, &sender, trials, TimeDelta::Millis(5), 3, &tq, cfg);
      pacer->EnsureStarted();
      pacer->SetAllowProbeWithoutMediaPacket(true);
      ProbeClusterConfig pcfg;
      pcfg.at_time = clock.CurrentTime();
      pcfg.target_data_rate = DataRate::KilobitsPerSec(4000);
      pcfg.target_duration = TimeDelta::Millis(15);
      pcfg.target_probe_count = 3;
      pcfg.id = 11;
      pcfg.min_probe_delta = TimeDelta::Millis(2);
      pacer->CreateProbeClusters(std::span<const ProbeClusterConfig>(&pcfg, 1));
    }
    // Initial attempt fails both padding requests -> 0 sent yet.
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Millis(100));
    RTC_CHECK_EQ(sender.padding_failures, 2u);
    RTC_CHECK_EQ(sender.padding_generated, 0u);
    // At 500 ms fallback deadline, probe retries and completes cleanly,
    // then stops scheduling further wakeups.
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Millis(1100));
    RTC_CHECK_GT(sender.padding_generated, 0u);
    const uint64_t wakeups_after_probe = tq.delayed_wakeups;
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Seconds(2));
    RTC_CHECK_EQ(tq.delayed_wakeups, wakeups_after_probe);
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer.reset();
    }
  }

  // 6. Probe activation without media: drain CreateProbeClusters() task FIRST
  // so only SetAllowProbeWithoutMediaPacket(true) can trigger activation, plus
  // Paused-while-probing no-spin check.
  if (check_wakeup_savings) {
    SimulatedClock clock(Timestamp::Seconds(600));
    SimpleFieldTrials trials;
    SimTimerTaskQueue tq(&clock);
    PacerCountingSender sender(&clock);
    sender.allow_padding = true;
    PacerConfig cfg = PacerConfig::Create(
        clock.CurrentTime(), DataRate::KilobitsPerSec(10000), DataRate::Zero(),
        TimeDelta::Millis(5));
    std::unique_ptr<TaskQueuePacedSender> pacer;
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer = std::make_unique<TaskQueuePacedSender>(
          &clock, &sender, trials, TimeDelta::Millis(5), 3, &tq, cfg);
      pacer->EnsureStarted();
      ProbeClusterConfig pcfg;
      pcfg.at_time = clock.CurrentTime();
      pcfg.target_data_rate = DataRate::KilobitsPerSec(4000);
      pcfg.target_duration = TimeDelta::Millis(15);
      pcfg.target_probe_count = 3;
      pcfg.id = 2;
      pcfg.min_probe_delta = TimeDelta::Millis(2);
      pacer->CreateProbeClusters(std::span<const ProbeClusterConfig>(&pcfg, 1));
    }
    // Drain CreateProbeClusters's immediate task before activating.
    tq.AdvanceTo(clock.CurrentTime());
    RTC_CHECK_EQ(sender.padding_generated, 0u);
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer->SetAllowProbeWithoutMediaPacket(true);
    }
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Millis(50));
    RTC_CHECK_GT(sender.padding_generated, 0u);

    // Paused while probing: must not spin or exceed bounded wakeups!
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      ProbeClusterConfig pcfg;
      pcfg.at_time = clock.CurrentTime();
      pcfg.target_data_rate = DataRate::KilobitsPerSec(4000);
      pcfg.target_duration = TimeDelta::Millis(15);
      pcfg.target_probe_count = 3;
      pcfg.id = 3;
      pcfg.min_probe_delta = TimeDelta::Millis(2);
      pacer->CreateProbeClusters(std::span<const ProbeClusterConfig>(&pcfg, 1));
      pacer->Pause();
    }
    const uint64_t w0 = tq.delayed_wakeups;
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Millis(1600),
                 /*max_tasks=*/500);
    RTC_CHECK_LE(tq.delayed_wakeups - w0, 10u);
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer.reset();
    }
  }

  // 7. RemovePacketsForSsrc mid-drain stops further wakeups cleanly.
  {
    SimulatedClock clock(Timestamp::Seconds(700));
    SimpleFieldTrials trials;
    SimTimerTaskQueue tq(&clock);
    PacerCountingSender sender(&clock);
    PacerConfig cfg = PacerConfig::Create(
        clock.CurrentTime(), DataRate::KilobitsPerSec(10000), DataRate::Zero(),
        TimeDelta::Millis(5));
    std::unique_ptr<TaskQueuePacedSender> pacer;
    uint16_t seq = 1;
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      pacer = std::make_unique<TaskQueuePacedSender>(
          &clock, &sender, trials, TimeDelta::Millis(5), 3, &tq, cfg);
      pacer->EnsureStarted();
      pacer->EnqueuePackets(
          MakeVideoFrameBatch(25, 1200, seq, clock.CurrentTime(), 0x7777));
      pacer->RemovePacketsForSsrc(0x7777);
    }
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Millis(50));
    const uint64_t wakeups_after_rm = tq.delayed_wakeups;
    tq.AdvanceTo(clock.CurrentTime() + TimeDelta::Seconds(2));
    if (check_wakeup_savings) {
      RTC_CHECK_EQ(tq.delayed_wakeups, wakeups_after_rm);
    }
    {
      SimTimerTaskQueue::ScopedCurrent setter(&tq);
      RTC_CHECK_EQ(pacer->QueueSizeData().bytes(), 0);
      pacer.reset();
    }
  }
}

struct PacerScenarioResult {
  uint64_t packets_sent = 0;
  uint64_t delayed_posted = 0;
  uint64_t high_prec_posted = 0;
  uint64_t delayed_wakeups = 0;
  uint64_t nonempty_batches = 0;
  uint64_t empty_batches = 0;
  double avg_batch_size = 0.0;
  uint64_t max_batch_size = 0;
  double cpu_us_per_sim_sec = 0.0;
  double cpu_ns_per_pkt = 0.0;
  uint64_t allocs = 0;
  uint64_t alloc_bytes = 0;
  uint64_t send_hash = 0;
};

PacerScenarioResult RunPacerScenario(int sim_seconds,
                                     int fps,
                                     int pkts_per_frame,
                                     size_t pkt_bytes,
                                     bool is_audio,
                                     int pacing_mbps,
                                     int burst_window_ms) {
  SimulatedClock clock(Timestamp::Seconds(100));
  SimpleFieldTrials trials;
  SimTimerTaskQueue tq(&clock);
  PacerCountingSender sender(&clock);

  PacerConfig cfg = PacerConfig::Create(
      clock.CurrentTime(), DataRate::KilobitsPerSec(pacing_mbps * 1000),
      DataRate::Zero(), TimeDelta::Millis(burst_window_ms));

  std::unique_ptr<TaskQueuePacedSender> pacer;
  {
    SimTimerTaskQueue::ScopedCurrent setter(&tq);
    pacer = std::make_unique<TaskQueuePacedSender>(
        &clock, &sender, trials, TimeDelta::Millis(5), 3, &tq, cfg);
    pacer->EnsureStarted();
  }

  // Pre-build RTP packet pool outside timed region so allocation tracking only
  // measures TaskQueuePacedSender + PacingController overhead.
  const int total_frames = sim_seconds * fps;
  std::vector<std::vector<std::unique_ptr<RtpPacketToSend>>> frames;
  frames.reserve(total_frames);
  uint16_t seq = 1;
  for (int f = 0; f < total_frames; ++f) {
    std::vector<std::unique_ptr<RtpPacketToSend>> batch;
    batch.reserve(pkts_per_frame);
    Timestamp cap_time =
        clock.CurrentTime() + TimeDelta::Micros(static_cast<int64_t>(f) *
                                                1000000LL / std::max(fps, 1));
    for (int p = 0; p < pkts_per_frame; ++p) {
      auto pkt = std::make_unique<RtpPacketToSend>(nullptr, pkt_bytes + 16);
      pkt->SetSsrc(is_audio ? 0x1111 : 0x2222);
      pkt->SetSequenceNumber(seq++);
      pkt->SetTimestamp(static_cast<uint32_t>(f * 1500));
      pkt->AllocatePayload(pkt_bytes);
      pkt->set_packet_type(is_audio ? RtpPacketMediaType::kAudio
                                    : RtpPacketMediaType::kVideo);
      pkt->set_capture_time(cap_time);
      batch.push_back(std::move(pkt));
    }
    frames.push_back(std::move(batch));
  }

  ResetAllocs();
  g_track_allocs.store(true, std::memory_order_relaxed);
  int64_t t0 = ThreadTimeNs();

  const Timestamp start_ts = clock.CurrentTime();
  if (fps == 0 || pkts_per_frame == 0) {
    tq.AdvanceTo(start_ts + TimeDelta::Seconds(sim_seconds));
  } else {
    for (int f = 0; f < total_frames; ++f) {
      Timestamp frame_ts =
          start_ts +
          TimeDelta::Micros(static_cast<int64_t>(f) * 1000000LL / fps);
      tq.AdvanceTo(frame_ts);
      {
        SimTimerTaskQueue::ScopedCurrent setter(&tq);
        pacer->EnqueuePackets(std::move(frames[f]));
      }
    }
    tq.AdvanceTo(start_ts + TimeDelta::Seconds(sim_seconds) +
                 TimeDelta::Millis(50));
  }

  int64_t t1 = ThreadTimeNs();
  g_track_allocs.store(false, std::memory_order_relaxed);

  PacerScenarioResult r;
  r.packets_sent = sender.packets_sent;
  r.delayed_posted = tq.delayed_tasks_posted;
  r.high_prec_posted = tq.high_precision_tasks_posted;
  r.delayed_wakeups = tq.delayed_wakeups;
  r.nonempty_batches = sender.nonempty_batches;
  r.empty_batches = sender.empty_batches;
  r.avg_batch_size = sender.nonempty_batches > 0
                         ? static_cast<double>(sender.total_batched_pkts) /
                               static_cast<double>(sender.nonempty_batches)
                         : 0.0;
  r.max_batch_size = sender.max_batch_pkts;
  r.cpu_us_per_sim_sec = static_cast<double>(t1 - t0) /
                         (1000.0 * static_cast<double>(sim_seconds));
  r.cpu_ns_per_pkt = sender.packets_sent > 0
                         ? static_cast<double>(t1 - t0) /
                               static_cast<double>(sender.packets_sent)
                         : 0.0;
  r.allocs = g_alloc_count.load(std::memory_order_relaxed);
  r.alloc_bytes = g_alloc_bytes.load(std::memory_order_relaxed);
  r.send_hash = sender.send_hash;

  {
    SimTimerTaskQueue::ScopedCurrent setter(&tq);
    pacer.reset();
  }
  return r;
}

// ============================================================================
// Part D: AudioEncoderOpus CPU profiling (DRED on/off x complexity x loss)
// ============================================================================

struct OpusBenchResult {
  double ns_per_20ms_frame = 0.0;
  double pct_one_core = 0.0;
  double avg_encoded_bytes = 0.0;
  bool dred_active = false;
  int dred_packets_seen = 0;
  uint64_t encoded_hash = 0;
};

OpusBenchResult RunOpusBench(bool enable_dred,
                             int complexity,
                             float loss_rate,
                             int bitrate_bps,
                             int warmup_20ms_frames,
                             int measured_20ms_frames) {
  EnvironmentFactory ef;
  ef.Set(std::make_unique<SimpleFieldTrials>(enable_dred));
  Environment env = ef.Create();

  AudioEncoderOpusConfig cfg;
  cfg.sample_rate_hz = 48000;
  cfg.num_channels = 1;
  cfg.frame_size_ms = 20;
  cfg.application = AudioEncoderOpusConfig::ApplicationMode::kVoip;
  cfg.bitrate_bps = bitrate_bps;
  cfg.fec_enabled = true;
  cfg.dtx_enabled = false;
  cfg.complexity = complexity;
  cfg.low_rate_complexity = complexity;
  RTC_CHECK(cfg.IsOk());

  auto enc =
      AudioEncoderOpus::MakeAudioEncoder(env, cfg, {.payload_type = 111});
  RTC_CHECK(enc != nullptr);
  enc->OnReceivedUplinkPacketLossFraction(loss_rate);

  // Synthesize realistic broadband speech-like 48 kHz mono audio (glottal
  // pulses + vocal-tract filtered noise + amplitude modulation) so Opus SILK /
  // Hybrid + DRED neural encoder actually engage and emit DRED frames.
  constexpr size_t kSamples10Ms = 480;
  std::vector<std::array<int16_t, kSamples10Ms>> pcm_bank(200);
  uint32_t rng = 0x12345678u;
  double lp1 = 0.0;
  double lp2 = 0.0;
  for (size_t f = 0; f < pcm_bank.size(); ++f) {
    for (size_t i = 0; i < kSamples10Ms; ++i) {
      double t = static_cast<double>(f * kSamples10Ms + i) / 48000.0;
      rng = rng * 1664525u + 1013904223u;
      double white = static_cast<double>((rng >> 16) & 0xFFFF) / 32768.0 - 1.0;
      // 2-pole low-pass filtered noise (~speech spectral tilt) + voiced pulse.
      lp1 += 0.18 * (white - lp1);
      lp2 += 0.12 * (lp1 - lp2);
      double f0 = 140.0 + 30.0 * std::sin(2.0 * 3.1415926535 * 2.3 * t);
      double voiced = std::sin(2.0 * 3.1415926535 * f0 * t) * 0.35 +
                      std::sin(2.0 * 3.1415926535 * f0 * 2.0 * t) * 0.20;
      double env_amp = 0.55 + 0.45 * std::sin(2.0 * 3.1415926535 * 3.7 * t);
      double sample = (lp2 * 2.2 + voiced * env_amp) * 14000.0;
      pcm_bank[f][i] =
          static_cast<int16_t>(std::clamp(sample, -32767.0, 32767.0));
    }
  }

  Buffer encoded;
  encoded.EnsureCapacity(1500);
  uint32_t rtp_ts = 0;

  for (int f = 0; f < warmup_20ms_frames; ++f) {
    for (int sub = 0; sub < 2; ++sub) {
      encoded.Clear();
      enc->Encode(rtp_ts, pcm_bank[(f * 2 + sub) % pcm_bank.size()], &encoded);
      rtp_ts += kSamples10Ms;
    }
  }

#if defined(WEBRTC_USE_OPUS_DRED)
  int dred_err = 0;
  std::unique_ptr<OpusDREDDecoder, decltype(&opus_dred_decoder_destroy)>
      dred_dec(opus_dred_decoder_create(&dred_err), opus_dred_decoder_destroy);
  std::unique_ptr<OpusDRED, decltype(&opus_dred_free)> dred_state(
      opus_dred_alloc(&dred_err), opus_dred_free);
#endif

  uint64_t total_bytes = 0;
  uint64_t hash = 14695981039346656037ULL;
  int dred_packets = 0;

  int64_t t0 = ThreadTimeNs();
  for (int f = 0; f < measured_20ms_frames; ++f) {
    for (int sub = 0; sub < 2; ++sub) {
      encoded.Clear();
      auto info = enc->Encode(rtp_ts, pcm_bank[(f * 2 + sub) % pcm_bank.size()],
                              &encoded);
      rtp_ts += kSamples10Ms;
      if (info.encoded_bytes > 0) {
        total_bytes += info.encoded_bytes;
        hash = Fnv1a64(std::span<const uint8_t>(encoded.data(), encoded.size()),
                       hash);
#if defined(WEBRTC_USE_OPUS_DRED)
        if (f < 25 && dred_dec && dred_state) {
          int dred_end = 0;
          int dur =
              opus_dred_parse(dred_dec.get(), dred_state.get(), encoded.data(),
                              static_cast<opus_int32>(encoded.size()), 4800,
                              48000, &dred_end, 1);
          if (dur > 0) {
            ++dred_packets;
          }
        }
#endif
      }
    }
  }
  int64_t t1 = ThreadTimeNs();

  OpusBenchResult r;
  r.ns_per_20ms_frame =
      static_cast<double>(t1 - t0) / static_cast<double>(measured_20ms_frames);
  r.pct_one_core = r.ns_per_20ms_frame / 20'000'000.0 * 100.0;
  r.avg_encoded_bytes = static_cast<double>(total_bytes) /
                        static_cast<double>(measured_20ms_frames);
  r.dred_active = (dred_packets > 0);
  r.dred_packets_seen = dred_packets;
  r.encoded_hash = hash;
  return r;
}

void RunVerify(bool check_wakeup_savings) {
  // Part A: UDP TX burst verification (4, 8, 16, 32 + mid-burst ECN toggle)
  for (int bsz : {4, 8, 16, 32}) {
    auto m_plain = RunUdpTxBurst(bsz, 20, 2, 1200, /*mark_batchable=*/false,
                                 /*toggle_ecn_mid_burst=*/false);
    auto m_batch = RunUdpTxBurst(bsz, 20, 2, 1200, /*mark_batchable=*/true,
                                 /*toggle_ecn_mid_burst=*/false);
    RTC_CHECK_EQ(m_plain.rx_payload_hash, m_batch.rx_payload_hash);
    RTC_CHECK_EQ(m_plain.sent_id_hash, m_batch.sent_id_hash);
    RTC_CHECK_EQ(m_plain.sent_callbacks, static_cast<uint64_t>(bsz * 20));
    RTC_CHECK_EQ(m_batch.sent_callbacks, static_cast<uint64_t>(bsz * 20));
    std::printf("udp_tx_b%-2d hash=%016llx id_hash=%016llx cbs=%llu\n", bsz,
                static_cast<unsigned long long>(m_batch.rx_payload_hash),
                static_cast<unsigned long long>(m_batch.sent_id_hash),
                static_cast<unsigned long long>(m_batch.sent_callbacks));
  }
  {
    auto m_ecn = RunUdpTxBurst(8, 10, 2, 512, /*mark_batchable=*/true,
                               /*toggle_ecn_mid_burst=*/true);
    RTC_CHECK_EQ(m_ecn.sent_callbacks, 80u);
    RTC_CHECK_EQ(m_ecn.ect1_seen, 40u);
    std::printf("udp_tx_ecn hash=%016llx ect1=%llu\n",
                static_cast<unsigned long long>(m_ecn.rx_payload_hash),
                static_cast<unsigned long long>(m_ecn.ect1_seen));
  }

  // Part B: SRTP verification
  auto s128 = RunSrtpBench(kSrtpAeadAes128Gcm, 28, 10, 200, /*verify=*/true);
  auto s256 = RunSrtpBench(kSrtpAeadAes256Gcm, 44, 10, 200, /*verify=*/true);
  std::printf("srtp_gcm128 ch=%016llx ph=%016llx\n",
              static_cast<unsigned long long>(s128.cipher_hash),
              static_cast<unsigned long long>(s128.plain_hash));
  std::printf("srtp_gcm256 ch=%016llx ph=%016llx\n",
              static_cast<unsigned long long>(s256.cipher_hash),
              static_cast<unsigned long long>(s256.plain_hash));

  // Part C: Pacer verification & edge cases
  auto p_idle = RunPacerScenario(5, 0, 0, 0, false, 15, 40);
  auto p_voice = RunPacerScenario(5, 50, 1, 160, true, 2, 40);
  auto p_vid40 = RunPacerScenario(2, 60, 25, 1200, false, 36, 40);
  auto p_vid5 = RunPacerScenario(2, 60, 25, 1200, false, 36, 5);
  RTC_CHECK_EQ(p_idle.delayed_wakeups, 0u);
  RTC_CHECK_EQ(p_voice.packets_sent, 250u);
  RTC_CHECK_EQ(p_vid40.packets_sent, 3000u);
  RTC_CHECK_EQ(p_vid5.packets_sent, 3000u);
  if (check_wakeup_savings) {
    RTC_CHECK_EQ(p_voice.delayed_wakeups, 0u);
    RTC_CHECK_EQ(p_vid40.delayed_wakeups, 0u);
    RTC_CHECK_EQ(p_vid5.delayed_wakeups, 120u);
  }
  std::printf("pacer_idle  wakeups=%llu\n",
              static_cast<unsigned long long>(p_idle.delayed_wakeups));
  std::printf("pacer_voice pkts=%llu hash=%016llx\n",
              static_cast<unsigned long long>(p_voice.packets_sent),
              static_cast<unsigned long long>(p_voice.send_hash));
  std::printf("pacer_vid40 pkts=%llu hash=%016llx\n",
              static_cast<unsigned long long>(p_vid40.packets_sent),
              static_cast<unsigned long long>(p_vid40.send_hash));
  std::printf("pacer_vid5  pkts=%llu hash=%016llx\n",
              static_cast<unsigned long long>(p_vid5.packets_sent),
              static_cast<unsigned long long>(p_vid5.send_hash));
  VerifyPacerEdgeCases(check_wakeup_savings);

  // Part D: Opus verification (128 kbps broadband speech -> DRED must emit)
  auto o_dred = RunOpusBench(true, 9, 0.0f, 128000, 20, 40);
  auto o_nodred = RunOpusBench(false, 9, 0.0f, 128000, 20, 40);
  RTC_CHECK(o_dred.dred_active);
  RTC_CHECK(!o_nodred.dred_active);
  std::printf("opus_verify dred=%d(%d) nodred=%d\n", o_dred.dred_active ? 1 : 0,
              o_dred.dred_packets_seen, o_nodred.dred_active ? 1 : 0);
}

void WarmupCpu() {
  volatile uint64_t acc = 1;
  int64_t end = ThreadTimeNs() + 150'000'000LL;
  while (ThreadTimeNs() < end) {
    for (int i = 0; i < 10000; ++i) {
      acc = acc * 6364136223846793005ULL + 1442695040888963407ULL;
    }
  }
}

void RunBench(bool probe_raw) {
  WarmupCpu();
  std::printf("=== Part A: Outgoing UDP burst sends (1200 B) ===\n");
  for (int bsz : {4, 8, 16, 32}) {
    int bursts = 16000 / bsz;
    int warmup = 1600 / bsz;
    auto m = RunUdpTxBurst(bsz, bursts, warmup, 1200, /*mark_batchable=*/true,
                           /*toggle_ecn_mid_burst=*/false);
    std::printf(
        "udp_tx_b%-2d              tx_ns_per_pkt=%.1f  user_us=%lld  "
        "sys_us=%lld"
        "  csw=%lld  allocs=%llu  bytes=%llu\n",
        bsz, m.tx_ns_per_pkt, static_cast<long long>(m.user_us),
        static_cast<long long>(m.sys_us), static_cast<long long>(m.csw),
        static_cast<unsigned long long>(m.allocs),
        static_cast<unsigned long long>(m.alloc_bytes));
  }
#if defined(WEBRTC_LINUX)
  if (probe_raw) {
    for (int bsz : {4, 8, 16, 32}) {
      ProbeRawSendmmsg(bsz, 16000 / bsz, 1200);
    }
  }
#endif

  std::printf(
      "\n=== Part B: SRTP protect/unprotect (1200 B, 1500 pps ref) ===\n");
  struct SuiteRow {
    const char* name;
    int suite;
    size_t key_len;
  };
  const SuiteRow suites[] = {
      {"aead_aes128_gcm", kSrtpAeadAes128Gcm, 28},
      {"aead_aes256_gcm", kSrtpAeadAes256Gcm, 44},
      {"aes128_cm_sha1 ", kSrtpAes128CmSha1_80, 30},
  };
  for (const auto& s : suites) {
    auto r = RunSrtpBench(s.suite, s.key_len, /*warmup=*/500, /*count=*/15000,
                          /*verify=*/false);
    std::printf(
        "srtp_%s  prot=%.1f ns (%.2f%%@1500pps, alloc=%llu)  "
        "unprot=%.1f ns (%.2f%%@1500pps, alloc=%llu)\n",
        s.name, r.protect_ns, r.protect_ns * 1500.0 / 1e7,
        static_cast<unsigned long long>(r.protect_allocs), r.unprotect_ns,
        r.unprotect_ns * 1500.0 / 1e7,
        static_cast<unsigned long long>(r.unprotect_allocs));
    std::printf(
        "  transport_%s tx_alloc=%.1f ns (alloc=%llu, %llu B)  "
        "tx_reuse=%.1f ns (alloc=%llu)  rx=%.1f ns (alloc=%llu, %llu B)\n",
        s.name, r.transport_send_alloc_ns,
        static_cast<unsigned long long>(r.transport_send_allocs),
        static_cast<unsigned long long>(r.transport_send_bytes),
        r.transport_send_reuse_ns,
        static_cast<unsigned long long>(r.transport_send_reuse_allocs),
        r.transport_recv_ns,
        static_cast<unsigned long long>(r.transport_recv_allocs),
        static_cast<unsigned long long>(r.transport_recv_bytes));
  }

  std::printf("\n=== Part C: TaskQueuePacedSender wakeups & CPU ===\n");
  struct PacerCase {
    const char* name;
    int sim_s;
    int fps;
    int pkts_per_frame;
    size_t bytes;
    bool audio;
    int pacing_mbps;
    int burst_ms;
  };
  const PacerCase pcases[] = {
      {"idle_10s           ", 10, 0, 0, 0, false, 15, 40},
      {"voice_50pps_10s    ", 10, 50, 1, 160, true, 2, 40},
      {"1080p60_40ms_10s   ", 10, 60, 25, 1200, false, 36, 40},
      {"1080p60_5ms_10s    ", 10, 60, 25, 1200, false, 36, 5},
      {"1440p60_5ms_10s    ", 10, 60, 35, 1200, false, 50, 5},
  };
  for (const auto& c : pcases) {
    auto r = RunPacerScenario(c.sim_s, c.fps, c.pkts_per_frame, c.bytes,
                              c.audio, c.pacing_mbps, c.burst_ms);
    std::printf(
        "pacer_%s pkts=%llu  posted=%llu (hp=%llu)  wakeups=%llu (%.1f/s)  "
        "batches=%llu (empty=%llu, avg=%.1f, max=%llu)  cpu=%.1f us/s "
        "(%.1f ns/pkt)  allocs=%llu\n",
        c.name, static_cast<unsigned long long>(r.packets_sent),
        static_cast<unsigned long long>(r.delayed_posted),
        static_cast<unsigned long long>(r.high_prec_posted),
        static_cast<unsigned long long>(r.delayed_wakeups),
        static_cast<double>(r.delayed_wakeups) / static_cast<double>(c.sim_s),
        static_cast<unsigned long long>(r.nonempty_batches),
        static_cast<unsigned long long>(r.empty_batches), r.avg_batch_size,
        static_cast<unsigned long long>(r.max_batch_size), r.cpu_us_per_sim_sec,
        r.cpu_ns_per_pkt, static_cast<unsigned long long>(r.allocs));
  }

  std::printf(
      "\n=== Part D: AudioEncoderOpus (48 kHz mono VoIP, 20 ms frames) ===\n");
  for (int bps : {64000, 128000, 32000}) {
    for (bool dred : {true, false}) {
      for (int comp : {10, 9, 6}) {
        for (float loss : {0.0f, 0.05f}) {
          auto r = RunOpusBench(dred, comp, loss, bps, /*warmup=*/40,
                                /*measured=*/300);
          std::printf(
              "opus_%3dk_dred%d_c%-2d_l%d%%  us/20ms=%.1f  core=%.2f%%  "
              "avg_bytes=%.1f  dred_pkts=%d\n",
              bps / 1000, dred ? 1 : 0, comp, static_cast<int>(loss * 100),
              r.ns_per_20ms_frame / 1000.0, r.pct_one_core, r.avg_encoded_bytes,
              r.dred_packets_seen);
        }
      }
    }
  }
}

}  // namespace
}  // namespace webrtc

int main(int argc, char** argv) {
  bool verify = false;
  bool check_wakeups = false;
  bool probe_raw = false;
  bool pacer_only = false;
  bool no_warmup = false;
  int pacer_sim_s = 10;
  for (int i = 1; i < argc; ++i) {
    std::string_view arg(argv[i]);
    if (arg == "--verify") {
      verify = true;
    } else if (arg == "--check-wakeups") {
      verify = true;
      check_wakeups = true;
    } else if (arg == "--probe-raw") {
      probe_raw = true;
    } else if (arg == "--pacer-only") {
      pacer_only = true;
    } else if (arg == "--no-warmup") {
      no_warmup = true;
    } else if (arg.starts_with("--sim-s=")) {
      pacer_sim_s = std::atoi(arg.substr(8).data());
      if (pacer_sim_s < 1) {
        pacer_sim_s = 1;
      }
    }
  }
  if (verify) {
    webrtc::RunVerify(check_wakeups);
    return 0;
  }
  if (pacer_only) {
    if (!no_warmup) {
      webrtc::WarmupCpu();
    }
    struct PacerCase {
      const char* name;
      int sim_s;
      int fps;
      int pkts_per_frame;
      size_t bytes;
      bool audio;
      int pacing_mbps;
      int burst_ms;
    };
    const PacerCase pcases[] = {
        {"idle         ", pacer_sim_s, 0, 0, 0, false, 15, 40},
        {"voice_50pps  ", pacer_sim_s, 50, 1, 160, true, 2, 40},
        {"1080p60_40ms ", pacer_sim_s, 60, 25, 1200, false, 36, 40},
        {"1080p60_5ms  ", pacer_sim_s, 60, 25, 1200, false, 36, 5},
        {"1440p60_5ms  ", pacer_sim_s, 60, 35, 1200, false, 50, 5},
    };
    for (const auto& c : pcases) {
      auto r =
          webrtc::RunPacerScenario(c.sim_s, c.fps, c.pkts_per_frame, c.bytes,
                                   c.audio, c.pacing_mbps, c.burst_ms);
      std::printf(
          "pacer_%s(%ds) pkts=%llu  posted=%llu (hp=%llu)  wakeups=%llu "
          "(%.1f/s)  batches=%llu (empty=%llu, avg=%.1f, max=%llu)  cpu=%.1f "
          "us/s (%.1f ns/pkt)  allocs=%llu  bytes=%llu\n",
          c.name, c.sim_s, static_cast<unsigned long long>(r.packets_sent),
          static_cast<unsigned long long>(r.delayed_posted),
          static_cast<unsigned long long>(r.high_prec_posted),
          static_cast<unsigned long long>(r.delayed_wakeups),
          static_cast<double>(r.delayed_wakeups) / static_cast<double>(c.sim_s),
          static_cast<unsigned long long>(r.nonempty_batches),
          static_cast<unsigned long long>(r.empty_batches), r.avg_batch_size,
          static_cast<unsigned long long>(r.max_batch_size),
          r.cpu_us_per_sim_sec, r.cpu_ns_per_pkt,
          static_cast<unsigned long long>(r.allocs),
          static_cast<unsigned long long>(r.alloc_bytes));
    }
    return 0;
  }
  webrtc::RunBench(probe_raw);
  return 0;
}
