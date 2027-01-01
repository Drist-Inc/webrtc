#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRISCORD_DIR="$REPO_ROOT/driscord"

die() {
    echo "ERROR: $*" >&2
    exit 1
}

export LC_ALL=C
export DEPOT_TOOLS_UPDATE=0
shopt -s nullglob

TARGET="${DRISCORD_WEBRTC_TARGET:-linux}"
SKIP_SYNC="${DRISCORD_WEBRTC_SKIP_SYNC:-0}"
PREPARE_CI=""
if (( $# )); then
    [[ $# == 3 && "$1" == --prepare-ci && ( "$2" == desktop || "$2" == android ) ]] \
        || die "usage: $0 --prepare-ci {desktop|android} EXISTING_VOLUME"
    [[ "$SKIP_SYNC" == 0 ]] || die "--prepare-ci needs network access and DRISCORD_WEBRTC_SKIP_SYNC=0"
    [[ -d "$3" ]] || die "cannot access CI volume $3"
    volume="$(CDPATH= cd -- "$3" && pwd -P)" || die "cannot access CI volume $3"
    PREPARE_CI="$2"
    if [[ "$PREPARE_CI" == desktop ]]; then
        TARGET=linux
        [[ ! -L "$volume/fork" ]] || die "refusing to prepare through symlink $volume/fork"
        DRISCORD_WEBRTC_CHECKOUT_ROOT="$volume/fork/tree"
    else
        TARGET=android
        DRISCORD_WEBRTC_CHECKOUT_ROOT="$volume/tree-android-fork"
    fi
fi
PATCH_ROOT="$DRISCORD_DIR/patches"
OPUS_BUILD_GN="$DRISCORD_DIR/opus/BUILD.gn"
DEPOT_TOOLS_REVISION="$(tr -d '[:space:]' < "$DRISCORD_DIR/depot_tools_revision.txt")"
REVISION="${DRISCORD_WEBRTC_REVISION:-$(git -C "$REPO_ROOT" rev-parse HEAD)}"
[[ "$REVISION" =~ ^[a-f0-9]{40}$ ]] || die "expected a full 40-char WebRTC commit, got '$REVISION'"

WEBRTC_BUILD_PATCHES=("$PATCH_ROOT"/common/build/*.patch "$PATCH_ROOT"/"$TARGET"/build/*.patch)
DEPOT_TOOLS_DIR="${DRISCORD_DEPOT_TOOLS_DIR:-$REPO_ROOT/.cache/depot_tools}"
CHECKOUT_ROOT="${DRISCORD_WEBRTC_CHECKOUT_ROOT:-$REPO_ROOT/.cache/webrtc-checkout}"
SOURCE_DIR="$CHECKOUT_ROOT/src"
LLVM_DIR="$SOURCE_DIR/third_party/llvm-build/Release+Asserts"
WINDOWS_BUILTINS="windows/clang_rt.builtins-x86_64.lib"
MACOS_BUILTINS="darwin/libclang_rt.osx.a"

check_checkout() {
    local dir="$1" top
    [[ -d "$dir" ]] || die "missing checkout directory $dir (target=$TARGET, uid=$UID). Check the WebRTC volume mount"
    [[ -x "$dir" && -r "$dir" ]] || die "cannot access checkout directory $dir (uid=$UID)"
    [[ -e "$dir/.git" ]] || die "missing Git metadata at $dir/.git. Restore the prepared checkout on the CI host"
    top="$(git -C "$dir" rev-parse --show-toplevel)" || die "cannot resolve Git root at $dir (uid=$UID)"
    [[ "$top" -ef "$dir" ]] || die "unexpected Git root '$top' for $dir"
}

check_source() {
    check_checkout "$SOURCE_DIR"
    local actual
    actual="$(git -C "$SOURCE_DIR" rev-parse HEAD)"
    [ "$actual" = "$REVISION" ] || die "expected WebRTC fork $REVISION, got $actual"
    git -C "$SOURCE_DIR" diff --quiet HEAD -- || die "WebRTC checkout has local modifications"
    check_checkout "$SOURCE_DIR/build"
    local build_revision
    build_revision="$(sed -nE 's|.*chromium/src/build@([0-9a-f]{40}).*|\1|p' "$SOURCE_DIR/DEPS")"
    [ "$build_revision" = "$(git -C "$SOURCE_DIR/build" rev-parse HEAD)" ] \
        || die "Chromium build checkout does not match fork DEPS ($build_revision)"
}

compiler_builtins() {
    local files=("$LLVM_DIR"/lib/clang/*/lib/"$1")
    [[ ${#files[@]} == 1 && -f "${files[0]}" ]] || die "expected one $1 runtime in $LLVM_DIR/lib/clang"
    printf '%s\n' "${files[0]}"
}

export CCACHE_BASEDIR="$CHECKOUT_ROOT" CCACHE_NOHASHDIR=1
if [[ -z "$PREPARE_CI" ]]; then
    command -v ccache >/dev/null || die "ccache is required"
fi

case "$TARGET" in
linux)
    OUT_DIR="${DRISCORD_WEBRTC_OUT_DIR:-$SOURCE_DIR/out/driscord-release}"
    SDK_ROOT="${DRISCORD_WEBRTC_SDK_ROOT:-$REPO_ROOT/.cache/webrtc-sdk-linux}"
    GCLIENT_TARGET_OS=""
    GN_TARGET_ARGS='rtc_use_pipewire=false
rtc_use_x11=false'
    OUT_NAME="driscord-release"
    ARCHIVE_NAME="libwebrtc.a"
    BUILTINS_NAME=""
    ;;
windows)
    OUT_DIR="${DRISCORD_WEBRTC_OUT_DIR:-$SOURCE_DIR/out/driscord-release-win}"
    SDK_ROOT="${DRISCORD_WEBRTC_SDK_ROOT:-$REPO_ROOT/.cache/webrtc-sdk-windows}"
    MSVC_SYSROOT="${DRISCORD_MSVC_SYSROOT:?the windows target needs DRISCORD_MSVC_SYSROOT}"
    MSVC_SYSROOT="$(cd "$MSVC_SYSROOT" && pwd)"
    for probe in "VC/Tools/MSVC" "Windows Kits/10/bin/SetEnv.x64.json"; do
        [ -e "$MSVC_SYSROOT/$probe" ] \
            || die "$MSVC_SYSROOT is not a packaged MSVC sysroot: $probe is missing"
    done
    GCLIENT_TARGET_OS="win"
    GN_TARGET_ARGS='target_os="win"
target_cpu="x64"'
    OUT_NAME="driscord-release-win"
    ARCHIVE_NAME="webrtc.lib"
    BUILTINS_NAME="$WINDOWS_BUILTINS"
    ;;
mac)
    OUT_DIR="${DRISCORD_WEBRTC_OUT_DIR:-$SOURCE_DIR/out/driscord-release-mac}"
    SDK_ROOT="${DRISCORD_WEBRTC_SDK_ROOT:-$REPO_ROOT/.cache/webrtc-sdk-mac}"
    MACOS_SDK="${DRISCORD_MACOS_SDK:?the mac target needs DRISCORD_MACOS_SDK}"
    MACOS_SDK="$(cd "$MACOS_SDK" && pwd)"
    for probe in "SDKSettings.json"; do
        [ -e "$MACOS_SDK/$probe" ] \
            || die "$MACOS_SDK is not a macOS SDK: $probe is missing"
    done
    MACOS_SDK_VERSION="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["Version"])' \
        "$MACOS_SDK/SDKSettings.json")"
    MACOS_SDK_BUILD="$(python3 -c 'import plistlib,sys
try:
    with open(sys.argv[1], "rb") as f:
        print(plistlib.load(f)["ProductBuildVersion"])
except OSError:
    print("")' "$MACOS_SDK/System/Library/CoreServices/SystemVersion.plist")"
    GCLIENT_TARGET_OS="mac"
    GN_TARGET_ARGS="target_os=\"mac\"
target_cpu=\"arm64\"
mac_sdk_official_version=\"$MACOS_SDK_VERSION\"
mac_sdk_official_build_version=\"$MACOS_SDK_BUILD\""
    OUT_NAME="driscord-release-mac"
    ARCHIVE_NAME="libwebrtc.a"
    BUILTINS_NAME="$MACOS_BUILTINS"
    ;;
android)
    GCLIENT_TARGET_OS="android"
    OUT_DIR="${DRISCORD_WEBRTC_OUT_DIR:-$SOURCE_DIR/out/driscord-release-android}"
    SDK_ROOT="${DRISCORD_WEBRTC_SDK_ROOT:-$REPO_ROOT/.cache/webrtc-sdk-android}"
    if [[ -z "$PREPARE_CI" ]]; then
        ANDROID_NDK="${ANDROID_NDK_ROOT:?the android target needs ANDROID_NDK_ROOT (NDK 27.2.12479018)}"
        ANDROID_NDK="$(cd "$ANDROID_NDK" && pwd)"
        [ -f "$ANDROID_NDK/source.properties" ] || die "Android NDK source.properties is missing"
        ANDROID_NDK_REVISION="$(sed -n 's/^Pkg.Revision[[:space:]]*=[[:space:]]*//p' \
            "$ANDROID_NDK/source.properties" | tr -d '\r[:space:]')"
        [ "$ANDROID_NDK_REVISION" = 27.2.12479018 ] \
            || die "Android NDK 27.2.12479018 is required to match the Qt kit; got $ANDROID_NDK_REVISION"
        GN_TARGET_ARGS="target_os=\"android\"
target_cpu=\"arm64\"
android_ndk_root=\"$ANDROID_NDK\"
default_min_sdk_version=28
android_ndk_api_level=28
android_static_analysis=\"off\"
rtc_use_x11=false
rtc_use_pipewire=false
rtc_enable_android_aaudio=false
rtc_use_h264=true
rtc_include_dav1d_in_internal_decoder_factory=true"
    fi
    OUT_NAME="driscord-release-android"
    ARCHIVE_NAME="libwebrtc.a"
    BUILTINS_NAME="linux/libclang_rt.builtins-aarch64-android.a"
    ;;
*)
    die "DRISCORD_WEBRTC_TARGET must be 'linux', 'windows', 'mac' or 'android', got '$TARGET'"
    ;;
esac

GCLIENT_JOBS="${DRISCORD_GCLIENT_JOBS:-8}"
GCLIENT_SYNC_ARGS=()
if [ "$TARGET" = android ]; then
    GCLIENT_SYNC_ARGS=(--no-history --shallow)
fi
NINJA_JOBS="${DRISCORD_NINJA_JOBS:-}"

if [[ -n "$PREPARE_CI" ]]; then
    [[ ! -L "$CHECKOUT_ROOT" && ! -L "$CHECKOUT_ROOT.driscord-build.lock" ]] \
        || die "refusing to prepare through symlink at $CHECKOUT_ROOT"
fi
if [[ "$SKIP_SYNC" == 1 ]]; then
    [[ -d "$CHECKOUT_ROOT" ]] || die "missing checkout directory $CHECKOUT_ROOT. Check the WebRTC volume mount"
else
    mkdir -p "$CHECKOUT_ROOT"
fi
exec 9>>"$CHECKOUT_ROOT.driscord-build.lock"
flock 9

if [[ -n "$PREPARE_CI" ]]; then
    first="$(find "$CHECKOUT_ROOT" -mindepth 1 -maxdepth 1 -print -quit)"
    [[ -z "$first" ]] || die "refusing to prepare non-empty checkout $CHECKOUT_ROOT"
    DEPOT_TOOLS_DIR="$CHECKOUT_ROOT/depot_tools"
elif [[ "$SKIP_SYNC" == 1 ]]; then
    # Validate both mounts before restoring leftovers from an interrupted build.
    check_checkout "$SOURCE_DIR"
    check_checkout "$SOURCE_DIR/build"
fi

OPUS_DIR="$SOURCE_DIR/third_party/opus"
OPUS_STOCK="$CHECKOUT_ROOT/.driscord-opus-stock"
OPUS_STAGING="$CHECKOUT_ROOT/.driscord-opus-staging"
TRIM_STATE="$CHECKOUT_ROOT/.driscord-trimmed-third-party"
restore_third_party() {
    if [[ -d "$OPUS_STOCK" ]]; then
        rm -rf "$OPUS_DIR"
        mv "$OPUS_STOCK" "$OPUS_DIR"
    fi
    rm -rf "$OPUS_STAGING"
    if [[ -d "$TRIM_STATE" && -d "$SOURCE_DIR" ]]; then
        python3 "$DRISCORD_DIR/trim_third_party.py" restore "$SOURCE_DIR" "$TRIM_STATE"
    fi
}
if [[ -z "$PREPARE_CI" ]]; then
    restore_third_party
fi

APPLIED_BUILD_PATCH_DIR="$CHECKOUT_ROOT/.driscord-applied-build-patches"
if [[ -z "$PREPARE_CI" && -e "$SOURCE_DIR/build/.git" ]]; then
    check_checkout "$SOURCE_DIR/build"
    git -C "$SOURCE_DIR/build" update-index -q --refresh || true
    if [ -d "$APPLIED_BUILD_PATCH_DIR" ]; then
        STAMPED_BUILD_PATCHES=("$APPLIED_BUILD_PATCH_DIR"/*.patch)
        for ((patch_index = ${#STAMPED_BUILD_PATCHES[@]} - 1; patch_index >= 0; --patch_index)); do
            patch="${STAMPED_BUILD_PATCHES[$patch_index]}"
            if git -C "$SOURCE_DIR/build" apply --reverse --index --check "$patch" 2>/dev/null; then
                git -C "$SOURCE_DIR/build" apply --reverse --index "$patch"
            elif ! git -C "$SOURCE_DIR/build" apply --index --check "$patch" 2>/dev/null; then
                die "nested build checkout has local modifications conflicting with $(basename "$patch")"
            fi
        done
        rm -rf "$APPLIED_BUILD_PATCH_DIR"
    fi
    ALL_BUILD_PATCHES=("$PATCH_ROOT"/*/build/*.patch)
    for ((patch_index = ${#ALL_BUILD_PATCHES[@]} - 1; patch_index >= 0; --patch_index)); do
        patch="${ALL_BUILD_PATCHES[$patch_index]}"
        if git -C "$SOURCE_DIR/build" apply --reverse --index --check "$patch" 2>/dev/null; then
            git -C "$SOURCE_DIR/build" apply --reverse --index "$patch"
        fi
    done
    git -C "$SOURCE_DIR/build" diff --quiet HEAD -- || die "Chromium build has local modifications"
fi

fetch_revision() {
    if git -C "$SOURCE_DIR" cat-file -e "$REVISION^{commit}" 2>/dev/null; then
        return 0
    fi
    if [ -n "${GITHUB_SERVER_URL:-}" ] && [ -n "${GITHUB_REPOSITORY:-}" ] && [ -n "${DRISCORD_GIT_TOKEN:-}" ]; then
        local auth remote
        auth="Authorization: basic $(printf 'x-access-token:%s' "$DRISCORD_GIT_TOKEN" | base64 -w0)"
        remote="${GITHUB_SERVER_URL%/}/${GITHUB_REPOSITORY}.git"
        git -C "$SOURCE_DIR" -c http.extraheader="$auth" fetch --no-tags "$remote" "$REVISION" \
            || git -C "$SOURCE_DIR" -c http.extraheader="$auth" fetch --no-tags "$remote" "${GITHUB_REF:-main}"
        return 0
    fi
    if [ -f "$REPO_ROOT/.git/shallow" ]; then
        die "local repo $REPO_ROOT is shallow; pass GITHUB_SERVER_URL/GITHUB_REPOSITORY/DRISCORD_GIT_TOKEN or unshallow $REPO_ROOT"
    fi
    git -C "$SOURCE_DIR" -c protocol.file.allow=always fetch --no-tags "$REPO_ROOT" "$REVISION"
}

if [ "$SKIP_SYNC" = 1 ]; then
    git -C "$SOURCE_DIR" diff --quiet HEAD -- || die "WebRTC checkout has local modifications"
    if [ "$(git -C "$SOURCE_DIR" rev-parse HEAD)" != "$REVISION" ]; then
        fetch_revision
        git -C "$SOURCE_DIR" checkout --detach "$REVISION"
    fi
    check_source
else
    if [ ! -x "$DEPOT_TOOLS_DIR/gclient" ]; then
        git clone --no-checkout --filter=blob:none \
            https://chromium.googlesource.com/chromium/tools/depot_tools.git "$DEPOT_TOOLS_DIR"
    fi
    if ! git -C "$DEPOT_TOOLS_DIR" cat-file -e "$DEPOT_TOOLS_REVISION^{commit}" 2>/dev/null; then
        git -C "$DEPOT_TOOLS_DIR" fetch --depth=1 origin "$DEPOT_TOOLS_REVISION"
    fi
    git -C "$DEPOT_TOOLS_DIR" checkout --detach --force "$DEPOT_TOOLS_REVISION"
    export PATH="$DEPOT_TOOLS_DIR:$PATH"
    if [ ! -e "$SOURCE_DIR" ]; then
        git -c protocol.file.allow=always clone --no-checkout "$REPO_ROOT" "$SOURCE_DIR"
    fi
    fetch_revision
    git -C "$SOURCE_DIR" checkout --detach "$REVISION"
    (cd "$CHECKOUT_ROOT" && "$DEPOT_TOOLS_DIR/gclient" config --name=src --unmanaged \
        --custom-var=checkout_configuration=small "$REPO_ROOT")
    if [[ "$PREPARE_CI" == desktop ]]; then
        printf 'target_os = ["win", "mac"]\n' >> "$CHECKOUT_ROOT/.gclient"
    elif [ -n "$GCLIENT_TARGET_OS" ]; then
        printf 'target_os = ["%s"]\n' "$GCLIENT_TARGET_OS" >> "$CHECKOUT_ROOT/.gclient"
    fi
    if [ "$TARGET" = android ]; then
        python3 - "$CHECKOUT_ROOT/.gclient" <<'EOF'
from pathlib import Path
import re
import sys

path = Path(sys.argv[1])
contents, changed = re.subn(r'("custom_deps"\s*:\s*)\{\s*\}',
                          r'\1{"src/third_party/rust-toolchain": None}',
                          path.read_text(), count=1)
if changed != 1:
    raise SystemExit("Unexpected gclient custom_deps format")
path.write_text(contents)
EOF
    fi
    (cd "$CHECKOUT_ROOT" && "$DEPOT_TOOLS_DIR/gclient" sync --nohooks \
        "${GCLIENT_SYNC_ARGS[@]}" -j"$GCLIENT_JOBS")
    check_source
fi

opus_archive="$CHECKOUT_ROOT/opus-1.6.1.tar.gz"
opus_checksum() {
    local sha=6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1
    printf '%s  %s\n' "$sha" "$1" | sha256sum --check --status
}
cache_opus() {
    if opus_checksum "$opus_archive" 2>/dev/null; then
        return
    fi
    local url=https://downloads.xiph.org/releases/opus/opus-1.6.1.tar.gz
    if [[ -n "${CI_FETCH_URL:-}" ]]; then
        url="${CI_FETCH_URL%/}/${url#https://}"
    fi
    mkdir -p "$OPUS_STAGING"
    curl -fsSL --retry 2 "$url" -o "$OPUS_STAGING/opus.tar.gz"
    opus_checksum "$OPUS_STAGING/opus.tar.gz" || die "Opus source checksum mismatch"
    mv "$OPUS_STAGING/opus.tar.gz" "$opus_archive"
}

if [[ -n "$PREPARE_CI" ]]; then
    for tool in "$SOURCE_DIR/buildtools/linux64/gn" "$SOURCE_DIR/third_party/ninja/ninja" \
                "$LLVM_DIR"/bin/{clang,clang++,llvm-nm}; do
        [[ -f "$tool" && -x "$tool" ]] || die "missing executable $tool"
    done
    if [[ "$PREPARE_CI" == desktop ]]; then
        compiler_builtins "$WINDOWS_BUILTINS" >/dev/null
        compiler_builtins "$MACOS_BUILTINS" >/dev/null
    else
        compiler_builtins "$BUILTINS_NAME" >/dev/null
    fi
    trap restore_third_party EXIT
    cache_opus
    echo "==> Prepared $PREPARE_CI WebRTC checkout at $CHECKOUT_ROOT ($REVISION)"
    exit 0
fi

for patch in "${WEBRTC_BUILD_PATCHES[@]}"; do
    if ! git -C "$SOURCE_DIR/build" apply --index --check "$patch" 2>/dev/null; then
        die "cannot safely apply nested build patch $(basename "$patch")"
    fi
done
rm -rf "$APPLIED_BUILD_PATCH_DIR"
if ((${#WEBRTC_BUILD_PATCHES[@]} > 0)); then
    mkdir -p "$APPLIED_BUILD_PATCH_DIR"
    patch_ordinal=0
    for patch in "${WEBRTC_BUILD_PATCHES[@]}"; do
        git -C "$SOURCE_DIR/build" apply --index "$patch"
        patch_ordinal=$((patch_ordinal + 1))
        cp "$patch" "$APPLIED_BUILD_PATCH_DIR/$(printf '%03d-%s' "$patch_ordinal" "$(basename "$patch")")"
    done
fi

trap restore_third_party EXIT
python3 "$DRISCORD_DIR/trim_third_party.py" apply "$SOURCE_DIR" "$TRIM_STATE"
cache_opus
mkdir -p "$OPUS_STAGING/src"
tar -xzf "$opus_archive" -C "$OPUS_STAGING/src" --strip-components=1
cp "$OPUS_BUILD_GN" "$OPUS_STAGING/BUILD.gn"
mv "$OPUS_DIR" "$OPUS_STOCK"
mv "$OPUS_STAGING" "$OPUS_DIR"

python3 "$SOURCE_DIR/build/util/lastchange.py" \
    -o "$SOURCE_DIR/build/util/LASTCHANGE"

if [ "$TARGET" = windows ]; then
    python3 - "$SOURCE_DIR" "$MSVC_SYSROOT" <<'EOF'
import json
import sys

source_dir, sysroot = sys.argv[1:3]
sys.path.insert(0, source_dir + "/build")
import vs_toolchain

with open(source_dir + "/build/win_toolchain.json", "w") as f:
    json.dump(
        {
            "path": sysroot,
            "version": vs_toolchain.GetVisualStudioVersion(),
            "win_sdk": sysroot + "/Windows Kits/10",
            "wdk": "",
            "runtime_dirs": [],
        },
        f,
    )
EOF
fi

if [ "$TARGET" = mac ]; then
    export FORCE_MAC_TOOLCHAIN=1
    XCODE_STUB="$SOURCE_DIR/build/mac_files/xcode_binaries/Contents"
    mkdir -p "$XCODE_STUB"
    cat > "$XCODE_STUB/version.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleShortVersionString</key>
	<string>27.2</string>
	<key>ProductBuildVersion</key>
	<string>18C55</string>
</dict>
</plist>
EOF
    SDK_LINK_DIR="$XCODE_STUB/Developer/Platforms/MacOSX.platform/Developer/SDKs"
    mkdir -p "$SDK_LINK_DIR"
    rm -f "$SDK_LINK_DIR/MacOSX$MACOS_SDK_VERSION.sdk"
    ln -s "$MACOS_SDK" "$SDK_LINK_DIR/MacOSX$MACOS_SDK_VERSION.sdk"
fi

GN_ARGS=$(cat <<'EOF'
is_debug=false
is_component_build=false
rtc_include_tests=false
rtc_build_examples=false
rtc_build_tools=false
rtc_enable_protobuf=false
treat_warnings_as_errors=false
use_custom_libcxx=false
use_sysroot=false
symbol_level=0
proprietary_codecs=true
ffmpeg_branding="Chrome"
rtc_use_h265=false
rtc_libvpx_build_vp9=false
rtc_include_legacy_audio_codecs=false
rtc_include_internal_audio_device=false
rtc_include_desktop_capture=false
rtc_include_video_capture=false
rtc_include_scream_cc=false
rtc_disable_trace_events=true
rtc_disable_metrics=true
rtc_rust=false
enable_rust=false
cc_wrapper="ccache"
EOF
)

if [ -n "$GN_TARGET_ARGS" ]; then
    GN_ARGS="$GN_ARGS
$GN_TARGET_ARGS"
fi

echo "==> Generating GN build ($TARGET @ $REVISION)..."
"$SOURCE_DIR/buildtools/linux64/gn" gen "$OUT_DIR" \
    --root="$SOURCE_DIR" --args="$GN_ARGS"

BUILD_TARGETS=(webrtc)
if [ "$TARGET" = android ]; then
    BUILD_TARGETS=(webrtc sdk/android:libwebrtc)
fi

"$SOURCE_DIR/third_party/ninja/ninja" -C "$OUT_DIR" -t commands "${BUILD_TARGETS[@]}" | python3 -c '
import re
import sys

compiler = re.compile(r"\bclang(?:\+\+|-cl)?(?=\s)")
source = re.compile(r"""\s(?:-c|/c)\s+"?[^"\s]+\.(?:c|cc|cpp|cxx|m|mm)"?(?=\s|$)""")
count = 0
for command in sys.stdin:
    if compiler.search(command) and source.search(command):
        count += 1
        if not re.search(r"(?:^|\s)ccache\s", command):
            raise SystemExit("GN generated a compiler invocation without ccache")
if not count:
    raise SystemExit("No compiler commands found in the generated WebRTC build")
print(f"Verified ccache in {count} WebRTC compiler commands")
'

echo "==> Building ${BUILD_TARGETS[*]}..."
"$SOURCE_DIR/third_party/ninja/ninja" -C "$OUT_DIR" \
    ${NINJA_JOBS:+-j"$NINJA_JOBS"} "${BUILD_TARGETS[@]}"

ARCHIVE="$OUT_DIR/obj/$ARCHIVE_NAME"
[ -f "$ARCHIVE" ] || die "GN completed but $ARCHIVE was not produced"
# Include undefined symbols so dangling high-bit-depth or stripped-module references fail here too.
"$SOURCE_DIR/third_party/llvm-build/Release+Asserts/bin/llvm-nm" --quiet -gj "$ARCHIVE" \
    | awk '/^_?dav1d_.*_8bpc/ { low=1 }
           /^_?dav1d_.*_16bpc/ { high_dav1d=1 }
           /^_?av1_highbd_inv_txfm_add_(sse4_1|avx2|neon)$/ { high_aom=1 }
           /^_?ff_h264_.*_10_(mmxext|sse2|ssse3|sse4|avx)$/ { high_h264=1 }
           /DesktopCapturer/ { desktop_cap=1 }
           /SharedScreenCastStream/ { screencast=1 }
           /pw_stream_/ { pipewire=1 }
           /libgav1/ { gav1=1 }
           /AudioDeviceLinux(Pulse|ALSA)|AudioDeviceMac|AudioDeviceWindowsCore/ { internal_adm=1 }
           END { exit !(low && !high_dav1d && !high_aom && !high_h264 &&
                        !desktop_cap && !screencast && !pipewire && !gav1 &&
                        !internal_adm) }' \
    || die "Expected only 8-bit dav1d/H.264, lowbd libaom, and no desktop_capture/pipewire/libgav1/internal_adm in $ARCHIVE"
if [ "$TARGET" = android ]; then
    cp "$OUT_DIR/lib.java/sdk/android/libwebrtc.jar" "$OUT_DIR/libwebrtc.jar"
fi

SDK_STAGING="$SDK_ROOT.staging"
rm -rf "$SDK_STAGING"
mkdir -p "$SDK_STAGING/src"
(
    cd "$SOURCE_DIR"
    # Export the Driscord include tree without Chromium's toolchains and sysroots.
    find api audio call common_audio common_video logging media modules net p2p pc \
        rtc_base sdk stats system_wrappers video \
        third_party/abseil-cpp/absl third_party/boringssl/src/include \
        third_party/dav1d/libdav1d/include third_party/jni_zero \
        third_party/libaom/source/libaom/aom third_party/libvpx/source/libvpx/vpx \
        third_party/libyuv/include third_party/openh264/src/codec/api/wels \
        third_party/opus/src/include third_party/pffft/src third_party/sframe/src/include \
        \( -name test -o -name testing -o -name neural_residual_echo_estimator \) -prune -o \
        -type f ! -path api/audio/tflite_model_handle.h \
        ! -path api/audio/neural_residual_echo_estimator_creator.h \
        \( -name '*.h' -o -name '*.hpp' -o -name '*.inc' \
        -o -name '*.inl' -o -name '*.def' \) -print0 \
        | tar --null --files-from=- -cf - \
        | tar -xf - -C "$SDK_STAGING/src"
)

OUT_REL="out/$OUT_NAME"
mkdir -p "$SDK_STAGING/src/$OUT_REL/obj"
(
    cd "$OUT_DIR"
    find gen -type f \
        \( -name '*.h' -o -name '*.hpp' -o -name '*.inc' \
        -o -name '*.inl' -o -name '*.def' \) -print0 \
        | tar --null --files-from=- -cf -
) | tar -xf - -C "$SDK_STAGING/src/$OUT_REL"

cp "$ARCHIVE" "$SDK_STAGING/src/$OUT_REL/obj/$ARCHIVE_NAME"
if [ "$TARGET" = android ]; then
    cp "$OUT_DIR/lib.java/sdk/android/libwebrtc.jar" "$SDK_STAGING/src/$OUT_REL/libwebrtc.jar"
fi
cp "$OUT_DIR/args.gn" "$SDK_STAGING/src/$OUT_REL/args.gn"

printf '%s\n' "$REVISION" > "$SDK_STAGING/src/$OUT_REL/driscord-sdk-revision"
(cd "$SDK_STAGING/src/$OUT_REL/obj" && sha256sum "$ARCHIVE_NAME") \
    > "$SDK_STAGING/src/$OUT_REL/driscord-sdk.sha256"
if [ "$TARGET" = android ]; then
    (cd "$SDK_STAGING/src/$OUT_REL" && sha256sum libwebrtc.jar) \
        >> "$SDK_STAGING/src/$OUT_REL/driscord-sdk.sha256"
fi
if [ -n "$BUILTINS_NAME" ]; then
    BUILTINS="$(compiler_builtins "$BUILTINS_NAME")"
    cp "$BUILTINS" "$SDK_STAGING/src/$OUT_REL/obj/$(basename "$BUILTINS_NAME")"
    (cd "$SDK_STAGING/src/$OUT_REL/obj" && sha256sum "$(basename "$BUILTINS_NAME")") \
        >> "$SDK_STAGING/src/$OUT_REL/driscord-sdk.sha256"
fi

rm -rf "$SDK_ROOT"
mv "$SDK_STAGING" "$SDK_ROOT"
echo "==> WebRTC binary SDK ready: $SDK_ROOT"

if [ -n "${DRISCORD_WEBRTC_TARBALL:-}" ]; then
    mkdir -p "$(dirname "$DRISCORD_WEBRTC_TARBALL")"
    TARBALL="$(cd "$(dirname "$DRISCORD_WEBRTC_TARBALL")" && pwd)/$(basename "$DRISCORD_WEBRTC_TARBALL")"
    tar -C "$(dirname "$SDK_ROOT")" \
        --sort=name --mtime='@0' --owner=0 --group=0 --numeric-owner \
        --transform "s|^$(basename "$SDK_ROOT")|google-webrtc-sdk|" \
        -cf - "$(basename "$SDK_ROOT")" | gzip -n -1 > "$TARBALL"
    echo "==> $TARBALL $(sha256sum "$TARBALL" | cut -d' ' -f1) $(stat -c %s "$TARBALL") bytes"
fi
