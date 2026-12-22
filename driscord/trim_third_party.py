#!/usr/bin/env python3
"""Temporarily trim unused third_party sources inside a WebRTC checkout.

WebRTC's nested Chromium third_party checkouts (ffmpeg, libvpx, dav1d) compile
containers, codecs and bit depths that Driscord never uses. This helper
backs up the few touched files into a state directory and applies minimal
filter edits before GN/Ninja run; `restore` puts the nested checkouts back
into a pristine state on exit.
"""

from __future__ import annotations

import argparse
import json
import shutil
from pathlib import Path

STATE_MANIFEST = "manifest.json"


def _gn_filter_exclude(var_names: list[str], exclude_var: str, indent: str = "") -> str:
    lines: list[str] = []
    for name in var_names:
        tmp = f"_driscord_tmp_{name}"
        lines.append(f"{indent}{tmp} = filter_exclude({name}, {exclude_var})")
        lines.append(f"{indent}{name} = []")
        lines.append(f"{indent}{name} = {tmp}")
    return "\n".join(lines) + "\n"


FFMPEG_H274_STUB = """\
/* Driscord: stub out H.274 film grain synthesis (~684 KiB static .bss unused in WebRTC H.264). */
#include "libavutil/error.h"
#include "h274.h"

int ff_h274_apply_film_grain(AVFrame *out, const AVFrame *in,
                             const AVFilmGrainParams *params) {
    (void)out;
    (void)in;
    (void)params;
    return AVERROR(ENOSYS);
}

int ff_h274_hash_init(H274HashContext **c, int type) {
    (void)type;
    if (c) *c = NULL;
    return AVERROR(ENOSYS);
}

int ff_h274_hash_verify(H274HashContext *c, const H274SEIPictureHash *hash,
                        const AVFrame *frame, int coded_width, int coded_height) {
    (void)c;
    (void)hash;
    (void)frame;
    (void)coded_width;
    (void)coded_height;
    return AVERROR(ENOSYS);
}

void ff_h274_hash_freep(H274HashContext **c) {
    if (c) *c = NULL;
}
"""

FFMPEG_FILTER_SNIPPET = (
    "\n# Driscord: keep only H.264 software decode (libavcodec H.264 + libavutil).\n"
    "_driscord_ffmpeg_exclude = [\n"
    '  "libavformat/*",\n'
    '  "*aac*",\n'
    '  "*sbrdsp*",\n'
    '  "*ac3*",\n'
    '  "*adts*",\n'
    '  "*dirac*",\n'
    '  "*flac*",\n'
    '  "*mpegaudio*",\n'
    '  "*mp3*",\n'
    '  "*vorbis*",\n'
    '  "*ogg*",\n'
    '  "*opus*",\n'
    '  "*vp3*",\n'
    '  "*vp9*",\n'
    '  "*kbdwin*",\n'
    '  "*sinewin*",\n'
    '  "*matroska*",\n'
    '  "*mov*",\n'
    '  "*pcm*",\n'
    '  "*rawdec*",\n'
    '  "*tx_float*",\n'
    '  "libavutil/tx.c",\n'
    '  "*cbrt_data*",\n'
    '  "*camellia*",\n'
    '  "libavutil/aes.c",\n'
    '  "libavutil/aes_ctr.c",\n'
    '  "*autorename_libavutil_aes*",\n'
    '  "*autorename_libavutil_x86_aes*",\n'
    '  "*twofish*",\n'
    '  "*encryption_info*",\n'
    '  "libavutil/csp.c",\n'
    '  "libavutil/iamf.c",\n'
    '  "*packetsync*",\n'
    '  "libavutil/integer.c",\n'
    '  "*float_dsp*",\n'
    '  "*fixed_dsp*",\n'
    '  "libavcodec/avdct.c",\n'
    '  "*mpeg4audio*",\n'
    '  "libavutil/lzo.c",\n'
    '  "libavutil/lls.c",\n'
    '  "libavutil/gain_map.c",\n'
    '  "libavutil/uuid.c",\n'
    '  "*mpeg12framerate*",\n'
    '  "libavutil/threadmessage.c",\n'
    '  "libavutil/executor.c",\n'
    "]\n"
    + _gn_filter_exclude(
        [
            "ffmpeg_c_sources",
            "ffmpeg_asm_sources",
            "ffmpeg_gas_sources",
            "ffmpeg_asm_deps",
            "ffmpeg_c_deps",
        ],
        "_driscord_ffmpeg_exclude",
    )
)

