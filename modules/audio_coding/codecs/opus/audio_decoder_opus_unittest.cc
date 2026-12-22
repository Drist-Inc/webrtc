/*
 *  Copyright (c) 2024 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/audio_coding/codecs/opus/audio_decoder_opus.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "api/audio/audio_frame.h"
#include "api/audio_codecs/audio_decoder.h"
#include "api/audio_codecs/audio_encoder.h"
#include "api/audio_codecs/opus/audio_encoder_opus_config.h"
#include "api/environment/environment.h"
#include "modules/audio_coding/codecs/opus/audio_encoder_opus.h"
#include "modules/audio_coding/test/PCMFile.h"
#include "rtc_base/buffer.h"
#include "rtc_base/checks.h"
#include "rtc_base/numerics/safe_conversions.h"
#include "rtc_base/random.h"
#include "test/create_test_environment.h"
#include "test/gmock.h"
#include "test/gtest.h"
#include "test/testsupport/file_utils.h"

namespace webrtc {
namespace {

using ::testing::SizeIs;

using DecodeResult = AudioDecoder::EncodedAudioFrame::DecodeResult;
using ParseResult = AudioDecoder::ParseResult;

constexpr int kSampleRateHz = 48000;

constexpr int kInputFrameDurationMs = 10;
constexpr int kInputFrameLength = kInputFrameDurationMs * kSampleRateHz / 1000;

constexpr int kEncoderFrameDurationMs = 20;
constexpr int kEncoderFrameLength =
    kEncoderFrameDurationMs * kSampleRateHz / 1000;

constexpr int kPayloadType = 123;

AudioEncoderOpusConfig GetEncoderConfig(int num_channels, bool dtx_enabled) {
  AudioEncoderOpusConfig config;

  config.frame_size_ms = kEncoderFrameDurationMs;
  config.sample_rate_hz = kSampleRateHz;
  config.num_channels = num_channels;
  config.application = AudioEncoderOpusConfig::ApplicationMode::kVoip;
  config.bitrate_bps = 32000;
  config.fec_enabled = false;
  config.cbr_enabled = false;
  config.max_playback_rate_hz = kSampleRateHz;
  config.complexity = 10;
  config.dtx_enabled = dtx_enabled;

  return config;
}

class WhiteNoiseGenerator {
 public:
  explicit WhiteNoiseGenerator(double amplitude_dbfs)
      : amplitude_(
            saturated_cast<int16_t>(std::pow(10, amplitude_dbfs / 20) *
                                    std::numeric_limits<int16_t>::max())),
        random_generator_(42) {}

  void GenerateNextFrame(std::span<int16_t> frame) {
    for (size_t i = 0; i < frame.size(); ++i) {
      frame[i] = saturated_cast<int16_t>(
          random_generator_.Rand(-amplitude_, amplitude_));
    }
  }

 private:
  const int32_t amplitude_;
  Random random_generator_;
};

bool IsZeroedFrame(std::span<const int16_t> audio) {
  for (const int16_t& v : audio) {
    if (v != 0)
      return false;
  }
  return true;
}

bool IsTrivialStereo(std::span<const int16_t> audio) {
  const int num_samples = CheckedDivExact(audio.size(), static_cast<size_t>(2));
  for (int i = 0, j = 0; i < num_samples; ++i, j += 2) {
    if (audio[j] != audio[j + 1]) {
      return false;
    }
  }
  return true;
}

void EncodeDecodeSpeech(AudioEncoderOpusImpl& encoder,
                        AudioDecoderOpusImpl& decoder,
                        uint32_t& rtp_timestamp,
                        uint32_t& timestamp,
                        int max_frames) {
  RTC_CHECK(encoder.NumChannels() == 1 || encoder.NumChannels() == 2);
  const bool stereo_encoding = encoder.NumChannels() == 2;
  const size_t decoder_num_channels = decoder.Channels();
  std::vector<int16_t> decoded_frame(kEncoderFrameLength *
                                     decoder_num_channels);

  PCMFile pcm_file;
  pcm_file.Open(test::ResourcePath(
                    stereo_encoding ? "near48_stereo" : "near48_mono", "pcm"),
                kSampleRateHz, "rb");
  pcm_file.ReadStereo(stereo_encoding);

  AudioFrame audio_frame;
  for (int i = 0; i < max_frames; ++i) {
    if (pcm_file.EndOfFile()) {
      break;
    }
    pcm_file.Read10MsData(audio_frame);
    Buffer payload;
    encoder.Encode(rtp_timestamp++, audio_frame.data_view().data(), &payload);

    // Ignore empty payloads: the encoder needs more audio to produce a packet.
    if (payload.empty()) {
      continue;
    }

    // Decode.
    std::vector<ParseResult> parse_results =
        decoder.ParsePayload(std::move(payload), timestamp++);
    RTC_CHECK_EQ(parse_results.size(), 1);
    std::optional<DecodeResult> decode_results =
        parse_results[0].frame->Decode(decoded_frame);
    RTC_CHECK(decode_results);
    RTC_CHECK_EQ(decode_results->num_decoded_samples, decoded_frame.size());
  }
}

void EncodeDecodeNoiseUntilDecoderInDtxMode(AudioEncoderOpusImpl& encoder,
                                            AudioDecoderOpusImpl& decoder,
                                            uint32_t& rtp_timestamp,
                                            uint32_t& timestamp) {
  WhiteNoiseGenerator generator(/*amplitude_dbfs=*/-70.0);
  std::vector<int16_t> input_frame(kInputFrameLength * encoder.NumChannels());
  const size_t decoder_num_channels = decoder.Channels();
  std::vector<int16_t> decoded_frame(kEncoderFrameLength *
                                     decoder_num_channels);

  for (int i = 0; i < 50; ++i) {
    generator.GenerateNextFrame(input_frame);
    Buffer payload;
    const AudioEncoder::EncodedInfo info =
        encoder.Encode(rtp_timestamp++, input_frame, &payload);

    // Ignore empty payloads: the encoder needs more audio to produce a packet.
    if (payload.empty()) {
      continue;
    }

    // Decode `payload`. If it encodes a DTX packet (i.e., 1 byte payload), the
    // decoder will switch to DTX mode. Otherwise, it may update the internal
    // decoder parameters for comfort noise generation.
    std::vector<ParseResult> parse_results =
        decoder.ParsePayload(std::move(payload), timestamp++);
    RTC_CHECK_EQ(parse_results.size(), 1);
    std::optional<DecodeResult> decode_results =
        parse_results[0].frame->Decode(decoded_frame);
    RTC_CHECK(decode_results);
    RTC_CHECK_EQ(decode_results->num_decoded_samples, decoded_frame.size());
    if (parse_results[0].frame->IsDtxPacket()) {
      return;
    }
  }
  RTC_CHECK_NOTREACHED();
}

