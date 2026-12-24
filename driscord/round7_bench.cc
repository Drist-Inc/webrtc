// Copyright 2026 Driscord contributors. All Rights Reserved.
//
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file in the root of the source
// tree. An additional intellectual property rights grant can be found
// in the file PATENTS.  All contributing project authors may
// be found in the AUTHORS file in the root of the source tree.

// Round 7 verification and microbenchmark harness:
//   1. Av1QpParser (libgav1-free OBU header parser) verified against
//      av1_qp_parser_unittest.cc bitstreams AND real libaom-encoded AV1
//      keyframes and inter frames across resolutions/modes/bitrates.
//   2. AudioTransportImpl (RecordedDataIsAvailable + NeedMorePlayData) with
//      real AudioMixerImpl, AudioSendStream, and ChannelSend (48 kHz mono and
//      stereo, 0/1/2 senders, active + muted render, plus real multi-threaded
//      TaskQueue concurrency check).
//   3. AsyncUDPSocket + PhysicalSocketServer UDP burst receive (1/16/32 packet
//      bursts, 8192 B jumbo datagram, ECN marking, kernel SO_TIMESTAMP arrival
//      time, payload integrity, epoll Wait() wakeup count, CPU ns/pkt, allocs).

#include <time.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/functional/any_invocable.h"
#include "absl/strings/string_view.h"
#include "api/audio/audio_frame.h"
#include "api/audio/audio_mixer.h"
#include "api/audio_codecs/audio_encoder.h"
#include "api/audio_codecs/audio_format.h"
#include "api/call/transport.h"
#include "api/crypto/crypto_options.h"
#include "api/environment/environment.h"
#include "api/environment/environment_factory.h"
#include "api/scoped_refptr.h"
#include "api/task_queue/default_task_queue_factory.h"
#include "api/task_queue/task_queue_base.h"
#include "api/task_queue/task_queue_factory.h"
#include "api/transport/ecn_marking.h"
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
#include "api/video_codecs/video_encoder.h"
#include "audio/audio_transport_impl.h"
#include "audio/channel_send.h"
#include "call/audio_sender.h"
#include "call/rtp_transport_controller_send_interface.h"
#include "modules/audio_mixer/audio_mixer_impl.h"
#include "modules/pacing/packet_router.h"
#include "modules/video_coding/codecs/av1/libaom_av1_encoder.h"
#include "modules/video_coding/include/video_codec_interface.h"
#include "modules/video_coding/include/video_error_codes.h"
#include "modules/video_coding/utility/av1_qp_parser.h"
#include "rtc_base/async_packet_socket.h"
#include "rtc_base/async_udp_socket.h"
#include "rtc_base/checks.h"
#include "rtc_base/event.h"
#include "rtc_base/network/received_packet.h"
#include "rtc_base/physical_socket_server.h"
#include "rtc_base/socket.h"
#include "rtc_base/socket_address.h"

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

uint64_t Fnv1a64(std::span<const uint8_t> data,
                 uint64_t seed = 14695981039346656037ULL) {
  uint64_t h = seed;
  for (uint8_t b : data) {
    h ^= b;
    h *= 1099511628211ULL;
  }
  return h;
}

uint64_t Fnv1a64Int16(std::span<const int16_t> samples,
                      uint64_t seed = 14695981039346656037ULL) {
  return Fnv1a64(std::span<const uint8_t>(
                     reinterpret_cast<const uint8_t*>(samples.data()),
                     samples.size() * sizeof(int16_t)),
                 seed);
}

// ============================================================================
// Part 1: Av1QpParser verification (when built with av1_qp_parser.cc)
// ============================================================================
#ifdef ROUND7_TEST_AV1_QP_PARSER

// Vectors from modules/video_coding/utility/av1_qp_parser_unittest.cc.
#define R7_OBU_TEMPORAL_DELIMITER 0x12, 0x0
#define R7_OBU_SEQUENCE_HEADER \
  0xa, 0xa, 0x0, 0x0, 0x0, 0x2, 0x27, 0xfe, 0xff, 0xfc, 0xc0, 0x20
#define R7_OBU_FRAME_1                                                        \
  0x32, 0x93, 0x2, 0x10, 0x0, 0xa8, 0x80, 0x0, 0x3, 0x0, 0x10, 0x10, 0x30,    \
      0x0, 0xd3, 0xc6, 0xc6, 0x82, 0xaa, 0x5e, 0xbf, 0x82, 0xf2, 0xa4, 0xa4,  \
      0x29, 0xab, 0xda, 0xd7, 0x1, 0x5, 0x0, 0xb3, 0xde, 0xa8, 0x6f, 0x8d,    \
      0xbf, 0x1b, 0xa8, 0x25, 0xc3, 0x84, 0x7c, 0x1a, 0x2b, 0x8b, 0x0, 0xff,  \
      0x19, 0x1f, 0x45, 0x7e, 0xe0, 0xbe, 0xe1, 0x3a, 0x63, 0xc2, 0xc6, 0x6e, \
      0xf4, 0xc8, 0xce, 0x11, 0xe1, 0x9f, 0x48, 0x64, 0x72, 0xeb, 0xbb, 0x4f, \
      0xf3, 0x94, 0xb4, 0xb6, 0x9d, 0x4f, 0x4, 0x18, 0x5e, 0x5e, 0x1b, 0x65,  \
      0x49, 0x74, 0x90, 0x13, 0x50, 0xef, 0x8c, 0xb8, 0xe8, 0xd9, 0x8e, 0x9c, \
      0xc9, 0x4d, 0xda, 0x60, 0x6a, 0xa, 0xf9, 0x75, 0xd0, 0x62, 0x69, 0xd,   \
      0xf5, 0xdc, 0xa9, 0xb9, 0x4c, 0x8, 0x9e, 0x33, 0x15, 0xa3, 0xe1, 0x42,  \
      0x0, 0xe2, 0xb0, 0x46, 0xd0, 0xf7, 0xad, 0x55, 0xbc, 0x75, 0xe9, 0xe3,  \
      0x1f, 0xa3, 0x41, 0x11, 0xba, 0xaa, 0x81, 0xf3, 0xcb, 0x82, 0x87, 0x71, \
      0x0, 0xe6, 0xb9, 0x8c, 0xe1, 0xe9, 0xd3, 0x21, 0xcc, 0xcd, 0xe7, 0x12,  \
      0xb9, 0xe, 0x43, 0x6a, 0xa3, 0x76, 0x5c, 0x35, 0x90, 0x45, 0x36, 0x52,  \
      0xb4, 0x2d, 0xa3, 0x55, 0xde, 0x20, 0xf8, 0x80, 0xe1, 0x26, 0x46, 0x1b, \
      0x3f, 0x59, 0xc7, 0x2e, 0x5b, 0x4a, 0x73, 0xf8, 0xb3, 0xf4, 0x62, 0xf4, \
      0xf5, 0xa4, 0xc2, 0xae, 0x9e, 0xa6, 0x9c, 0x10, 0xbb, 0xe1, 0xd6, 0x88, \
      0x75, 0xb9, 0x85, 0x48, 0xe5, 0x7, 0x12, 0xf3, 0x11, 0x85, 0x8e, 0xa2,  \
      0x95, 0x9d, 0xed, 0x50, 0xfb, 0x6, 0x5a, 0x1, 0x37, 0xc4, 0x8e, 0x9e,   \
      0x73, 0x9b, 0x96, 0x64, 0xbd, 0x42, 0xb, 0x80, 0xde, 0x57, 0x86, 0xcb,  \
      0x7d, 0xab, 0x12, 0xb2, 0xcc, 0xe6, 0xea, 0xb5, 0x89, 0xeb, 0x91, 0xb3, \
      0x93, 0xb2, 0x4f, 0x2f, 0x5b, 0xf3, 0x72, 0x12, 0x51, 0x56, 0x75, 0xb3, \
      0xdd, 0x49, 0xb6, 0x5b, 0x77, 0xbe, 0xc5, 0xd7, 0xd4, 0xaf, 0xd6, 0x6b, \
      0x38
