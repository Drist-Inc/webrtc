/*
 * Copyright 2025 The WebRTC project authors. All rights reserved.
 *
 * Use of this source code is governed by a BSD-style license
 * that can be found in the LICENSE file in the root of the source
 * tree. An additional intellectual property rights grant can be found
 * in the file PATENTS.  All contributing project authors may
 * be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/video_coding/utility/av1_qp_parser.h"

#include <algorithm>
#include <array>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

#include "rtc_base/bitstream_reader.h"

namespace webrtc {
namespace {

constexpr uint8_t kObuSequenceHeader = 1;
constexpr uint8_t kObuTemporalDelimiter = 2;
constexpr uint8_t kObuFrameHeader = 3;
constexpr uint8_t kObuFrame = 6;
constexpr uint8_t kObuRedundantFrameHeader = 7;

constexpr uint8_t kFrameKey = 0;
constexpr uint8_t kFrameInter = 1;
constexpr uint8_t kFrameIntraOnly = 2;
constexpr uint8_t kFrameSwitch = 3;

constexpr int kNumRefFrames = 8;
constexpr int kNumInterRefFrames = 7;
constexpr int kSelectScreenContentTools = 2;
constexpr int kSelectIntegerMv = 2;
constexpr int kSuperResScaleNumerator = 8;
constexpr int kMaxTileWidth = 4096;
constexpr int kMaxTileArea = 4096 * 2304;
constexpr int kMaxTileCols = 64;
constexpr int kMaxTileRows = 64;
constexpr int kMaxOperatingPoints = 32;

bool IsIntraFrame(uint8_t frame_type) {
  return frame_type == kFrameKey || frame_type == kFrameIntraOnly;
}

int TileLog2(int blk_size, int target) {
  int k = 0;
  for (; (blk_size << k) < target; ++k) {
  }
  return k;
}

int CeilLog2(int value) {
  int k = 0;
  int v = value - 1;
  while (v > 0) {
    v >>= 1;
    ++k;
  }
  return k;
}

void SkipUvlc(BitstreamReader& reader) {
  int leading_zeros = 0;
  while (leading_zeros < 32) {
    if (reader.ReadBit() != 0) {
      break;
    }
    ++leading_zeros;
  }
  if (leading_zeros < 32) {
    reader.ConsumeBits(leading_zeros);
  }
}

int GetRelativeDistance(int a, int b, int order_hint_bits) {
  if (order_hint_bits == 0) {
    return 0;
  }
  int diff = a - b;
  int m = 1 << (order_hint_bits - 1);
  return (diff & (m - 1)) - (diff & m);
}

struct SequenceHeader {
  bool reduced_still_picture_header = false;
  bool decoder_model_info_present = false;
  bool equal_picture_interval = false;
  int buffer_removal_time_length = 0;
  int frame_presentation_time_length = 0;
  int operating_points_cnt = 1;
  std::array<uint16_t, kMaxOperatingPoints> operating_point_idc = {};
  std::array<bool, kMaxOperatingPoints> decoder_model_present_for_op = {};
  int frame_width_bits = 0;
  int frame_height_bits = 0;
  int32_t max_frame_width = 0;
  int32_t max_frame_height = 0;
  bool frame_id_numbers_present = false;
  int delta_frame_id_length = 0;
  int frame_id_length = 0;
  bool use_128x128_superblock = false;
  bool enable_order_hint = false;
  bool enable_ref_frame_mvs = false;
  int order_hint_bits = 0;
  int force_screen_content_tools = kSelectScreenContentTools;
  int force_integer_mv = kSelectIntegerMv;
  bool enable_superres = false;

  bool operator==(const SequenceHeader& other) const = default;
};

struct RefFrameState {
  bool valid = false;
  bool showable_frame = false;
  uint8_t frame_type = kFrameKey;
  uint16_t frame_id = 0;
  int order_hint = 0;
  int32_t upscaled_width = 0;
  int32_t height = 0;
  int32_t render_width = 0;
  int32_t render_height = 0;
};

struct FrameHeaderInfo {
  bool show_existing_frame = false;
  int frame_to_show = 0;
  uint8_t frame_type = kFrameKey;
  bool show_frame = false;
  bool showable_frame = false;
  bool error_resilient_mode = false;
  uint16_t current_frame_id = 0;
  bool frame_size_override_flag = false;
  int order_hint = 0;
  uint8_t refresh_frame_flags = 0;
  int32_t width = 0;
  int32_t upscaled_width = 0;
  int32_t height = 0;
  int32_t render_width = 0;
  int32_t render_height = 0;
  int columns4x4 = 0;
  int rows4x4 = 0;
  std::array<int8_t, kNumInterRefFrames> ref_frame_idx = {};
  uint32_t base_q_idx = 0;
};

bool ParseSequenceHeader(std::span<const uint8_t> payload,
                         SequenceHeader* out) {
  BitstreamReader reader(payload);
  SequenceHeader seq;

  reader.ConsumeBits(3);  // seq_profile
  reader.ConsumeBits(1);  // still_picture
  seq.reduced_still_picture_header = reader.Read<bool>();

  if (seq.reduced_still_picture_header) {
    seq.operating_points_cnt = 1;
    seq.operating_point_idc[0] = 0;
    seq.decoder_model_present_for_op[0] = false;
    reader.ConsumeBits(5);  // seq_level_idx[0]
  } else {
    int buffer_delay_length = 0;
    if (reader.Read<bool>()) {  // timing_info_present_flag
      reader.ConsumeBits(32);   // num_units_in_display_tick
      reader.ConsumeBits(32);   // time_scale
      seq.equal_picture_interval = reader.Read<bool>();
      if (seq.equal_picture_interval) {
        SkipUvlc(reader);
      }
      seq.decoder_model_info_present = reader.Read<bool>();
      if (seq.decoder_model_info_present) {
        buffer_delay_length = static_cast<int>(reader.ReadBits(5)) + 1;
        reader.ConsumeBits(32);  // num_units_in_decoding_tick
        seq.buffer_removal_time_length =
            static_cast<int>(reader.ReadBits(5)) + 1;
        seq.frame_presentation_time_length =
            static_cast<int>(reader.ReadBits(5)) + 1;
      }
    }
    const bool initial_display_delay_present = reader.Read<bool>();
    seq.operating_points_cnt = static_cast<int>(reader.ReadBits(5)) + 1;
    for (int i = 0; i < seq.operating_points_cnt; ++i) {
      seq.operating_point_idc[i] = static_cast<uint16_t>(reader.ReadBits(12));
      const uint32_t seq_level_idx = static_cast<uint32_t>(reader.ReadBits(5));
      if (seq_level_idx > 7) {
        reader.ConsumeBits(1);  // seq_tier
      }
      if (seq.decoder_model_info_present) {
        seq.decoder_model_present_for_op[i] = reader.Read<bool>();
        if (seq.decoder_model_present_for_op[i]) {
          reader.ConsumeBits(2 * buffer_delay_length + 1);
        }
      }
      if (initial_display_delay_present) {
        if (reader.Read<bool>()) {
          reader.ConsumeBits(4);
        }
      }
    }
  }

  seq.frame_width_bits = static_cast<int>(reader.ReadBits(4)) + 1;
  seq.frame_height_bits = static_cast<int>(reader.ReadBits(4)) + 1;
  seq.max_frame_width =
      static_cast<int32_t>(reader.ReadBits(seq.frame_width_bits)) + 1;
  seq.max_frame_height =
      static_cast<int32_t>(reader.ReadBits(seq.frame_height_bits)) + 1;

  if (!seq.reduced_still_picture_header) {
    seq.frame_id_numbers_present = reader.Read<bool>();
    if (seq.frame_id_numbers_present) {
      seq.delta_frame_id_length = static_cast<int>(reader.ReadBits(4)) + 2;
      const int additional_frame_id_length =
          static_cast<int>(reader.ReadBits(3)) + 1;
      seq.frame_id_length =
          seq.delta_frame_id_length + additional_frame_id_length;
      if (seq.frame_id_length > 16) {
        return false;
      }
    }
  }

  seq.use_128x128_superblock = reader.Read<bool>();
  reader.ConsumeBits(2);  // enable_filter_intra, enable_intra_edge_filter

  if (seq.reduced_still_picture_header) {
    seq.force_screen_content_tools = kSelectScreenContentTools;
    seq.force_integer_mv = kSelectIntegerMv;
  } else {
    reader.ConsumeBits(4);  // interintra, masked, warped, dual_filter
    seq.enable_order_hint = reader.Read<bool>();
    if (seq.enable_order_hint) {
      reader.ConsumeBits(1);  // enable_jnt_comp
      seq.enable_ref_frame_mvs = reader.Read<bool>();
    }
    if (reader.Read<bool>()) {  // seq_choose_screen_content_tools
      seq.force_screen_content_tools = kSelectScreenContentTools;
    } else {
      seq.force_screen_content_tools = reader.ReadBit();
    }
    if (seq.force_screen_content_tools > 0) {
      if (reader.Read<bool>()) {  // seq_choose_integer_mv
        seq.force_integer_mv = kSelectIntegerMv;
      } else {
        seq.force_integer_mv = reader.ReadBit();
      }
    } else {
      seq.force_integer_mv = kSelectIntegerMv;
    }
    if (seq.enable_order_hint) {
      seq.order_hint_bits = static_cast<int>(reader.ReadBits(3)) + 1;
    }
  }

  seq.enable_superres = reader.Read<bool>();
  if (!reader.Ok()) {
    return false;
  }
  *out = seq;
  return true;
}

class Av1QpHeaderParser : public Av1QpParser {
 public:
  Av1QpHeaderParser() = default;

  std::optional<uint32_t> Parse(std::span<const uint8_t> frame_data) override {
    return Parse(frame_data, 0);
  }

  std::optional<uint32_t> Parse(std::span<const uint8_t> frame_data,
                                int operating_point) override {
    if (frame_data.empty()) {
      return std::nullopt;
    }

    std::optional<uint32_t> highest_acceptable_spatial_layers_qp;
    size_t pos = 0;
    const size_t size = frame_data.size();

    while (pos < size) {
      const uint8_t header = frame_data[pos++];
      if ((header & 0x80) != 0) {
        return std::nullopt;
      }
      const uint8_t obu_type = (header >> 3) & 0x0F;
      const bool has_extension = (header & 0x04) != 0;
      const bool has_size_field = (header & 0x02) != 0;

      uint8_t temporal_id = 0;
      uint8_t spatial_id = 0;
      if (has_extension) {
        if (pos >= size) {
          return std::nullopt;
        }
        const uint8_t ext = frame_data[pos++];
        temporal_id = (ext >> 5) & 0x07;
        spatial_id = (ext >> 3) & 0x03;
      }

      size_t obu_size = 0;
      if (has_size_field) {
        uint64_t decoded = 0;
        bool terminated = false;
        for (int i = 0; i < 8; ++i) {
          if (pos >= size) {
            return std::nullopt;
          }
          const uint8_t byte = frame_data[pos++];
          decoded |= static_cast<uint64_t>(byte & 0x7F) << (7 * i);
          if ((byte & 0x80) == 0) {
            terminated = true;
            break;
          }
        }
        if (!terminated || decoded > size - pos) {
          return std::nullopt;
        }
        obu_size = static_cast<size_t>(decoded);
      } else {
        obu_size = size - pos;
      }

      const std::span<const uint8_t> payload = frame_data.subspan(pos, obu_size);
      pos += obu_size;

      if (obu_type == kObuTemporalDelimiter) {
        continue;
      }
      if (obu_type == kObuSequenceHeader) {
        SequenceHeader seq;
        if (!ParseSequenceHeader(payload, &seq)) {
          return std::nullopt;
        }
        if (!has_sequence_header_ || !(seq == sequence_header_)) {
          refs_.fill(RefFrameState{});
          current_frame_id_ = -1;
        }
        sequence_header_ = seq;
        has_sequence_header_ = true;
        continue;
      }

      if (has_sequence_header_) {
        const int op_idx =
            (operating_point >= 0 &&
             operating_point < sequence_header_.operating_points_cnt)
                ? operating_point
                : 0;
        const uint16_t idc = sequence_header_.operating_point_idc[op_idx];
        if (idc != 0) {
          const bool in_temporal = ((idc >> temporal_id) & 1) != 0;
          const bool in_spatial = ((idc >> (spatial_id + 8)) & 1) != 0;
          if (!in_temporal || !in_spatial) {
            continue;
          }
        }
      }

      if (obu_type == kObuRedundantFrameHeader) {
        continue;
      }

      if (obu_type == kObuFrameHeader || obu_type == kObuFrame) {
        if (!has_sequence_header_) {
          return std::nullopt;
        }
        FrameHeaderInfo fh;
        if (!ParseFrameHeader(payload, temporal_id, spatial_id, &fh)) {
          return std::nullopt;
        }
        if (!fh.show_existing_frame && fh.base_q_idx != 0) {
          highest_acceptable_spatial_layers_qp = fh.base_q_idx;
        }
        UpdateReferenceFrames(fh);
      }
    }

    return highest_acceptable_spatial_layers_qp;
  }

 private:
  void MarkInvalidReferenceFrames() {
    int lower_bound =
        current_frame_id_ - (1 << sequence_header_.delta_frame_id_length);
    bool lower_bound_is_smaller = true;
    if (lower_bound <= 0) {
      lower_bound += 1 << sequence_header_.frame_id_length;
      lower_bound_is_smaller = false;
    }
    for (int i = 0; i < kNumRefFrames; ++i) {
      const int ref_id = refs_[i].frame_id;
      if (lower_bound_is_smaller) {
        if (ref_id > current_frame_id_ || ref_id < lower_bound) {
          refs_[i].valid = false;
        }
      } else {
        if (ref_id > current_frame_id_ && ref_id < lower_bound) {
          refs_[i].valid = false;
        }
      }
    }
  }

  bool ParseSuperResAndComputeSize(BitstreamReader& reader,
                                   FrameHeaderInfo* fh) const {
    fh->upscaled_width = fh->width;
    bool use_superres = false;
    if (sequence_header_.enable_superres) {
      use_superres = reader.Read<bool>();
    }
    if (use_superres) {
      const int denom = static_cast<int>(reader.ReadBits(3)) + 9;
      fh->width =
          (fh->upscaled_width * kSuperResScaleNumerator + (denom / 2)) / denom;
    }
    if (!reader.Ok() || fh->width <= 0 || fh->height <= 0 ||
        fh->upscaled_width > INT32_MAX / fh->height) {
      return false;
    }
    fh->columns4x4 = ((fh->width + 7) >> 3) << 1;
    fh->rows4x4 = ((fh->height + 7) >> 3) << 1;
    return true;
  }

  bool ParseFrameSizeAndRenderSize(BitstreamReader& reader,
                                   FrameHeaderInfo* fh) const {
    if (fh->frame_size_override_flag) {
      fh->width =
          static_cast<int32_t>(reader.ReadBits(sequence_header_.frame_width_bits)) +
          1;
      fh->height = static_cast<int32_t>(
                       reader.ReadBits(sequence_header_.frame_height_bits)) +
                   1;
      if (!reader.Ok() || fh->width > sequence_header_.max_frame_width ||
          fh->height > sequence_header_.max_frame_height) {
        return false;
      }
    } else {
      fh->width = sequence_header_.max_frame_width;
      fh->height = sequence_header_.max_frame_height;
    }
    if (!ParseSuperResAndComputeSize(reader, fh)) {
      return false;
    }
    if (reader.Read<bool>()) {  // render_and_frame_size_different
      fh->render_width = static_cast<int32_t>(reader.ReadBits(16)) + 1;
      fh->render_height = static_cast<int32_t>(reader.ReadBits(16)) + 1;
    } else {
      fh->render_width = fh->upscaled_width;
      fh->render_height = fh->height;
    }
    return reader.Ok();
  }

  bool SetFrameReferences(int8_t last_frame_idx,
                          int8_t gold_frame_idx,
                          FrameHeaderInfo* fh) const {
    fh->ref_frame_idx.fill(-1);
    fh->ref_frame_idx[0] = last_frame_idx;  // LAST_FRAME
    fh->ref_frame_idx[3] = gold_frame_idx;  // GOLDEN_FRAME

    std::array<bool, kNumRefFrames> used = {};
    used[last_frame_idx] = true;
    used[gold_frame_idx] = true;

    const int cur_hint = 1 << (sequence_header_.order_hint_bits - 1);
    std::array<int, kNumRefFrames> shifted = {};
    for (int i = 0; i < kNumRefFrames; ++i) {
      shifted[i] = cur_hint +
                   GetRelativeDistance(refs_[i].order_hint, fh->order_hint,
                                       sequence_header_.order_hint_bits);
    }

    if (shifted[last_frame_idx] >= cur_hint ||
        shifted[gold_frame_idx] >= cur_hint) {
      return false;
    }

    auto find_latest_backward = [&]() {
      int ref = -1;
      int best = INT_MIN;
      for (int i = 0; i < kNumRefFrames; ++i) {
        if (!used[i] && shifted[i] >= cur_hint && shifted[i] >= best) {
          ref = i;
          best = shifted[i];
        }
      }
      return ref;
    };
    auto find_earliest_backward = [&]() {
      int ref = -1;
      int best = INT_MAX;
      for (int i = 0; i < kNumRefFrames; ++i) {
        if (!used[i] && shifted[i] >= cur_hint && shifted[i] < best) {
          ref = i;
          best = shifted[i];
        }
      }
      return ref;
    };
    auto find_latest_forward = [&]() {
      int ref = -1;
      int best = INT_MIN;
      for (int i = 0; i < kNumRefFrames; ++i) {
        if (!used[i] && shifted[i] < cur_hint && shifted[i] >= best) {
          ref = i;
          best = shifted[i];
        }
      }
      return ref;
    };

    int ref = find_latest_backward();
    if (ref >= 0) {
      fh->ref_frame_idx[6] = static_cast<int8_t>(ref);  // ALTREF
      used[ref] = true;
    }
    ref = find_earliest_backward();
    if (ref >= 0) {
      fh->ref_frame_idx[4] = static_cast<int8_t>(ref);  // BWDREF
      used[ref] = true;
    }
    ref = find_earliest_backward();
    if (ref >= 0) {
      fh->ref_frame_idx[5] = static_cast<int8_t>(ref);  // ALTREF2
      used[ref] = true;
    }

    constexpr int kRemOrder[5] = {1, 2, 4, 5, 6};
    for (int slot : kRemOrder) {
      if (fh->ref_frame_idx[slot] < 0) {
        ref = find_latest_forward();
        if (ref >= 0) {
          fh->ref_frame_idx[slot] = static_cast<int8_t>(ref);
          used[ref] = true;
        }
      }
    }

    int earliest = 0;
    for (int i = 1; i < kNumRefFrames; ++i) {
      if (shifted[i] < shifted[earliest]) {
        earliest = i;
      }
    }
    for (int8_t& idx : fh->ref_frame_idx) {
      if (idx < 0) {
        idx = static_cast<int8_t>(earliest);
      }
    }
    return true;
  }

  bool ParseTileInfo(BitstreamReader& reader, const FrameHeaderInfo& fh) const {
    const int sb_cols = sequence_header_.use_128x128_superblock
                            ? ((fh.columns4x4 + 31) >> 5)
                            : ((fh.columns4x4 + 15) >> 4);
    const int sb_rows = sequence_header_.use_128x128_superblock
                            ? ((fh.rows4x4 + 31) >> 5)
                            : ((fh.rows4x4 + 15) >> 4);
    const int sb_shift = sequence_header_.use_128x128_superblock ? 5 : 4;
    const int sb_size = 2 + sb_shift;
    const int sb_max_tile_width = kMaxTileWidth >> sb_size;
    const int sb_max_tile_area = kMaxTileArea >> (2 * sb_size);
    const int min_log2_cols = TileLog2(sb_max_tile_width, sb_cols);
    const int max_log2_cols = CeilLog2(std::min(sb_cols, kMaxTileCols));
    const int max_log2_rows = CeilLog2(std::min(sb_rows, kMaxTileRows));
    const int min_log2_tiles =
        std::max(min_log2_cols, TileLog2(sb_max_tile_area, sb_rows * sb_cols));

    int tile_cols_log2 = 0;
    int tile_rows_log2 = 0;
    int tile_cols = 0;
    int tile_rows = 0;

    if (reader.Read<bool>()) {  // uniform_tile_spacing_flag
      tile_cols_log2 = min_log2_cols;
      while (tile_cols_log2 < max_log2_cols) {
        if (reader.ReadBit() == 0) {
          break;
        }
        ++tile_cols_log2;
      }
      const int tile_width_sb =
          (sb_cols + (1 << tile_cols_log2) - 1) >> tile_cols_log2;
      if (tile_width_sb <= 0) {
        return false;
      }
      tile_cols = (sb_cols + tile_width_sb - 1) / tile_width_sb;

      const int min_log2_rows = std::max(min_log2_tiles - tile_cols_log2, 0);
      tile_rows_log2 = min_log2_rows;
      while (tile_rows_log2 < max_log2_rows) {
        if (reader.ReadBit() == 0) {
          break;
        }
        ++tile_rows_log2;
      }
      const int tile_height_sb =
          (sb_rows + (1 << tile_rows_log2) - 1) >> tile_rows_log2;
      if (tile_height_sb <= 0) {
        return false;
      }
      tile_rows = (sb_rows + tile_height_sb - 1) / tile_height_sb;
    } else {
      int widest_tile_sb = 1;
      for (int start = 0; start < sb_cols; ++tile_cols) {
        if (tile_cols >= kMaxTileCols) {
          return false;
        }
        const int max_w = std::min(sb_cols - start, sb_max_tile_width);
        const int width_sb =
            static_cast<int>(reader.ReadNonSymmetric(max_w)) + 1;
        widest_tile_sb = std::max(widest_tile_sb, width_sb);
        start += width_sb;
      }
      tile_cols_log2 = CeilLog2(tile_cols);

      int max_tile_area_sb = sb_rows * sb_cols;
      if (min_log2_tiles > 0) {
        max_tile_area_sb >>= (min_log2_tiles + 1);
      }
      const int max_tile_height_sb =
          std::max(max_tile_area_sb / widest_tile_sb, 1);

      for (int start = 0; start < sb_rows; ++tile_rows) {
        if (tile_rows >= kMaxTileRows) {
          return false;
        }
        const int max_h = std::min(sb_rows - start, max_tile_height_sb);
        const int height_sb =
            static_cast<int>(reader.ReadNonSymmetric(max_h)) + 1;
        start += height_sb;
      }
      tile_rows_log2 = CeilLog2(tile_rows);
    }

    const int tile_bits = tile_cols_log2 + tile_rows_log2;
    if (tile_bits > 0) {
      const int context_update_tile_id =
          static_cast<int>(reader.ReadBits(tile_bits));
      if (context_update_tile_id >= tile_cols * tile_rows) {
        return false;
      }
      reader.ConsumeBits(2);  // tile_size_bytes_minus_1
    }
    return reader.Ok();
  }

  bool ParseFrameHeader(std::span<const uint8_t> payload,
                        uint8_t temporal_id,
                        uint8_t spatial_id,
                        FrameHeaderInfo* fh) {
    BitstreamReader reader(payload);

    if (sequence_header_.reduced_still_picture_header) {
      fh->frame_type = kFrameKey;
      fh->show_frame = true;
      fh->showable_frame = false;
      fh->error_resilient_mode = true;
    } else {
      fh->show_existing_frame = reader.Read<bool>();
      if (fh->show_existing_frame) {
        fh->frame_to_show = static_cast<int>(reader.ReadBits(3));
        if (sequence_header_.decoder_model_info_present &&
            !sequence_header_.equal_picture_interval) {
          reader.ConsumeBits(sequence_header_.frame_presentation_time_length);
        }
        if (sequence_header_.frame_id_numbers_present) {
          const uint16_t display_id = static_cast<uint16_t>(
              reader.ReadBits(sequence_header_.frame_id_length));
          if (!reader.Ok() || !refs_[fh->frame_to_show].valid ||
              display_id != refs_[fh->frame_to_show].frame_id) {
            return false;
          }
        }
        if (!reader.Ok() || !refs_[fh->frame_to_show].valid ||
            !refs_[fh->frame_to_show].showable_frame) {
          return false;
        }
        if (refs_[fh->frame_to_show].frame_type == kFrameKey) {
          fh->refresh_frame_flags = 0xFF;
          refs_[fh->frame_to_show].showable_frame = false;
          current_frame_id_ = refs_[fh->frame_to_show].frame_id;
        }
        return true;
      }

      fh->frame_type = static_cast<uint8_t>(reader.ReadBits(2));
      fh->show_frame = reader.Read<bool>();
      if (fh->show_frame && sequence_header_.decoder_model_info_present &&
          !sequence_header_.equal_picture_interval) {
        reader.ConsumeBits(sequence_header_.frame_presentation_time_length);
      }
      if (fh->show_frame) {
        fh->showable_frame = (fh->frame_type != kFrameKey);
      } else {
        fh->showable_frame = reader.Read<bool>();
      }
      if (fh->frame_type == kFrameSwitch ||
          (fh->frame_type == kFrameKey && fh->show_frame)) {
        fh->error_resilient_mode = true;
      } else {
        fh->error_resilient_mode = reader.Read<bool>();
      }
    }

    if (fh->frame_type == kFrameKey && fh->show_frame) {
      refs_.fill(RefFrameState{});
    }

    const bool disable_cdf_update = reader.Read<bool>();
    bool allow_screen_content_tools = false;
    if (sequence_header_.force_screen_content_tools ==
        kSelectScreenContentTools) {
      allow_screen_content_tools = reader.Read<bool>();
    } else {
      allow_screen_content_tools =
          sequence_header_.force_screen_content_tools != 0;
    }

    int force_integer_mv = 0;
    if (allow_screen_content_tools) {
      if (sequence_header_.force_integer_mv == kSelectIntegerMv) {
        force_integer_mv = reader.ReadBit();
      } else {
        force_integer_mv = sequence_header_.force_integer_mv;
      }
    }
    if (IsIntraFrame(fh->frame_type)) {
      force_integer_mv = 1;
    }

    if (sequence_header_.frame_id_numbers_present) {
      fh->current_frame_id = static_cast<uint16_t>(
          reader.ReadBits(sequence_header_.frame_id_length));
      const int prev_id = current_frame_id_;
      current_frame_id_ = fh->current_frame_id;
      if (fh->frame_type != kFrameKey || !fh->show_frame) {
        if (prev_id >= 0) {
          int diff = current_frame_id_ - prev_id;
          const int max_id = 1 << sequence_header_.frame_id_length;
          if (diff <= 0) {
            diff += max_id;
          }
          if (diff >= max_id / 2) {
            return false;
          }
        }
        MarkInvalidReferenceFrames();
      }
    } else {
      fh->current_frame_id = 0;
      current_frame_id_ = 0;
    }

    if (fh->frame_type == kFrameSwitch) {
      fh->frame_size_override_flag = true;
    } else if (!sequence_header_.reduced_still_picture_header) {
      fh->frame_size_override_flag = reader.Read<bool>();
    }

    if (sequence_header_.order_hint_bits > 0) {
      fh->order_hint =
          static_cast<int>(reader.ReadBits(sequence_header_.order_hint_bits));
    }

    if (!IsIntraFrame(fh->frame_type) && !fh->error_resilient_mode) {
      reader.ConsumeBits(3);  // primary_ref_frame
    }

    if (sequence_header_.decoder_model_info_present) {
      if (reader.Read<bool>()) {  // buffer_removal_time_present_flag
        for (int i = 0; i < sequence_header_.operating_points_cnt; ++i) {
          if (!sequence_header_.decoder_model_present_for_op[i]) {
            continue;
          }
          const uint16_t idc = sequence_header_.operating_point_idc[i];
          if (idc == 0 || ((((idc >> temporal_id) & 1) != 0) &&
                           (((idc >> (spatial_id + 8)) & 1) != 0))) {
            reader.ConsumeBits(sequence_header_.buffer_removal_time_length);
          }
        }
      }
    }

    if (fh->frame_type == kFrameSwitch ||
        (fh->frame_type == kFrameKey && fh->show_frame)) {
      fh->refresh_frame_flags = 0xFF;
    } else {
      fh->refresh_frame_flags = static_cast<uint8_t>(reader.ReadBits(8));
      if (fh->frame_type == kFrameIntraOnly &&
          fh->refresh_frame_flags == 0xFF) {
        return false;
      }
    }

    if ((!IsIntraFrame(fh->frame_type) || fh->refresh_frame_flags != 0xFF) &&
        fh->error_resilient_mode && sequence_header_.enable_order_hint) {
      for (int i = 0; i < kNumRefFrames; ++i) {
        const int ref_hint =
            static_cast<int>(reader.ReadBits(sequence_header_.order_hint_bits));
        if (ref_hint != refs_[i].order_hint) {
          refs_[i].valid = false;
        }
      }
    }

    if (IsIntraFrame(fh->frame_type)) {
      if (!ParseFrameSizeAndRenderSize(reader, fh)) {
        return false;
      }
      if (allow_screen_content_tools && fh->width == fh->upscaled_width) {
        reader.ConsumeBits(1);  // allow_intrabc
      }
    } else {
      bool frame_refs_short_signaling = false;
      if (sequence_header_.enable_order_hint) {
        frame_refs_short_signaling = reader.Read<bool>();
        if (frame_refs_short_signaling) {
          const int8_t last_idx = static_cast<int8_t>(reader.ReadBits(3));
          const int8_t gold_idx = static_cast<int8_t>(reader.ReadBits(3));
          if (!reader.Ok() || !SetFrameReferences(last_idx, gold_idx, fh)) {
            return false;
          }
        }
      }

      for (int i = 0; i < kNumInterRefFrames; ++i) {
        if (!frame_refs_short_signaling) {
          fh->ref_frame_idx[i] = static_cast<int8_t>(reader.ReadBits(3));
        }
        const int idx = fh->ref_frame_idx[i];
        if (!reader.Ok() || idx < 0 || idx >= kNumRefFrames ||
            !refs_[idx].valid) {
          return false;
        }
        if (sequence_header_.frame_id_numbers_present) {
          const int delta_id =
              static_cast<int>(
                  reader.ReadBits(sequence_header_.delta_frame_id_length)) +
              1;
          const int max_id = 1 << sequence_header_.frame_id_length;
          const int expected_id =
              (fh->current_frame_id + max_id - delta_id) % max_id;
          if (!reader.Ok() || expected_id != refs_[idx].frame_id) {
            return false;
          }
        }
      }

      if (fh->frame_size_override_flag && !fh->error_resilient_mode) {
        bool found_ref = false;
        for (int idx : fh->ref_frame_idx) {
          if (reader.Read<bool>()) {
            found_ref = true;
            fh->width = refs_[idx].upscaled_width;
            fh->height = refs_[idx].height;
            fh->render_width = refs_[idx].render_width;
            fh->render_height = refs_[idx].render_height;
            if (!ParseSuperResAndComputeSize(reader, fh)) {
              return false;
            }
            break;
          }
        }
        if (!found_ref && !ParseFrameSizeAndRenderSize(reader, fh)) {
          return false;
        }
      } else {
        if (!ParseFrameSizeAndRenderSize(reader, fh)) {
          return false;
        }
      }

      if (force_integer_mv == 0) {
        reader.ConsumeBits(1);  // allow_high_precision_mv
      }
      if (!reader.Read<bool>()) {  // is_filter_switchable
        reader.ConsumeBits(2);     // interpolation_filter
      }
      reader.ConsumeBits(1);  // is_motion_mode_switchable
      if (!fh->error_resilient_mode && sequence_header_.enable_ref_frame_mvs) {
        reader.ConsumeBits(1);  // use_ref_frame_mvs
      }
    }

    if (!disable_cdf_update && !sequence_header_.reduced_still_picture_header) {
      reader.ConsumeBits(1);  // disable_frame_end_update_cdf
    }

    if (!ParseTileInfo(reader, *fh)) {
      return false;
    }

    // quantization_params(): base_q_idx is the first 8-bit field.
    fh->base_q_idx = static_cast<uint32_t>(reader.ReadBits(8));
    return reader.Ok();
  }

  void UpdateReferenceFrames(const FrameHeaderInfo& fh) {
    if (fh.refresh_frame_flags == 0) {
      return;
    }
    RefFrameState next;
    if (fh.show_existing_frame) {
      next = refs_[fh.frame_to_show];
    } else {
      next.valid = true;
      next.showable_frame = fh.showable_frame;
      next.frame_type = fh.frame_type;
      next.frame_id = fh.current_frame_id;
      next.order_hint = fh.order_hint;
      next.upscaled_width = fh.upscaled_width;
      next.height = fh.height;
      next.render_width = fh.render_width;
      next.render_height = fh.render_height;
    }
    for (int i = 0; i < kNumRefFrames; ++i) {
      if ((fh.refresh_frame_flags & (1u << i)) != 0) {
        refs_[i] = next;
      }
    }
  }

  bool has_sequence_header_ = false;
  SequenceHeader sequence_header_;
  std::array<RefFrameState, kNumRefFrames> refs_ = {};
  int current_frame_id_ = -1;
};

}  // namespace

std::unique_ptr<Av1QpParser> Av1QpParser::Create(Settings /*settings*/) {
  // Both base QP and average QP settings use the lightweight OBU header parser
  // without pulling libgav1 into the build.
  return std::make_unique<Av1QpHeaderParser>();
}

}  // namespace webrtc