// Generates packets by encoding speech frames and decodes them until a non-DTX
// packet is generated and, when that condition is met, returns the decoded
// audio samples.
std::vector<int16_t> EncodeDecodeSpeechUntilOneFrameIsDecoded(
    AudioEncoderOpusImpl& encoder,
    AudioDecoderOpusImpl& decoder,
    uint32_t& rtp_timestamp,
    uint32_t& timestamp) {
  RTC_CHECK(encoder.NumChannels() == 1 || encoder.NumChannels() == 2);
  const bool stereo_encoding = encoder.NumChannels() == 2;
  const size_t decoder_num_channels = decoder.Channels();
  std::vector<int16_t> decoded_frame(kEncoderFrameLength *
                                     decoder_num_channels);

  PCMFile pcm_file;
  pcm_file.Open(test::ResourcePath(
                    stereo_encoding ? "near48_stereo" : "near48_mono", "pcm"),
                kSampleRateHz, "rb");
  pcm_file.ReadStereo(stereo_encoding);

  AudioFrame audio_frame;
  while (true) {
    if (pcm_file.EndOfFile()) {
      break;
    }
    pcm_file.Read10MsData(audio_frame);
    Buffer payload;
    encoder.Encode(rtp_timestamp++, audio_frame.data_view().data(), &payload);

    // Ignore empty payloads: the encoder needs more audio to produce a packet.
    if (payload.empty()) {
      continue;
    }

    // Decode `payload`.
    std::vector<ParseResult> parse_results =
        decoder.ParsePayload(std::move(payload), timestamp++);
    RTC_CHECK_EQ(parse_results.size(), 1);
    std::optional<DecodeResult> decode_results =
        parse_results[0].frame->Decode(decoded_frame);
    RTC_CHECK(decode_results);

    if (parse_results[0].frame->IsDtxPacket()) {
      continue;
    }
    RTC_CHECK_EQ(decode_results->num_decoded_samples, decoded_frame.size());
    return decoded_frame;
  }
  RTC_CHECK_NOTREACHED();
}

}  // namespace

TEST(AudioDecoderOpusTest, MonoEncoderStereoDecoderOutputsTrivialStereo) {
  const Environment env = CreateTestEnvironment();
  WhiteNoiseGenerator generator(/*amplitude_dbfs=*/-70.0);
  std::array<int16_t, kInputFrameLength> input_frame;
  // Create a mono encoder.
  AudioEncoderOpusConfig encoder_config =
      GetEncoderConfig(/*num_channels=*/1, /*dtx_enabled=*/false);
  AudioEncoderOpusImpl encoder(env, std::move(encoder_config), kPayloadType);
  // Create a stereo decoder.
  constexpr size_t kDecoderNumChannels = 2;
  AudioDecoderOpusImpl decoder(env.field_trials(), kDecoderNumChannels,
                               kSampleRateHz);
  std::array<int16_t, kEncoderFrameLength * kDecoderNumChannels> decoded_frame;

  uint32_t rtp_timestamp = 0xFFFu;
  uint32_t timestamp = 0;
  for (int i = 0; i < 30; ++i) {
    generator.GenerateNextFrame(input_frame);
    Buffer payload;
    encoder.Encode(rtp_timestamp++, input_frame, &payload);
    if (payload.empty()) {
      continue;
    }

    // Decode.
    std::vector<ParseResult> parse_results =
        decoder.ParsePayload(std::move(payload), timestamp++);
    RTC_CHECK_EQ(parse_results.size(), 1);
    std::optional<DecodeResult> decode_results =
        parse_results[0].frame->Decode(decoded_frame);
    RTC_CHECK(decode_results);
    RTC_CHECK_EQ(decode_results->num_decoded_samples, decoded_frame.size());

    EXPECT_TRUE(IsTrivialStereo(decoded_frame));
  }
}

