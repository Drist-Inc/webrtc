/*
 *  Copyright (c) 2014 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/rtp_rtcp/source/rtp_format_h264.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include "absl/algorithm/container.h"
#include "common_video/h264/h264_common.h"
#include "modules/rtp_rtcp/source/byte_io.h"
#include "modules/rtp_rtcp/source/rtp_format.h"
#include "modules/rtp_rtcp/source/rtp_packet_to_send.h"
#include "modules/video_coding/codecs/h264/include/h264_globals.h"
#include "rtc_base/checks.h"
#include "rtc_base/logging.h"

namespace webrtc {
namespace {

constexpr size_t kNalHeaderSize = 1;
constexpr size_t kFuAHeaderSize = 2;
constexpr size_t kLengthFieldSize = 2;

}  // namespace

RtpPacketizerH264::RtpPacketizerH264(std::span<const uint8_t> payload,
                                     PayloadSizeLimits limits,
                                     H264PacketizationMode packetization_mode)
    : limits_(limits.Sanitize()), num_packets_left_(0) {
  // Guard against uninitialized memory in packetization_mode.
  RTC_CHECK(packetization_mode == H264PacketizationMode::NonInterleaved ||
            packetization_mode == H264PacketizationMode::SingleNalUnit);

  // Scan NALU start codes directly into stack-backed storage to avoid
  // per-frame heap allocations from H264::FindNaluIndices + std::deque.
  absl::InlinedVector<std::span<const uint8_t>, 8> input_fragments;
  if (payload.size() >= H264::kNaluShortStartSequenceSize) {
    const size_t end = payload.size() - H264::kNaluShortStartSequenceSize;
    size_t prev_payload_start = 0;
    bool have_prev = false;
    // Leave one byte after a start code for the NAL header.
    for (size_t i = 0; i < end;) {
      const auto* marker = static_cast<const uint8_t*>(
          std::memchr(payload.data() + i + 2, 1, end - i));
      if (!marker)
        break;
      i = static_cast<size_t>(marker - payload.data()) - 2;
      if (payload[i + 1] == 0 && payload[i] == 0) {
        size_t start_offset = i;
        if (start_offset > 0 && payload[start_offset - 1] == 0) {
          --start_offset;
        }
        if (have_prev) {
          input_fragments.push_back(payload.subspan(
              prev_payload_start, start_offset - prev_payload_start));
        }
        prev_payload_start = i + 3;
        have_prev = true;
      }
      i += 3;
    }
    if (have_prev) {
      input_fragments.push_back(payload.subspan(
          prev_payload_start, payload.size() - prev_payload_start));
    }
  }

  bool has_empty_fragments = absl::c_any_of(
      input_fragments,
      [](const std::span<const uint8_t> fragment) { return fragment.empty(); });
  if (has_empty_fragments ||
      !GeneratePackets(input_fragments, packetization_mode)) {
    // If empty fragments were found or we failed to generate all the packets,
    // discard already generated packets in case the caller would ignore the
    // return value and still try to call NextPacket().
    num_packets_left_ = 0;
    next_packet_index_ = 0;
    packets_.clear();
  }
}

RtpPacketizerH264::~RtpPacketizerH264() = default;

size_t RtpPacketizerH264::NumPackets() const {
  return num_packets_left_;
}

bool RtpPacketizerH264::GeneratePackets(
    std::span<const std::span<const uint8_t>> fragments,
    H264PacketizationMode packetization_mode) {
  for (size_t i = 0; i < fragments.size();) {
    RTC_DCHECK(!fragments[i].empty());
    switch (packetization_mode) {
      case H264PacketizationMode::SingleNalUnit:
        if (!PacketizeSingleNalu(fragments, i))
          return false;
        ++i;
        break;
      case H264PacketizationMode::NonInterleaved:
        int fragment_len = fragments[i].size();
        int single_packet_capacity = limits_.max_payload_len;
        if (fragments.size() == 1)
          single_packet_capacity -= limits_.single_packet_reduction_len;
        else if (i == 0)
          single_packet_capacity -= limits_.first_packet_reduction_len;
        else if (i + 1 == fragments.size())
          single_packet_capacity -= limits_.last_packet_reduction_len;

        if (fragment_len > single_packet_capacity) {
          if (!PacketizeFuA(fragments, i))
            return false;
          ++i;
        } else {
          i = PacketizeStapA(fragments, i);
        }
        break;
    }
  }
  return true;
}

bool RtpPacketizerH264::PacketizeFuA(
    std::span<const std::span<const uint8_t>> fragments,
    size_t fragment_index) {
  // Fragment payload into packets (FU-A).
  std::span<const uint8_t> fragment = fragments[fragment_index];

  if (limits_.max_payload_len <= static_cast<int>(kFuAHeaderSize)) {
    return false;
  }

  PayloadSizeLimits limits = limits_;
  // Leave room for the FU-A header.
  limits.max_payload_len -= kFuAHeaderSize;
  // Update single/first/last packet reductions unless it is single/first/last
  // fragment.
  if (fragments.size() != 1) {
    // if this fragment is put into a single packet, it might still be the
    // first or the last packet in the whole sequence of packets.
    if (fragment_index == fragments.size() - 1) {
      limits.single_packet_reduction_len = limits_.last_packet_reduction_len;
    } else if (fragment_index == 0) {
      limits.single_packet_reduction_len = limits_.first_packet_reduction_len;
    } else {
      limits.single_packet_reduction_len = 0;
    }
  }
  if (fragment_index != 0)
    limits.first_packet_reduction_len = 0;
  if (fragment_index != fragments.size() - 1)
    limits.last_packet_reduction_len = 0;

  // Strip out the original header.
  size_t payload_left = fragment.size() - kNalHeaderSize;
  int offset = kNalHeaderSize;

  // Inline SplitAboutEqually arithmetic directly into `packets_` to avoid
  // per-NALU std::vector<int> heap allocations.
  RTC_DCHECK_GE(limits.first_packet_reduction_len, 0);
  RTC_DCHECK_GE(limits.last_packet_reduction_len, 0);
  int payload_len = static_cast<int>(payload_left);
  if (limits.max_payload_len >=
      limits.single_packet_reduction_len + payload_len) {
    RTC_CHECK_GT(payload_len, 0);
    packets_.emplace_back(fragment.subspan(offset, payload_len),
                          /*first_fragment=*/true,
                          /*last_fragment=*/true, false, fragment[0]);
    ++num_packets_left_;
    return true;
  }
  if (limits.max_payload_len - limits.first_packet_reduction_len < 1 ||
      limits.max_payload_len - limits.last_packet_reduction_len < 1) {
    return false;
  }
  int total_bytes = payload_len + limits.first_packet_reduction_len +
                    limits.last_packet_reduction_len;
  int num_packets =
      (total_bytes + limits.max_payload_len - 1) / limits.max_payload_len;
  if (num_packets == 1) {
    num_packets = 2;
  }
  if (payload_len < num_packets) {
    return false;
  }
  int bytes_per_packet = total_bytes / num_packets;
  int num_larger_packets = total_bytes % num_packets;
  int remaining_data = payload_len;
  int remaining_packets = num_packets;
  packets_.reserve(packets_.size() + static_cast<size_t>(num_packets));
  bool first_packet = true;
  while (remaining_data > 0) {
    if (remaining_packets == num_larger_packets) {
      ++bytes_per_packet;
    }
    int current_packet_bytes = bytes_per_packet;
    if (first_packet) {
      if (current_packet_bytes > limits.first_packet_reduction_len + 1) {
        current_packet_bytes -= limits.first_packet_reduction_len;
      } else {
        current_packet_bytes = 1;
      }
    }
    if (current_packet_bytes > remaining_data) {
      current_packet_bytes = remaining_data;
    }
    if (remaining_packets == 2 && current_packet_bytes == remaining_data) {
      --current_packet_bytes;
    }
    RTC_CHECK_GT(current_packet_bytes, 0);
    remaining_data -= current_packet_bytes;
    --remaining_packets;
    packets_.emplace_back(fragment.subspan(offset, current_packet_bytes),
                          /*first_fragment=*/first_packet,
                          /*last_fragment=*/remaining_data == 0, false,
                          fragment[0]);
    offset += current_packet_bytes;
    payload_left -= current_packet_bytes;
    ++num_packets_left_;
    first_packet = false;
  }
  RTC_CHECK_EQ(0, payload_left);
  return true;
}