#define R7_OBU_FRAME_2                                                       \
  0x32, 0x33, 0x30, 0x3, 0xc3, 0x0, 0xa7, 0x2e, 0x46, 0xa8, 0x80, 0x0, 0x3,  \
      0x0, 0x10, 0x1, 0x0, 0xa0, 0x0, 0xed, 0xb1, 0x51, 0x15, 0x58, 0xc7,    \
      0x69, 0x3, 0x26, 0x35, 0xeb, 0x5a, 0x2d, 0x7a, 0x53, 0x24, 0x26, 0x20, \
      0xa6, 0x11, 0x7, 0x49, 0x76, 0xa3, 0xc7, 0x62, 0xf8, 0x3, 0x32, 0xb0,  \
      0x98, 0x17, 0x3d, 0x80
#define R7_OBU_SEQ_SVC_L3T1                                               \
  0x0a, 0x0d, 0x00, 0x27, 0x01, 0x01, 0x80, 0x80, 0x40, 0x40, 0x89, 0xff, \
      0x80, 0x34, 0x01
#define R7_OBU_F1_SL1                                                         \
  0x32, 0x31, 0x12, 0x73, 0xc0, 0x07, 0xc0, 0x07, 0xd2, 0x80, 0x02, 0x08,     \
      0x20, 0x84, 0x00, 0x09, 0x00, 0x05, 0x6b, 0x68, 0x4c, 0xef, 0x9e, 0xe5, \
      0x27, 0xff, 0x0d, 0xb1, 0x41, 0xde, 0xc9, 0xdd, 0x3c, 0x52, 0xea, 0xbf, \
      0xaa, 0xf5, 0x8f, 0x57, 0xaa, 0xdd, 0xe5, 0xf1, 0x19, 0x22, 0x3d, 0x5e, \
      0x5a, 0x16, 0x2d
#define R7_OBU_F1_SL2                                                         \
  0x36, 0x08, 0x17, 0x31, 0xe0, 0x40, 0x02, 0x00, 0x00, 0xf7, 0xc0, 0x07,     \
      0xc0, 0x07, 0xc0, 0xf8, 0x81, 0xff, 0xff, 0xfe, 0x2c, 0x54, 0xd8, 0x00, \
      0x76, 0x90
#define R7_OBU_F1_SL3                                                     \
  0x36, 0x10, 0x11, 0x30, 0xe0, 0x84, 0x04, 0x00, 0x01, 0xf1, 0x03, 0xff, \
      0xff, 0xfc, 0x58, 0xa9, 0xb0, 0x00, 0x8c, 0x70

constexpr uint8_t kAv1Frame1Qp81[] = {R7_OBU_TEMPORAL_DELIMITER,
                                      R7_OBU_SEQUENCE_HEADER, R7_OBU_FRAME_1};
constexpr uint8_t kAv1Frame2Qp81[] = {R7_OBU_TEMPORAL_DELIMITER,
                                      R7_OBU_FRAME_2};
constexpr uint8_t kAv1SvcL3T1[] = {R7_OBU_TEMPORAL_DELIMITER,
                                   R7_OBU_SEQ_SVC_L3T1, R7_OBU_F1_SL1,
                                   R7_OBU_F1_SL2, R7_OBU_F1_SL3};

// Header prefix of kCodedFrameAssymetricQp (base Q-index 26).
constexpr uint8_t kAv1AsymQp26Prefix[] = {
    0x12, 0x00, 0x0a, 0x17, 0x04, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00,
    0x7b, 0x00, 0x00, 0x0e, 0x43, 0xcf, 0xef, 0xfa, 0x00, 0x4f, 0xa2, 0x02,
    0x02, 0x02, 0x08, 0x32, 0xb2, 0x20, 0x14, 0x00, 0x00, 0x00, 0x10, 0x68,
    0x12, 0x01, 0x04, 0x10, 0x40, 0x80, 0x00, 0x10, 0x47, 0x1c, 0x61, 0x80};

scoped_refptr<I420Buffer> MakeTestVideoFrame(int w, int h, int idx, bool screen) {
  auto buf = I420Buffer::Create(w, h);
  uint8_t* y = buf->MutableDataY();
  for (int r = 0; r < h; ++r) {
    for (int c = 0; c < w; ++c) {
      if (screen) {
        bool border = (r % 64 < 2) || (c % 64 < 2);
        bool cursor = (c >= ((idx * 19) % (w - 32)) &&
                       c < ((idx * 19) % (w - 32)) + 32 &&
                       r >= ((idx * 13) % (h - 32)) &&
                       r < ((idx * 13) % (h - 32)) + 32);
        y[r * buf->StrideY() + c] =
            cursor ? 235
                   : (border ? 32
                             : static_cast<uint8_t>(170 + ((r / 64 + c / 64) & 1) * 45));
      } else {
        y[r * buf->StrideY() + c] = static_cast<uint8_t>(
            16 + (((c + idx * 9) * 219) / (w + 1) +
                  ((r + idx * 7) * 219) / (h + 1)) /
                     2);
      }
    }
  }
  const int cw = (w + 1) / 2;
  const int ch = (h + 1) / 2;
  uint8_t* u = buf->MutableDataU();
  uint8_t* v = buf->MutableDataV();
  for (int r = 0; r < ch; ++r) {
    for (int c = 0; c < cw; ++c) {
      u[r * buf->StrideU() + c] = static_cast<uint8_t>(96 + ((c + idx * 3) & 63));
      v[r * buf->StrideV() + c] = static_cast<uint8_t>(160 - ((r + idx * 3) & 63));
    }
  }
  return buf;
}