TEST(AudioDecoderOpusTest,
     MonoEncoderStereoDecoderOutputsTrivialStereoComfortNoise) {
  const Environment env = CreateTestEnvironment();
  // Create a mono encoder.
  AudioEncoderOpusConfig encoder_config =
      GetEncoderConfig(/*num_channels=*/1, /*dtx_enabled=*/true);
  AudioEncoderOpusImpl encoder(env, std::move(encoder_config), kPayloadType);
  // Create a stereo decoder.
  constexpr size_t kDecoderNumChannels = 2;
  AudioDecoderOpusImpl decoder(env.field_trials(), kDecoderNumChannels,
                               kSampleRateHz);
  std::vector<int16_t> decoded_frame;

  uint32_t rtp_timestamp = 0xFFFu;
  uint32_t timestamp = 0;
  // Feed the encoder with speech, otherwise DTX will never kick in.
  EncodeDecodeSpeech(encoder, decoder, rtp_timestamp, timestamp,
                     /*max_frames=*/100);
  // Feed the encoder with noise until the decoder is in DTX mode.
  EncodeDecodeNoiseUntilDecoderInDtxMode(encoder, decoder, rtp_timestamp,
                                         timestamp);

  // Decode an empty packet so that Opus generates comfort noise.
  decoded_frame.resize(kEncoderFrameLength * kDecoderNumChannels);
  AudioDecoder::SpeechType speech_type;
  const int num_decoded_samples =
      decoder.Decode(/*encoded=*/nullptr, /*encoded_len=*/0, kSampleRateHz,
                     decoded_frame.size(), decoded_frame.data(), &speech_type);
  ASSERT_EQ(speech_type, AudioDecoder::SpeechType::kComfortNoise);
  RTC_CHECK_GT(num_decoded_samples, 0);
  RTC_CHECK_LE(num_decoded_samples, decoded_frame.size());
  std::span<const int16_t> decoded_view(decoded_frame.data(),
                                        num_decoded_samples);
  // Make sure that comfort noise is not a muted frame.
  ASSERT_FALSE(IsZeroedFrame(decoded_view));
  EXPECT_TRUE(IsTrivialStereo(decoded_view));

  // Also check the first decoded audio frame after comfort noise.
  decoded_frame = EncodeDecodeSpeechUntilOneFrameIsDecoded(
      encoder, decoder, rtp_timestamp, timestamp);
  ASSERT_THAT(decoded_frame, SizeIs(kDecoderNumChannels * kEncoderFrameLength));
  ASSERT_FALSE(IsZeroedFrame(decoded_frame));
  EXPECT_TRUE(IsTrivialStereo(decoded_frame));
}

TEST(AudioDecoderOpusTest, MonoEncoderStereoDecoderOutputsTrivialStereoPlc) {
  const Environment env = CreateTestEnvironment(
      {.field_trials = "WebRTC-Audio-OpusGeneratePlc/Enabled/"});
  // Create a mono encoder.
  AudioEncoderOpusConfig encoder_config =
      GetEncoderConfig(/*num_channels=*/1, /*dtx_enabled=*/false);
  AudioEncoderOpusImpl encoder(env, std::move(encoder_config), kPayloadType);
  // Create a stereo decoder.
  constexpr size_t kDecoderNumChannels = 2;
  AudioDecoderOpusImpl decoder(env.field_trials(), kDecoderNumChannels,
                               kSampleRateHz);

  uint32_t rtp_timestamp = 0xFFFu;
  uint32_t timestamp = 0;
  // Feed the encoder with speech.
  EncodeDecodeSpeech(encoder, decoder, rtp_timestamp, timestamp,
                     /*max_frames=*/100);

  // Generate packet loss concealment.
  BufferT<int16_t> concealment_audio;
  constexpr int kIgnored = 123;
  decoder.GeneratePlc(/*requested_samples_per_channel=*/kIgnored,
                      &concealment_audio);
  // Opus generates one 10 ms block per call, regardless of the request.
  RTC_CHECK_EQ(concealment_audio.size(),
               kSampleRateHz / 100 * kDecoderNumChannels);
  std::span<const int16_t> decoded_view(concealment_audio.data(),
                                        concealment_audio.size());
  // Make sure that packet loss concealment is not a muted frame.
  ASSERT_FALSE(IsZeroedFrame(decoded_view));
  EXPECT_TRUE(IsTrivialStereo(decoded_view));

  // Also check the first decoded audio frame after packet loss concealment.
  std::vector<int16_t> decoded_frame = EncodeDecodeSpeechUntilOneFrameIsDecoded(
      encoder, decoder, rtp_timestamp, timestamp);
  ASSERT_THAT(decoded_frame, SizeIs(kDecoderNumChannels * kEncoderFrameLength));
  ASSERT_FALSE(IsZeroedFrame(decoded_frame));
  EXPECT_TRUE(IsTrivialStereo(decoded_frame));
}

