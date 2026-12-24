#!/usr/bin/env python3
"""Temporarily trim unused third_party sources inside a WebRTC checkout.

WebRTC's nested Chromium third_party checkouts (ffmpeg, libaom, libvpx, dav1d,
libjpeg_turbo) compile containers, codecs, bit depths, and non-realtime tables
that Driscord never uses. This helper backs up the touched files into a state
directory and applies minimal filter edits before GN/Ninja run; `restore` puts
the nested checkouts back into a pristine state on exit.
"""

from __future__ import annotations

import argparse
import json
import re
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


def _replace_exact(text: str, old: str, new: str, path: str, count: int = 1) -> str:
    actual = text.count(old)
    if actual != count:
        raise SystemExit(f"Unexpected {path}: expected {count}x {old[:80]!r}, found {actual}")
    return text.replace(old, new, count)


def _replace_between(
    text: str, start_marker: str, end_marker: str, replacement: str, path: str
) -> str:
    start = text.find(start_marker)
    if start < 0:
        raise SystemExit(f"Unexpected {path}: missing start marker {start_marker[:80]!r}")
    end = text.find(end_marker, start + len(start_marker))
    if end < 0:
        raise SystemExit(f"Unexpected {path}: missing end marker {end_marker[:80]!r}")
    return text[:start] + replacement + text[end:]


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

FFMPEG_ITUT35_STUB = """\
/* Driscord: stub out ITU-T T.35 SEI side-data (Dolby Vision/HDR10+/AOM film grain).
 * WebRTC H264DecoderImpl ignores these side-data blocks; stubbing drops ~100 KiB
 * code + 32.8 KiB static .bss from libavutil/crc.c.
 */
#include "itut35.h"

int ff_itut_t35_parse_buffer(FFITUTT35 *const itut_t35, const uint8_t *buf,
                             size_t buf_size, int flags) {
    (void)itut_t35;
    (void)buf;
    (void)buf_size;
    (void)flags;
    return 0;
}

int ff_itut_t35_parse_payload_to_struct(FFITUTT35 *const itut_t35,
                                        FFITUTT35Aux *const aux,
                                        FFITUTT35Meta *const metadata,
                                        int err_recognition) {
    (void)itut_t35;
    (void)aux;
    (void)metadata;
    (void)err_recognition;
    return 0;
}

int ff_itut_t35_parse_payload_to_frame(FFITUTT35 *const itut_t35,
                                       FFITUTT35Aux *const aux,
                                       AVCodecContext *avctx, AVFrame *frame) {
    (void)itut_t35;
    (void)aux;
    (void)avctx;
    (void)frame;
    return 0;
}

void ff_itut_t35_unref(FFITUTT35Meta *metadata) {
    (void)metadata;
}
"""

FFMPEG_CODEC_DESC_STUB = """\
/* Driscord: keep only AV_CODEC_ID_H264 descriptor (~43 KiB .data.rel.ro/.rodata trimmed). */
#include <stdlib.h>
#include <string.h>

#include "libavutil/internal.h"
#include "libavutil/macros.h"

#include "codec_id.h"
#include "codec_desc.h"
#include "profiles.h"

static const AVCodecDescriptor codec_descriptors[] = {
    {
        .id        = AV_CODEC_ID_H264,
        .type      = AVMEDIA_TYPE_VIDEO,
        .name      = "h264",
        .long_name = NULL_IF_CONFIG_SMALL("H.264 / AVC / MPEG-4 AVC / MPEG-4 part 10"),
        .props     = AV_CODEC_PROP_LOSSY | AV_CODEC_PROP_LOSSLESS |
                     AV_CODEC_PROP_REORDER | AV_CODEC_PROP_FIELDS,
        .profiles  = NULL_IF_CONFIG_SMALL(ff_h264_profiles),
    },
};

const AVCodecDescriptor *avcodec_descriptor_get(enum AVCodecID id) {
    if (id == AV_CODEC_ID_H264)
        return &codec_descriptors[0];
    return NULL;
}

const AVCodecDescriptor *avcodec_descriptor_next(const AVCodecDescriptor *prev) {
    if (!prev)
        return &codec_descriptors[0];
    return NULL;
}

const AVCodecDescriptor *avcodec_descriptor_get_by_name(const char *name) {
    if (name && !strcmp(name, codec_descriptors[0].name))
        return &codec_descriptors[0];
    return NULL;
}

enum AVMediaType avcodec_get_type(enum AVCodecID codec_id) {
    const AVCodecDescriptor *desc = avcodec_descriptor_get(codec_id);
    return desc ? desc->type : AVMEDIA_TYPE_UNKNOWN;
}
"""