struct Av1EncodedFrame {
  std::vector<uint8_t> bytes;
  int encoder_qp = -1;
  bool is_key = false;
};

class Av1EncodeCollector final : public EncodedImageCallback {
 public:
  Result OnEncodedImage(const EncodedImage& img,
                        const CodecSpecificInfo*) override {
    Av1EncodedFrame f;
    f.bytes.assign(img.data(), img.data() + img.size());
    f.encoder_qp = img.qp_;
    f.is_key = (img._frameType == VideoFrameType::kVideoFrameKey);
    frames.push_back(std::move(f));
    return Result(Result::OK);
  }
  void OnFrameDropped(uint32_t, int, bool) override {}
  std::vector<Av1EncodedFrame> frames;
};

void VerifyAv1QpParser(const Environment& env, bool verbose) {
  // 1. Unit-test bitstreams.
  {
    auto p = Av1QpParser::Create();
    RTC_CHECK_EQ(p->Parse(kAv1Frame1Qp81).value_or(999), 81u);
    RTC_CHECK_EQ(p->Parse(kAv1Frame2Qp81).value_or(999), 81u);
  }
  {
    auto p = Av1QpParser::Create();
    RTC_CHECK(!p->Parse(kAv1Frame2Qp81).has_value());
  }
  {
    auto p = Av1QpParser::Create();
    RTC_CHECK_EQ(p->Parse(kAv1SvcL3T1, 2).value_or(999), 40u);
  }
  {
    auto p = Av1QpParser::Create();
    RTC_CHECK_EQ(p->Parse(kAv1SvcL3T1, 1).value_or(999), 241u);
  }
  {
    auto p = Av1QpParser::Create();
    RTC_CHECK_EQ(p->Parse(kAv1SvcL3T1, 0).value_or(999), 241u);
  }
  {
    // Strip OBU_FRAME size field to test !obu_has_size_field on asymmetric QP 26
    // prefix (truncated tile data is fine because header parser stops at QP).
    std::vector<uint8_t> buf(std::begin(kAv1AsymQp26Prefix),
                             std::end(kAv1AsymQp26Prefix));
    buf.resize(4176, 0);  // 27 B prefix + 3 B OBU hdr + 4146 B LEB128 size
    auto p = Av1QpParser::Create();
    RTC_CHECK_EQ(p->Parse(buf).value_or(999), 26u);
  }

  // 2. Real libaom-encoded AV1 keyframes and inter frames across resolutions,
  // modes, and bitrates (varying QPs).
  struct Case {
    const char* name;
    int width;
    int height;
    int bitrate_kbps;
    VideoCodecMode mode;
    ScalabilityMode scalability;
    int num_frames;
  };
  const Case cases[] = {
      {"cam_320x240_150k_L1T1", 320, 240, 150, VideoCodecMode::kRealtimeVideo,
       ScalabilityMode::kL1T1, 10},
      {"cam_640x360_800k_L1T3", 640, 360, 800, VideoCodecMode::kRealtimeVideo,
       ScalabilityMode::kL1T3, 12},
      {"scr_1280x720_400k_L1T1", 1280, 720, 400, VideoCodecMode::kScreensharing,
       ScalabilityMode::kL1T1, 8},
      {"scr_1920x1080_2500k_L1T2", 1920, 1080, 2500,
       VideoCodecMode::kScreensharing, ScalabilityMode::kL1T2, 6},
  };

  int total_checked = 0;
  for (const auto& c : cases) {
    auto enc = CreateLibaomAv1Encoder(env);
    RTC_CHECK(enc != nullptr);
    VideoCodec cfg{};
    cfg.codecType = kVideoCodecAV1;
    cfg.width = c.width;
    cfg.height = c.height;
    cfg.startBitrate = c.bitrate_kbps;
    cfg.minBitrate = 50;
    cfg.maxBitrate = c.bitrate_kbps * 2;
    cfg.maxFramerate = 30;
    cfg.qpMax = 56;
    cfg.mode = c.mode;
    cfg.SetFrameDropEnabled(false);
    cfg.SetScalabilityMode(c.scalability);

    Av1EncodeCollector collector;
    RTC_CHECK_EQ(enc->RegisterEncodeCompleteCallback(&collector),
                 WEBRTC_VIDEO_CODEC_OK);
    VideoEncoder::Settings settings(VideoEncoder::Capabilities(false), 4, 1200);
    RTC_CHECK_EQ(enc->InitEncode(&cfg, settings), WEBRTC_VIDEO_CODEC_OK);

    VideoBitrateAllocation alloc;
    alloc.SetBitrate(0, 0, c.bitrate_kbps * 1000);
    enc->SetRates(VideoEncoder::RateControlParameters(alloc, 30.0));

    for (int i = 0; i < c.num_frames; ++i) {
      auto frame_buf = MakeTestVideoFrame(
          c.width, c.height, i, c.mode == VideoCodecMode::kScreensharing);
      VideoFrame vf = VideoFrame::Builder()
                          .set_video_frame_buffer(frame_buf)
                          .set_rtp_timestamp(static_cast<uint32_t>(i * 3000))
                          .build();
      std::vector<VideoFrameType> types = {
          (i == 0 || i == c.num_frames / 2) ? VideoFrameType::kVideoFrameKey
                                            : VideoFrameType::kVideoFrameDelta};
      RTC_CHECK_EQ(enc->Encode(vf, &types), WEBRTC_VIDEO_CODEC_OK);
    }

    auto parser = Av1QpParser::Create();
    RTC_CHECK_EQ(static_cast<int>(collector.frames.size()), c.num_frames);
    for (int i = 0; i < c.num_frames; ++i) {
      const auto& f = collector.frames[i];
      std::optional<uint32_t> parsed = parser->Parse(f.bytes);
      RTC_CHECK(parsed.has_value())
          << "Av1QpParser failed on " << c.name << " frame " << i;
      RTC_CHECK_EQ(static_cast<int>(*parsed), f.encoder_qp)
          << "QP mismatch on " << c.name << " frame " << i
          << " (key=" << f.is_key << ")";
      ++total_checked;
    }
    enc->Release();
  }
  if (verbose) {
    std::printf("av1_qp_parser_verify: PASS (6 unittest vectors + %d libaom frames)\n",
                total_checked);
  }
}
#endif  // ROUND7_TEST_AV1_QP_PARSER

