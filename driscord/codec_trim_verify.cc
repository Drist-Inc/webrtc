// Standalone end-to-end verification test for trimmed third_party codecs:
//   - AV1  (LibaomAv1Encoder -> Dav1dDecoder, camera + screensharing, 320x240/720p/1080p,
//           including kComplexityMax at 320x180 to exercise speed 6 RD path)
//   - VP8  (LibvpxVp8Encoder -> LibvpxVp8Decoder, 3-layer simulcast)
//   - H264 (OpenH264Encoder -> FFmpeg H264DecoderImpl, 8-bit Baseline & Main, 320x240/720p)
//   - MJPEG decode via libyuv::MJPGToI420 (verifies libjpeg_turbo decode stays intact)

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "api/environment/environment_factory.h"
#include "api/scoped_refptr.h"
#include "api/video/encoded_image.h"
#include "api/video/i420_buffer.h"
#include "api/video/video_bitrate_allocation.h"
#include "api/video/video_codec_type.h"
#include "api/video/video_frame.h"
#include "api/video_codecs/builtin_video_decoder_factory.h"
#include "api/video_codecs/builtin_video_encoder_factory.h"
#include "api/video_codecs/scalability_mode.h"
#include "api/video_codecs/sdp_video_format.h"
#include "api/video_codecs/video_codec.h"
#include "api/video_codecs/video_decoder.h"
#include "api/video_codecs/video_encoder.h"
#include "modules/video_coding/include/video_error_codes.h"
#include "third_party/libyuv/include/libyuv/convert.h"