TEST(AudioDecoderOpusTest, MonoEncoderStereoDecoderOutputsTrivialStereoFec) {
  const Environment env = CreateTestEnvironment();
  AudioEncoderOpusConfig encoder_config =
      GetEncoderConfig(/*num_channels=*/1, /*dtx_enabled=*/false);
  encoder_config.fec_enabled = true;
  AudioEncoderOpusImpl encoder(env, std::move(encoder_config), kPayloadType);
  // FEC will only be encoded if there is packet loss.
  encoder.OnReceivedUplinkPacketLossFraction(0.2);

  constexpr size_t kDecoderNumChannels = 2;
  AudioDecoderOpusImpl decoder(env.field_trials(), kDecoderNumChannels,
                               kSampleRateHz);
  std::vector<int16_t> decoded_frame(kEncoderFrameLength * kDecoderNumChannels);

  PCMFile pcm_file;
  pcm_file.Open(test::ResourcePath("near48_mono", "pcm"), kSampleRateHz, "rb");
  pcm_file.ReadStereo(false);

  AudioFrame audio_frame;
  uint32_t rtp_timestamp = 0xFFFu;
  uint32_t timestamp = 0;
  // Encode and decode until FEC is found in a packet.
  bool fec_found = false;
  while (!fec_found && !pcm_file.EndOfFile()) {
    pcm_file.Read10MsData(audio_frame);
    Buffer payload;
    encoder.Encode(rtp_timestamp++, audio_frame.data_view().data(), &payload);

    // Ignore empty payloads: the encoder needs more audio to produce a packet.
    if (payload.empty()) {
      continue;
    }

    // Decode `payload`.
    std::vector<ParseResult> parse_results =
        decoder.ParsePayload(std::move(payload), timestamp++);
    if (parse_results.size() == 1) {
      // No FEC frame encoded. Decode to update the decoder state.
      parse_results[0].frame->Decode(decoded_frame);
      continue;
    }
    ASSERT_EQ(parse_results.size(), 2u);
    ASSERT_EQ(parse_results[0].priority, 1);  // FEC frame.
    fec_found = true;

    std::optional<DecodeResult> decode_results =
        parse_results[0].frame->Decode(decoded_frame);
    ASSERT_TRUE(decode_results.has_value());
    EXPECT_EQ(decode_results->num_decoded_samples, decoded_frame.size());
    EXPECT_TRUE(IsTrivialStereo(decoded_frame));
  }
  EXPECT_TRUE(fec_found);
}

TEST(AudioDecoderOpusTest,
     StereoEncoderStereoDecoderOutputsNonTrivialStereoComfortNoise) {
  const Environment env = CreateTestEnvironment();
  // Create a stereo encoder.
  AudioEncoderOpusConfig encoder_config =
      GetEncoderConfig(/*num_channels=*/2, /*dtx_enabled=*/true);
  AudioEncoderOpusImpl encoder(env, std::move(encoder_config), kPayloadType);
  // Create a stereo decoder.
  constexpr size_t kDecoderNumChannels = 2;
  AudioDecoderOpusImpl decoder(env.field_trials(), kDecoderNumChannels,
                               kSampleRateHz);

  uint32_t rtp_timestamp = 0xFFFu;
  uint32_t timestamp = 0;
  // Feed the encoder with speech, otherwise DTX will never kick in.
  EncodeDecodeSpeech(encoder, decoder, rtp_timestamp, timestamp,
                     /*max_frames=*/100);
  // Feed the encoder with noise and decode until the decoder is in DTX mode.
  EncodeDecodeNoiseUntilDecoderInDtxMode(encoder, decoder, rtp_timestamp,
                                         timestamp);

  // Decode an empty packet so that Opus generates comfort noise.
  std::array<int16_t, kEncoderFrameLength * kDecoderNumChannels> decoded_frame;
  AudioDecoder::SpeechType speech_type;
  const int num_decoded_samples =
      decoder.Decode(/*encoded=*/nullptr, /*encoded_len=*/0, kSampleRateHz,
                     decoded_frame.size(), decoded_frame.data(), &speech_type);
  ASSERT_EQ(speech_type, AudioDecoder::SpeechType::kComfortNoise);
  RTC_CHECK_GT(num_decoded_samples, 0);
  RTC_CHECK_LE(num_decoded_samples, decoded_frame.size());
  std::span<const int16_t> decoded_view(decoded_frame.data(),
                                        num_decoded_samples);
  // Make sure that comfort noise is not a muted frame.
  ASSERT_FALSE(IsZeroedFrame(decoded_view));

  EXPECT_FALSE(IsTrivialStereo(decoded_view));
}

TEST(AudioDecoderOpusTest,
     StereoEncoderStereoDecoderOutputsNonTrivialStereoPlc) {
  const Environment env = CreateTestEnvironment(
      {.field_trials = "WebRTC-Audio-OpusGeneratePlc/Enabled/"});
  // Create a stereo encoder.
  AudioEncoderOpusConfig encoder_config =
      GetEncoderConfig(/*num_channels=*/2, /*dtx_enabled=*/false);
  AudioEncoderOpusImpl encoder(env, std::move(encoder_config), kPayloadType);
  // Create a stereo decoder.
  constexpr size_t kDecoderNumChannels = 2;
  AudioDecoderOpusImpl decoder(env.field_trials(), kDecoderNumChannels,
                               kSampleRateHz);

  uint32_t rtp_timestamp = 0xFFFu;
  uint32_t timestamp = 0;
  // Feed the encoder with speech.
  EncodeDecodeSpeech(encoder, decoder, rtp_timestamp, timestamp,
                     /*max_frames=*/100);

  // Generate packet loss concealment.
  BufferT<int16_t> concealment_audio;
  constexpr int kIgnored = 123;
  decoder.GeneratePlc(/*requested_samples_per_channel=*/kIgnored,
                      &concealment_audio);
  RTC_CHECK_GT(concealment_audio.size(), 0);
  std::span<const int16_t> decoded_view(concealment_audio.data(),
                                        concealment_audio.size());
  // Make sure that packet loss concealment is not a muted frame.
  ASSERT_FALSE(IsZeroedFrame(decoded_view));

  EXPECT_FALSE(IsTrivialStereo(decoded_view));
}

