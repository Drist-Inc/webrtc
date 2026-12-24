/*
 *  Copyright (c) 2017 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "call/rtp_demuxer.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <span>
#include <string>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/strings/string_view.h"
#include "call/rtp_packet_sink_interface.h"
#include "modules/rtp_rtcp/include/rtp_rtcp_defines.h"
#include "modules/rtp_rtcp/source/rtp_header_extensions.h"
#include "modules/rtp_rtcp/source/rtp_packet_received.h"
#include "rtc_base/checks.h"
#include "rtc_base/containers/flat_map.h"
#include "rtc_base/containers/flat_set.h"
#include "rtc_base/logging.h"
#include "rtc_base/strings/string_builder.h"

namespace webrtc {
namespace {

template <typename Container, typename Value>
size_t RemoveFromMultimapByValue(Container* multimap, const Value& value) {
  size_t count = 0;
  for (auto it = multimap->begin(); it != multimap->end();) {
    if (it->second == value) {
      it = multimap->erase(it);
      ++count;
    } else {
      ++it;
    }
  }
  return count;
}

template <typename Map, typename Value>
size_t RemoveFromMapByValue(Map* map, const Value& value) {
  return EraseIf(*map, [&](const auto& elem) { return elem.second == value; });
}

// Zero-copy equivalent of BaseRtpStringExtension::Parse.
absl::string_view ParseStringExtensionView(std::span<const uint8_t> data) {
  if (data.empty() || data[0] == 0) {
    return {};
  }
  const char* cstr = reinterpret_cast<const char*>(data.data());
  return absl::string_view(cstr, strnlen(cstr, data.size()));
}

}  // namespace

RtpDemuxerCriteria::RtpDemuxerCriteria(
    absl::string_view mid,
    absl::string_view rsid /*= absl::string_view()*/)
    : mid_(mid), rsid_(rsid) {
}

RtpDemuxerCriteria::RtpDemuxerCriteria() = default;

RtpDemuxerCriteria::RtpDemuxerCriteria(bool match_any)
    : match_any_(match_any) {}

RtpDemuxerCriteria::~RtpDemuxerCriteria() = default;

std::string RtpDemuxerCriteria::ToString() const {
  if (match_any_) {
    return "{any}";
  }
  StringBuilder sb;
  sb << "{mid: " << (mid_.empty() ? "<empty>" : mid_)
     << ", rsid: " << (rsid_.empty() ? "<empty>" : rsid_) << ", ssrcs: [";

  for (auto ssrc : ssrcs_) {
    sb << ssrc << ", ";
  }

  sb << "], payload_types = [";

  for (auto pt : payload_types_) {
    sb << pt << ", ";
  }

  sb << "]}";
  return sb.Release();
}

bool RtpDemuxerCriteria::IsValid() const {
  if (!match_any() && payload_types().empty() && ssrcs().empty() &&
      mid().empty() && rsid().empty()) {
    // Criteria is not valid because can't match anything.
    return false;
  }
  if (mid().size() > BaseRtpStringExtension::kMaxValueSizeBytes ||
      rsid().size() > BaseRtpStringExtension::kMaxValueSizeBytes) {
    return false;
  }

  if (!mid().empty() && !IsLegalMidName(mid())) {
    return false;
  }
  if (!rsid().empty() && !IsLegalRsidName(rsid())) {
    return false;
  }

  return true;
}

// static
std::string RtpDemuxer::DescribePacket(const RtpPacketReceived& packet) {
  StringBuilder sb;
  sb << "PT=" << packet.PayloadType() << " SSRC=" << packet.Ssrc();
  absl::string_view mid =
      ParseStringExtensionView(packet.GetRawExtension<RtpMid>());
  if (!mid.empty()) {
    sb << " MID=" << mid;
  }
  absl::string_view rsid =
      ParseStringExtensionView(packet.GetRawExtension<RtpStreamId>());
  if (!rsid.empty()) {
    sb << " RSID=" << rsid;
  }
  absl::string_view rrsid =
      ParseStringExtensionView(packet.GetRawExtension<RepairedRtpStreamId>());
  if (!rrsid.empty()) {
    sb << " RRSID=" << rrsid;
  }
  return sb.Release();
}

RtpDemuxer::RtpDemuxer(bool use_mid /* = true*/) : use_mid_(use_mid) {}

RtpDemuxer::~RtpDemuxer() {
  RTC_DCHECK(sink_by_mid_.empty());
  RTC_DCHECK(sink_by_ssrc_.empty());
  RTC_DCHECK(sinks_by_pt_.empty());
  RTC_DCHECK(sink_by_mid_and_rsid_.empty());
  RTC_DCHECK(sink_by_rsid_.empty());
}