// ============================================================================
// Part 2: AudioTransportImpl + ChannelSend benchmark & verifier
// ============================================================================

// Deterministic single-threaded task queue that executes posted tasks on Drain()
// (so ChannelSend's encoder_queue_ runs deterministically on the benchmark thread
// with exact CPU + allocation accounting and identical cross-SDK behavior).
class ManualTaskQueue final : public TaskQueueBase {
 public:
  class ScopedCurrent {
   public:
    explicit ScopedCurrent(ManualTaskQueue* q) : setter_(q) {}

   private:
    TaskQueueBase::CurrentTaskQueueSetter setter_;
  };

  void Delete() override {
    Drain();
    delete this;
  }

  void SetImmediate(bool immediate) { immediate_ = immediate; }

  void PostTaskImpl(absl::AnyInvocable<void() &&> task,
                    const PostTaskTraits&,
                    const Location&) override {
    if (immediate_) {
      CurrentTaskQueueSetter setter(this);
      std::move(task)();
      return;
    }
    tasks_.push_back(std::move(task));
  }

  void PostDelayedTaskImpl(absl::AnyInvocable<void() &&> /*task*/,
                           TimeDelta,
                           const PostDelayedTaskTraits&,
                           const Location&) override {
    // Ignore delayed/repeating timers (e.g. RTCP) since this manual queue
    // only drains immediate posted audio frames without advancing time.
  }

  void Drain() {
    CurrentTaskQueueSetter setter(this);
    while (!tasks_.empty()) {
      auto task = std::move(tasks_.front());
      tasks_.pop_front();
      std::move(task)();
    }
  }

 private:
  std::deque<absl::AnyInvocable<void() &&>> tasks_;
  bool immediate_ = false;
};

class ManualTaskQueueFactory final : public TaskQueueFactory {
 public:
  std::unique_ptr<TaskQueueBase, TaskQueueDeleter> CreateTaskQueue(
      absl::string_view,
      Priority) const override {
    auto* q = new ManualTaskQueue();
    queues_.push_back(q);
    return std::unique_ptr<TaskQueueBase, TaskQueueDeleter>(q);
  }

  void SetImmediateAll(bool immediate) const {
    for (ManualTaskQueue* q : queues_) {
      q->SetImmediate(immediate);
    }
  }

  void DrainAll() const {
    for (ManualTaskQueue* q : queues_) {
      q->Drain();
    }
  }

  void ClearRegistry() const { queues_.clear(); }

 private:
  mutable std::vector<ManualTaskQueue*> queues_;
};

class NullTransport final : public Transport {
 public:
  bool SendRtp(std::span<const uint8_t> packet, const PacketOptions&) override {
    rtp_packets += 1;
    rtp_hash = Fnv1a64(packet, rtp_hash);
    return true;
  }
  bool SendRtcp(std::span<const uint8_t>, const PacketOptions&) override {
    return true;
  }
  uint64_t rtp_packets = 0;
  uint64_t rtp_hash = 14695981039346656037ULL;
};

class NullRtpPacketSender final : public RtpPacketSender {
 public:
  void EnqueuePackets(
      std::vector<std::unique_ptr<RtpPacketToSend>>) override {}
  void RemovePacketsForSsrc(uint32_t) override {}
};

class StubRtpTransportControllerSend final
    : public RtpTransportControllerSendInterface {
 public:
  PacketRouter* packet_router() override { return &packet_router_; }
  RtpVideoSenderInterface* CreateRtpVideoSender(
      const std::map<uint32_t, RtpState>&,
      const std::map<uint32_t, RtpPayloadState>&,
      const RtpConfig&,
      int,
      Transport*,
      const RtpSenderObservers&,
      std::unique_ptr<FecController>,
      const RtpSenderFrameEncryptionConfig&,
      scoped_refptr<FrameTransformerInterface>) override {
    return nullptr;
  }
  void DestroyRtpVideoSender(RtpVideoSenderInterface*) override {}
  void RegisterSendingRtpStream(RtpRtcpInterface&) override {}
  void DeRegisterSendingRtpStream(RtpRtcpInterface&) override {}
  NetworkStateEstimateObserver* network_state_estimate_observer() override {
    return nullptr;
  }
  RtpPacketSender* packet_sender() override { return &packet_sender_; }
  void SetAllocatedSendBitrateLimits(BitrateAllocationLimits) override {}
  void ReconfigureBandwidthEstimation(
      const BandwidthEstimationSettings&) override {}
  void SetQueueTimeLimit(int) override {}
  StreamFeedbackProvider* GetStreamFeedbackProvider() override {
    return nullptr;
  }
  void RegisterTargetTransferRateObserver(
      TargetTransferRateObserver*) override {}
  void OnNetworkRouteChanged(absl::string_view, const NetworkRoute&) override {}
  void OnNetworkAvailability(bool) override {}
  NetworkLinkRtcpObserver* GetRtcpObserver() override { return nullptr; }
  int64_t GetPacerQueuingDelayMs() const override { return 0; }
  std::optional<Timestamp> GetFirstPacketTime() const override {
    return std::nullopt;
  }
  void EnablePeriodicAlrProbing(bool) override {}
  void OnSentPacket(const SentPacketInfo&) override {}
  void OnReceivedPacket(const ReceivedPacket&) override {}
  void SetSdpBitrateParameters(const BitrateConstraints&) override {}
  void SetClientBitratePreferences(const BitrateSettings&) override {}
  void AccountForAudioPacketsInPacedSender(bool) override {}
  void EnsureStarted() override {}
  NetworkControllerInterface* GetNetworkController() override {
    return nullptr;
  }
  void SetPreferredRtcpCcAckType(RtcpFeedbackType) override {}
  std::optional<int> ReceivedCongestionControlFeedbackCount() const override {
    return std::nullopt;
  }
  flat_map<uint32_t, ReceivedCongestionControlFeedbackStats>
  GetCongestionControlFeedbackStatsPerSsrc() const override {
    return {};
  }
  std::optional<int> ReceivedTransportCcFeedbackCount() const override {
    return std::nullopt;
  }
  DataSize GetTransportOverhead() const override { return DataSize::Zero(); }

 private:
  PacketRouter packet_router_;
  NullRtpPacketSender packet_sender_;
};

// Lightweight deterministic 48 kHz encoder so the benchmark isolates
// AudioTransportImpl + ChannelSend + ACM without Opus CPU noise, while still
// digesting every single PCM sample into deterministic encoded bytes.
class HashAudioEncoder final : public AudioEncoder {
 public:
  HashAudioEncoder(int sample_rate_hz, size_t num_channels, int payload_type)
      : sample_rate_hz_(sample_rate_hz),
        num_channels_(num_channels),
        payload_type_(payload_type) {}