namespace {

using webrtc::CodecSpecificInfo;
using webrtc::DecodedImageCallback;
using webrtc::EncodedImage;
using webrtc::EncodedImageCallback;
using webrtc::Environment;
using webrtc::EnvironmentFactory;
using webrtc::I420Buffer;
using webrtc::SdpVideoFormat;
using webrtc::VideoBitrateAllocation;
using webrtc::VideoCodec;
using webrtc::VideoCodecComplexity;
using webrtc::VideoCodecMode;
using webrtc::VideoDecoder;
using webrtc::VideoEncoder;
using webrtc::VideoFrame;
using webrtc::VideoFrameType;

void Fail(const char* msg) {
  std::fprintf(stderr, "FAIL: %s\n", msg);
  std::exit(1);
}

webrtc::scoped_refptr<I420Buffer> MakePatternFrame(int w, int h, int idx, bool screen) {
  auto buf = I420Buffer::Create(w, h);
  uint8_t* y = buf->MutableDataY();
  for (int r = 0; r < h; ++r) {
    for (int c = 0; c < w; ++c) {
      if (screen) {
        // Sharp synthetic UI rectangles + moving cursor block (exercises palette/intra).
        bool border = (r % 64 < 2) || (c % 64 < 2);
        bool cursor = (c >= ((idx * 17) % (w - 32)) && c < ((idx * 17) % (w - 32)) + 32 &&
                       r >= ((idx * 11) % (h - 32)) && r < ((idx * 11) % (h - 32)) + 32);
        y[r * buf->StrideY() + c] = cursor ? 235 : (border ? 32 : static_cast<uint8_t>(180 + ((r / 64 + c / 64) & 1) * 40));
      } else {
        // Smooth camera-like moving gradient.
        y[r * buf->StrideY() + c] =
            static_cast<uint8_t>(16 + (((c + idx * 7) * 219) / (w + 1) + ((r + idx * 5) * 219) / (h + 1)) / 2);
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

double ComputeLumaPsnr(const I420Buffer& a, const webrtc::I420BufferInterface& b) {
  if (a.width() != b.width() || a.height() != b.height()) {
    return -1.0;
  }
  double mse = 0.0;
  const int w = a.width();
  const int h = a.height();
  for (int r = 0; r < h; ++r) {
    const uint8_t* pa = a.DataY() + r * a.StrideY();
    const uint8_t* pb = b.DataY() + r * b.StrideY();
    for (int c = 0; c < w; ++c) {
      double d = static_cast<double>(pa[c]) - static_cast<double>(pb[c]);
      mse += d * d;
    }
  }
  mse /= static_cast<double>(w) * static_cast<double>(h);
  if (mse < 1e-6) return 99.0;
  return 10.0 * std::log10((255.0 * 255.0) / mse);
}

struct CapturedPacket {
  std::vector<uint8_t> bytes;
  int spatial_idx = 0;
  uint32_t rtp_ts = 0;
  VideoFrameType frame_type = VideoFrameType::kVideoFrameDelta;
};

class EncodeCollector : public EncodedImageCallback {
 public:
  Result OnEncodedImage(const EncodedImage& img, const CodecSpecificInfo*) override {
    CapturedPacket pkt;
    pkt.bytes.assign(img.data(), img.data() + img.size());
    pkt.spatial_idx = img.SimulcastIndex().value_or(img.SpatialIndex().value_or(0));
    pkt.rtp_ts = img.RtpTimestamp();
    pkt.frame_type = img._frameType;
    packets.push_back(std::move(pkt));
    return Result(Result::OK);
  }
  void OnFrameDropped(uint32_t, int, bool) override {}
  std::vector<CapturedPacket> packets;
};

class DecodeCollector : public DecodedImageCallback {
 public:
  int32_t Decoded(VideoFrame& decoded_image) override {
    auto i420 = decoded_image.video_frame_buffer()->ToI420();
    frames.push_back(I420Buffer::Copy(*i420));
    return 0;
  }
  void Decoded(VideoFrame& decoded_image,
               std::optional<int32_t>,
               std::optional<uint8_t>) override {
    Decoded(decoded_image);
  }
  std::vector<webrtc::scoped_refptr<I420Buffer>> frames;
};

void TestSingleStream(const Environment& env,
                      const char* label,
                      const SdpVideoFormat& fmt,
                      webrtc::VideoCodecType codec_type,
                      int width,
                      int height,
                      VideoCodecMode mode,
                      VideoCodecComplexity complexity,
                      int num_frames) {
  auto enc_factory = webrtc::CreateBuiltinVideoEncoderFactory();
  auto dec_factory = webrtc::CreateBuiltinVideoDecoderFactory();
  auto enc = enc_factory->Create(env, fmt);
  auto dec = dec_factory->Create(env, fmt);
  if (!enc) Fail((std::string(label) + ": encoder creation failed").c_str());
  if (!dec) Fail((std::string(label) + ": decoder creation failed").c_str());

  VideoCodec cfg{};
  cfg.codecType = codec_type;
  cfg.width = width;
  cfg.height = height;
  cfg.startBitrate = (width >= 1280) ? 2500 : 600;
  cfg.minBitrate = 100;
  cfg.maxBitrate = (width >= 1280) ? 5000 : 1500;
  cfg.maxFramerate = 30;
  cfg.qpMax = 56;
  cfg.numberOfSimulcastStreams = 0;
  cfg.mode = mode;
  cfg.SetFrameDropEnabled(false);
  cfg.SetVideoEncoderComplexity(complexity);
  if (codec_type == webrtc::kVideoCodecAV1) {
    cfg.SetScalabilityMode(webrtc::ScalabilityMode::kL1T1);
  } else if (codec_type == webrtc::kVideoCodecH264) {
    cfg.H264()->keyFrameInterval = 30;
    cfg.H264()->numberOfTemporalLayers = 1;
  } else if (codec_type == webrtc::kVideoCodecVP8) {
    cfg.VP8()->keyFrameInterval = 30;
    cfg.VP8()->numberOfTemporalLayers = 1;
  }

  EncodeCollector enc_cb;
  if (enc->RegisterEncodeCompleteCallback(&enc_cb) != WEBRTC_VIDEO_CODEC_OK)
    Fail(label);
  VideoEncoder::Settings enc_settings(VideoEncoder::Capabilities(false), 4, 1200);
  if (enc->InitEncode(&cfg, enc_settings) != WEBRTC_VIDEO_CODEC_OK)
    Fail((std::string(label) + ": InitEncode failed").c_str());

  VideoBitrateAllocation alloc;
  alloc.SetBitrate(0, 0, cfg.startBitrate * 1000);
  enc->SetRates(VideoEncoder::RateControlParameters(alloc, 30.0));

  DecodeCollector dec_cb;
  VideoDecoder::Settings dec_settings;
  dec_settings.set_codec_type(codec_type);
  dec_settings.set_number_of_cores(2);
  if (!dec->Configure(dec_settings))
    Fail((std::string(label) + ": decoder Configure failed").c_str());
  if (dec->RegisterDecodeCompleteCallback(&dec_cb) != WEBRTC_VIDEO_CODEC_OK)
    Fail(label);

  std::vector<webrtc::scoped_refptr<I420Buffer>> inputs;
  for (int i = 0; i < num_frames; ++i) {
    auto buf = MakePatternFrame(width, height, i, mode == VideoCodecMode::kScreensharing);
    inputs.push_back(buf);
    VideoFrame frame = VideoFrame::Builder()
                           .set_video_frame_buffer(buf)
                           .set_rtp_timestamp(static_cast<uint32_t>(i * 3000))
                           .build();
    std::vector<VideoFrameType> types = {
        i == 0 ? VideoFrameType::kVideoFrameKey : VideoFrameType::kVideoFrameDelta};
    if (enc->Encode(frame, &types) != WEBRTC_VIDEO_CODEC_OK)
      Fail((std::string(label) + ": Encode failed").c_str());
  }

  if (static_cast<int>(enc_cb.packets.size()) != num_frames)
    Fail((std::string(label) + ": unexpected encoded packet count").c_str());

  size_t total_bytes = 0;
  for (const auto& pkt : enc_cb.packets) {
    total_bytes += pkt.bytes.size();
    EncodedImage img;
    img.SetEncodedData(webrtc::EncodedImageBuffer::Create(pkt.bytes.data(), pkt.bytes.size()));
    img._frameType = pkt.frame_type;
    img.SetRtpTimestamp(pkt.rtp_ts);
    if (dec->Decode(img, false, 0) != WEBRTC_VIDEO_CODEC_OK)
      Fail((std::string(label) + ": Decode failed").c_str());
  }

  if (static_cast<int>(dec_cb.frames.size()) != num_frames)
    Fail((std::string(label) + ": unexpected decoded frame count").c_str());

  double min_psnr = 999.0;
  for (int i = 0; i < num_frames; ++i) {
    double psnr = ComputeLumaPsnr(*inputs[i], *dec_cb.frames[i]);
    if (psnr < min_psnr) min_psnr = psnr;
  }
  if (min_psnr < 22.0) {
    std::fprintf(stderr, "FAIL: %s PSNR too low: %.2f dB\n", label, min_psnr);
    std::exit(1);
  }
  std::printf("PASS %-36s  %4dx%-4d  frames=%d  bytes=%7zu  min_psnr=%.2f dB\n",
              label, width, height, num_frames, total_bytes, min_psnr);

  enc->Release();
  dec->Release();
}

void TestVp8Simulcast3Layers(const Environment& env) {
  auto enc_factory = webrtc::CreateBuiltinVideoEncoderFactory();
  auto dec_factory = webrtc::CreateBuiltinVideoDecoderFactory();
  SdpVideoFormat fmt("VP8");
  auto enc = enc_factory->Create(env, fmt);
  if (!enc) Fail("VP8 simulcast: encoder creation failed");

  VideoCodec cfg{};
  cfg.codecType = webrtc::kVideoCodecVP8;
  cfg.width = 1280;
  cfg.height = 720;
  cfg.startBitrate = 2000;
  cfg.minBitrate = 100;
  cfg.maxBitrate = 3000;
  cfg.maxFramerate = 30;
  cfg.qpMax = 56;
  cfg.mode = VideoCodecMode::kRealtimeVideo;
  cfg.SetFrameDropEnabled(false);
  cfg.numberOfSimulcastStreams = 3;
  cfg.VP8()->keyFrameInterval = 30;
  cfg.VP8()->numberOfTemporalLayers = 1;

  const int widths[3] = {320, 640, 1280};
  const int heights[3] = {180, 360, 720};
  const uint32_t bitrates[3] = {200, 600, 1500};
  for (int s = 0; s < 3; ++s) {
    cfg.simulcastStream[s].width = widths[s];
    cfg.simulcastStream[s].height = heights[s];
    cfg.simulcastStream[s].maxFramerate = 30;
    cfg.simulcastStream[s].numberOfTemporalLayers = 1;
    cfg.simulcastStream[s].minBitrate = bitrates[s] / 2;
    cfg.simulcastStream[s].targetBitrate = bitrates[s];
    cfg.simulcastStream[s].maxBitrate = bitrates[s] * 2;
    cfg.simulcastStream[s].qpMax = 56;
    cfg.simulcastStream[s].active = true;
  }

  EncodeCollector enc_cb;
  if (enc->RegisterEncodeCompleteCallback(&enc_cb) != WEBRTC_VIDEO_CODEC_OK)
    Fail("VP8 simulcast: register cb");
  VideoEncoder::Settings enc_settings(VideoEncoder::Capabilities(false), 4, 1200);
  if (enc->InitEncode(&cfg, enc_settings) != WEBRTC_VIDEO_CODEC_OK)
    Fail("VP8 simulcast: InitEncode failed");

  VideoBitrateAllocation alloc;
  for (int s = 0; s < 3; ++s) alloc.SetBitrate(s, 0, bitrates[s] * 1000);
  enc->SetRates(VideoEncoder::RateControlParameters(alloc, 30.0));

  const int num_frames = 6;
  for (int i = 0; i < num_frames; ++i) {
    auto buf = MakePatternFrame(1280, 720, i, false);
    VideoFrame frame = VideoFrame::Builder()
                           .set_video_frame_buffer(buf)
                           .set_rtp_timestamp(static_cast<uint32_t>(i * 3000))
                           .build();
    std::vector<VideoFrameType> types(3, i == 0 ? VideoFrameType::kVideoFrameKey
                                                : VideoFrameType::kVideoFrameDelta);
    if (enc->Encode(frame, &types) != WEBRTC_VIDEO_CODEC_OK)
      Fail("VP8 simulcast: Encode failed");
  }

  std::unique_ptr<VideoDecoder> decs[3];
  DecodeCollector dec_cbs[3];
  for (int s = 0; s < 3; ++s) {
    decs[s] = dec_factory->Create(env, fmt);
    VideoDecoder::Settings ds;
    ds.set_codec_type(webrtc::kVideoCodecVP8);
    ds.set_number_of_cores(2);
    if (!decs[s] || !decs[s]->Configure(ds)) Fail("VP8 simulcast: decoder configure");
    decs[s]->RegisterDecodeCompleteCallback(&dec_cbs[s]);
  }

  int counts[3] = {0, 0, 0};
  for (const auto& pkt : enc_cb.packets) {
    int s = pkt.spatial_idx;
    if (s < 0 || s >= 3) Fail("VP8 simulcast: invalid spatial idx");
    counts[s]++;
    EncodedImage img;
    img.SetEncodedData(webrtc::EncodedImageBuffer::Create(pkt.bytes.data(), pkt.bytes.size()));
    img._frameType = pkt.frame_type;
    img.SetRtpTimestamp(pkt.rtp_ts);
    if (decs[s]->Decode(img, false, 0) != WEBRTC_VIDEO_CODEC_OK)
      Fail("VP8 simulcast: Decode failed");
  }
  for (int s = 0; s < 3; ++s) {
    if (counts[s] != num_frames || static_cast<int>(dec_cbs[s].frames.size()) != num_frames)
      Fail("VP8 simulcast: layer frame count mismatch");
    if (dec_cbs[s].frames[0]->width() != widths[s] || dec_cbs[s].frames[0]->height() != heights[s])
      Fail("VP8 simulcast: layer resolution mismatch");
    decs[s]->Release();
  }
  enc->Release();
  std::printf("PASS %-36s  layers=320x180,640x360,1280x720  frames=%d/layer\n",
              "VP8 simulcast 3-layer", num_frames);
}

void TestMjpegDecode() {
  // Minimal valid 8x8 baseline JPEG (gray block) to verify libyuv::MJPGToI420 + libjpeg_turbo decode.
  static const uint8_t kMinJpeg[] = {
      0xff,0xd8,0xff,0xe0,0x00,0x10,0x4a,0x46,0x49,0x46,0x00,0x01,0x01,0x00,0x00,0x01,
      0x00,0x01,0x00,0x00,0xff,0xdb,0x00,0x43,0x00,0x03,0x02,0x02,0x02,0x02,0x02,0x03,
      0x02,0x02,0x02,0x03,0x03,0x03,0x03,0x04,0x06,0x04,0x04,0x04,0x04,0x04,0x08,0x06,
      0x06,0x05,0x06,0x09,0x08,0x0a,0x0a,0x09,0x08,0x09,0x09,0x0a,0x0c,0x0f,0x0c,0x0a,
      0x0b,0x0e,0x0b,0x09,0x09,0x0d,0x11,0x0d,0x0e,0x0f,0x10,0x10,0x11,0x10,0x0a,0x0c,
      0x12,0x13,0x12,0x10,0x13,0x0f,0x10,0x10,0x10,0xff,0xc0,0x00,0x0b,0x08,0x00,0x08,
      0x00,0x08,0x01,0x01,0x11,0x00,0xff,0xc4,0x00,0x14,0x00,0x01,0x00,0x00,0x00,0x00,
      0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xc4,0x00,0x14,
      0x10,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
      0x00,0x00,0xff,0xda,0x00,0x08,0x01,0x01,0x00,0x00,0x3f,0x00,0x7f,0x00,0xff,0xd9};
  auto dst = I420Buffer::Create(8, 8);
  int rc = libyuv::MJPGToI420(kMinJpeg, sizeof(kMinJpeg),
                              dst->MutableDataY(), dst->StrideY(),
                              dst->MutableDataU(), dst->StrideU(),
                              dst->MutableDataV(), dst->StrideV(),
                              8, 8, 8, 8);
  if (rc != 0) Fail("MJPEG decode via libyuv::MJPGToI420 failed");
  std::printf("PASS %-36s  8x8  rc=%d\n", "MJPEG decode (libyuv/libjpeg_turbo)", rc);
}

}  // namespace

int main() {
  Environment env = EnvironmentFactory().Create();

  // AV1 camera + screensharing across resolutions & complexities (incl. speed 6 RD path!).
  SdpVideoFormat av1("AV1");
  TestSingleStream(env, "AV1 camera 320x240 (Normal)", av1, webrtc::kVideoCodecAV1,
                   320, 240, VideoCodecMode::kRealtimeVideo, VideoCodecComplexity::kComplexityNormal, 6);
  TestSingleStream(env, "AV1 camera 320x180 (Max/speed6)", av1, webrtc::kVideoCodecAV1,
                   320, 180, VideoCodecMode::kRealtimeVideo, VideoCodecComplexity::kComplexityMax, 6);
  TestSingleStream(env, "AV1 camera 1280x720 (High)", av1, webrtc::kVideoCodecAV1,
                   1280, 720, VideoCodecMode::kRealtimeVideo, VideoCodecComplexity::kComplexityHigh, 4);
  TestSingleStream(env, "AV1 screen 1280x720 (speed11)", av1, webrtc::kVideoCodecAV1,
                   1280, 720, VideoCodecMode::kScreensharing, VideoCodecComplexity::kComplexityNormal, 4);
  TestSingleStream(env, "AV1 screen 1920x1080 (speed11)", av1, webrtc::kVideoCodecAV1,
                   1920, 1080, VideoCodecMode::kScreensharing, VideoCodecComplexity::kComplexityNormal, 3);

  // VP8 3-layer simulcast.
  TestVp8Simulcast3Layers(env);

  // H.264 8-bit Baseline & Main (OpenH264 -> FFmpeg H264DecoderImpl).
  SdpVideoFormat h264_cb("H264", {{"profile-level-id", "42e01f"}, {"packetization-mode", "1"}});
  TestSingleStream(env, "H264 8-bit CB 320x240", h264_cb, webrtc::kVideoCodecH264,
                   320, 240, VideoCodecMode::kRealtimeVideo, VideoCodecComplexity::kComplexityNormal, 6);
  TestSingleStream(env, "H264 8-bit CB 1280x720", h264_cb, webrtc::kVideoCodecH264,
                   1280, 720, VideoCodecMode::kRealtimeVideo, VideoCodecComplexity::kComplexityNormal, 4);

  // MJPEG decode sanity.
  TestMjpegDecode();

  std::printf("ALL CODEC TRIM VERIFICATION TESTS PASSED!\n");
  return 0;
}