size_t RtpPacketizerH264::PacketizeStapA(
    std::span<const std::span<const uint8_t>> fragments,
    size_t fragment_index) {
  // Aggregate fragments into one packet (STAP-A).
  size_t payload_size_left = limits_.max_payload_len;
  int aggregated_fragments = 0;
  size_t fragment_headers_length = 0;
  std::span<const uint8_t> fragment = fragments[fragment_index];
  RTC_CHECK_GE(payload_size_left, fragment.size());
  ++num_packets_left_;

  const bool has_first_fragment = fragment_index == 0;
  auto payload_size_needed = [&] {
    size_t fragment_size = fragment.size() + fragment_headers_length;
    bool has_last_fragment = fragment_index == fragments.size() - 1;
    int reduction_len = 0;
    if (has_first_fragment && has_last_fragment) {
      reduction_len = limits_.single_packet_reduction_len;
    } else if (has_first_fragment) {
      reduction_len = limits_.first_packet_reduction_len;
    } else if (has_last_fragment) {
      reduction_len = limits_.last_packet_reduction_len;
    }
    return fragment_size + reduction_len;
  };
  while (payload_size_left >= payload_size_needed()) {
    RTC_CHECK_GT(fragment.size(), 0);

    packets_.emplace_back(fragment, /*first=*/aggregated_fragments == 0,
                          /*last=*/false, /*aggregated=*/true, fragment[0]);
    payload_size_left -= fragment.size();
    payload_size_left -= fragment_headers_length;

    fragment_headers_length = kLengthFieldSize;
    // If we are going to try to aggregate more fragments into this packet
    // we need to add the STAP-A NALU header and a length field for the first
    // NALU of this packet.
    if (aggregated_fragments == 0)
      fragment_headers_length += kNalHeaderSize + kLengthFieldSize;
    ++aggregated_fragments;

    // Next fragment.
    ++fragment_index;
    if (fragment_index == fragments.size())
      break;
    fragment = fragments[fragment_index];
  }
  RTC_CHECK_GT(aggregated_fragments, 0);
  packets_.back().last_fragment = true;
  return fragment_index;
}