  int SampleRateHz() const override { return sample_rate_hz_; }
  size_t NumChannels() const override { return num_channels_; }
  size_t Num10MsFramesInNextPacket() const override { return 1; }
  size_t Max10MsFramesInAPacket() const override { return 1; }
  int GetTargetBitrate() const override { return 64000; }
  std::optional<std::pair<TimeDelta, TimeDelta>> GetFrameLengthRange()
      const override {
    return std::make_pair(TimeDelta::Millis(10), TimeDelta::Millis(10));
  }
  void Reset() override {
    frame_count_ = 0;
    pcm_hash_ = 14695981039346656037ULL;
  }

  void SetTargetEvent(uint64_t target, Event* ev) {
    target_frames_ = target;
    target_event_ = ev;
  }

  uint64_t pcm_hash() const { return pcm_hash_; }
  uint64_t frame_count() const { return frame_count_; }

 protected:
  EncodedInfo EncodeImpl(uint32_t rtp_timestamp,
                         std::span<const int16_t> audio,
                         Buffer* /*encoded*/) override {
    pcm_hash_ = Fnv1a64Int16(audio, pcm_hash_);
    ++frame_count_;
    if (target_event_ && frame_count_ == target_frames_) {
      target_event_->Set();
    }

    // Return 0 bytes so ACM exercises the full capture -> encoder_queue ->
    // Add10MsData -> EncodeImpl path without RTPSenderAudio packet alloc noise.
    EncodedInfo info;
    info.encoded_bytes = 0;
    info.encoded_timestamp = rtp_timestamp;
    info.payload_type = payload_type_;
    info.speech = true;
    info.encoder_type = CodecType::kOther;
    return info;
  }

 private:
  const int sample_rate_hz_;
  const size_t num_channels_;
  const int payload_type_;
  uint64_t frame_count_ = 0;
  uint64_t pcm_hash_ = 14695981039346656037ULL;
  uint64_t target_frames_ = 0;
  Event* target_event_ = nullptr;
};

// AudioSender backed by real voe::ChannelSendInterface, mirroring
// AudioSendStream's dispatch (calling SendPooledAudioData on R7, SendAudioData
// on R6).
class ChannelAudioSender final : public AudioSender {
 public:
  explicit ChannelAudioSender(std::unique_ptr<voe::ChannelSendInterface> ch)
      : channel_(std::move(ch)) {}

  void SendAudioData(std::unique_ptr<AudioFrame> audio_frame) override {
    channel_->ProcessAndEncodeAudio(std::move(audio_frame));
  }

#ifdef ROUND7_HAS_POOLED_AUDIO_SENDER
  bool SendPooledAudioData(PooledAudioFrame& audio_frame) override {
    return channel_->ProcessAndEncodePooledAudio(audio_frame);
  }
#endif

  voe::ChannelSendInterface* channel() { return channel_.get(); }

 private:
  std::unique_ptr<voe::ChannelSendInterface> channel_;
};

class PatternAudioMixerSource final : public AudioMixer::Source {
 public:
  PatternAudioMixerSource(int ssrc, int sample_rate_hz, size_t num_channels)
      : ssrc_(ssrc), sample_rate_hz_(sample_rate_hz), channels_(num_channels) {}

  void SetMuted(bool muted) { muted_ = muted; }

  AudioFrameInfo GetAudioFrameWithInfo(int target_sample_rate_hz,
                                       AudioFrame* audio_frame) override {
    const size_t samples = static_cast<size_t>(target_sample_rate_hz / 100);
    if (muted_) {
      audio_frame->Reset();
      audio_frame->SetSampleRateAndChannelSize(target_sample_rate_hz);
      audio_frame->num_channels_ = channels_;
      audio_frame->Mute();
      return AudioFrameInfo::kMuted;
    }
    audio_frame->ResetWithoutMuting();
    audio_frame->SetSampleRateAndChannelSize(target_sample_rate_hz);
    auto dst = audio_frame->mutable_data(samples, channels_);
    for (size_t i = 0; i < samples * channels_; ++i) {
      dst.data()[i] =
          static_cast<int16_t>(((tick_ * 37 + i * 13) & 0x3FFF) - 0x2000);
    }
    ++tick_;
    return AudioFrameInfo::kNormal;
  }

  int Ssrc() const override { return ssrc_; }
  int PreferredSampleRate() const override { return sample_rate_hz_; }

 private:
  const int ssrc_;
  const int sample_rate_hz_;
  const size_t channels_;
  bool muted_ = false;
  uint32_t tick_ = 0;
};

struct AudioVerifyDigest {
  uint64_t enc1_hash = 0;
  uint64_t enc2_hash = 0;
  uint64_t play_active_hash = 0;
  uint64_t play_muted_hash = 0;
};

struct AudioBenchResult {
  double capture_1sender_ns = 0.0;
  uint64_t capture_1sender_allocs = 0;
  uint64_t capture_1sender_bytes = 0;
  double capture_2senders_ns = 0.0;
  uint64_t capture_2senders_allocs = 0;
  uint64_t capture_2senders_bytes = 0;
  double playout_48k_stereo_ns = 0.0;
  uint64_t playout_48k_stereo_allocs = 0;
  uint64_t playout_48k_stereo_bytes = 0;
  AudioVerifyDigest digest;
};

