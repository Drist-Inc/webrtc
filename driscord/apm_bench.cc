// Copyright 2026 Driscord contributors. All Rights Reserved.
//
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file in the root of the source
// tree. An additional intellectual property rights grant can be found
// in the file PATENTS. All contributing project authors may
// be found in the AUTHORS file in the root of the source tree.

// Standalone, single-threaded SDK benchmark. Redirect --verify to a binary file
// and compare both PCM directions and field-wise statistics with cmp.
#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#endif

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <limits>
#include <new>
#include <optional>
#include <string_view>
#include <vector>

#include "api/audio/audio_processing.h"
#include "api/audio/builtin_audio_processing_builder.h"
#include "api/audio/echo_canceller3_config.h"
#include "api/environment/environment_factory.h"
#include "rtc_base/checks.h"

namespace {
struct Heap {
  size_t allocs;
  size_t bytes;
  size_t live;
} heap{};

// Account for requested bytes independently of allocator rounding.
struct Header {
  void* base;
  size_t size;
};

void* Allocate(size_t size, size_t alignment) {
  if (size > std::numeric_limits<size_t>::max() - alignment - sizeof(Header))
    std::abort();
  void* base = std::malloc(size + alignment + sizeof(Header));
  if (!base)
    std::abort();
  uintptr_t start = reinterpret_cast<uintptr_t>(base) + sizeof(Header);
  auto* p =
      reinterpret_cast<Header*>((start + alignment - 1) & ~(alignment - 1));
  new (p - 1) Header{base, size};
  ++heap.allocs;
  heap.bytes += size;
  heap.live += size;
  return p;
}

void Free(void* p) {
  if (!p)
    return;
  auto* header = static_cast<Header*>(p) - 1;
  heap.live -= header->size;
  std::free(header->base);
}
}  // namespace

void* operator new(size_t n) {
  return Allocate(n, alignof(std::max_align_t));
}
void* operator new[](size_t n) {
  return ::operator new(n);
}
void* operator new(size_t n, std::align_val_t a) {
  return Allocate(n, static_cast<size_t>(a));
}
void* operator new[](size_t n, std::align_val_t a) {
  return ::operator new(n, a);
}
void operator delete(void* p) noexcept {
  Free(p);
}
void operator delete[](void* p) noexcept {
  Free(p);
}
void operator delete(void* p, size_t) noexcept {
  Free(p);
}
void operator delete[](void* p, size_t) noexcept {
  Free(p);
}
void operator delete(void* p, std::align_val_t) noexcept {
  Free(p);
}
void operator delete[](void* p, std::align_val_t) noexcept {
  Free(p);
}
void operator delete(void* p, size_t, std::align_val_t) noexcept {
  Free(p);
}
void operator delete[](void* p, size_t, std::align_val_t) noexcept {
  Free(p);
}