bool RtpPacketizerH264::PacketizeSingleNalu(
    std::span<const std::span<const uint8_t>> fragments,
    size_t fragment_index) {
  // Add a single NALU to the queue, no aggregation.
  size_t payload_size_left = limits_.max_payload_len;
  if (fragments.size() == 1)
    payload_size_left -= limits_.single_packet_reduction_len;
  else if (fragment_index == 0)
    payload_size_left -= limits_.first_packet_reduction_len;
  else if (fragment_index + 1 == fragments.size())
    payload_size_left -= limits_.last_packet_reduction_len;
  std::span<const uint8_t> fragment = fragments[fragment_index];
  if (payload_size_left < fragment.size()) {
    RTC_LOG(LS_ERROR) << "Failed to fit a fragment to packet in SingleNalu "
                         "packetization mode. Payload size left "
                      << payload_size_left << ", fragment length "
                      << fragment.size() << ", packet capacity "
                      << limits_.max_payload_len;
    return false;
  }
  RTC_CHECK(!fragment.empty());
  packets_.emplace_back(fragment, /*first=*/true, /*last=*/true,
                        /*aggregated=*/false, fragment[0]);
  ++num_packets_left_;
  return true;
}

bool RtpPacketizerH264::NextPacket(RtpPacketToSend* rtp_packet) {
  RTC_DCHECK(rtp_packet);
  if (next_packet_index_ >= packets_.size()) {
    return false;
  }

  const PacketUnit& packet = packets_[next_packet_index_];
  if (packet.first_fragment && packet.last_fragment) {
    // Single NAL unit packet.
    rtp_packet->SetPayload(packet.source_fragment);
    ++next_packet_index_;
  } else if (packet.aggregated) {
    NextAggregatePacket(rtp_packet);
  } else {
    NextFragmentPacket(rtp_packet);
  }
  rtp_packet->SetMarker(next_packet_index_ >= packets_.size());
  --num_packets_left_;
  return true;
}

void RtpPacketizerH264::NextAggregatePacket(RtpPacketToSend* rtp_packet) {
  // Reserve maximum available payload, set actual payload size later.
  size_t payload_capacity = rtp_packet->FreeCapacity();
  RTC_CHECK_GE(payload_capacity, kNalHeaderSize);
  uint8_t* buffer = rtp_packet->AllocatePayload(payload_capacity);
  RTC_DCHECK(buffer);
  const PacketUnit* packet = &packets_[next_packet_index_];
  RTC_CHECK(packet->first_fragment);
  // STAP-A NALU header.
  buffer[0] =
      (packet->header & (kH264FBit | kH264NriMask)) | H264::NaluType::kStapA;
  size_t index = kNalHeaderSize;
  bool is_last_fragment = packet->last_fragment;
  while (packet->aggregated) {
    std::span<const uint8_t> fragment = packet->source_fragment;
    RTC_CHECK_LE(index + kLengthFieldSize + fragment.size(), payload_capacity);
    // Add NAL unit length field.
    ByteWriter<uint16_t>::WriteBigEndian(&buffer[index], fragment.size());
    index += kLengthFieldSize;
    // Add NAL unit.
    memcpy(&buffer[index], fragment.data(), fragment.size());
    index += fragment.size();
    ++next_packet_index_;
    if (is_last_fragment)
      break;
    packet = &packets_[next_packet_index_];
    is_last_fragment = packet->last_fragment;
  }
  RTC_CHECK(is_last_fragment);
  rtp_packet->SetPayloadSize(index);
}

void RtpPacketizerH264::NextFragmentPacket(RtpPacketToSend* rtp_packet) {
  const PacketUnit& packet = packets_[next_packet_index_++];
  // NAL unit fragmented over multiple packets (FU-A).
  // We do not send original NALU header, so it will be replaced by the
  // FU indicator header of the first packet.
  uint8_t fu_indicator =
      (packet.header & (kH264FBit | kH264NriMask)) | H264::NaluType::kFuA;
  uint8_t fu_header = 0;

  // S | E | R | 5 bit type.
  fu_header |= (packet.first_fragment ? kH264SBit : 0);
  fu_header |= (packet.last_fragment ? kH264EBit : 0);
  uint8_t type = packet.header & kH264TypeMask;
  fu_header |= type;
  std::span<const uint8_t> fragment = packet.source_fragment;
  uint8_t* buffer =
      rtp_packet->AllocatePayload(kFuAHeaderSize + fragment.size());
  buffer[0] = fu_indicator;
  buffer[1] = fu_header;
  memcpy(buffer + kFuAHeaderSize, fragment.data(), fragment.size());
}

}  // namespace webrtc