AudioBenchResult RunAudioBench(int warmup_frames, int measured_frames) {
  AudioBenchResult res;

  // Deterministic environment with ManualTaskQueueFactory.
  ManualTaskQueueFactory tq_factory;
  ManualTaskQueue network_queue;
  ManualTaskQueue::ScopedCurrent net_setter(&network_queue);

  EnvironmentFactory env_factory;
  env_factory.Set(&tq_factory);
  Environment env = env_factory.Create();

  auto mixer = AudioMixerImpl::Create();
  PatternAudioMixerSource mixer_src(1001, 48000, 2);
  mixer->AddSource(&mixer_src);

  AudioTransportImpl transport(mixer.get(), /*audio_processing=*/nullptr,
                               /*async_audio_processing_factory=*/nullptr);

  NullTransport net_tx1;
  NullTransport net_tx2;
  StubRtpTransportControllerSend rtp_ctrl;
  CryptoOptions crypto;

  auto ch1 = voe::CreateChannelSend(
      env, &net_tx1, nullptr, nullptr, crypto, false, 5000, 0x1111,
      std::nullopt, "", nullptr, &rtp_ctrl);
  auto ch2 = voe::CreateChannelSend(
      env, &net_tx2, nullptr, nullptr, crypto, false, 5000, 0x2222,
      std::nullopt, "", nullptr, &rtp_ctrl);

  auto enc1_owned = std::make_unique<HashAudioEncoder>(48000, 2, 111);
  auto enc2_owned = std::make_unique<HashAudioEncoder>(48000, 2, 111);
  HashAudioEncoder* enc1 = enc1_owned.get();
  HashAudioEncoder* enc2 = enc2_owned.get();

  ch1->SetEncoder(111, SdpAudioFormat("opus", 48000, 2), std::move(enc1_owned));
  ch2->SetEncoder(111, SdpAudioFormat("opus", 48000, 2), std::move(enc2_owned));
  ch1->RegisterSenderCongestionControlObjects(&rtp_ctrl);
  ch2->RegisterSenderCongestionControlObjects(&rtp_ctrl);
  ch1->StartSend();
  ch2->StartSend();

  ChannelAudioSender sender1(std::move(ch1));
  ChannelAudioSender sender2(std::move(ch2));

  std::array<int16_t, 480 * 2> mic_pcm{};
  for (size_t i = 0; i < mic_pcm.size(); ++i) {
    mic_pcm[i] = static_cast<int16_t>(((i * 53 + 17) & 0x3FFF) - 0x2000);
  }
  uint32_t new_mic_level = 0;

  // --- Case A: Capture 48 kHz stereo, 1 sender ---
  transport.UpdateAudioSenders({&sender1}, 48000, 2);
  for (int i = 0; i < warmup_frames; ++i) {
    transport.RecordedDataIsAvailable(
        mic_pcm.data(), 480, 4, 2, 48000, 20, 0, 0, false, new_mic_level,
        static_cast<int64_t>(i) * 10'000'000LL);
    tq_factory.DrainAll();
  }
  enc1->Reset();
  ResetAllocs();
  g_track_allocs.store(true, std::memory_order_relaxed);
  int64_t t0 = ThreadTimeNs();
  for (int i = 0; i < measured_frames; ++i) {
    mic_pcm[0] = static_cast<int16_t>(i);
    transport.RecordedDataIsAvailable(
        mic_pcm.data(), 480, 4, 2, 48000, 20, 0, 0, false, new_mic_level,
        static_cast<int64_t>(warmup_frames + i) * 10'000'000LL);
    tq_factory.DrainAll();
  }
  int64_t t1 = ThreadTimeNs();
  g_track_allocs.store(false, std::memory_order_relaxed);
  res.capture_1sender_ns =
      static_cast<double>(t1 - t0) / static_cast<double>(measured_frames);
  res.capture_1sender_allocs = g_alloc_count.load(std::memory_order_relaxed);
  res.capture_1sender_bytes = g_alloc_bytes.load(std::memory_order_relaxed);
  res.digest.enc1_hash = enc1->pcm_hash();
  RTC_CHECK_EQ(enc1->frame_count(), static_cast<uint64_t>(measured_frames));

  // --- Case B: Capture 48 kHz stereo, 2 senders ---
  transport.UpdateAudioSenders({&sender1, &sender2}, 48000, 2);
  for (int i = 0; i < warmup_frames; ++i) {
    transport.RecordedDataIsAvailable(
        mic_pcm.data(), 480, 4, 2, 48000, 20, 0, 0, false, new_mic_level,
        static_cast<int64_t>(100000 + i) * 10'000'000LL);
    tq_factory.DrainAll();
  }
  enc1->Reset();
  enc2->Reset();
  ResetAllocs();
  g_track_allocs.store(true, std::memory_order_relaxed);
  t0 = ThreadTimeNs();
  for (int i = 0; i < measured_frames; ++i) {
    mic_pcm[1] = static_cast<int16_t>(i * 3);
    transport.RecordedDataIsAvailable(
        mic_pcm.data(), 480, 4, 2, 48000, 20, 0, 0, false, new_mic_level,
        static_cast<int64_t>(200000 + i) * 10'000'000LL);
    tq_factory.DrainAll();
  }
  t1 = ThreadTimeNs();
  g_track_allocs.store(false, std::memory_order_relaxed);
  res.capture_2senders_ns =
      static_cast<double>(t1 - t0) / static_cast<double>(measured_frames);
  res.capture_2senders_allocs = g_alloc_count.load(std::memory_order_relaxed);
  res.capture_2senders_bytes = g_alloc_bytes.load(std::memory_order_relaxed);
  res.digest.enc2_hash = enc1->pcm_hash() ^ (enc2->pcm_hash() * 1315423911ULL);
  RTC_CHECK_EQ(enc1->pcm_hash(), enc2->pcm_hash());

  // --- Case C: Playout NeedMorePlayData 48 kHz stereo (active + muted) ---
  std::array<int16_t, 480 * 2> play_pcm{};
  size_t n_out = 0;
  int64_t elapsed_ms = 0;
  int64_t ntp_ms = 0;

  mixer_src.SetMuted(false);
  for (int i = 0; i < warmup_frames; ++i) {
    transport.NeedMorePlayData(480, 4, 2, 48000, play_pcm.data(), n_out,
                               &elapsed_ms, &ntp_ms);
  }
  uint64_t active_hash = 14695981039346656037ULL;
  uint64_t muted_hash = 14695981039346656037ULL;
  ResetAllocs();
  g_track_allocs.store(true, std::memory_order_relaxed);
  t0 = ThreadTimeNs();
  for (int i = 0; i < measured_frames; ++i) {
    const bool muted = ((i & 3) == 3);
    mixer_src.SetMuted(muted);
    transport.NeedMorePlayData(480, 4, 2, 48000, play_pcm.data(), n_out,
                               &elapsed_ms, &ntp_ms);
    if (muted) {
      muted_hash = Fnv1a64Int16(play_pcm, muted_hash);
    } else {
      active_hash = Fnv1a64Int16(play_pcm, active_hash);
    }
  }
  t1 = ThreadTimeNs();
  g_track_allocs.store(false, std::memory_order_relaxed);
  res.playout_48k_stereo_ns =
      static_cast<double>(t1 - t0) / static_cast<double>(measured_frames);
  res.playout_48k_stereo_allocs = g_alloc_count.load(std::memory_order_relaxed);
  res.playout_48k_stereo_bytes = g_alloc_bytes.load(std::memory_order_relaxed);
  res.digest.play_active_hash = active_hash;
  res.digest.play_muted_hash = muted_hash;

  // Clean shutdown of channels before queues are destroyed.
  // Enable inline execution so ChannelSend::StopSend and ~ChannelSend
  // synchronous Event::Wait flushes complete immediately on this thread.
  tq_factory.DrainAll();
  tq_factory.SetImmediateAll(true);
  transport.UpdateAudioSenders({}, 48000, 2);
  sender1.channel()->StopSend();
  sender2.channel()->StopSend();
  sender1.channel()->ResetSenderCongestionControlObjects();
  sender2.channel()->ResetSenderCongestionControlObjects();
  tq_factory.ClearRegistry();
  return res;
}