bool RtpDemuxer::IsEmpty() const {
  return sink_by_mid_.empty() && sink_by_ssrc_.empty() &&
         sinks_by_pt_.empty() && sink_by_mid_and_rsid_.empty() &&
         sink_by_rsid_.empty() && match_any_sink_ == nullptr;
}

bool RtpDemuxer::AddSink(const RtpDemuxerCriteria& criteria,
                         RtpPacketSinkInterface* absl_nonnull sink) {
  RTC_DCHECK(sink != nullptr);

  if (!criteria.IsValid()) {
    RTC_LOG(LS_ERROR) << "Unable to add sink=" << sink
                      << " due to invalid criteria " << criteria;
    return false;
  }

  // We return false instead of DCHECKing for logical conflicts with the new
  // criteria because new sinks are created according to user-specified SDP and
  // we do not want to crash due to a data validation error.
  if (CriteriaWouldConflict(criteria)) {
    RTC_LOG(LS_ERROR) << "Unable to add sink=" << sink
                      << " due to conflicting criteria " << criteria;
    return false;
  }

  if (criteria.match_any()) {
    match_any_sink_ = sink;
  }

  if (!criteria.mid().empty()) {
    if (criteria.rsid().empty()) {
      sink_by_mid_.emplace(criteria.mid(), sink);
    } else {
      sink_by_mid_and_rsid_.emplace(
          std::make_pair(criteria.mid(), criteria.rsid()), sink);
    }
  } else {
    if (!criteria.rsid().empty()) {
      sink_by_rsid_.emplace(criteria.rsid(), sink);
    }
  }

  for (uint32_t ssrc : criteria.ssrcs()) {
    auto result = sink_by_ssrc_.emplace(ssrc, sink);
    if (!result.second) {
      if (signaled_ssrcs_.find(ssrc) == signaled_ssrcs_.end()) {
        result.first->second = sink;
      }
    }
    signaled_ssrcs_.insert(ssrc);
  }

  for (uint8_t payload_type : criteria.payload_types()) {
    sinks_by_pt_.emplace(payload_type, sink);
  }

  RefreshKnownMids();
  ClearFastCache();

  RTC_DLOG(LS_INFO) << "Added sink = " << sink << " for criteria " << criteria;

  return true;
}

bool RtpDemuxer::CriteriaWouldConflict(
    const RtpDemuxerCriteria& criteria) const {
  if (match_any_sink_) {
    // If we already have a sink matching all packets, any new criteria would
    // conflict.
    return true;
  }

  if (criteria.match_any()) {
    // A match_all criteria conflicts if and only if we have another sink
    // already registered.
    return !IsEmpty();
  }

  if (!criteria.mid().empty()) {
    if (criteria.rsid().empty()) {
      // If the MID is in the known_mids_ set, then there is already a sink
      // added for this MID directly, or there is a sink already added with a
      // MID, RSID pair for our MID and some RSID.
      // Adding this criteria would cause one of these rules to be shadowed, so
      // reject this new criteria.
      if (known_mids_.find(criteria.mid()) != known_mids_.end()) {
        RTC_LOG(LS_INFO) << criteria << " would conflict with known mid";
        return true;
      }
    } else {
      // If the exact rule already exists, then reject this duplicate.
      const auto sink_by_mid_and_rsid = sink_by_mid_and_rsid_.find(
          std::make_pair(criteria.mid(), criteria.rsid()));
      if (sink_by_mid_and_rsid != sink_by_mid_and_rsid_.end()) {
        RTC_LOG(LS_INFO) << criteria << " would conflict with existing sink = "
                         << sink_by_mid_and_rsid->second
                         << " by mid+rsid binding";
        return true;
      }
      // If there is already a sink registered for the bare MID, then this
      // criteria will never receive any packets because they will just be
      // directed to that MID sink, so reject this new criteria.
      const auto sink_by_mid = sink_by_mid_.find(criteria.mid());
      if (sink_by_mid != sink_by_mid_.end()) {
        RTC_LOG(LS_INFO) << criteria << " would conflict with existing sink = "
                         << sink_by_mid->second << " by mid binding";
        return true;
      }
    }
  }

  for (uint32_t ssrc : criteria.ssrcs()) {
    const auto sink_by_ssrc = sink_by_ssrc_.find(ssrc);
    if (sink_by_ssrc != sink_by_ssrc_.end()) {
      if (signaled_ssrcs_.find(ssrc) != signaled_ssrcs_.end()) {
        RTC_LOG(LS_INFO) << criteria << " would conflict with existing sink = "
                         << sink_by_ssrc->second << " binding by SSRC=" << ssrc;
        return true;
      }
    }
  }

  // TODO(steveanton): May also sanity check payload types.

  return false;
}

