# Driscord WebRTC

The fork retains Google WebRTC history through `b9d8abadc582c0e2980fff664ab24fd3f1781625`.
The next four commits through `d4a3a409f3` import the common, Linux,
Windows and Android changes from Driscord `df22ef0a`. They include stereo RED, Opus
DRED, VP8 buffer reuse, desktop capture and platform build fixes.

Driscord pins a full commit in `third_party/google_webrtc_revision.txt`.
Use its `scripts/build_google_webrtc.sh` for the SDK. It handles depot_tools,
the Opus 1.6.1 build and two platform patches for Chromium's separate
`src/build` repository. Keep DEPS and the nested checkouts in sync when rolling
upstream. Promote a new pin only on the integration branch after comparison.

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