// Verify real multi-threaded capture -> encoder_queue recycling & teardown.
void VerifyAudioMultithreaded() {
  ManualTaskQueue network_queue;
  ManualTaskQueue::ScopedCurrent net_setter(&network_queue);

  Environment env = EnvironmentFactory().Create();
  auto mixer = AudioMixerImpl::Create();
  AudioTransportImpl transport(mixer.get(), nullptr, nullptr);

  NullTransport net_tx;
  StubRtpTransportControllerSend rtp_ctrl;
  CryptoOptions crypto;
  auto ch = voe::CreateChannelSend(env, &net_tx, nullptr, nullptr, crypto,
                                   false, 5000, 0x3333, std::nullopt, "",
                                   nullptr, &rtp_ctrl);
  auto enc_owned = std::make_unique<HashAudioEncoder>(48000, 1, 111);
  HashAudioEncoder* enc = enc_owned.get();
  ch->SetEncoder(111, SdpAudioFormat("opus", 48000, 1), std::move(enc_owned));
  ch->RegisterSenderCongestionControlObjects(&rtp_ctrl);
  ch->StartSend();

  ChannelAudioSender sender(std::move(ch));
  transport.UpdateAudioSenders({&sender}, 48000, 1);

  std::array<int16_t, 480> mono_pcm{};
  for (size_t i = 0; i < mono_pcm.size(); ++i) {
    mono_pcm[i] = static_cast<int16_t>(i * 11 - 2400);
  }
  uint32_t new_mic_level = 0;
  constexpr int kFrames = 200;
  Event all_encoded;
  enc->SetTargetEvent(kFrames, &all_encoded);
  for (int i = 0; i < kFrames; ++i) {
    transport.RecordedDataIsAvailable(
        mono_pcm.data(), 480, 2, 1, 48000, 10, 0, 0, false, new_mic_level,
        static_cast<int64_t>(i) * 10'000'000LL);
  }

  RTC_CHECK(all_encoded.Wait(TimeDelta::Seconds(5)));
  RTC_CHECK_EQ(enc->frame_count(), static_cast<uint64_t>(kFrames));
  transport.UpdateAudioSenders({}, 48000, 1);
  sender.channel()->StopSend();
  sender.channel()->ResetSenderCongestionControlObjects();
}

// ============================================================================
// Part 3: AsyncUDPSocket + PhysicalSocketServer burst receive bench & verify
// ============================================================================

struct UdpBurstMetrics {
  double ns_per_pkt = 0.0;
  uint64_t wait_calls = 0;
  uint64_t allocs = 0;
  uint64_t alloc_bytes = 0;
  uint64_t payload_hash = 0;
  uint64_t timestamps_present = 0;
  uint64_t ect1_seen = 0;
};

UdpBurstMetrics RunUdpBurst(int burst_size,
                            int num_bursts,
                            int warmup_bursts,
                            size_t payload_bytes,
                            bool test_ecn) {
  Environment env = EnvironmentFactory().Create();
  PhysicalSocketServer pss;

  SocketAddress bind_addr("127.0.0.1", 0);
  auto rx = AsyncUDPSocket::Create(env, bind_addr, pss);
  auto tx = AsyncUDPSocket::Create(env, bind_addr, pss);
  RTC_CHECK(rx != nullptr && tx != nullptr);

  // Give the loopback receive buffer generous room for 32-pkt bursts.
  rx->SetOption(Socket::OPT_RCVBUF, 2 * 1024 * 1024);
  tx->SetOption(Socket::OPT_SNDBUF, 2 * 1024 * 1024);
  if (test_ecn) {
    rx->SetOption(Socket::OPT_RECV_ECN, 1);
  }

  const SocketAddress rx_addr = rx->GetLocalAddress();
  const SocketAddress tx_addr = tx->GetLocalAddress();

  uint64_t received = 0;
  uint64_t payload_hash = 14695981039346656037ULL;
  uint64_t timestamps_present = 0;
  uint64_t ect1_seen = 0;
  bool record_hash = false;

  rx->RegisterReceivedPacketCallback(
      [&](AsyncPacketSocket*, const ReceivedIpPacket& pkt) {
        RTC_CHECK(pkt.source_address() == tx_addr);
        RTC_CHECK_EQ(pkt.payload().size(), payload_bytes);
        if (record_hash) {
          payload_hash = Fnv1a64(pkt.payload(), payload_hash);
          if (pkt.arrival_time().has_value()) {
            ++timestamps_present;
          }
          if (pkt.ecn() == EcnMarking::kEct1) {
            ++ect1_seen;
          }
        }
        ++received;
      });

  std::vector<uint8_t> pkt_buf(payload_bytes);
  for (size_t i = 0; i < payload_bytes; ++i) {
    pkt_buf[i] = static_cast<uint8_t>((i * 73 + 19) & 0xFF);
  }
  AsyncSocketPacketOptions opts;
  opts.ect_1 = test_ecn;

  auto run_bursts = [&](int count, uint64_t* wait_calls_out,
                        int64_t* rx_cpu_ns_out) {
    uint64_t waits = 0;
    int64_t rx_ns = 0;
    for (int b = 0; b < count; ++b) {
      for (int p = 0; p < burst_size; ++p) {
        const uint32_t seq = static_cast<uint32_t>(b * burst_size + p);
        std::memcpy(pkt_buf.data(), &seq, sizeof(seq));
        int sent = tx->SendTo(pkt_buf.data(), pkt_buf.size(), rx_addr, opts);
        RTC_CHECK_EQ(sent, static_cast<int>(pkt_buf.size()));
      }
      const uint64_t target = received + static_cast<uint64_t>(burst_size);
      const int64_t t0 = ThreadTimeNs();
      while (received < target) {
        ++waits;
        const uint64_t before = received;
        RTC_CHECK(pss.Wait(TimeDelta::Zero(), /*process_io=*/true));
        if (received == before) {
          RTC_CHECK(pss.Wait(TimeDelta::Millis(1), /*process_io=*/true));
        }
      }
      rx_ns += ThreadTimeNs() - t0;
    }
    *wait_calls_out = waits;
    *rx_cpu_ns_out = rx_ns;
  };

  uint64_t dummy_waits = 0;
  int64_t dummy_ns = 0;
  run_bursts(warmup_bursts, &dummy_waits, &dummy_ns);

  record_hash = true;
  uint64_t measured_waits = 0;
  int64_t measured_ns = 0;
  ResetAllocs();
  g_track_allocs.store(true, std::memory_order_relaxed);
  run_bursts(num_bursts, &measured_waits, &measured_ns);
  g_track_allocs.store(false, std::memory_order_relaxed);

  UdpBurstMetrics m;
  const uint64_t total_pkts =
      static_cast<uint64_t>(burst_size) * static_cast<uint64_t>(num_bursts);
  m.ns_per_pkt =
      static_cast<double>(measured_ns) / static_cast<double>(total_pkts);
  m.wait_calls = measured_waits;
  m.allocs = g_alloc_count.load(std::memory_order_relaxed);
  m.alloc_bytes = g_alloc_bytes.load(std::memory_order_relaxed);
  m.payload_hash = payload_hash;
  m.timestamps_present = timestamps_present;
  m.ect1_seen = ect1_seen;
  return m;
}