FFMPEG_OPTIONS_TABLE_STUB = """\
/* Driscord: keep only non-zero AVCodecContext defaults needed by avcodec_alloc_context3()
 * for H.264 decoding (~33 KiB .data.rel.ro/.rodata trimmed).
 */
#ifndef AVCODEC_OPTIONS_TABLE_H
#define AVCODEC_OPTIONS_TABLE_H

#include "config_components.h"

#include <float.h>
#include <limits.h>
#include <stdint.h>

#include "libavutil/opt.h"
#include "avcodec.h"
#include "version_major.h"

#define OFFSET(x) offsetof(AVCodecContext, x)
#define V AV_OPT_FLAG_VIDEO_PARAM
#define A AV_OPT_FLAG_AUDIO_PARAM
#define S AV_OPT_FLAG_SUBTITLE_PARAM
#define E AV_OPT_FLAG_ENCODING_PARAM
#define D AV_OPT_FLAG_DECODING_PARAM
#define CC AV_OPT_FLAG_CHILD_CONSTS

static const AVOption avcodec_options[] = {
    {"bug", NULL, OFFSET(workaround_bugs), AV_OPT_TYPE_FLAGS, {.i64 = FF_BUG_AUTODETECT}, INT_MIN, INT_MAX, V|D},
    {"ec", NULL, OFFSET(error_concealment), AV_OPT_TYPE_FLAGS, {.i64 = 3}, INT_MIN, INT_MAX, V|D},
    {"threads", NULL, OFFSET(thread_count), AV_OPT_TYPE_INT, {.i64 = 1}, 0, INT_MAX, V|A|E|D},
    {"profile", NULL, OFFSET(profile), AV_OPT_TYPE_INT, {.i64 = AV_PROFILE_UNKNOWN}, INT_MIN, INT_MAX, V|A|E|CC},
    {"level", NULL, OFFSET(level), AV_OPT_TYPE_INT, {.i64 = AV_LEVEL_UNKNOWN}, INT_MIN, INT_MAX, V|A|E|CC},
    {"skip_loop_filter", NULL, OFFSET(skip_loop_filter), AV_OPT_TYPE_INT, {.i64 = AVDISCARD_DEFAULT}, INT_MIN, INT_MAX, V|D},
    {"skip_idct", NULL, OFFSET(skip_idct), AV_OPT_TYPE_INT, {.i64 = AVDISCARD_DEFAULT}, INT_MIN, INT_MAX, V|D},
    {"skip_pred", NULL, OFFSET(skip_pred), AV_OPT_TYPE_INT, {.i64 = AVDISCARD_DEFAULT}, INT_MIN, INT_MAX, V|D},
    {"skip_frame", NULL, OFFSET(skip_frame), AV_OPT_TYPE_INT, {.i64 = AVDISCARD_DEFAULT}, INT_MIN, INT_MAX, V|D},
    {"color_primaries", NULL, OFFSET(color_primaries), AV_OPT_TYPE_INT, {.i64 = AVCOL_PRI_UNSPECIFIED}, 1, INT_MAX, V|E|D},
    {"color_trc", NULL, OFFSET(color_trc), AV_OPT_TYPE_INT, {.i64 = AVCOL_TRC_UNSPECIFIED}, 1, INT_MAX, V|E|D},
    {"colorspace", NULL, OFFSET(colorspace), AV_OPT_TYPE_INT, {.i64 = AVCOL_SPC_UNSPECIFIED}, 0, INT_MAX, V|E|D},
    {"color_range", NULL, OFFSET(color_range), AV_OPT_TYPE_INT, {.i64 = AVCOL_RANGE_UNSPECIFIED}, 0, INT_MAX, V|E|D},
    {"chroma_sample_location", NULL, OFFSET(chroma_sample_location), AV_OPT_TYPE_INT, {.i64 = AVCHROMA_LOC_UNSPECIFIED}, 0, INT_MAX, V|E|D},
    {"alpha_mode", NULL, OFFSET(alpha_mode), AV_OPT_TYPE_INT, {.i64 = AVALPHA_MODE_UNSPECIFIED}, 0, INT_MAX, V|E|D},
    {"thread_type", NULL, OFFSET(thread_type), AV_OPT_TYPE_FLAGS, {.i64 = FF_THREAD_SLICE|FF_THREAD_FRAME}, 0, INT_MAX, V|A|E|D},
    {"request_sample_fmt", NULL, OFFSET(request_sample_fmt), AV_OPT_TYPE_SAMPLE_FMT, {.i64 = AV_SAMPLE_FMT_NONE}, -1, INT_MAX, A|D},
    {"sub_charenc_mode", NULL, OFFSET(sub_charenc_mode), AV_OPT_TYPE_FLAGS, {.i64 = FF_SUB_CHARENC_MODE_AUTOMATIC}, -1, INT_MAX, S|D},
    {"apply_cropping", NULL, OFFSET(apply_cropping), AV_OPT_TYPE_BOOL, {.i64 = 1}, 0, 1, V|D},
    {"field_order", NULL, OFFSET(field_order), AV_OPT_TYPE_INT, {.i64 = AV_FIELD_UNKNOWN}, 0, 5, V|D|E},
    {"pixel_format", NULL, OFFSET(pix_fmt), AV_OPT_TYPE_PIXEL_FMT, {.i64 = AV_PIX_FMT_NONE}, -1, INT_MAX, 0},
    {"max_pixels", NULL, OFFSET(max_pixels), AV_OPT_TYPE_INT64, {.i64 = INT_MAX}, 0, INT_MAX, A|V|S|D|E},
    {"max_samples", NULL, OFFSET(max_samples), AV_OPT_TYPE_INT64, {.i64 = INT_MAX}, 0, INT_MAX, A|D|E},
    {"hwaccel_flags", NULL, OFFSET(hwaccel_flags), AV_OPT_TYPE_FLAGS, {.i64 = AV_HWACCEL_FLAG_IGNORE_LEVEL}, 0, UINT_MAX, V|D},
    {"extra_hw_frames", NULL, OFFSET(extra_hw_frames), AV_OPT_TYPE_INT, {.i64 = -1}, -1, INT_MAX, V|D},
    {"discard_damaged_percentage", NULL, OFFSET(discard_damaged_percentage), AV_OPT_TYPE_INT, {.i64 = 95}, 0, 100, V|D},
    {NULL},
};

#undef A
#undef V
#undef S
#undef E
#undef D
#undef CC
#undef OFFSET

#endif /* AVCODEC_OPTIONS_TABLE_H */
"""