LIBVPX_FILTER_SNIPPET = (
    "\n# Driscord: strip VP9 and VP9-only highbd sources when rtc_libvpx_build_vp9=false (VP8 camera only).\n"
    'import("//webrtc.gni")\n'
    "if (!rtc_libvpx_build_vp9) {\n"
    '  _driscord_vp9_exclude = [ "*/vp9/*", "*highbd*" ]\n'
    + _gn_filter_exclude(
        [
            "libvpx_srcs_x86",
            "libvpx_srcs_x86_assembly",
            "libvpx_srcs_x86_mmx",
            "libvpx_srcs_x86_sse2",
            "libvpx_srcs_x86_ssse3",
            "libvpx_srcs_x86_sse4_1",
            "libvpx_srcs_x86_avx",
            "libvpx_srcs_x86_avx2",
            "libvpx_srcs_x86_avx512",
            "libvpx_srcs_x86_64",
            "libvpx_srcs_x86_64_assembly",
            "libvpx_srcs_x86_64_mmx",
            "libvpx_srcs_x86_64_sse2",
            "libvpx_srcs_x86_64_ssse3",
            "libvpx_srcs_x86_64_sse4_1",
            "libvpx_srcs_x86_64_avx",
            "libvpx_srcs_x86_64_avx2",
            "libvpx_srcs_x86_64_avx512",
            "libvpx_srcs_arm64",
            "libvpx_srcs_arm64_neon",
            "libvpx_srcs_arm64_neon_dotprod",
            "libvpx_srcs_arm64_neon_i8mm",
            "libvpx_srcs_arm64_sve",
            "libvpx_srcs_arm64_sve2",
            "libvpx_srcs_arm64_highbd",
            "libvpx_srcs_arm64_highbd_neon",
            "libvpx_srcs_arm64_highbd_neon_dotprod",
            "libvpx_srcs_arm64_highbd_neon_i8mm",
            "libvpx_srcs_arm64_highbd_sve",
            "libvpx_srcs_arm64_highbd_sve2",
            "libvpx_srcs_generic",
        ],
        "_driscord_vp9_exclude",
        indent="  ",
    )
    + "}\n"
)


def backup_file(source_dir: Path, state_dir: Path, rel: str, backed_up: list[str]) -> Path:
    src = source_dir / rel
    dst = state_dir / "files" / rel
    if rel not in backed_up:
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, dst)
        backed_up.append(rel)
        # A later upstream anchor may fail. Record each backup before editing.
        tmp = state_dir / "manifest.tmp"
        tmp.write_text(json.dumps({"files": backed_up}))
        tmp.replace(state_dir / STATE_MANIFEST)
    return src


def restore(source_dir: Path, state_dir: Path) -> None:
    manifest_path = state_dir / STATE_MANIFEST
    if not manifest_path.exists():
        if state_dir.exists():
            shutil.rmtree(state_dir)
        return
    manifest = json.loads(manifest_path.read_text())
    for rel in manifest.get("files", []):
        backup = state_dir / "files" / rel
        target = source_dir / rel
        if backup.exists():
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(backup, target)
    shutil.rmtree(state_dir)