void RunVerify() {
  Environment env = EnvironmentFactory().Create();
#ifdef ROUND7_TEST_AV1_QP_PARSER
  VerifyAv1QpParser(env, /*verbose=*/false);
#endif
  AudioBenchResult audio = RunAudioBench(/*warmup_frames=*/10,
                                         /*measured_frames=*/200);
  VerifyAudioMultithreaded();

  UdpBurstMetrics u1 = RunUdpBurst(1, 100, 10, 1200, /*test_ecn=*/false);
  UdpBurstMetrics u16 = RunUdpBurst(16, 40, 5, 1200, /*test_ecn=*/false);
  UdpBurstMetrics u32 = RunUdpBurst(32, 20, 5, 1200, /*test_ecn=*/false);
  UdpBurstMetrics u_jumbo = RunUdpBurst(4, 10, 2, 8192, /*test_ecn=*/false);
  UdpBurstMetrics u_ecn = RunUdpBurst(8, 10, 2, 512, /*test_ecn=*/true);

  RTC_CHECK_EQ(u1.timestamps_present, 100u);
  RTC_CHECK_EQ(u16.timestamps_present, 640u);
  RTC_CHECK_EQ(u32.timestamps_present, 640u);
  RTC_CHECK_EQ(u_jumbo.timestamps_present, 40u);
  RTC_CHECK_EQ(u_ecn.timestamps_present, 80u);
  RTC_CHECK_EQ(u_ecn.ect1_seen, 80u);

  std::printf("audio_enc1_hash=%016llx\n",
              static_cast<unsigned long long>(audio.digest.enc1_hash));
  std::printf("audio_enc2_hash=%016llx\n",
              static_cast<unsigned long long>(audio.digest.enc2_hash));
  std::printf("audio_play_active_hash=%016llx\n",
              static_cast<unsigned long long>(audio.digest.play_active_hash));
  std::printf("audio_play_muted_hash=%016llx\n",
              static_cast<unsigned long long>(audio.digest.play_muted_hash));
  std::printf("udp_b1_hash=%016llx\n",
              static_cast<unsigned long long>(u1.payload_hash));
  std::printf("udp_b16_hash=%016llx\n",
              static_cast<unsigned long long>(u16.payload_hash));
  std::printf("udp_b32_hash=%016llx\n",
              static_cast<unsigned long long>(u32.payload_hash));
  std::printf("udp_jumbo_hash=%016llx\n",
              static_cast<unsigned long long>(u_jumbo.payload_hash));
  std::printf("udp_ecn_hash=%016llx ect1=%llu\n",
              static_cast<unsigned long long>(u_ecn.payload_hash),
              static_cast<unsigned long long>(u_ecn.ect1_seen));
}

void RunBench() {
  Environment env = EnvironmentFactory().Create();
#ifdef ROUND7_TEST_AV1_QP_PARSER
  VerifyAv1QpParser(env, /*verbose=*/true);
#endif
  AudioBenchResult audio = RunAudioBench(/*warmup_frames=*/200,
                                         /*measured_frames=*/5000);
  std::printf(
      "audio_capture_1sender   ns_per_frame=%.1f allocs=%llu bytes=%llu\n",
      audio.capture_1sender_ns,
      static_cast<unsigned long long>(audio.capture_1sender_allocs),
      static_cast<unsigned long long>(audio.capture_1sender_bytes));
  std::printf(
      "audio_capture_2senders  ns_per_frame=%.1f allocs=%llu bytes=%llu\n",
      audio.capture_2senders_ns,
      static_cast<unsigned long long>(audio.capture_2senders_allocs),
      static_cast<unsigned long long>(audio.capture_2senders_bytes));
  std::printf(
      "audio_playout_48k_st    ns_per_frame=%.1f allocs=%llu bytes=%llu\n",
      audio.playout_48k_stereo_ns,
      static_cast<unsigned long long>(audio.playout_48k_stereo_allocs),
      static_cast<unsigned long long>(audio.playout_48k_stereo_bytes));

  UdpBurstMetrics u1 = RunUdpBurst(1, 2000, 200, 1200, /*test_ecn=*/false);
  UdpBurstMetrics u16 = RunUdpBurst(16, 400, 40, 1200, /*test_ecn=*/false);
  UdpBurstMetrics u32 = RunUdpBurst(32, 300, 30, 1200, /*test_ecn=*/false);
  std::printf(
      "udp_burst_1             ns_per_pkt=%.1f waits=%llu allocs=%llu bytes=%llu\n",
      u1.ns_per_pkt, static_cast<unsigned long long>(u1.wait_calls),
      static_cast<unsigned long long>(u1.allocs),
      static_cast<unsigned long long>(u1.alloc_bytes));
  std::printf(
      "udp_burst_16            ns_per_pkt=%.1f waits=%llu allocs=%llu bytes=%llu\n",
      u16.ns_per_pkt, static_cast<unsigned long long>(u16.wait_calls),
      static_cast<unsigned long long>(u16.allocs),
      static_cast<unsigned long long>(u16.alloc_bytes));
  std::printf(
      "udp_burst_32            ns_per_pkt=%.1f waits=%llu allocs=%llu bytes=%llu\n",
      u32.ns_per_pkt, static_cast<unsigned long long>(u32.wait_calls),
      static_cast<unsigned long long>(u32.allocs),
      static_cast<unsigned long long>(u32.alloc_bytes));
}

}  // namespace
}  // namespace webrtc

int main(int argc, char** argv) {
  if (argc > 1 && std::string_view(argv[1]) == "--verify") {
    webrtc::RunVerify();
    return 0;
  }
  webrtc::RunBench();
  return 0;
}
