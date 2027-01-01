# Driscord WebRTC

Fork of upstream [Google WebRTC (`webrtc.googlesource.com/src`)](https://webrtc.googlesource.com/src),
preserving full upstream Git history through commit
[`b9d8abadc582c0e2980fff664ab24fd3f1781625`](https://webrtc.googlesource.com/src/+/b9d8abadc582c0e2980fff664ab24fd3f1781625)
([view in this repository](https://github.com/Drist-Inc/webrtc/commit/b9d8abadc582c0e2980fff664ab24fd3f1781625)).
The next four commits through `d4a3a409f3` import the common, Linux,
Windows and Android changes from Driscord `df22ef0a`. They include stereo RED, Opus
DRED, VP8 buffer reuse, desktop capture and platform build fixes.

This repository builds and packages prebuilt binary WebRTC SDKs for
`Drist-Inc/driscord-client` via `driscord/build_sdk.sh` (set
`DRISCORD_WEBRTC_TARGET=linux|windows|mac|android` and optionally
`DRISCORD_WEBRTC_TARBALL=<path>`) and verifies/publishes them via
`driscord/publish_sdk.py`. It handles depot_tools, the Opus 1.6.1
build (`driscord/opus/BUILD.gn`) and two platform patches for Chromium's
separate `src/build` repository (`driscord/patches/`). Driscord pins the
published binary SDK SHA-256 digests in `third_party/webrtc.json`. Keep DEPS
and nested checkouts in sync when rolling upstream.

## Prepare the offline CI checkouts

On the networked Linux CI host, check out the fork revision to build. Run
these commands from the repository root as the runner's user. Set `VOLUME`
to the existing directory shared with the offline jobs.

```sh
DRISCORD_WEBRTC_SKIP_SYNC=0 bash driscord/build_sdk.sh --prepare-ci desktop "$VOLUME"
DRISCORD_WEBRTC_SKIP_SYNC=0 bash driscord/build_sdk.sh --prepare-ci android "$VOLUME"
```

Desktop prepares `fork/tree` for Linux, Windows and macOS. Android prepares
`tree-android-fork`. Each destination must be absent or empty. If a directory
already contains files, check the volume mount and preserve the existing
tree before provisioning a replacement.

Preparation syncs the pinned DEPS, checks the Git roots, build tools and
compiler runtimes, and caches the verified Opus source archive. It stops
before patching or building. For offline builds, use
`DRISCORD_WEBRTC_SKIP_SYNC=1` with the platform SDKs installed.

## RED packetization benchmark

Run from the fork root with a Linux Driscord Release SDK. Set `SDK` to the
directory containing `src`. Compile this same benchmark against each archive.

```sh
export CCACHE_BASEDIR="$PWD" CCACHE_NOHASHDIR=1
ccache clang++ -std=c++20 -O3 -DNDEBUG -fno-rtti -DWEBRTC_POSIX -DWEBRTC_LINUX \
  -isystem "$SDK/src" -isystem "$SDK/src/third_party/abseil-cpp" \
  -c driscord/red_bench.cc -o /tmp/red_bench.o
clang++ -fuse-ld=lld /tmp/red_bench.o "$SDK/src/out/driscord-release/obj/libwebrtc.a" \
  -ldl -lpthread -o /tmp/red_bench
/tmp/red_bench --verify > /tmp/red.bin
echo '35bdb878eb3f5e83422c96fe3139db477e19bec767a9a592f149a88d050798a9  /tmp/red.bin' | sha256sum -c -
/tmp/red_bench
```

The digest is from the unoptimized `d4a3a409f3` implementation. It covers
payloads, metadata, timestamp wrap and gaps, non-speech, bitrate changes,
history resets, packet size and transport overhead boundaries.

Initial experiment on AMD Ryzen 9 5950X, Linux x86-64, one pinned logical CPU.
Same GN release flags for every RED object linked ahead of the same SDK archive.
Median thread CPU ns/packet over 13 shuffled rounds, 10,000 warm-up and 500,000
measured packets per case per round. The fake encoder supplies deterministic
bytes. These numbers exclude actual Opus encoding, network and playback.

| Payload | Baseline | Reserve only | Swap only | Both |
|---|---:|---:|---:|---:|
| Stereo 480 B, one copy | 83.99 | 70.44 | 77.30 | 64.67 |
| 160 B, two copies | 88.27 | 63.77 | 83.41 | 62.18 |
| 320 B, two copies | 95.05 | 73.59 | 91.33 | 67.41 |
| 960 B, no copy fits | 56.44 | 57.69 | 48.61 | 48.22 |

## Media experiments against 0476147725

Build `neteq_bench.cc` and `pacer_bench.cc` with the same commands as RED,
substituting the benchmark name. Use each SDK's own headers when compiling.
Run `--verify` with both binaries and compare their output with `cmp`.
Use a pinned CPU, alternate the order and compare medians over repeated runs.

- NetEq reuses expired arrival-history nodes. In 21 paired runs on the 5950X,
  median Opus insertion time fell from 544 to 483 ns (ordered) and 669 to
  622 ns (loss, duplicates and reordering). PCM and playout traces matched.
  After warm-up, 640,000 ordered insertions needed zero new history nodes.
  Peak live allocations fell by only 64 bytes.
- The pacer skips rotating a single stream. With 96 video packets per burst,
  queue CPU time fell about 5% and requested allocation bytes fell 14%.
  Peak queue memory rose 512 bytes. Full-controller timings were inconclusive.
  The simulated maximum voice wait stayed 750 microseconds with default pacing.
- VideoStreamEncoder bypasses its preparation queue only when mapping is
  synchronous and no older frames are pending. The 120/144/240 FPS LiveKit
  benchmark checks decoded arrival gaps. A higher decoded FPS was not observed.
- `red_bench --adaptive` checks the experimental `Enabled-Adaptive` group of
  `WebRTC-Audio-StereoFullRed`. Five clean uplink reports at least 500 ms apart
  allow every other 40 ms copy to be skipped. Loss or feedback expiry after
  three seconds restores full coverage. The 400-packet synthetic clean span
  used 289,200 instead of 386,000 payload bytes. Only 200 frames had a backup.
  Keep this opt-in because SFU feedback cannot detect viewer-only loss.
  The primary stream and microphone DRED configuration stay unchanged.

## Fork trimming & hotpath optimizations (`v160-driscord.2`)

- **Dead-weight & static `.bss` trimming (`driscord/trim_third_party.py`, `driscord/build_sdk.sh`):**
  - Stripped VP9 & high-bit-depth libvpx, Perfetto tracing, legacy audio codecs
    (Opus-only), `video_capture_internal_impl`, SCReAM CC (`rtc_include_scream_cc=false`),
    non-H.264 FFmpeg codecs/containers, FFmpeg `h274` Film Grain (`-684 KiB` `.bss`),
    and enabled `CHROMIUM_NO_LOGGING` in release Opus/FFmpeg builds.
  - Linked `test_livekit_media` size dropped from `30.64 MiB` (`1.57 MiB` `.bss`)
    to `27.16 MiB` (`352 KiB` `.bss`, `-77.6%` `.bss`, `-2.24 MiB` `.text`).
- **Post-stream memory retention fixes:**
  - `H264DecoderImpl::Release()` now releases `ffmpeg_buffer_pool_` (reclaiming up to
    32 retained I420 frames immediately on decode stop instead of waiting for destruction).
  - `PacketBuffer::ClearInternal()` shrinks `buffer_` back to `start_buffer_size_`
    after transient packet-loss expansion.
- **`RtpPacketHistory` (`driscord/rtp_history_bench.cc`):**
  - Replaced `std::deque<StoredPacket>` with power-of-two `PacketRing` (reclaiming
    storage on `Reset()`) and deferred `large_payload_packet_` materialization in
    `PaddingMode::kRecentLargePacket` until eviction/replacement.
  - `--verify` is byte-identical (`3,992 B`). On 100k video packets: allocations fell
    `10,006 -> 6` (`-99.94%`), allocated bytes `4.59 MiB -> 189 KiB` (`-96.0%`),
    median CPU `224.9 -> 140.6 ns/pkt` (`-37.5%`).
- **`PrioritizedPacketQueue` (`driscord/pacer_bench.cc`):**
  - Replaced per-stream `std::deque<QueuedPacket>` with power-of-two `PacketFifo`
    and removed per-packet `std::list<Timestamp> enqueue_times_` (computing
    `OldestEnqueueTime()` across active queue heads).
  - `--verify` is byte-identical (`151,583 B`); across the two steps median CPU
    fell to `32.7 ns/pkt` (`voice_only`, `-25%` vs v3), `27.8 ns/pkt` (`camera`,
    `-35%`), `26.1 ns/pkt` (`screen`, `-47%`), `25.9 ns/pkt` (`simulcast`, `-51%`),
    and `-23..24%` on full pacer controller paths.

## Hotpath zero-alloc & FFmpeg `libavutil` trimming (`v160-driscord.4`)

- **`TransportFeedbackAdapter` (`driscord/transport_feedback_bench.cc`):**
  - Replaced `std::map<int64_t, PacketFeedback> history_` with a bounded
    power-of-two `FeedbackRing` (`<= 2048` slots, `<= ~320 KiB`) + `cold_` spill
    for long-lived lost packets, `rtp_to_transport_sequence_number_` with
    `absl::flat_hash_map<uint64_t, int64_t>`, and `InFlightBytesTracker` with
    `absl::InlinedVector`.
  - `--verify` (TWCC, RFC 8888 CCFB, non-RTX retransmits, route switch, `>2048`
    spill recovery) is byte-identical (`6,102 B`). On 100k packets with 2% loss:
    median CPU `595.4 -> 278.1 ns/pkt` (`-53.3%`, `2.14x` faster), allocations
    `233,336 -> 34,128` (`-85.4%`), allocated bytes `46.25 -> 24.93 MiB` (`-46.1%`).
- **`RtpPacketizerH264` (`driscord/h264_packetizer_bench.cc`):**
  - Replaced both per-frame `std::deque` members and intermediate `std::vector`
    allocations (NALU scan + `SplitAboutEqually`) with stack-backed
    `absl::InlinedVector`.
  - `--verify` is byte-identical (`1,043 B`). On 20k 1080p60 frames (186k packets):
    allocations fell `121,002 -> 334` (`-99.72%`), bytes `24.32 MiB -> 256.5 KiB` (`-98.95%`).
- **`PacketRouter` & `SendDelayStats`:**
  - Replaced per-batch `std::set<RtpRtcpInterface*>` with `absl::InlinedVector`,
    and per-video-packet `std::map<uint16_t, Packet>` in `SendDelayStats` with a
    flat ring buffer (0 per-packet allocations).
- **Dead FFmpeg `libavutil` trimming (`driscord/trim_third_party.py`):**
  - Excluded 31+ unreachable FFmpeg objects (FFT/MDCT `tx_float`, `cbrt_data`,
    `camellia`, `aes`, `twofish`, `iamf`, `float_dsp`, `fixed_dsp`, etc.),
    cutting archive `.bss` from `697.2` to `384.3 KiB` (`-312.9 KiB`, `-44.9%`).

## Receive-path, send-path & APM/AEC3 optimizations (`v160-driscord.5`)

- **Receive-path zero-alloc (`driscord/receive_path_bench.cc`, `driscord/neteq_bench.cc`):**
  - `PacketArrivalHistory`: replaced `std::map` + 2× `std::deque` with
    contiguous reusable `PacketQueue` + amortized compaction (`-59%` history
    CPU, `-99.97%` impaired allocs `40,732 -> 12`, `-15.6..-17.0%` full NetEq
    Opus insertion CPU).
  - `PacketLossStats`: replaced 2× `std::set<uint16_t>` with inline 101-slot
    sorted wrap-aware array (`-77..-82%` CPU, `0` heap allocations).
  - `RtpVideoStreamReceiver2`: consolidated `last_seq_num_for_pic_id_` and
    `last_timestamp_for_pic_id_` into `frame_history_` with spare node reuse
    (`-8.4..-16.9%` CPU, `-29.1%` stalled peak RAM).
  - Both `neteq_bench --verify` (`6.34 MiB`) and `receive_path_bench --verify`
    (`601 KiB`) are byte-identical vs `v160-driscord.4`.
- **RTP send-path allocation & COW reduction (`driscord/rtp_video_send_bench.cc`):**
  - `RTPSenderVideo`: reserved packet batch, released unused templates before
    payload writes, moved final `middle_packet`, and prepended RED headers
    in-place instead of cloning a second `RtpPacketToSend`.
  - `RtpSenderEgress`: replaced RED payload before `SetPayloadType` so COW
    copies only the RTP header during FEC prep; `RtpPacket` reserves 4
    extension entries on first write.
  - `--verify` (`24.33 MiB`), `pacer_bench --verify`, and
    `rtp_history_bench --verify` are byte-identical; allocations fell `-6.1%`
    (video), `-26.1%` / `-31.7%` bytes (RED/ULPFEC), and `-21.7%` (audio).
- **AudioProcessing & AEC3 (`driscord/apm_bench.cc`):**
  - `AudioProcessingImpl`: lazily allocates the 100-frame legacy AGC1 render
    queue only when legacy digital AGC1 is active (`-35,096 B` per APM
    instance); skips capture RMS/volume histogram work when
    `!RTC_METRICS_ENABLED`.
  - AEC3: defers matched-filter peak search & overlap tie-breaking to winning
    candidates, fast-paths strict-majority lag aggregation, early-rejects
    ineligible narrowband peaks, and skips disabled dump formatting.
  - `--verify` (`18.64 MiB`) is byte-identical; `-2.6..-5.3%` CPU across all
    11/11 pairs (`-5.28%` instructions), `0` steady-state allocations.

## Audio mixing and Opus recovery (`v160-driscord.6`)

- Stereo mixing processes left and right together. A single input shares its
  immutable RTP metadata. Multiple inputs retain source order and the limiter.
- The stereo decoder warms the same recovery predictor with float output,
  reuses expired DRED storage and shares each frame's payload with its predictor.
  The encoder, 100 ms history window and NetEq playout policy are unchanged.
- On Linux x86-64 (Ryzen 5950X, Clang 23), eight active mono sources with one
  RTP record each took 3.61 instead of 8.08 us per 10 ms mix. Decoding 128 kbps
  mono Opus with DRED to stereo took 67.61 instead of 69.32 us per 20 ms packet,
  with 4.22 instead of 9.12 C++ allocations including packet parsing.
  NetEq, receive path and APM verification outputs matched the prior SDK.

## SDK and RTP processing (`v160-driscord.7`)

- The SDK ships headers for Driscord, including generated headers and the
  Android JNI bridge. Chromium toolchains, sysroots, test trees and optional
  TensorFlow Lite audio APIs are excluded. Add any new consumer dependency to
  the export in `build_sdk.sh` and check its public header in `publish_sdk.py`.
- The bundled dav1d decoder builds only the 8-bit path accepted by WebRTC.
  The archive check also rejects remaining references to 10/12-bit routines.
- The default environment skips allocating RTP, RTCP and audio playout events.
  Explicit loggers still receive events before recording starts.
- H.264 locates Annex B delimiters with `memchr`. AV1 reserves packet space
  based on transmitted OBUs. Compare `h264_packetizer_bench --verify` and
  `rtp_video_send_bench --verify` with the previous SDK using `cmp`.

## Round 6: binary size, video receive, GoogCC/SRTP and post-release RAM (`v160-driscord.8`)

Built on top of `922814e789` (`WebRTC-LowLatencyScreenPacing`). All 11 `--verify`
benchmarks are byte-identical (`cmp` exit 0) against `922814e789`, `tests/pacing.cpp`
passes, and `driscord/codec_trim_verify.cc` verifies all 9 AV1, VP8, H.264 and
MJPEG paths end-to-end.

- **Binary size & static `.bss` trimming (`driscord/trim_third_party.py`, `driscord/build_sdk.sh`):**
  - FFmpeg H.264 8-bit only (reject `bit_depth != 8` in `h264_ps.c`, strip
    9/10/12/14-bit C templates and x86/aarch64 10-bit dispatch, stub `itut35.c`
    / Dolby Vision / HDR10+ / AOM film grain / `crc.c`, compact `codec_desc.c` /
    `options_table.h` / `pixdesc.c`, shrink 4:2:2 CAVLC DC table `32 KiB -> 1 KiB`).
  - `libaom`: strip dead `highbd_{inv,fwd}_txfm_*` (keeping 8-bit `av1_lowbd_fwd_txfm`
    SIMD intact), omit `216 KiB` `.rodata` `wedge_mask_buf` / `smooth_interintra_mask_buf`
    (with stack fallback), drop 10/12-bit ratectrl `.bss` (`-42 KiB`), stub
    `encoder_set_option` / `arg_defs.c`, and stub disabled trellis (`txb_rdopt.c` /
    `av1_optimize_txb_2d_avx2`).
  - `libvpx`: strip remaining VP9-only `vpx_dsp` modules and RTCD bindings;
    `libjpeg_turbo`: strip JPEG encoder Huffman SIMD (`~100 KiB` `.rodata`) while
    keeping 100% of MJPEG decode SIMD.
  - Archive `libwebrtc.a`: `49.42 -> 46.84 MB` (`-2.46 MiB`, `.text` `-1.39 MiB` /
    `-8.11%`, `.rodata` `-402 KiB` / `-9.38%`, `.data.rel.ro` `-92 KiB` / `-28.3%`,
    `.bss` `-105 KiB` / `-27.3%`). Linked `rdp`: `28.65 -> 26.47 MB` (`-2.08 MiB`,
    `.bss` `-29.5%`). Linked `driscord_client`: `116.22 -> 114.39 MB` (`-1.74 MiB`,
    `.bss` `-106 KiB` / `-17.3%`).
- **Video receive, NACK, FrameBuffer, RtpDemuxer, RTCP (`driscord/nack_framebuffer_bench.cc`):**
  - `NackRequester` in-order fast path + flat sorted vector with `head_` offset
    and packed `NackInfo`; `FrameBuffer` 8-slot `node_type` spare cache + 1-frame
    fast paths; `RtpDemuxer` zero-copy `GetRawExtension` + transparent lookup +
    1-entry MRU + `absl::flat_hash_map` SSRC cache; `RTCPReceiver` stack flags +
    `InlinedVector` batches.
  - 5-round alternating medians on pinned CPU 2 (Linux x86-64, Clang 23):
    `nack_inorder` `8.96 -> 2.91 ns/op` (`-67.5%`), `nack_loss_burst` `13.89 -> 6.25 ns/op`
    (`-55.0%`, allocs `8,571 -> 13`), `framebuffer_inorder` `56.68 -> 29.57 ns/op`
    (`-47.8%`, `0` allocs), `framebuffer_svc_ooo` `109.83 -> 96.64 ns/op` (`-12.0%`,
    `0` allocs), `demux_ssrc_steady` `60.50 -> 10.27 ns/op` (`-83.0%`, `0` allocs),
    `demux_mid_rsid_ext` `134.75 -> 31.29 ns/op` (`-76.8%`, `0` allocs),
    `rtcp_twcc_rr` `-10.0%` CPU / `-43.1%` alloc bytes, `rtcp_sr_nack_pli` `-8.5%` CPU /
    `-52.2%` alloc bytes.
- **GoogCC, DelayBasedBwe, SRTP/ICE transport & post-release RAM (`driscord/googcc_transport_bench.cc`):**
  - `GoogCcNetworkController` + `DelayBasedBwe` span overload (removes redundant
    `SortedByReceiveTime()` copy+sort), ring buffers in `RobustThroughputEstimator`,
    `TrendlineEstimator`, `SendSideBandwidthEstimation`, and `feedback_max_rtts_`,
    zero-alloc `LossBasedBweV2` / `ProbeBitrateEstimator` / `ProbeController`.
  - `RtpTransport::DemuxPacket` static 12-byte `RtpPacketReceived` template avoids
    per-packet 1,500 B `CopyOnWriteBuffer` allocation; `Connection::OnReadPacket`
    inline RFC 5389 STUN pre-filter skips `IceMessage` setup on RTP/RTCP packets.
  - `LibvpxVp8Encoder::Release()` frees `scaled_buffer_pools_` + `img_wrap`
    (post-`Release()` retained RAM `987.1 -> 14.1 KiB`, `-98.6%`); `Dav1dDecoder::Decode()`
    uses stack `Dav1dPicture` (`-25%` allocs, `-42.2%` bytes, `-4.9%` CPU);
    `LibaomAv1Encoder::Release()` and `VideoStreamEncoderImpl::ShutdownOnEncoderQueue()`
    clear retained buffers.
  - 5-round alternating medians on pinned CPU 2: `googcc_clean_10k` `5352 -> 3344 ns/fb`
    (`-37.5%`, internal allocs `195,573 -> 2`), `googcc_loss_10k` `5422 -> 3678 ns/fb`
    (`-32.2%`, internal allocs `203,949 -> 2`), `delay_bwe_direct` `1157 -> 847 ns/fb`
    (`-26.8%`, `61,785 -> 0` allocs), `srtp_transport_50k` `-3.2%` CPU (incl. AEAD-GCM),
    allocs `-50.0%`, bytes `-55.3%`.

## Round 7: pure RTC engine (no desktop_capture/ADM/libgav1), pooled AudioFrame and UDP recvmmsg (`v160-driscord.9`)

- **Native decoupling (`webrtc.gni`, `modules/audio_device/`, `driscord/build_sdk.sh`):**
  - Added `rtc_include_desktop_capture=false` (+ `rtc_use_pipewire=false`,
    `rtc_use_x11=false`) and `rtc_include_internal_audio_device=false` (retaining
    `AudioDeviceDummy` / `TestAudioDeviceModule` for `kDummyAudio` and tests),
    stripping all WebRTC screen capture, PipeWire, X11, and platform ADM backends
    (Linux ALSA/Pulse, Windows WASAPI/ADM2, macOS CoreAudio).
  - Replaced `third_party/libgav1` (`~200 KiB`) in `modules/video_coding/utility/av1_qp_parser.cc`
    with a self-contained AV1 OBU header `base_q_idx` parser verified against
    6 unit-test bitstreams and 36 real `libaom`-encoded keyframes/delta frames.
  - Archive `libwebrtc.a`: `46.84 -> 45.77 MB` (`-1.02 MiB` vs `v160-driscord.8`,
    `-3.48 MiB` cumulative vs `922814e789`; `.text` `-206.5 KiB`, `.rodata`
    `-53.8 KiB`, `.data.rel.ro` `-25.2 KiB`). Extended `llvm-nm` archive gate
    rejects any `DesktopCapturer`, `SharedScreenCastStream`, `pw_stream_`,
    `libgav1`, or internal platform ADM symbols.
- **Hotpath optimizations (`driscord/round7_bench.cc`):**
  - Pooled `AudioFrame` recycling across `AudioTransportImpl` -> `ChannelSend`
    plus 48 kHz zero-resample fast path: `audio_capture_1sender` allocs
    `10,313 -> 313` (`-97.0%`), bytes `77.52 MB -> 160 KB` (`-99.79%`), CPU
    `1919 -> 1770 ns/frame` (`-7.8%`); `audio_capture_2senders` `-8.4%` CPU,
    bytes `155.04 MB -> 320 KB` (`-99.79%`); `audio_playout_48k_st` `0` allocs.
  - Linux UDP `recvmmsg` batching in `PhysicalSocketServer` / `AsyncUDPSocket`
    (preserving `SCM_TIMESTAMP` and ECN markings): `udp_burst_16` `2514 -> 1685 ns/pkt`
    (`-33.0%`, `16x` fewer `epoll_wait` wakeups), `udp_burst_32` `2496 -> 1596 ns/pkt`
    (`-36.1%`, `32x` fewer wakeups), `0` allocs. All 12 `--verify` traces match
    `v160-driscord.8` byte-for-byte (`cmp` exit 0).