namespace webrtc {
namespace {
constexpr int kRate = 48000;
constexpr int kFrames = 10000;
constexpr int kWarmup = 500;
struct Frame {
  std::array<int16_t, 960> render;
  std::array<int16_t, 960> capture;
};

std::vector<Frame> Signals(int channels) {
  std::vector<Frame> frames(400);
  uint32_t seed = 42;
  for (int i = 0; i < 400; ++i) {
    for (int j = 0; j < 480 * channels; ++j) {
      double t = (480 * i + j / channels) / double(kRate);
      double phase = t * (i % 100 < 50 ? 880 : 1130) + j % channels;
      seed = seed * 1664525u + 1013904223u;
      int noise = int(seed >> 24) - 128;
      frames[i].render[j] =
          5500 * std::sin(phase) + 2300 * std::sin(3 * phase) + 6 * noise;
      int delay = i < 200 ? 6 : 11;
      int echo = i >= delay ? frames[i - delay].render[j] / 2 : 0;
      double speech =
          i % 90 < 60 ? 4000 * std::sin(1320 * t) + 1900 * std::sin(2640 * t)
                      : 0;
      frames[i].capture[j] = speech + echo + noise;
    }
  }
  return frames;
}

template <typename T>
void Write(const T* values, size_t n = 1) {
  RTC_CHECK_EQ(std::fwrite(values, sizeof(T), n, stdout), n);
}

template <typename T>
void WriteStat(std::optional<T> stat) {
  uint8_t present = stat.has_value();
  Write(&present);
  if (stat)
    Write(&*stat);
}

void Run(int channels, bool agc2, bool verify) {
  auto frames = Signals(channels);
  const StreamConfig stream(kRate, channels);
  const auto env = CreateEnvironment();
  AudioProcessing::Config config;
  config.pipeline.maximum_internal_processing_rate = kRate;
  config.echo_canceller.enabled = true;
  config.high_pass_filter.enabled = true;
  config.gain_controller1.enabled = !agc2;
  config.gain_controller2.enabled = agc2;
  config.gain_controller2.adaptive_digital.enabled = agc2;
  config.noise_suppression.level =
      AudioProcessing::Config::NoiseSuppression::Level::kHigh;
  BuiltinAudioProcessingBuilder builder(config);
  // Match the AEC3 settings inside Driscord's echo reference wrapper.
  EchoCanceller3Config aec;
  aec.comfort_noise.noise_floor_dbfs = -120;
  builder.SetEchoCancellerConfig(aec, std::nullopt);
  const Heap before = heap;
  auto apm = builder.Build(env);
  RTC_CHECK(apm);
  RTC_CHECK_EQ(apm->Initialize({{stream, stream, stream, stream}}), 0);
  const Heap init = heap;
  int level = 128;
  auto process = [&](int i) {
    Frame f = frames[i % frames.size()];
    if (verify) {
      if (i < 50 || (i >= 900 && i < 1000))
        f = {};
      if (i == 300 || i == 350)
        apm->set_output_will_be_muted(i == 300);
      if (i == 400 || i == 700 || i == 900 || i == 1100 || i == 1300) {
        auto updated = config;
        updated.noise_suppression.enabled = i == 400;
        if (i == 700) {
          updated.pipeline.maximum_internal_processing_rate = 32000;
          updated.echo_canceller.enabled = false;
          updated.gain_controller1.enabled = false;
          updated.gain_controller2.enabled = false;
        }
        // Exercise the legacy render queue, including an AGC1-only mode switch.
        if (i == 1100) {
          updated.gain_controller2.enabled = false;
          updated.gain_controller1.enabled = true;
          updated.gain_controller1.analog_gain_controller.enabled = false;
          updated.gain_controller1.mode =
              AudioProcessing::Config::GainController1::kFixedDigital;
        }
        apm->ApplyConfig(updated);
      }
    }
    RTC_CHECK_EQ(apm->ProcessReverseStream(f.render.data(), stream, stream,
                                           f.render.data()),
                 0);
    RTC_CHECK_EQ(apm->set_stream_delay_ms(40 + (i / 100 % 4) * 10), 0);
    if (verify && i >= 900)
      apm->set_stream_analog_level(level);
    RTC_CHECK_EQ(
        apm->ProcessStream(f.capture.data(), stream, stream, f.capture.data()),
        0);
    if (verify) {
      if (i >= 900)
        level = apm->recommended_stream_analog_level();
      Write(f.render.data(), stream.num_samples());
      Write(f.capture.data(), stream.num_samples());
      Write(&level);
      const auto stats = apm->GetStatistics();
      WriteStat(stats.echo_return_loss);
      WriteStat(stats.echo_return_loss_enhancement);
      WriteStat(stats.divergent_filter_fraction);
      WriteStat(stats.delay_median_ms);
      WriteStat(stats.delay_standard_deviation_ms);
      WriteStat(stats.residual_echo_likelihood);
      WriteStat(stats.residual_echo_likelihood_recent_max);
      WriteStat(stats.delay_ms);
    }
  };
  if (verify) {
    for (int i = 0; i < 1600; ++i)
      process(i);
    return;
  }
  for (int i = 0; i < kWarmup; ++i)
    process(i);
  const Heap warm = heap;
  const auto start = std::clock();
  for (int i = kWarmup; i < kWarmup + kFrames; ++i)
    process(i);
  const double us = (std::clock() - start) * 1e6 / CLOCKS_PER_SEC / kFrames;
  const Heap end = heap;
  apm = nullptr;
  std::printf(
      "agc%d %dch %.3f init_bytes=%zu live_bytes=%zu frames=%d allocs=%zu "
      "bytes=%zu\n",
      agc2 ? 2 : 1, channels, us, init.bytes - before.bytes,
      end.live - heap.live, kFrames, end.allocs - warm.allocs,
      end.bytes - warm.bytes);
}
}  // namespace
}  // namespace webrtc

int main(int argc, char** argv) {
  const bool verify = argc == 2 && std::string_view(argv[1]) == "--verify";
  RTC_CHECK(argc == 1 || verify);
#if defined(_WIN32)
  if (verify)
    RTC_CHECK_NE(_setmode(_fileno(stdout), _O_BINARY), -1);
#endif
  for (bool agc2 : {false, true})
    for (int channels : {1, 2})
      webrtc::Run(channels, agc2, verify);
  RTC_CHECK_EQ(std::fflush(stdout), 0);
}