#if defined(WEBRTC_USE_OPUS_DRED)
namespace {

std::vector<Buffer> MakeDredPackets(bool enable_dred = true,
                                    int channels = 1,
                                    bool fec = false) {
  int error = OPUS_OK;
  std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> encoder(
      opus_encoder_create(kSampleRateHz, channels, OPUS_APPLICATION_VOIP,
                          &error),
      opus_encoder_destroy);
  RTC_CHECK_EQ(error, OPUS_OK);
  RTC_CHECK(encoder);
  RTC_CHECK_EQ(opus_encoder_ctl(encoder.get(),
                                OPUS_SET_BITRATE(fec             ? 20000
                                                 : channels == 1 ? 32000
                                                                 : 128000)),
               OPUS_OK);
  RTC_CHECK_EQ(
      opus_encoder_ctl(encoder.get(), OPUS_SET_FORCE_CHANNELS(channels)),
      OPUS_OK);
  RTC_CHECK_EQ(
      opus_encoder_ctl(encoder.get(), OPUS_SET_INBAND_FEC(fec ? 1 : 0)),
      OPUS_OK);
  RTC_CHECK_EQ(opus_encoder_ctl(encoder.get(), OPUS_SET_PACKET_LOSS_PERC(20)),
               OPUS_OK);
  RTC_CHECK_EQ(opus_encoder_ctl(encoder.get(),
                                OPUS_SET_DRED_DURATION(enable_dred ? 10 : 0)),
               OPUS_OK);
  if (fec) {
    RTC_CHECK_EQ(
        opus_encoder_ctl(encoder.get(), OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE)),
        OPUS_OK);
    RTC_CHECK_EQ(opus_encoder_ctl(encoder.get(), OPUS_SET_MAX_BANDWIDTH(
                                                     OPUS_BANDWIDTH_WIDEBAND)),
                 OPUS_OK);
  }
  std::vector<Buffer> packets;
  std::vector<int16_t> input(kEncoderFrameLength * channels);
  std::array<uint8_t, 1500> encoded;
  WhiteNoiseGenerator generator(/*amplitude_dbfs=*/-12.0);
  for (int i = 0; i < 60; ++i) {
    generator.GenerateNextFrame(input);
    const int bytes =
        opus_encode(encoder.get(), input.data(), kEncoderFrameLength,
                    encoded.data(), encoded.size());
    RTC_CHECK_GT(bytes, 0);
    packets.emplace_back(encoded.data(), bytes);
  }
  return packets;
}

void DecodePrimary(AudioDecoderOpusImpl& decoder,
                   const Buffer& packet,
                   uint32_t timestamp) {
  auto results =
      decoder.ParsePayload(Buffer(packet.data(), packet.size()), timestamp);
  RTC_CHECK_EQ(results.back().priority, 0);
  std::vector<int16_t> output(results.back().frame->Duration() *
                              decoder.Channels());
  RTC_CHECK(results.back().frame->Decode(output).has_value());
}

}  // namespace

TEST(AudioDecoderOpusTest, DredRecoversThreeLostPacketsAcrossTimestampWrap) {
  const Environment env =
      CreateTestEnvironment({.field_trials = "WebRTC-Audio-OpusDred/Enabled/"});
  AudioDecoderOpusImpl decoder(env.field_trials(), 1, kSampleRateHz);
  const auto packets = MakeDredPackets();
  constexpr uint32_t kStart = 0xFFFF2A40;
  const size_t first_lost = packets.size() - 4;
  for (size_t i = 0; i < first_lost; ++i) {
    DecodePrimary(decoder, packets[i], kStart + i * kEncoderFrameLength);
  }
  const uint32_t timestamp =
      kStart + (packets.size() - 1) * kEncoderFrameLength;
  auto results = decoder.ParsePayload(
      Buffer(packets.back().data(), packets.back().size()), timestamp);
  ASSERT_GT(results.size(), 1u);
  EXPECT_EQ(results.back().priority, 0);
  EXPECT_EQ(results.back().timestamp, timestamp);
  uint32_t next = kStart + first_lost * kEncoderFrameLength;
  size_t recovered = 0;
  std::array<int16_t, kEncoderFrameLength> output;
  bool nonzero = false;
  for (auto& result : results) {
    if (result.priority != 2) {
      continue;
    }
    const uint32_t offset = timestamp - result.timestamp;
    EXPECT_LE(offset, kSampleRateHz / 10);
    EXPECT_GT(offset, 0u);
    EXPECT_EQ(result.frame->Duration(), kEncoderFrameLength);
    if (result.timestamp != next) {
      continue;
    }
    const auto decoded = result.frame->Decode(output);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(decoded->num_decoded_samples, output.size());
    EXPECT_EQ(decoded->speech_type, AudioDecoder::kSpeech);
    nonzero = nonzero || !IsZeroedFrame(output);
    recovered += output.size();
    next += output.size();
  }
  EXPECT_EQ(recovered, 3u * kEncoderFrameLength);
  EXPECT_EQ(next, timestamp);
  EXPECT_TRUE(nonzero);
  std::array<int16_t, kEncoderFrameLength> primary_output;
  EXPECT_TRUE(results.back().frame->Decode(primary_output));
}