void RtpDemuxer::RefreshKnownMids() {
  known_mids_.clear();

  for (auto const& item : sink_by_mid_) {
    const std::string& mid = item.first;
    known_mids_.insert(mid);
  }

  for (auto const& item : sink_by_mid_and_rsid_) {
    const std::string& mid = item.first.first;
    known_mids_.insert(mid);
  }
}

bool RtpDemuxer::AddSink(uint32_t ssrc,
                         RtpPacketSinkInterface* absl_nonnull sink) {
  RtpDemuxerCriteria criteria;
  criteria.ssrcs().insert(ssrc);
  return AddSink(criteria, sink);
}

void RtpDemuxer::AddSink(absl::string_view rsid,
                         RtpPacketSinkInterface* absl_nonnull sink) {
  RtpDemuxerCriteria criteria(absl::string_view() /* mid */, rsid);
  AddSink(criteria, sink);
}

void RtpDemuxer::RemoveAllSinks() {
  sink_by_mid_.clear();
  sink_by_ssrc_.clear();
  sinks_by_pt_.clear();
  sink_by_mid_and_rsid_.clear();
  sink_by_rsid_.clear();
  signaled_ssrcs_.clear();
  known_mids_.clear();
  match_any_sink_ = nullptr;
  mid_by_ssrc_.clear();
  rsid_by_ssrc_.clear();
  ClearFastCache();
}

bool RtpDemuxer::RemoveSink(const RtpPacketSinkInterface* absl_nonnull sink) {
  RTC_DCHECK(sink);
  flat_set<uint32_t> ssrcs = GetSsrcsForSink(sink);
  for (uint32_t ssrc : ssrcs) {
    signaled_ssrcs_.erase(ssrc);
  }
  size_t num_removed = RemoveFromMapByValue(&sink_by_mid_, sink) +
                       RemoveFromMapByValue(&sink_by_ssrc_, sink) +
                       RemoveFromMultimapByValue(&sinks_by_pt_, sink) +
                       RemoveFromMapByValue(&sink_by_mid_and_rsid_, sink) +
                       RemoveFromMapByValue(&sink_by_rsid_, sink);
  if (match_any_sink_ == sink) {
    match_any_sink_ = nullptr;
    ++num_removed;
  }
  RefreshKnownMids();
  ClearFastCache();
  return num_removed > 0;
}

flat_set<uint32_t> RtpDemuxer::GetSsrcsForSink(
    const RtpPacketSinkInterface* absl_nonnull sink) const {
  flat_set<uint32_t> ssrcs;
  for (const auto& [ssrc, stored_sink] : sink_by_ssrc_) {
    if (stored_sink == sink) {
      ssrcs.insert(ssrc);
    }
  }
  return ssrcs;
}

bool RtpDemuxer::OnRtpPacket(const RtpPacketReceived& packet) {
  RtpPacketSinkInterface* sink = ResolveSink(packet);
  if (sink != nullptr) {
    sink->OnRtpPacket(packet);
    return true;
  }
  return false;
}