def apply(source_dir: Path, state_dir: Path) -> None:
    # Always restore any stale state from an interrupted run first.
    restore(source_dir, state_dir)
    state_dir.mkdir(parents=True, exist_ok=True)
    backed_up: list[str] = []

    # 1. Trim third_party/ffmpeg to H.264 decoder only.
    ff_build_rel = "third_party/ffmpeg/BUILD.gn"
    ff_build = backup_file(source_dir, state_dir, ff_build_rel, backed_up)
    ff_text = ff_build.read_text()
    anchor = 'import("ffmpeg_options.gni")\n'
    if anchor not in ff_text:
        raise SystemExit(f"Unexpected {ff_build_rel}: missing ffmpeg_options.gni import")
    ff_text = ff_text.replace(anchor, anchor + FFMPEG_FILTER_SNIPPET, 1)
    log_anchor = '    "FFMPEG_CONFIGURATION=NULL",\n'
    if log_anchor not in ff_text:
        raise SystemExit(f"Unexpected {ff_build_rel}: missing FFMPEG_CONFIGURATION anchor")
    ff_text = ff_text.replace(
        log_anchor,
        log_anchor + '    "CHROMIUM_NO_LOGGING",\n',
        1,
    )
    ff_build.write_text(ff_text)

    # Stub out H.274 film grain synthesis (~684 KiB static .bss unused in WebRTC H.264).
    h274_c = backup_file(source_dir, state_dir, "third_party/ffmpeg/libavcodec/h274.c", backed_up)
    h274_c.write_text(FFMPEG_H274_STUB)
    h274_h = backup_file(source_dir, state_dir, "third_party/ffmpeg/libavcodec/h274.h", backed_up)
    h274_h_text = h274_h.read_text()
    h274_target = "    return model_id == 0 && pix_fmt == AV_PIX_FMT_YUV420P;\n"
    if h274_target not in h274_h_text:
        raise SystemExit("Unexpected third_party/ffmpeg/libavcodec/h274.h: missing film grain check")
    h274_h.write_text(h274_h_text.replace(h274_target, "    (void)model_id; (void)pix_fmt;\n    return 0;\n", 1))

    ff_config_root = source_dir / "third_party/ffmpeg/chromium/config/Chrome"
    for codec_list in sorted(ff_config_root.glob("*/*/libavcodec/codec_list.c")):
        rel = str(codec_list.relative_to(source_dir))
        p = backup_file(source_dir, state_dir, rel, backed_up)
        p.write_text(
            "static const FFCodec * const codec_list[] = {\n"
            "    &ff_h264_decoder,\n"
            "    NULL };\n"
        )
    for parser_list in sorted(ff_config_root.glob("*/*/libavcodec/parser_list.c")):
        rel = str(parser_list.relative_to(source_dir))
        p = backup_file(source_dir, state_dir, rel, backed_up)
        p.write_text(
            "static const FFCodecParser * const parser_list[] = {\n"
            "    &ff_h264_parser,\n"
            "    NULL };\n"
        )
    for demuxer_list in sorted(ff_config_root.glob("*/*/libavformat/demuxer_list.c")):
        rel = str(demuxer_list.relative_to(source_dir))
        p = backup_file(source_dir, state_dir, rel, backed_up)
        p.write_text(
            "static const FFInputFormat * const demuxer_list[] = {\n"
            "    NULL };\n"
        )

    # 2. Trim VP9 sources from third_party/libvpx when rtc_libvpx_build_vp9=false.
    vpx_build_rel = "third_party/libvpx/BUILD.gn"
    vpx_build = backup_file(source_dir, state_dir, vpx_build_rel, backed_up)
    vpx_text = vpx_build.read_text()
    vpx_anchor = 'import("//third_party/libvpx/libvpx_srcs.gni")\n'
    if vpx_anchor not in vpx_text:
        raise SystemExit(f"Unexpected {vpx_build_rel}: missing libvpx_srcs.gni import")
    vpx_text = vpx_text.replace(vpx_anchor, vpx_anchor + LIBVPX_FILTER_SNIPPET, 1)

    vp9_rc_target = (
        '    "//third_party/libvpx/source/libvpx/vp9/ratectrl_rtc.cc",\n'
        '    "//third_party/libvpx/source/libvpx/vp9/ratectrl_rtc.h",\n'
    )
    if vp9_rc_target not in vpx_text:
        raise SystemExit(f"Unexpected {vpx_build_rel}: missing libvpxrc vp9 sources")
    vpx_text = vpx_text.replace(vp9_rc_target, "", 1)
    vpx_rc_anchor = '    "//third_party/libvpx/source/libvpx/vpx/internal/vpx_ratectrl_rtc.h",\n  ]\n'
    if vpx_rc_anchor not in vpx_text:
        raise SystemExit(f"Unexpected {vpx_build_rel}: missing libvpxrc anchor")
    vpx_text = vpx_text.replace(
        vpx_rc_anchor,
        vpx_rc_anchor
        + "  if (rtc_libvpx_build_vp9) {\n"
        + "    sources += [\n"
        + '      "//third_party/libvpx/source/libvpx/vp9/ratectrl_rtc.cc",\n'
        + '      "//third_party/libvpx/source/libvpx/vp9/ratectrl_rtc.h",\n'
        + "    ]\n"
        + "  }\n",
        1,
    )
    vpx_build.write_text(vpx_text)

    # Also strip VP9-only highbd assignments inside setup_rtcd_internal() so
    # vpx_dsp_rtcd.c no longer forces 1.1+ MiB of VP9-only highbd SIMD/ASM into
    # libwebrtc.a and every linked binary, while keeping declarations and
    # vpx_config.{h,asm} intact so shared VP8/vpx_dsp code compiles cleanly.
    vpx_config_root = source_dir / "third_party/libvpx/source/config"
    for rtcd in sorted(vpx_config_root.glob("*/*/vpx_dsp_rtcd.h")):
        rel = str(rtcd.relative_to(source_dir))
        p = backup_file(source_dir, state_dir, rel, backed_up)
        out_lines: list[str] = []
        in_setup = False
        for ln in p.read_text().splitlines(keepends=True):
            if "setup_rtcd_internal(" in ln:
                in_setup = True
            if in_setup and "highbd" in ln.lower():
                continue
            out_lines.append(ln)
        p.write_text("".join(out_lines))

    # avg_pred_avx2.c defines vpx_highbd_comp_avg_pred_avx2 which calls the
    # stripped vpx_highbd_comp_avg_pred_sse2; disable that VP9-only block so
    # COFF/lld-link on Windows has zero unresolved symbols.
    avg_pred_rel = "third_party/libvpx/source/libvpx/vpx_dsp/x86/avg_pred_avx2.c"
    avg_pred = backup_file(source_dir, state_dir, avg_pred_rel, backed_up)
    avg_pred_text = avg_pred.read_text()
    avg_pred_target = "#if CONFIG_VP9_HIGHBITDEPTH\nvoid vpx_highbd_comp_avg_pred_avx2("
    if avg_pred_target not in avg_pred_text:
        raise SystemExit(f"Unexpected {avg_pred_rel}: missing CONFIG_VP9_HIGHBITDEPTH block")
    avg_pred.write_text(
        avg_pred_text.replace(
            avg_pred_target,
            "#if 0  // Driscord: VP9 highbd stripped\nvoid vpx_highbd_comp_avg_pred_avx2(",
            1,
        )
    )

    # 3. WebRTC's Dav1dDecoder::OutputPicture accepts only 8-bit frames.
    dav_build = backup_file(source_dir, state_dir, "third_party/dav1d/BUILD.gn", backed_up)
    dav_text = dav_build.read_text()
    for old, new in (
        ('    ":dav1d_10bit",\n', ""),
        ("sources = x86_asm_sources", 'sources = filter_exclude(x86_asm_sources, [ "*16_*.asm" ])'),
        ("sources += arm64_asm_sources",
         'sources += filter_exclude(arm64_asm_sources, [ "*16.S", "*16_sve.S" ])'),
    ):
        if dav_text.count(old) != 1:
            raise SystemExit(f"Unexpected {dav_build}: expected one {old!r}")
        dav_text = dav_text.replace(old, new)
    dav_build.write_text(dav_text)

    # Android shares the Linux arm64 config.
    for platform in ("linux/x64", "win/x64", "apple/arm64", "linux/arm64"):
        rel = f"third_party/dav1d/config/{platform}/config.h"
        config = backup_file(source_dir, state_dir, rel, backed_up)
        text = config.read_text()
        if "#define CONFIG_8BPC 1\n" not in text or text.count("#define CONFIG_16BPC 1\n") != 1:
            raise SystemExit(f"Unexpected dav1d bit depths in {rel}")
        config.write_text(text.replace("#define CONFIG_16BPC 1\n", "#define CONFIG_16BPC 0\n"))

    print(f"Trimmed {len(backed_up)} third_party files (H.264, VP8, 8-bit AV1)")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("action", choices=("apply", "restore"))
    parser.add_argument("source_dir", type=Path)
    parser.add_argument("state_dir", type=Path)
    args = parser.parse_args()
    if args.action == "apply":
        apply(args.source_dir, args.state_dir)
    else:
        restore(args.source_dir, args.state_dir)


if __name__ == "__main__":
    main()