TEST(AudioDecoderOpusTest, DredDoesNotRewindStartupOrReset) {
  const Environment env =
      CreateTestEnvironment({.field_trials = "WebRTC-Audio-OpusDred/Enabled/"});
  AudioDecoderOpusImpl decoder(env.field_trials(), 1, kSampleRateHz);
  const auto packets = MakeDredPackets();
  auto results = decoder.ParsePayload(
      Buffer(packets.back().data(), packets.back().size()), 10000);
  ASSERT_THAT(results, SizeIs(1));
  EXPECT_EQ(results.front().timestamp, 10000u);
  std::array<int16_t, kEncoderFrameLength> output;
  ASSERT_TRUE(results.front().frame->Decode(output));
  decoder.Reset();
  results = decoder.ParsePayload(
      Buffer(packets.back().data(), packets.back().size()), 20000);
  ASSERT_THAT(results, SizeIs(1));
  EXPECT_EQ(results.front().timestamp, 20000u);
}

TEST(AudioDecoderOpusTest, DredLeavesNoLossPrimaryPcmIdentical) {
  const Environment enabled =
      CreateTestEnvironment({.field_trials = "WebRTC-Audio-OpusDred/Enabled/"});
  const Environment disabled = CreateTestEnvironment();
  AudioDecoderOpusImpl recovery(enabled.field_trials(), 1, kSampleRateHz);
  AudioDecoderOpusImpl baseline(disabled.field_trials(), 1, kSampleRateHz);
  const auto packets = MakeDredPackets();
  std::array<int16_t, kEncoderFrameLength> recovered_output;
  std::array<int16_t, kEncoderFrameLength> baseline_output;
  for (size_t i = 0; i < packets.size(); ++i) {
    auto recovered = recovery.ParsePayload(
        Buffer(packets[i].data(), packets[i].size()), i * kEncoderFrameLength);
    auto normal = baseline.ParsePayload(
        Buffer(packets[i].data(), packets[i].size()), i * kEncoderFrameLength);
    ASSERT_THAT(recovered, SizeIs(1));
    ASSERT_TRUE(recovered.back().frame->Decode(recovered_output));
    ASSERT_TRUE(normal.back().frame->Decode(baseline_output));
    EXPECT_EQ(recovered_output, baseline_output);
  }
}

TEST(AudioDecoderOpusTest, DredOnlyQueuesObservedGapAndIgnoresReorderedCopies) {
  const Environment env =
      CreateTestEnvironment({.field_trials = "WebRTC-Audio-OpusDred/Enabled/"});
  AudioDecoderOpusImpl decoder(env.field_trials(), 1, kSampleRateHz);
  const auto packets = MakeDredPackets();
  constexpr uint32_t kStart = 100000;
  DecodePrimary(decoder, packets[50], kStart);
  auto results =
      decoder.ParsePayload(Buffer(packets[54].data(), packets[54].size()),
                           kStart + 4 * kEncoderFrameLength);
  ASSERT_GT(results.size(), 1u);
  for (const auto& result : results) {
    if (result.priority == 2) {
      EXPECT_GE(result.timestamp, kStart + kEncoderFrameLength);
      EXPECT_LT(result.timestamp, kStart + 4 * kEncoderFrameLength);
    }
  }
  // A late RED or reordered primary copy must not rewind the next expected
  // timestamp and manufacture a second gap for the next contiguous packet.
  results = decoder.ParsePayload(Buffer(packets[52].data(), packets[52].size()),
                                 kStart + 2 * kEncoderFrameLength);
  EXPECT_THAT(results, SizeIs(1));
  results = decoder.ParsePayload(Buffer(packets[55].data(), packets[55].size()),
                                 kStart + 5 * kEncoderFrameLength);
  EXPECT_THAT(results, SizeIs(1));
}

TEST(AudioDecoderOpusTest, DredDisabledReceiverAndStereoKeepOnlyPrimary) {
  const auto packets = MakeDredPackets();
  const Environment disabled = CreateTestEnvironment();
  const Environment enabled =
      CreateTestEnvironment({.field_trials = "WebRTC-Audio-OpusDred/Enabled/"});
  AudioDecoderOpusImpl mono(disabled.field_trials(), 1, kSampleRateHz);
  AudioDecoderOpusImpl stereo(enabled.field_trials(), 2, kSampleRateHz);
  for (AudioDecoderOpusImpl* decoder : {&mono, &stereo}) {
    DecodePrimary(*decoder, packets.front(), 0);
    auto results = decoder->ParsePayload(
        Buffer(packets.back().data(), packets.back().size()), 10000);
    ASSERT_THAT(results, SizeIs(1));
    EXPECT_EQ(results.front().priority, 0);
  }
}