RtpPacketSinkInterface* absl_nullable RtpDemuxer::ResolveSink(
    const RtpPacketReceived& packet) {
  if (match_any_sink_) {
    return match_any_sink_;
  }

  // See the BUNDLE spec for high level reference to this algorithm:
  // https://www.rfc-editor.org/rfc/rfc8843.html#name-associating-rtp-rtcp-stream

  // RSID and RRID are routed to the same sinks. If an RSID is specified on a
  // repair packet, it should be ignored and the RRID should be used.
  absl::string_view packet_mid;
  if (use_mid_) {
    packet_mid = ParseStringExtensionView(packet.GetRawExtension<RtpMid>());
  }
  absl::string_view packet_rsid =
      ParseStringExtensionView(packet.GetRawExtension<RepairedRtpStreamId>());
  if (packet_rsid.empty()) {
    packet_rsid =
        ParseStringExtensionView(packet.GetRawExtension<RtpStreamId>());
  }
  const uint32_t ssrc = packet.Ssrc();
  const bool no_header_ids = packet_mid.empty() && packet_rsid.empty();

  // Steady-state fast path: packets without MID/RSID/RRSID header extensions
  // whose SSRC has already been resolved and bound.
  if (no_header_ids) {
    if (last_fast_sink_ != nullptr && last_fast_ssrc_ == ssrc) {
      return last_fast_sink_;
    }
    if (auto it = resolved_sink_by_ssrc_.find(ssrc);
        it != resolved_sink_by_ssrc_.end()) {
      last_fast_ssrc_ = ssrc;
      last_fast_sink_ = it->second;
      return it->second;
    }
  } else {
    // Fast path when packet carries repeated MID/RSID extensions matching an
    // already-latched and resolved SSRC: avoids known_mids_, sink_by_mid_,
    // sink_by_mid_and_rsid_, and AddSsrcSinkBinding lookups.
    RtpPacketSinkInterface* cached_sink = nullptr;
    if (last_fast_sink_ != nullptr && last_fast_ssrc_ == ssrc) {
      cached_sink = last_fast_sink_;
    } else if (auto it = resolved_sink_by_ssrc_.find(ssrc);
               it != resolved_sink_by_ssrc_.end()) {
      cached_sink = it->second;
    }
    if (cached_sink != nullptr) {
      bool mid_matches = packet_mid.empty();
      if (!mid_matches) {
        auto it = mid_by_ssrc_.find(ssrc);
        mid_matches = (it != mid_by_ssrc_.end() && it->second == packet_mid);
      }
      bool rsid_matches = packet_rsid.empty();
      if (mid_matches && !rsid_matches) {
        auto it = rsid_by_ssrc_.find(ssrc);
        rsid_matches = (it != rsid_by_ssrc_.end() && it->second == packet_rsid);
      }
      if (mid_matches && rsid_matches) {
        last_fast_ssrc_ = ssrc;
        last_fast_sink_ = cached_sink;
        return cached_sink;
      }
    }
  }

  // The BUNDLE spec says to drop any packets with unknown MIDs, even if the
  // SSRC is known/latched.
  if (!packet_mid.empty() &&
      known_mids_.find(packet_mid) == known_mids_.end()) {
    return nullptr;
  }

  // Cache information we learn about SSRCs and IDs. We need to do this even if
  // there isn't a rule/sink yet because we might add an MID/RSID rule after
  // learning an MID/RSID<->SSRC association.
  bool binding_changed = false;
  bool mid_persisted = packet_mid.empty();
  bool rsid_persisted = packet_rsid.empty();
  auto latch_ssrc_id = [ssrc, &binding_changed](
                           flat_map<uint32_t, std::string>& id_by_ssrc,
                           absl::string_view packet_id,
                           bool& persisted) -> absl::string_view {
    if (!packet_id.empty()) {
      auto it = id_by_ssrc.find(ssrc);
      if (it != id_by_ssrc.end()) {
        if (it->second != packet_id) {
          it->second.assign(packet_id.data(), packet_id.size());
          binding_changed = true;
        }
        persisted = true;
      } else if (id_by_ssrc.size() < kMaxSsrcBindings) {
        id_by_ssrc.emplace(ssrc, std::string(packet_id));
        binding_changed = true;
        persisted = true;
      }
      return packet_id;
    }
    auto it = id_by_ssrc.find(ssrc);
    return it != id_by_ssrc.end() ? absl::string_view(it->second)
                                  : absl::string_view();
  };
  const absl::string_view mid =
      latch_ssrc_id(mid_by_ssrc_, packet_mid, mid_persisted);
  const absl::string_view rsid =
      latch_ssrc_id(rsid_by_ssrc_, packet_rsid, rsid_persisted);
  if (binding_changed) {
    InvalidateFastCacheForSsrc(ssrc);
  }

  const bool can_cache = mid_persisted && rsid_persisted;
  auto cache_and_return =
      [this, ssrc, can_cache](RtpPacketSinkInterface* absl_nullable sink)
      -> RtpPacketSinkInterface* absl_nullable {
    if (can_cache && sink != nullptr &&
        resolved_sink_by_ssrc_.size() < kMaxSsrcBindings &&
        sink_by_ssrc_.contains(ssrc)) {
      resolved_sink_by_ssrc_[ssrc] = sink;
      last_fast_ssrc_ = ssrc;
      last_fast_sink_ = sink;
    }
    return sink;
  };

  // If MID and/or RSID is specified, prioritize that for demuxing the packet.
  // The motivation behind the BUNDLE algorithm is that we trust these are used
  // deliberately by senders and are more likely to be correct than SSRC/payload
  // type which are included with every packet.
  // TODO(steveanton): According to the BUNDLE spec, new SSRC mappings are only
  //                   accepted if the packet's extended sequence number is
  //                   greater than that of the last SSRC mapping update.
  //                   https://tools.ietf.org/html/rfc7941#section-4.2.6
  if (!mid.empty()) {
    RtpPacketSinkInterface* sink_by_mid = ResolveSinkByMid(mid, ssrc);
    if (sink_by_mid != nullptr) {
      return cache_and_return(sink_by_mid);
    }

    // RSID is scoped to a given MID if both are included.
    if (!rsid.empty()) {
      RtpPacketSinkInterface* sink_by_mid_rsid =
          ResolveSinkByMidRsid(mid, rsid, ssrc);
      if (sink_by_mid_rsid != nullptr) {
        return cache_and_return(sink_by_mid_rsid);
      }
    }

    // At this point, there is at least one sink added for this MID and an RSID
    // but either the packet does not have an RSID or it is for a different
    // RSID. This falls outside the BUNDLE spec so drop the packet.
    return nullptr;
  }

  // RSID can be used without MID as long as they are unique.
  if (!rsid.empty()) {
    RtpPacketSinkInterface* sink_by_rsid = ResolveSinkByRsid(rsid, ssrc);
    if (sink_by_rsid != nullptr) {
      return cache_and_return(sink_by_rsid);
    }
  }

  // We trust signaled SSRC more than payload type which is likely to conflict
  // between streams.
  const auto ssrc_sink_it = sink_by_ssrc_.find(ssrc);
  if (ssrc_sink_it != sink_by_ssrc_.end()) {
    return cache_and_return(ssrc_sink_it->second);
  }

  if (use_payload_type_demuxing_) {
    // Legacy senders will only signal payload type.
    // Support that as a last resort.
    return cache_and_return(
        ResolveSinkByPayloadType(packet.PayloadType(), ssrc));
  }

  return nullptr;
}