FFMPEG_FILTER_SNIPPET = (
    "\n# Driscord: keep only 8-bit H.264 software decode (libavcodec H.264 + libavutil).\n"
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
    '  "*h264_*_10bit*",\n'
    '  "*aom_film_grain*",\n'
    '  "*dovi_rpu*",\n'
    '  "*hdr_dynamic_*",\n'
    '  "*atsc_a53*",\n'
    '  "libavutil/crc.c",\n'
    '  "*autorename_libavutil_crc*",\n'
    '  "libavutil/lfg.c",\n'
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

LIBAOM_FILTER_SNIPPET = (
    "\n# Driscord: strip dead highbd transforms (CONFIG_AV1_HIGHBITDEPTH=0) and CLI arg_defs.\n"
    "_driscord_libaom_exclude = [\n"
    '  "*highbd_inv_txfm_*",\n'
    '  "*highbd_fwd_txfm_*",\n'
    '  "*/av1/arg_defs.c",\n'
    "]\n"
    + _gn_filter_exclude(
        [
            "aom_av1_common_intrin_sse4_1",
            "aom_av1_common_intrin_avx2",
            "aom_av1_common_intrin_neon",
            "aom_av1_encoder_intrin_sse4_1",
            "aom_av1_encoder_intrin_avx2",
            "aom_av1_encoder_intrin_neon",
            "aom_av1_common_sources",
            "aom_av1_encoder_sources",
        ],
        "_driscord_libaom_exclude",
    )
)

LIBVPX_FILTER_SNIPPET = (
    "\n# Driscord: strip VP9, highbd, and VP9-only vpx_dsp sources when rtc_libvpx_build_vp9=false.\n"
    'import("//webrtc.gni")\n'
    "if (!rtc_libvpx_build_vp9) {\n"
    "  _driscord_vp9_exclude = [\n"
    '    "*/vp9/*",\n'
    '    "*highbd*",\n'
    '    "*/vpx_dsp/*fwd_txfm*",\n'
    '    "*/vpx_dsp/*/fdct*",\n'
    '    "*/vpx_dsp/*inv_txfm*",\n'
    '    "*/vpx_dsp/*/idct*",\n'
    '    "*/vpx_dsp/*/inv_wht*",\n'
    '    "*/vpx_dsp/*loopfilter*",\n'
    '    "*/vpx_dsp/*convolve*",\n'
    '    "*/vpx_dsp/*subpixel_8t*",\n'
    '    "*/vpx_dsp/*subpixel_4t*",\n'
    '    "*/vpx_dsp/*subpixel_bilinear*",\n'
    '    "*/vpx_dsp/*quantize*",\n'
    '    "*/vpx_dsp/avg.c",\n'
    '    "*/vpx_dsp/*/avg_*",\n'
    '    "*/vpx_dsp/*/hadamard_*",\n'
    '    "*/vpx_dsp/sum_squares.c",\n'
    '    "*/vpx_dsp/*/sum_squares_*",\n'
    '    "*/vpx_dsp/sse.c",\n'
    '    "*/vpx_dsp/*/sse_*",\n'
    '    "*/vpx_dsp/bitreader*",\n'
    '    "*/vpx_dsp/bitwriter*",\n'
    '    "*/vpx_dsp/prob.c",\n'
    "  ]\n"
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

# VP9-only vpx_dsp_rtcd.h symbol patterns stripped from setup_rtcd_internal().
VPX_DSP_VP9_ONLY_RE = re.compile(
    r"(?i)(highbd|"
    r"\bvpx_(?:fdct|fht|fwht|idct|iht|iwht|lpf_|convolve|scaled_|quantize|"
    r"avg_|comp_avg|hadamard|sum_squares|sse\b|satd|int_pro|minmax))"
)

# libaom av1_rtcd.h functions redirected to their *_c fallbacks because
# highbd_{inv,fwd}_txfm_* and av1_optimize_txb_2d_avx2 are stripped.
AOM_RTCD_FORCE_C_RE = re.compile(
    r"\b(av1_highbd_inv_txfm_add|av1_highbd_iwht4x4_16_add|"
    r"av1_inv_txfm2d_add_[0-9]+x[0-9]+|av1_fwd_txfm2d_[0-9]+x[0-9]+|"
    r"av1_fwht4x4|av1_optimize_txb_2d)\b"
)

FFMPEG_KEEP_PIX_FMTS = (
    "AV_PIX_FMT_YUV420P",
    "AV_PIX_FMT_YUV422P",
    "AV_PIX_FMT_YUV444P",
    "AV_PIX_FMT_YUVJ420P",
    "AV_PIX_FMT_YUVJ422P",
    "AV_PIX_FMT_YUVJ444P",
    "AV_PIX_FMT_GRAY8",
    "AV_PIX_FMT_NV12",
    "AV_PIX_FMT_NV21",
    "AV_PIX_FMT_GBRP",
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


def _trim_ffmpeg_pixdesc(source_dir: Path, state_dir: Path, backed_up: list[str]) -> None:
    """Keep only 8-bit H.264 pixel format descriptors (~30 KiB .data.rel.ro trimmed)."""
    rel = "third_party/ffmpeg/libavutil/pixdesc.c"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    text = p.read_text()

    arr_start = "static const AVPixFmtDescriptor av_pix_fmt_descriptors[AV_PIX_FMT_NB] = {\n"
    arr_end = "};\n\nstatic const char * const color_range_names"
    s_idx = text.find(arr_start)
    e_idx = text.find(arr_end)
    if s_idx < 0 or e_idx < 0:
        raise SystemExit(f"Unexpected {rel}: missing av_pix_fmt_descriptors table")

    body = text[s_idx + len(arr_start) : e_idx]
    kept_entries: list[str] = []
    for fmt in FFMPEG_KEEP_PIX_FMTS:
        m = re.search(rf"    \[{fmt}\]\s*=\s*\{{", body)
        if not m:
            raise SystemExit(f"Unexpected {rel}: missing {fmt} descriptor")
        i = m.end() - 1
        depth = 0
        while i < len(body):
            ch = body[i]
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    end_brace = i + 1
                    break
            i += 1
        else:
            raise SystemExit(f"Unexpected {rel}: unclosed brace for {fmt}")
        entry_body = body[m.end() - 1 : end_brace]
        kept_entries.append(f"    {{ {fmt}, {entry_body} }},")

    compact_table = (
        "/* Driscord: compact 8-bit H.264 pixel format table (~30 KiB .data.rel.ro trimmed). */\n"
        "typedef struct DriscordPixFmtEntry {\n"
        "    enum AVPixelFormat id;\n"
        "    AVPixFmtDescriptor desc;\n"
        "} DriscordPixFmtEntry;\n\n"
        "static const DriscordPixFmtEntry av_pix_fmt_entries[] = {\n"
        + "\n".join(kept_entries)
        + "\n};\n"
    )
    text = text[:s_idx] + compact_table + text[e_idx + 3 :]

    text = _replace_exact(
        text,
        "static enum AVPixelFormat get_pix_fmt_internal(const char *name)\n"
        "{\n"
        "    enum AVPixelFormat pix_fmt;\n\n"
        "    for (pix_fmt = 0; pix_fmt < AV_PIX_FMT_NB; pix_fmt++)\n"
        "        if (av_pix_fmt_descriptors[pix_fmt].name &&\n"
        "            (!strcmp(av_pix_fmt_descriptors[pix_fmt].name, name) ||\n"
        "             av_match_name(name, av_pix_fmt_descriptors[pix_fmt].alias)))\n"
        "            return pix_fmt;\n\n"
        "    return AV_PIX_FMT_NONE;\n"
        "}\n\n"
        "const char *av_get_pix_fmt_name(enum AVPixelFormat pix_fmt)\n"
        "{\n"
        "    return (unsigned)pix_fmt < AV_PIX_FMT_NB ?\n"
        "        av_pix_fmt_descriptors[pix_fmt].name : NULL;\n"
        "}",
        "static enum AVPixelFormat get_pix_fmt_internal(const char *name)\n"
        "{\n"
        "    for (size_t i = 0; i < FF_ARRAY_ELEMS(av_pix_fmt_entries); i++)\n"
        "        if (av_pix_fmt_entries[i].desc.name &&\n"
        "            (!strcmp(av_pix_fmt_entries[i].desc.name, name) ||\n"
        "             av_match_name(name, av_pix_fmt_entries[i].desc.alias)))\n"
        "            return av_pix_fmt_entries[i].id;\n\n"
        "    return AV_PIX_FMT_NONE;\n"
        "}\n\n"
        "const char *av_get_pix_fmt_name(enum AVPixelFormat pix_fmt)\n"
        "{\n"
        "    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(pix_fmt);\n"
        "    return desc ? desc->name : NULL;\n"
        "}",
        rel,
    )

    text = _replace_exact(
        text,
        "        const AVPixFmtDescriptor *pixdesc = &av_pix_fmt_descriptors[pix_fmt];\n"
        "        snprintf(buf, buf_size, \"%-11s %7d %10d\", pixdesc->name,\n"
        "                 pixdesc->nb_components, av_get_bits_per_pixel(pixdesc));",
        "        const AVPixFmtDescriptor *pixdesc = av_pix_fmt_desc_get(pix_fmt);\n"
        "        if (pixdesc)\n"
        "            snprintf(buf, buf_size, \"%-11s %7d %10d\", pixdesc->name,\n"
        "                     pixdesc->nb_components, av_get_bits_per_pixel(pixdesc));\n"
        "        else if (buf_size > 0)\n"
        "            buf[0] = '\\0';",
        rel,
    )

    text = _replace_exact(
        text,
        "const AVPixFmtDescriptor *av_pix_fmt_desc_get(enum AVPixelFormat pix_fmt)\n"
        "{\n"
        "    if (pix_fmt < 0 || pix_fmt >= AV_PIX_FMT_NB)\n"
        "        return NULL;\n"
        "    return &av_pix_fmt_descriptors[pix_fmt];\n"
        "}\n\n"
        "const AVPixFmtDescriptor *av_pix_fmt_desc_next(const AVPixFmtDescriptor *prev)\n"
        "{\n"
        "    if (!prev)\n"
        "        return &av_pix_fmt_descriptors[0];\n"
        "    while (prev - av_pix_fmt_descriptors < FF_ARRAY_ELEMS(av_pix_fmt_descriptors) - 1) {\n"
        "        prev++;\n"
        "        if (prev->name)\n"
        "            return prev;\n"
        "    }\n"
        "    return NULL;\n"
        "}\n\n"
        "enum AVPixelFormat av_pix_fmt_desc_get_id(const AVPixFmtDescriptor *desc)\n"
        "{\n"
        "    if (desc < av_pix_fmt_descriptors ||\n"
        "        desc >= av_pix_fmt_descriptors + FF_ARRAY_ELEMS(av_pix_fmt_descriptors))\n"
        "        return AV_PIX_FMT_NONE;\n\n"
        "    return desc - av_pix_fmt_descriptors;\n"
        "}",
        "const AVPixFmtDescriptor *av_pix_fmt_desc_get(enum AVPixelFormat pix_fmt)\n"
        "{\n"
        "    for (size_t i = 0; i < FF_ARRAY_ELEMS(av_pix_fmt_entries); i++)\n"
        "        if (av_pix_fmt_entries[i].id == pix_fmt)\n"
        "            return &av_pix_fmt_entries[i].desc;\n"
        "    return NULL;\n"
        "}\n\n"
        "const AVPixFmtDescriptor *av_pix_fmt_desc_next(const AVPixFmtDescriptor *prev)\n"
        "{\n"
        "    if (!prev)\n"
        "        return &av_pix_fmt_entries[0].desc;\n"
        "    for (size_t i = 0; i + 1 < FF_ARRAY_ELEMS(av_pix_fmt_entries); i++)\n"
        "        if (&av_pix_fmt_entries[i].desc == prev)\n"
        "            return &av_pix_fmt_entries[i + 1].desc;\n"
        "    return NULL;\n"
        "}\n\n"
        "enum AVPixelFormat av_pix_fmt_desc_get_id(const AVPixFmtDescriptor *desc)\n"
        "{\n"
        "    for (size_t i = 0; i < FF_ARRAY_ELEMS(av_pix_fmt_entries); i++)\n"
        "        if (&av_pix_fmt_entries[i].desc == desc)\n"
        "            return av_pix_fmt_entries[i].id;\n"
        "    return AV_PIX_FMT_NONE;\n"
        "}",
        rel,
    )
    p.write_text(text)


def _trim_ffmpeg_h264_8bit(source_dir: Path, state_dir: Path, backed_up: list[str]) -> None:
    """Strip >8-bit H.264 C templates and x86/aarch64 10-bit ASM dispatch (~550+ KiB)."""
    # Reject >8-bit bitstreams cleanly at SPS parse time.
    rel = "third_party/ffmpeg/libavcodec/h264_ps.c"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    p.write_text(
        _replace_exact(
            p.read_text(),
            "        if (sps->bit_depth_luma   < 8 || sps->bit_depth_luma   > 14 ||\n"
            "            sps->bit_depth_chroma < 8 || sps->bit_depth_chroma > 14) {\n",
            "        if (sps->bit_depth_luma   != 8 ||\n"
            "            sps->bit_depth_chroma != 8) {\n",
            rel,
        )
    )

    # h264qpel.c: keep only BIT_DEPTH 8 (~275 KiB saved).
    rel = "third_party/ffmpeg/libavcodec/h264qpel.c"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    txt = p.read_text()
    txt = _replace_exact(
        txt,
        '#define BIT_DEPTH 9\n#include "h264qpel_template.c"\n#undef BIT_DEPTH\n\n'
        '#define BIT_DEPTH 10\n#include "h264qpel_template.c"\n#undef BIT_DEPTH\n#undef pixeltmp\n\n'
        '#define pixeltmp int32_t\n#define BIT_DEPTH 12\n#include "h264qpel_template.c"\n#undef BIT_DEPTH\n\n'
        '#define BIT_DEPTH 14\n#include "h264qpel_template.c"\n#undef BIT_DEPTH\n',
        "#undef pixeltmp\n",
        rel,
    )
    txt = _replace_exact(
        txt,
        "    if (bit_depth <= 8) {\n"
        "        SET_QPEL(FPEL, 8);\n"
        "    } else {\n"
        "        SET_QPEL(FPEL, 16);\n"
        "    }\n\n"
        "    switch (bit_depth) {\n"
        "    default:\n"
        "        SET_QPEL(dspfunc2, 8);\n"
        "        break;\n"
        "    case 9:\n"
        "        SET_QPEL(dspfunc2, 9);\n"
        "        break;\n"
        "    case 10:\n"
        "        SET_QPEL(dspfunc2, 10);\n"
        "        break;\n"
        "    case 12:\n"
        "        SET_QPEL(dspfunc2, 12);\n"
        "        break;\n"
        "    case 14:\n"
        "        SET_QPEL(dspfunc2, 14);\n"
        "        break;\n"
        "    }\n",
        "    SET_QPEL(FPEL, 8);\n"
        "    SET_QPEL(dspfunc2, 8);\n",
        rel,
    )
    p.write_text(txt)

    # h264pred.c: keep only BIT_DEPTH 8 (~133 KiB saved).
    rel = "third_party/ffmpeg/libavcodec/h264pred.c"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    txt = p.read_text()
    txt = _replace_exact(
        txt,
        '#define BIT_DEPTH 9\n#include "h264pred_template.c"\n#undef BIT_DEPTH\n\n'
        '#define BIT_DEPTH 10\n#include "h264pred_template.c"\n#undef BIT_DEPTH\n\n'
        '#define BIT_DEPTH 12\n#include "h264pred_template.c"\n#undef BIT_DEPTH\n\n'
        '#define BIT_DEPTH 14\n#include "h264pred_template.c"\n#undef BIT_DEPTH\n',
        "",
        rel,
    )
    txt = _replace_exact(
        txt,
        "    switch (bit_depth) {\n"
        "        case 9:\n"
        "            H264_PRED(9)\n"
        "            break;\n"
        "        case 10:\n"
        "            H264_PRED(10)\n"
        "            break;\n"
        "        case 12:\n"
        "            H264_PRED(12)\n"
        "            break;\n"
        "        case 14:\n"
        "            H264_PRED(14)\n"
        "            break;\n"
        "        default:\n",
        "    switch (bit_depth) {\n"
        "        default:\n",
        rel,
    )
    p.write_text(txt)

    # h264dsp.c: keep only BIT_DEPTH 8 (~45 KiB saved).
    rel = "third_party/ffmpeg/libavcodec/h264dsp.c"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    txt = p.read_text()
    txt = _replace_exact(
        txt,
        '#define BIT_DEPTH 9\n#include "h264dsp_template.c"\n#undef BIT_DEPTH\n\n'
        '#define BIT_DEPTH 10\n#include "h264dsp_template.c"\n#undef BIT_DEPTH\n\n'
        '#define BIT_DEPTH 12\n#include "h264dsp_template.c"\n#undef BIT_DEPTH\n\n'
        '#define BIT_DEPTH 14\n#include "h264dsp_template.c"\n#undef BIT_DEPTH\n\n'
        '#define BIT_DEPTH 8\n#include "h264addpx_template.c"\n#undef BIT_DEPTH\n\n'
        '#define BIT_DEPTH 16\n#include "h264addpx_template.c"\n#undef BIT_DEPTH\n',
        '#define BIT_DEPTH 8\n#include "h264addpx_template.c"\n#undef BIT_DEPTH\n',
        rel,
    )
    txt = _replace_exact(
        txt,
        "    if (bit_depth > 8 && bit_depth <= 16) {\n"
        "        SET_PIXSIZE_FUNCS(16);\n"
        "    } else {\n"
        "        SET_PIXSIZE_FUNCS(8);\n"
        "    }\n",
        "    SET_PIXSIZE_FUNCS(8);\n",
        rel,
    )
    txt = _replace_exact(
        txt,
        "    switch (bit_depth) {\n"
        "    case 9:\n"
        "        H264_DSP(9);\n"
        "        break;\n"
        "    case 10:\n"
        "        H264_DSP(10);\n"
        "        break;\n"
        "    case 12:\n"
        "        H264_DSP(12);\n"
        "        break;\n"
        "    case 14:\n"
        "        H264_DSP(14);\n"
        "        break;\n"
        "    default:\n",
        "    switch (bit_depth) {\n"
        "    default:\n",
        rel,
    )
    p.write_text(txt)

    # h264idct.c: keep only BIT_DEPTH 8 (~18 KiB saved).
    rel = "third_party/ffmpeg/libavcodec/h264idct.c"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    p.write_text(
        _replace_exact(
            p.read_text(),
            '#define BIT_DEPTH 9\n#include "h264idct_template.c"\n#undef BIT_DEPTH\n\n'
            '#define BIT_DEPTH 10\n#include "h264idct_template.c"\n#undef BIT_DEPTH\n\n'
            '#define BIT_DEPTH 12\n#include "h264idct_template.c"\n#undef BIT_DEPTH\n\n'
            '#define BIT_DEPTH 14\n#include "h264idct_template.c"\n#undef BIT_DEPTH',
            "",
            rel,
        )
    )

    # h264chroma.c: keep only BIT_DEPTH 8 (~6 KiB saved).
    rel = "third_party/ffmpeg/libavcodec/h264chroma.c"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    txt = p.read_text()
    txt = _replace_exact(
        txt,
        '#define BIT_DEPTH 16\n#define MC2_STATIC static\n#include "h264chroma_template.c"\n#undef MC2_STATIC\n#undef BIT_DEPTH\n',
        "",
        rel,
    )
    txt = _replace_exact(
        txt,
        "    if (bit_depth > 8 && bit_depth <= 16) {\n"
        "        SET_CHROMA(16);\n"
        "    } else {\n"
        "        SET_CHROMA(8);\n"
        "    }\n",
        "    SET_CHROMA(8);\n",
        rel,
    )
    p.write_text(txt)

    # h264_mb.c: drop BITS 16 simple specialization (~28 KiB saved).
    rel = "third_party/ffmpeg/libavcodec/h264_mb.c"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    txt = p.read_text()
    txt = _replace_exact(
        txt,
        '#undef  BITS\n#define BITS   16\n#include "h264_mb_template.c"\n',
        "#undef  BITS\n#define BITS   16\n",
        rel,
    )
    txt = _replace_exact(
        txt,
        "    } else if (h->pixel_shift) {\n"
        "        hl_decode_mb_simple_16(h, sl);\n",
        "    } else if (h->pixel_shift) {\n"
        "        hl_decode_mb_complex(h, sl);\n",
        rel,
    )
    p.write_text(txt)

    # x86 10-bit init dispatch guards (allows excluding *h264_*_10bit*.asm).
    rel = "third_party/ffmpeg/libavcodec/x86/h264_qpel.c"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    txt = p.read_text()
    txt = _replace_exact(
        txt,
        "        } else if (bit_depth == 10) {\n"
        "            SET_QPEL_FUNCS(put_h264_qpel, 2, 4,  10_mmxext, ff_);\n"
        "            SET_QPEL_FUNCS(avg_h264_qpel, 2, 4,  10_mmxext, ff_);\n"
        "        }\n",
        "        }\n",
        rel,
    )
    txt = _replace_exact(
        txt,
        "        if (bit_depth == 10) {\n"
        "            SET_QPEL_FUNCS(put_h264_qpel, 0, 16, 10_sse2, ff_);\n"
        "            SET_QPEL_FUNCS(put_h264_qpel, 1,  8, 10_sse2, ff_);\n"
        "            SET_QPEL_FUNCS(avg_h264_qpel, 0, 16, 10_sse2, ff_);\n"
        "            SET_QPEL_FUNCS(avg_h264_qpel, 1,  8, 10_sse2, ff_);\n"
        "            H264_QPEL_FUNCS_10(1, 0, sse2);\n"
        "            H264_QPEL_FUNCS_10(2, 0, sse2);\n"
        "            H264_QPEL_FUNCS_10(3, 0, sse2);\n"
        "        }\n",
        "",
        rel,
    )
    txt = _replace_exact(
        txt,
        "        if (bit_depth == 10) {\n"
        "            H264_QPEL_FUNCS_10(1, 0, ssse3_cache64);\n"
        "            H264_QPEL_FUNCS_10(2, 0, ssse3_cache64);\n"
        "            H264_QPEL_FUNCS_10(3, 0, ssse3_cache64);\n"
        "        }\n",
        "",
        rel,
    )
    p.write_text(txt)

    rel = "third_party/ffmpeg/libavcodec/x86/h264dsp_init.c"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    p.write_text(
        _replace_between(
            p.read_text(),
            "    } else if (bit_depth == 10) {\n",
            "\n}\n",
            "    }\n",
            rel,
        )
    )

    rel = "third_party/ffmpeg/libavcodec/x86/h264_intrapred_init.c"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    p.write_text(
        _replace_between(
            p.read_text(),
            "    } else if (bit_depth == 10) {\n",
            "\n}\n",
            "    }\n",
            rel,
        )
    )

    rel = "third_party/ffmpeg/libavcodec/x86/h264chroma_init.c"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    txt = p.read_text()
    txt = _replace_exact(
        txt,
        "    if (EXTERNAL_MMXEXT(cpu_flags) && bit_depth > 8 && bit_depth <= 10) {\n"
        "        c->put_h264_chroma_pixels_tab[2] = ff_put_h264_chroma_mc2_10_mmxext;\n"
        "        c->avg_h264_chroma_pixels_tab[2] = ff_avg_h264_chroma_mc2_10_mmxext;\n"
        "        c->put_h264_chroma_pixels_tab[1] = ff_put_h264_chroma_mc4_10_mmxext;\n"
        "        c->avg_h264_chroma_pixels_tab[1] = ff_avg_h264_chroma_mc4_10_mmxext;\n"
        "    }\n\n"
        "    if (EXTERNAL_SSE2(cpu_flags) && bit_depth > 8 && bit_depth <= 10) {\n"
        "        c->put_h264_chroma_pixels_tab[0] = ff_put_h264_chroma_mc8_10_sse2;\n"
        "        c->avg_h264_chroma_pixels_tab[0] = ff_avg_h264_chroma_mc8_10_sse2;\n"
        "    }\n",
        "",
        rel,
    )
    txt = _replace_exact(
        txt,
        "    if (EXTERNAL_AVX(cpu_flags) && bit_depth > 8 && bit_depth <= 10) {\n"
        "        // AVX implies !cache64.\n"
        "        // TODO: Port cache(32|64) detection from x264.\n"
        "        c->put_h264_chroma_pixels_tab[0] = ff_put_h264_chroma_mc8_10_avx;\n"
        "        c->avg_h264_chroma_pixels_tab[0] = ff_avg_h264_chroma_mc8_10_avx;\n"
        "    }\n",
        "",
        rel,
    )
    p.write_text(txt)

    # aarch64 10-bit init dispatch guards (enables dead-stripping of 10-bit NEON symbols).
    rel = "third_party/ffmpeg/libavcodec/aarch64/h264dsp_init_aarch64.c"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    p.write_text(
        _replace_between(
            p.read_text(),
            "    } else if (have_neon(cpu_flags) && bit_depth == 10) {\n",
            "\n}\n",
            "    }\n",
            rel,
        )
    )

    rel = "third_party/ffmpeg/libavcodec/aarch64/h264pred_init.c"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    p.write_text(
        _replace_between(
            p.read_text(),
            "    if (bit_depth == 10) {\n",
            "\n}\n\nav_cold void ff_h264_pred_init_aarch64(",
            "",
            rel,
        )
    )

    rel = "third_party/ffmpeg/libavcodec/aarch64/h264qpel_init_aarch64.c"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    p.write_text(
        _replace_between(
            p.read_text(),
            "    } else if (have_neon(cpu_flags) && bit_depth == 10) {\n",
            "\n}\n",
            "    }\n",
            rel,
        )
    )


def _trim_libaom(source_dir: Path, state_dir: Path, backed_up: list[str]) -> None:
    """Trim dead highbd txfms, wedge/interintra masks, trellis opt, CLI args, and highbd ratectrl BSS."""
    # 1. Exclude highbd_{inv,fwd}_txfm_* and av1/arg_defs.c in BUILD.gn.
    rel = "third_party/libaom/BUILD.gn"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    txt = p.read_text()
    anchor = 'import("//third_party/libaom/libaom_srcs.gni")\n'
    p.write_text(_replace_exact(txt, anchor, anchor + LIBAOM_FILTER_SNIPPET, rel))

    # 2. Redirect stripped RTCD functions to *_c across all target platforms.
    aom_cfg_root = source_dir / "third_party/libaom/source/config"
    for rtcd in sorted(aom_cfg_root.glob("*/*/config/av1_rtcd.h")):
        rel = str(rtcd.relative_to(source_dir))
        p = backup_file(source_dir, state_dir, rel, backed_up)
        out_lines: list[str] = []
        in_setup = False
        for ln in p.read_text().splitlines(keepends=True):
            if "setup_rtcd_internal(" in ln:
                in_setup = True
            if not in_setup:
                # ARM64/compile-time RTCD macros: `#define av1_foo av1_foo_neon` -> `av1_foo_c`
                m = re.match(r"^(\s*#define\s+)([a-zA-Z0-9_]+)(\s+)([a-zA-Z0-9_]+)(\s*)$", ln)
                if m and AOM_RTCD_FORCE_C_RE.fullmatch(m.group(2)) and not m.group(4).endswith("_c"):
                    ln = f"{m.group(1)}{m.group(2)}{m.group(3)}{m.group(2)}_c{m.group(5)}"
            else:
                # Runtime RTCD setup: drop SIMD overrides for stripped symbols, keep `= *_c;`
                if "if (flags &" in ln and AOM_RTCD_FORCE_C_RE.search(ln):
                    continue
            out_lines.append(ln)
        p.write_text("".join(out_lines))

    # 3. Drop 216 KiB .rodata wedge_mask_buf + smooth_interintra_mask_buf in reconinter.c.
    #    WebRTC LibaomAv1Encoder unconditionally disables interintra/wedge/masked comp;
    #    keep build_smooth_interintra_mask() on the stack as a 100% functional fallback.
    rel = "third_party/libaom/source/libaom/av1/common/reconinter.c"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    txt = p.read_text()
    txt = _replace_exact(
        txt,
        '#include "av1/common/wedge_masks_data.inc"\n',
        "/* Driscord: omit 216 KiB .rodata wedge/smooth_interintra mask tables (disabled in WebRTC). */\n"
        "static const uint8_t wedge_mask_buf[MAX_WEDGE_SQUARE] = { 0 };\n"
        "static const uint32_t wedge_masks[BLOCK_SIZES_ALL][2][MAX_WEDGE_TYPES] = { { { 0 } } };\n",
        rel,
    )
    txt = _replace_exact(
        txt,
        "#if CONFIG_AV1_HIGHBITDEPTH\n"
        "static const uint8_t ii_weights1d[MAX_SB_SIZE] = {\n",
        "#if 1  // Driscord: enable on-the-fly smooth interintra mask fallback\n"
        "static const uint8_t ii_weights1d[MAX_SB_SIZE] = {\n",
        rel,
    )
    txt = _replace_exact(
        txt,
        "#if CONFIG_AV1_HIGHBITDEPTH\n"
        "// Used at runtime by combine_interintra_highbd() below for a per-call\n",
        "#if 1  // Driscord: enable on-the-fly smooth interintra mask fallback\n"
        "// Used at runtime by combine_interintra_highbd() below for a per-call\n",
        rel,
    )
    txt = _replace_exact(
        txt,
        "  const uint8_t *mask = smooth_interintra_mask_buf[mode][plane_bsize];\n"
        "  aom_blend_a64_mask(comppred, compstride, intrapred, intrastride, interpred,\n"
        "                     interstride, mask, bw, bw, bh, 0, 0);\n",
        "  uint8_t mask[MAX_SB_SQUARE];\n"
        "  build_smooth_interintra_mask(mask, bw, plane_bsize, mode);\n"
        "  aom_blend_a64_mask(comppred, compstride, intrapred, intrastride, interpred,\n"
        "                     interstride, mask, bw, bw, bh, 0, 0);\n",
        rel,
    )
    p.write_text(txt)

    # 4. Guard 10-bit/12-bit minq .bss tables in ratectrl.c (~42 KiB .bss saved).
    rel = "third_party/libaom/source/libaom/av1/encoder/ratectrl.c"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    txt = p.read_text()
    txt = _replace_exact(
        txt,
        "      case AOM_BITS_8: name = name##_8; break;               \\\n"
        "      case AOM_BITS_10: name = name##_10; break;             \\\n"
        "      case AOM_BITS_12: name = name##_12; break;             \\\n",
        "      case AOM_BITS_8: name = name##_8; break;               \\\n",
        rel,
    )
    txt = _replace_exact(
        txt,
        "      case AOM_BITS_8: name = name##_8[mode_idx][res_idx]; break;   \\\n"
        "      case AOM_BITS_10: name = name##_10[mode_idx][res_idx]; break; \\\n"
        "      case AOM_BITS_12: name = name##_12[mode_idx][res_idx]; break; \\\n",
        "      case AOM_BITS_8: name = name##_8[mode_idx][res_idx]; break;   \\\n",
        rel,
    )
    txt = _replace_exact(
        txt,
        "static int kf_low_motion_minq_10[MODE_NUM][RES_NUM][QINDEX_RANGE];\n"
        "static int kf_high_motion_minq_10[MODE_NUM][RES_NUM][QINDEX_RANGE];\n"
        "static int arfgf_low_motion_minq_10[MODE_NUM][RES_NUM][QINDEX_RANGE];\n"
        "static int arfgf_high_motion_minq_10[MODE_NUM][RES_NUM][QINDEX_RANGE];\n"
        "static int inter_minq_10[MODE_NUM][RES_NUM][QINDEX_RANGE];\n"
        "static int rtc_minq_10[QINDEX_RANGE];\n"
        "static int kf_low_motion_minq_12[MODE_NUM][RES_NUM][QINDEX_RANGE];\n"
        "static int kf_high_motion_minq_12[MODE_NUM][RES_NUM][QINDEX_RANGE];\n"
        "static int arfgf_low_motion_minq_12[MODE_NUM][RES_NUM][QINDEX_RANGE];\n"
        "static int arfgf_high_motion_minq_12[MODE_NUM][RES_NUM][QINDEX_RANGE];\n"
        "static int inter_minq_12[MODE_NUM][RES_NUM][QINDEX_RANGE];\n"
        "static int rtc_minq_12[QINDEX_RANGE];\n",
        "",
        rel,
    )
    txt = _replace_exact(
        txt,
        "  init_minq_luts(kf_low_motion_minq_10, kf_high_motion_minq_10,\n"
        "                 arfgf_low_motion_minq_10, arfgf_high_motion_minq_10,\n"
        "                 inter_minq_10, rtc_minq_10, AOM_BITS_10);\n"
        "  init_minq_luts(kf_low_motion_minq_12, kf_high_motion_minq_12,\n"
        "                 arfgf_low_motion_minq_12, arfgf_high_motion_minq_12,\n"
        "                 inter_minq_12, rtc_minq_12, AOM_BITS_12);\n",
        "",
        rel,
    )
    p.write_text(txt)

    # 5. Stub encoder_set_option() in av1_cx_iface.c (~40 KiB with arg_defs.c excluded).
    rel = "third_party/libaom/source/libaom/av1/av1_cx_iface.c"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    p.write_text(
        _replace_between(
            p.read_text(),
            "static aom_codec_err_t encoder_set_option(aom_codec_alg_priv_t *ctx,\n"
            "                                          const char *name, const char *value) {\n",
            "\nstatic aom_codec_err_t ctrl_get_seq_level_idx(",
            "static aom_codec_err_t encoder_set_option(aom_codec_alg_priv_t *ctx,\n"
            "                                          const char *name, const char *value) {\n"
            "  (void)ctx;\n"
            "  (void)name;\n"
            "  (void)value;\n"
            "  return AOM_CODEC_UNSUP_FEATURE;\n"
            "}\n",
            rel,
        )
    )

    # 6. Stub trellis coefficient optimization (AV1E_SET_DISABLE_TRELLIS_QUANT=1 in WebRTC).
    rel = "third_party/libaom/source/libaom/av1/encoder/txb_rdopt.c"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    p.write_text(
        _replace_between(
            p.read_text(),
            "int av1_optimize_txb_2d_c(int eob, int64_t rdmult, tran_low_t *const qcoeff,\n",
            "\nstatic AOM_FORCE_INLINE int warehouse_efficients_txb_loop(",
            "/* Driscord: WebRTC sets AV1E_SET_DISABLE_TRELLIS_QUANT=1; keep cost_coeffs only. */\n"
            "int av1_optimize_txb_2d_c(int eob, int64_t rdmult, tran_low_t *const qcoeff,\n"
            "                          tran_low_t *const dqcoeff,\n"
            "                          struct OptimizeTxb2dParams *const params,\n"
            "                          TX_SIZE tx_size) {\n"
            "  (void)rdmult; (void)qcoeff; (void)dqcoeff; (void)params; (void)tx_size;\n"
            "  return eob;\n"
            "}\n\n"
            "int av1_optimize_txb_multi(const struct AV1_COMP *cpi, MACROBLOCK *x, int plane,\n"
            "                           int block, TX_SIZE tx_size, TX_TYPE tx_type,\n"
            "                           const TXB_CTX *const txb_ctx, int *rate_cost,\n"
            "                           int sharpness) {\n"
            "  (void)cpi; (void)tx_size; (void)tx_type; (void)txb_ctx; (void)sharpness;\n"
            "  if (rate_cost) *rate_cost = 0;\n"
            "  return x->plane[plane].eobs[block];\n"
            "}\n\n"
            "int av1_optimize_txb(const struct AV1_COMP *cpi, MACROBLOCK *x, int plane,\n"
            "                     int block, TX_SIZE tx_size, TX_TYPE tx_type,\n"
            "                     const TXB_CTX *const txb_ctx, int *rate_cost,\n"
            "                     int sharpness) {\n"
            "  (void)cpi; (void)tx_size; (void)tx_type; (void)txb_ctx; (void)sharpness;\n"
            "  if (rate_cost) *rate_cost = 0;\n"
            "  return x->plane[plane].eobs[block];\n"
            "}\n",
            rel,
        )
    )

    rel = "third_party/libaom/source/libaom/av1/encoder/x86/encodetxb_avx2.c"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    txt = p.read_text()
    cut_anchor = "static AOM_FORCE_INLINE __m256i\ncompute_m_range_32_avx2("
    cut_idx = txt.find(cut_anchor)
    if cut_idx < 0:
        raise SystemExit(f"Unexpected {rel}: missing compute_m_range_32_avx2 anchor")
    p.write_text(txt[:cut_idx] + "/* Driscord: av1_optimize_txb_2d_avx2 trimmed (trellis disabled). */\n")


def _trim_libjpeg_turbo(source_dir: Path, state_dir: Path, backed_up: list[str]) -> None:
    """Drop JPEG encoder Huffman SIMD tables (~100 KiB .rodata) while keeping 100% MJPEG decode."""
    rel = "third_party/libjpeg_turbo/BUILD.gn"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    txt = p.read_text()
    for target in (
        '        "simd/x86_64/jchuff-sse2.asm",\n',
        '        "simd/arm/aarch64/jchuff-neon.c",\n',
    ):
        txt = _replace_exact(txt, target, "", rel)
    p.write_text(txt)

    rel = "third_party/libjpeg_turbo/simd/x86_64/jsimd.c"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    p.write_text(
        _replace_exact(
            p.read_text(),
            "GLOBAL(int)\n"
            "jsimd_can_huff_encode_one_block(void)\n"
            "{\n"
            "  init_simd();\n\n"
            "  if (DCTSIZE != 8)\n"
            "    return 0;\n"
            "  if (sizeof(JCOEF) != 2)\n"
            "    return 0;\n\n"
            "  if ((simd_support & JSIMD_SSE2) && simd_huffman &&\n"
            "      IS_ALIGNED_SSE(jconst_huff_encode_one_block))\n"
            "    return 1;\n\n"
            "  return 0;\n"
            "}\n\n"
            "GLOBAL(JOCTET *)\n"
            "jsimd_huff_encode_one_block(void *state, JOCTET *buffer, JCOEFPTR block,\n"
            "                            int last_dc_val, c_derived_tbl *dctbl,\n"
            "                            c_derived_tbl *actbl)\n"
            "{\n"
            "  return jsimd_huff_encode_one_block_sse2(state, buffer, block, last_dc_val,\n"
            "                                          dctbl, actbl);\n"
            "}\n",
            "GLOBAL(int)\n"
            "jsimd_can_huff_encode_one_block(void) { return 0; }\n\n"
            "GLOBAL(JOCTET *)\n"
            "jsimd_huff_encode_one_block(void *state, JOCTET *buffer, JCOEFPTR block,\n"
            "                            int last_dc_val, c_derived_tbl *dctbl,\n"
            "                            c_derived_tbl *actbl)\n"
            "{\n"
            "  (void)state; (void)block; (void)last_dc_val; (void)dctbl; (void)actbl;\n"
            "  return buffer;\n"
            "}\n",
            rel,
        )
    )

    rel = "third_party/libjpeg_turbo/simd/arm/aarch64/jsimd.c"
    p = backup_file(source_dir, state_dir, rel, backed_up)
    txt = p.read_text()
    txt = _replace_between(
        txt,
        "GLOBAL(int)\njsimd_can_huff_encode_one_block(void)\n",
        "\nGLOBAL(int)\njsimd_can_encode_mcu_AC_first_prepare(void)\n",
        "GLOBAL(int)\n"
        "jsimd_can_huff_encode_one_block(void) { return 0; }\n\n"
        "GLOBAL(JOCTET *)\n"
        "jsimd_huff_encode_one_block(void *state, JOCTET *buffer, JCOEFPTR block,\n"
        "                            int last_dc_val, c_derived_tbl *dctbl,\n"
        "                            c_derived_tbl *actbl)\n"
        "{\n"
        "  (void)state; (void)block; (void)last_dc_val; (void)dctbl; (void)actbl;\n"
        "  return buffer;\n"
        "}\n",
        rel,
    )
    p.write_text(txt)


def apply(source_dir: Path, state_dir: Path) -> None:
    # Always restore any stale state from an interrupted run first.
    restore(source_dir, state_dir)
    state_dir.mkdir(parents=True, exist_ok=True)
    backed_up: list[str] = []

    # 1. Trim third_party/ffmpeg to 8-bit H.264 decoder only + compact metadata/BSS.
    ff_build_rel = "third_party/ffmpeg/BUILD.gn"
    ff_build = backup_file(source_dir, state_dir, ff_build_rel, backed_up)
    ff_text = ff_build.read_text()
    anchor = 'import("ffmpeg_options.gni")\n'
    ff_text = _replace_exact(ff_text, anchor, anchor + FFMPEG_FILTER_SNIPPET, ff_build_rel)
    log_anchor = '    "FFMPEG_CONFIGURATION=NULL",\n'
    ff_text = _replace_exact(
        ff_text, log_anchor, log_anchor + '    "CHROMIUM_NO_LOGGING",\n', ff_build_rel
    )
    ff_build.write_text(ff_text)

    # Stub out H.274 film grain synthesis (~684 KiB static .bss unused in WebRTC H.264).
    h274_c = backup_file(source_dir, state_dir, "third_party/ffmpeg/libavcodec/h274.c", backed_up)
    h274_c.write_text(FFMPEG_H274_STUB)
    h274_h_rel = "third_party/ffmpeg/libavcodec/h274.h"
    h274_h = backup_file(source_dir, state_dir, h274_h_rel, backed_up)
    h274_h.write_text(
        _replace_exact(
            h274_h.read_text(),
            "    return model_id == 0 && pix_fmt == AV_PIX_FMT_YUV420P;\n",
            "    (void)model_id; (void)pix_fmt;\n    return 0;\n",
            h274_h_rel,
        )
    )

    # Stub out ITU-T T.35 SEI side-data (drops Dolby Vision/HDR10+/AOM film grain + 32.8 KiB crc .bss).
    itut35_c = backup_file(source_dir, state_dir, "third_party/ffmpeg/libavcodec/itut35.c", backed_up)
    itut35_c.write_text(FFMPEG_ITUT35_STUB)
    sei_rel = "third_party/ffmpeg/libavcodec/h2645_sei.c"
    sei_p = backup_file(source_dir, state_dir, sei_rel, backed_up)
    sei_p.write_text(
        _replace_exact(
            sei_p.read_text(),
            "#if CONFIG_HEVC_SEI\n"
            "    ret = ff_aom_attach_film_grain_sets(&itut_t35->aom_film_grain, frame);\n"
            "    if (ret < 0)\n"
            "        return ret;\n"
            "#endif\n",
            "#if 0  /* Driscord: AOM film grain SEI trimmed */\n#endif\n",
            sei_rel,
        )
    )

    # Trim codec_desc.c (~43 KiB), options_table.h (~33 KiB), pixdesc.c (~30 KiB),
    # and shrink 4:2:2 CAVLC DC table from 13-bit 1-level (32 KiB .bss) to 7-bit 2-level (~1 KiB .bss).
    codec_desc = backup_file(source_dir, state_dir, "third_party/ffmpeg/libavcodec/codec_desc.c", backed_up)
    codec_desc.write_text(FFMPEG_CODEC_DESC_STUB)
    opts_tbl = backup_file(source_dir, state_dir, "third_party/ffmpeg/libavcodec/options_table.h", backed_up)
    opts_tbl.write_text(FFMPEG_OPTIONS_TABLE_STUB)
    _trim_ffmpeg_pixdesc(source_dir, state_dir, backed_up)

    cavlc_rel = "third_party/ffmpeg/libavcodec/h264_cavlc.c"
    cavlc = backup_file(source_dir, state_dir, cavlc_rel, backed_up)
    cavlc_txt = cavlc.read_text()
    cavlc_txt = _replace_exact(
        cavlc_txt,
        "#define CHROMA422_DC_COEFF_TOKEN_VLC_BITS 13\n",
        "#define CHROMA422_DC_COEFF_TOKEN_VLC_BITS 7\n",
        cavlc_rel,
    )
    cavlc_txt = _replace_exact(
        cavlc_txt,
        "static VLCElem chroma422_dc_coeff_token_vlc_table[1 << CHROMA422_DC_COEFF_TOKEN_VLC_BITS];\n",
        "static VLCElem chroma422_dc_coeff_token_vlc_table[256];\n",
        cavlc_rel,
    )
    cavlc_txt = _replace_exact(
        cavlc_txt,
        "            coeff_token = get_vlc2(gb, chroma422_dc_coeff_token_vlc_table,\n"
        "                                   CHROMA422_DC_COEFF_TOKEN_VLC_BITS, 1);\n",
        "            coeff_token = get_vlc2(gb, chroma422_dc_coeff_token_vlc_table,\n"
        "                                   CHROMA422_DC_COEFF_TOKEN_VLC_BITS, 2);\n",
        cavlc_rel,
    )
    cavlc.write_text(cavlc_txt)

    # Strip >8-bit H.264 C templates + x86/aarch64 10-bit init dispatch.
    _trim_ffmpeg_h264_8bit(source_dir, state_dir, backed_up)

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

    # 2. Trim dead highbd/non-realtime paths from third_party/libaom.
    _trim_libaom(source_dir, state_dir, backed_up)

    # 3. Trim VP9 and VP9-only vpx_dsp sources from third_party/libvpx when rtc_libvpx_build_vp9=false.
    vpx_build_rel = "third_party/libvpx/BUILD.gn"
    vpx_build = backup_file(source_dir, state_dir, vpx_build_rel, backed_up)
    vpx_text = vpx_build.read_text()
    vpx_anchor = 'import("//third_party/libvpx/libvpx_srcs.gni")\n'
    vpx_text = _replace_exact(vpx_text, vpx_anchor, vpx_anchor + LIBVPX_FILTER_SNIPPET, vpx_build_rel)

    vp9_rc_target = (
        '    "//third_party/libvpx/source/libvpx/vp9/ratectrl_rtc.cc",\n'
        '    "//third_party/libvpx/source/libvpx/vp9/ratectrl_rtc.h",\n'
    )
    vpx_text = _replace_exact(vpx_text, vp9_rc_target, "", vpx_build_rel)
    vpx_rc_anchor = '    "//third_party/libvpx/source/libvpx/vpx/internal/vpx_ratectrl_rtc.h",\n  ]\n'
    vpx_text = _replace_exact(
        vpx_text,
        vpx_rc_anchor,
        vpx_rc_anchor
        + "  if (rtc_libvpx_build_vp9) {\n"
        + "    sources += [\n"
        + '      "//third_party/libvpx/source/libvpx/vp9/ratectrl_rtc.cc",\n'
        + '      "//third_party/libvpx/source/libvpx/vp9/ratectrl_rtc.h",\n'
        + "    ]\n"
        + "  }\n",
        vpx_build_rel,
    )
    vpx_build.write_text(vpx_text)

    # Strip VP9-only & highbd assignments inside setup_rtcd_internal() across all targets
    # so vpx_dsp_rtcd.c does not pull dead VP9 transforms/loopfilter/convolve/quantize/highbd
    # into libwebrtc.a or linked binaries, while keeping declarations intact.
    vpx_config_root = source_dir / "third_party/libvpx/source/config"
    for rtcd in sorted(vpx_config_root.glob("*/*/vpx_dsp_rtcd.h")):
        rel = str(rtcd.relative_to(source_dir))
        p = backup_file(source_dir, state_dir, rel, backed_up)
        out_lines: list[str] = []
        in_setup = False
        for ln in p.read_text().splitlines(keepends=True):
            if "setup_rtcd_internal(" in ln:
                in_setup = True
            if in_setup and VPX_DSP_VP9_ONLY_RE.search(ln):
                continue
            out_lines.append(ln)
        p.write_text("".join(out_lines))

    # 4. WebRTC's Dav1dDecoder::OutputPicture accepts only 8-bit frames.
    dav_build = backup_file(source_dir, state_dir, "third_party/dav1d/BUILD.gn", backed_up)
    dav_text = dav_build.read_text()
    for old, new in (
        ('    ":dav1d_10bit",\n', ""),
        ("sources = x86_asm_sources", 'sources = filter_exclude(x86_asm_sources, [ "*16_*.asm" ])'),
        (
            "sources += arm64_asm_sources",
            'sources += filter_exclude(arm64_asm_sources, [ "*16.S", "*16_sve.S" ])',
        ),
    ):
        dav_text = _replace_exact(dav_text, old, new, "third_party/dav1d/BUILD.gn")
    dav_build.write_text(dav_text)

    # Android shares the Linux arm64 config.
    for platform in ("linux/x64", "win/x64", "apple/arm64", "linux/arm64"):
        rel = f"third_party/dav1d/config/{platform}/config.h"
        config = backup_file(source_dir, state_dir, rel, backed_up)
        text = config.read_text()
        if "#define CONFIG_8BPC 1\n" not in text or text.count("#define CONFIG_16BPC 1\n") != 1:
            raise SystemExit(f"Unexpected dav1d bit depths in {rel}")
        config.write_text(text.replace("#define CONFIG_16BPC 1\n", "#define CONFIG_16BPC 0\n"))

    # 5. Trim JPEG encoder Huffman SIMD (~100 KiB .rodata) while keeping 8-bit MJPEG decode intact.
    _trim_libjpeg_turbo(source_dir, state_dir, backed_up)

    print(f"Trimmed {len(backed_up)} third_party files (8-bit H.264, 8-bit RT AV1, VP8, 8-bit dav1d, MJPEG dec)")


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