TEST(AudioDecoderOpusTest, DredMissingOrMalformedExtensionKeepsPrimaryPath) {
  const Environment env =
      CreateTestEnvironment({.field_trials = "WebRTC-Audio-OpusDred/Enabled/"});
  AudioDecoderOpusImpl decoder(env.field_trials(), 1, kSampleRateHz);
  const auto packets = MakeDredPackets(/*enable_dred=*/false);
  DecodePrimary(decoder, packets.front(), 0);
  auto results = decoder.ParsePayload(
      Buffer(packets.back().data(), packets.back().size()), 10000);
  ASSERT_THAT(results, SizeIs(1));
  std::array<int16_t, kEncoderFrameLength> output;
  EXPECT_TRUE(results.front().frame->Decode(output));
  const uint8_t malformed[] = {0x03, 0xFF};
  results = decoder.ParsePayload(Buffer(malformed, sizeof(malformed)), 20000);
  ASSERT_THAT(results, SizeIs(1));
  EXPECT_EQ(results.front().priority, 0);
}

TEST(AudioDecoderOpusTest,
     StereoOutputRecoveryDoesNotAlterPrimaryOrPacketQueue) {
  const Environment enabled =
      CreateTestEnvironment({.field_trials = "WebRTC-Audio-OpusDred/Enabled/"});
  const Environment disabled = CreateTestEnvironment();
  AudioDecoderOpusImpl recovery(enabled.field_trials(), 2, kSampleRateHz);
  AudioDecoderOpusImpl baseline(disabled.field_trials(), 2, kSampleRateHz);
  const auto packets = MakeDredPackets();
  constexpr uint32_t kStart = 0xFFFF2A40;
  std::array<int16_t, 2 * kEncoderFrameLength> actual, expected;
  for (size_t i = 0; i < 50; ++i) {
    auto recovered =
        recovery.ParsePayload(Buffer(packets[i].data(), packets[i].size()),
                              kStart + i * kEncoderFrameLength);
    auto normal =
        baseline.ParsePayload(Buffer(packets[i].data(), packets[i].size()),
                              kStart + i * kEncoderFrameLength);
    ASSERT_THAT(recovered, SizeIs(1));
    ASSERT_TRUE(recovered.back().frame->Decode(actual));
    ASSERT_TRUE(normal.back().frame->Decode(expected));
    EXPECT_EQ(actual, expected);
  }
  auto carrier =
      recovery.ParsePayload(Buffer(packets[54].data(), packets[54].size()),
                            kStart + 54 * kEncoderFrameLength);
  auto normal =
      baseline.ParsePayload(Buffer(packets[54].data(), packets[54].size()),
                            kStart + 54 * kEncoderFrameLength);
  ASSERT_THAT(carrier, SizeIs(1));
  std::array<int16_t, 2 * kInputFrameLength> tail;
  tail.fill(100);
  EXPECT_TRUE(
      recovery.RecoverConcealment(kStart + 50 * kEncoderFrameLength, tail));
  EXPECT_EQ(tail.front(), 100);
  EXPECT_EQ(tail.back(), 100);
  EXPECT_TRUE(IsTrivialStereo(tail));
  ASSERT_TRUE(carrier.back().frame->Decode(actual));
  ASSERT_TRUE(normal.back().frame->Decode(expected));
  EXPECT_EQ(actual, expected);
  tail.fill(100);
  const auto unchanged = tail;
  EXPECT_FALSE(
      recovery.RecoverConcealment(kStart + 70 * kEncoderFrameLength, tail));
  EXPECT_EQ(tail, unchanged);
}

TEST(AudioDecoderOpusTest, StereoOutputRecoveryRequiresRecentMonoDred) {
  const Environment env =
      CreateTestEnvironment({.field_trials = "WebRTC-Audio-OpusDred/Enabled/"});
  const auto mono = MakeDredPackets(false);
  const auto stereo = MakeDredPackets(false, 2);
  for (const auto* packets : {&mono, &stereo}) {
    AudioDecoderOpusImpl decoder(env.field_trials(), 2, kSampleRateHz);
    for (size_t i = 0; i < packets->size(); ++i)
      DecodePrimary(decoder, (*packets)[i], i * kEncoderFrameLength);
    std::array<int16_t, 2 * kInputFrameLength> tail;
    tail.fill(100);
    const auto unchanged = tail;
    EXPECT_FALSE(decoder.RecoverConcealment(
        packets->size() * kEncoderFrameLength, tail));
    EXPECT_EQ(tail, unchanged);
  }
}