RtpPacketSinkInterface* absl_nullable RtpDemuxer::ResolveSinkByMid(
    absl::string_view mid,
    uint32_t ssrc) {
  const auto it = sink_by_mid_.find(mid);
  if (it != sink_by_mid_.end()) {
    RtpPacketSinkInterface* sink = it->second;
    AddSsrcSinkBinding(ssrc, sink);
    return sink;
  }
  return nullptr;
}

RtpPacketSinkInterface* absl_nullable RtpDemuxer::ResolveSinkByMidRsid(
    absl::string_view mid,
    absl::string_view rsid,
    uint32_t ssrc) {
  const auto it = sink_by_mid_and_rsid_.find(std::make_pair(mid, rsid));
  if (it != sink_by_mid_and_rsid_.end()) {
    RtpPacketSinkInterface* sink = it->second;
    AddSsrcSinkBinding(ssrc, sink);
    return sink;
  }
  return nullptr;
}

RtpPacketSinkInterface* absl_nullable RtpDemuxer::ResolveSinkByRsid(
    absl::string_view rsid,
    uint32_t ssrc) {
  const auto it = sink_by_rsid_.find(rsid);
  if (it != sink_by_rsid_.end()) {
    RtpPacketSinkInterface* sink = it->second;
    AddSsrcSinkBinding(ssrc, sink);
    return sink;
  }
  return nullptr;
}

RtpPacketSinkInterface* absl_nullable RtpDemuxer::ResolveSinkByPayloadType(
    uint8_t payload_type,
    uint32_t ssrc) {
  const auto range = sinks_by_pt_.equal_range(payload_type);
  if (range.first != range.second) {
    auto it = range.first;
    const auto end = range.second;
    if (std::next(it) == end) {
      RtpPacketSinkInterface* sink = it->second;
      AddSsrcSinkBinding(ssrc, sink);
      return sink;
    }
  }
  return nullptr;
}

void RtpDemuxer::AddSsrcSinkBinding(uint32_t ssrc,
                                    RtpPacketSinkInterface* absl_nonnull sink) {
  if (sink_by_ssrc_.size() >= kMaxSsrcBindings) {
    RTC_LOG(LS_WARNING) << "New SSRC=" << ssrc
                        << " sink binding ignored; limit of" << kMaxSsrcBindings
                        << " bindings has been reached.";
    return;
  }

  auto result = sink_by_ssrc_.emplace(ssrc, sink);
  auto it = result.first;
  bool inserted = result.second;
  if (inserted) {
    RTC_DLOG(LS_INFO) << "Added sink = " << sink
                      << " binding with SSRC=" << ssrc;
  } else if (it->second != sink) {
    RTC_DLOG(LS_INFO) << "Updated sink = " << sink
                      << " binding with SSRC=" << ssrc;
    it->second = sink;
    InvalidateFastCacheForSsrc(ssrc);
  }
}

}  // namespace webrtc