TEST(AudioDecoderOpusTest, StereoOutputRecoveryExpiresAcrossPlainPackets) {
  const Environment env =
      CreateTestEnvironment({.field_trials = "WebRTC-Audio-OpusDred/Enabled/"});
  AudioDecoderOpusImpl decoder(env.field_trials(), 2, kSampleRateHz);
  auto packets = MakeDredPackets();
  DecodePrimary(decoder, packets[50], 0);
  // Plain packets still warm PLC but must not refresh the 100 ms DRED window.
  for (int i = 1; i <= 4; ++i) {
    auto& packet = packets[50 + i];
    const int size = opus_packet_unpad(packet.data(), packet.size());
    ASSERT_GT(size, 0);
    packet.SetSize(size);
    DecodePrimary(decoder, packet, i * kEncoderFrameLength);
  }
  std::array<int16_t, 2 * kInputFrameLength> tail{};
  constexpr uint32_t kEnd = 5 * kEncoderFrameLength;
  EXPECT_TRUE(decoder.RecoverConcealment(kEnd, tail));
  EXPECT_TRUE(IsTrivialStereo(tail));
  const auto unchanged = tail;
  EXPECT_FALSE(decoder.RecoverConcealment(kEnd + kInputFrameLength, tail));
  EXPECT_EQ(tail, unchanged);

  DecodePrimary(decoder, packets[56], 6 * kEncoderFrameLength);
  EXPECT_TRUE(decoder.RecoverConcealment(7 * kEncoderFrameLength, tail));
}

TEST(AudioDecoderOpusTest, StereoOutputRecoveryInvalidatesQueuedFramesOnReset) {
  const Environment env =
      CreateTestEnvironment({.field_trials = "WebRTC-Audio-OpusDred/Enabled/"});
  AudioDecoderOpusImpl decoder(env.field_trials(), 2, kSampleRateHz);
  const auto mono = MakeDredPackets();
  auto held = decoder.ParsePayload(Buffer(mono[50].data(), mono[50].size()), 0);
  decoder.Reset();
  auto current = decoder.ParsePayload(Buffer(mono[54].data(), mono[54].size()),
                                      4 * kEncoderFrameLength);
  std::array<int16_t, 2 * kEncoderFrameLength> decoded;
  ASSERT_TRUE(held.back().frame->Decode(decoded));
  std::array<int16_t, 2 * kInputFrameLength> tail;
  tail.fill(100);
  const auto unchanged = tail;
  EXPECT_FALSE(decoder.RecoverConcealment(kEncoderFrameLength, tail));
  EXPECT_EQ(tail, unchanged);
}

TEST(AudioDecoderOpusTest,
     StereoOutputRecoveryInvalidatesReorderedStereoDecode) {
  const Environment env =
      CreateTestEnvironment({.field_trials = "WebRTC-Audio-OpusDred/Enabled/"});
  const auto mono = MakeDredPackets();
  const auto stereo = MakeDredPackets(false, 2);
  for (bool reordered : {false, true}) {
    AudioDecoderOpusImpl decoder(env.field_trials(), 2, kSampleRateHz);
    auto held =
        decoder.ParsePayload(Buffer(mono[50].data(), mono[50].size()), 0);
    auto stereo_frame =
        decoder.ParsePayload(Buffer(stereo[50].data(), stereo[50].size()),
                             (reordered ? 3 : 1) * kEncoderFrameLength);
    auto newer_mono =
        decoder.ParsePayload(Buffer(mono[54].data(), mono[54].size()),
                             (reordered ? 2 : 4) * kEncoderFrameLength);
    std::array<int16_t, 2 * kEncoderFrameLength> decoded;
    if (reordered) {
      ASSERT_TRUE(newer_mono.back().frame->Decode(decoded));
    } else {
      ASSERT_TRUE(held.back().frame->Decode(decoded));
    }
    ASSERT_TRUE(stereo_frame.back().frame->Decode(decoded));
    EXPECT_FALSE(IsTrivialStereo(decoded));
    std::array<int16_t, 2 * kInputFrameLength> tail;
    tail.fill(100);
    const auto unchanged = tail;
    EXPECT_FALSE(decoder.RecoverConcealment(
        (reordered ? 4 : 2) * kEncoderFrameLength, tail));
    EXPECT_EQ(tail, unchanged);
  }
}

TEST(AudioDecoderOpusTest, StereoOutputRecoveryWarmsWithExactFecDuration) {
  const Environment env =
      CreateTestEnvironment({.field_trials = "WebRTC-Audio-OpusDred/Enabled/"});
  AudioDecoderOpusImpl decoder(env.field_trials(), 2, kSampleRateHz);
  const auto packets = MakeDredPackets(true, 1, true);
  const auto warmup = MakeDredPackets();
  for (size_t i = 0; i < 50; ++i)
    DecodePrimary(decoder, warmup[i], i * kEncoderFrameLength);
  bool found_fec = false;
  for (size_t i = 51; i < packets.size(); ++i) {
    auto frames = decoder.ParsePayload(
        Buffer(packets[i].data(), packets[i].size()), i * kEncoderFrameLength);
    if (frames.front().priority != 1)
      continue;
    found_fec = true;
    std::array<int16_t, 2 * kEncoderFrameLength> decoded;
    const auto result = frames.front().frame->Decode(decoded);
    ASSERT_TRUE(result);
    ASSERT_EQ(result->num_decoded_samples, decoded.size());
    std::array<int16_t, 2 * kInputFrameLength> tail;
    tail.fill(100);
    EXPECT_TRUE(decoder.RecoverConcealment(i * kEncoderFrameLength, tail));
    EXPECT_TRUE(IsTrivialStereo(tail));
    break;
  }
  EXPECT_TRUE(found_fec);
}

#endif

}  // namespace webrtc
