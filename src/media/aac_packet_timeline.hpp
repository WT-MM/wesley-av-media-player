#pragma once
#include "media/audio_codec_timing.hpp"
#include "media/fragmented_mp4.hpp"
#include <algorithm>
#include <cassert>
#include <memory>
#include <vector>

namespace wam::media {
// Every audio packet of a track: where the container stamps it, and which
// frames it presents. Kept as runs of packets on one grid, since an ordinary
// track is a single run and a packet of its own cost 16 MB for three hours.
// Immutable after finish().
class AacPacketTimeline {
  static constexpr std::int64_t kAacFrames = codec::kAacLcSamplesPerAccessUnit;

public:
  struct Packet { std::int64_t start; std::int64_t duration; };
  // `coarse` for a container whose stamps, in milliseconds say, cannot name a
  // frame: a run then begins at the nearest one.
  explicit AacPacketTimeline(std::uint32_t rate, bool coarse = false)
      : rate_(rate), coarse_(coarse) {}
  bool append(MediaTime pts, MediaTime duration) {
    if (!follows(pts) || !duration.valid() || duration.value <= 0) return false;
    // Packet durations describe timestamp jitter as well as real edits.
    // Only cumulative displacement from this run's ORIGINAL grid can
    // establish a boundary. Inside the bound, all decoded PCM is contiguous.
    auto grid = size_ ? projectAacPacketGrid(pts, runs_.back().origin, size_-runs_.back().ordinal, rate_)
                      : std::nullopt;
    if (!grid) {
      const auto exact = coarse_ ? nearestAudioFrameIndex(pts, rate_) : exactAudioFrameIndex(pts, rate_);
      if (!exact) return false;
      if (size_) {
        // The last packet of the run now ends where this one begins: a gap
        // extends it, an overlap trims it. See packet().
        runs_.back().end = *exact;
        const auto previous = packet(size_-1);
        if (__int128(*exact)-previous.start > INT64_MAX) return false;
      }
      grid = MediaTime{*exact,static_cast<std::int32_t>(rate_)};
      runs_.push_back({pts,*exact,*exact,size_});
    }
    if (grid->value > INT64_MAX-kAacFrames) return false;
    runs_.back().end = grid->value+kAacFrames;
    last_ = pts;
    previousDuration_ = duration;
    ++size_;
    return true;
  }
  // `count` packets that follow each other by `duration`. Those of one access
  // unit each stay as far from their grid as the first, so that they are one
  // step; any others are appended one by one.
  bool append(MediaTime pts, MediaTime duration, std::size_t count) {
    if (!count || !pts.valid() || !duration.valid() || pts.timescale != duration.timescale ||
        count > kMaximumAudioIndexScanPackets-size_ ||
        __int128(pts.value)+__int128(count)*duration.value > INT64_MAX) return false;
    const auto stamp = [&](std::size_t i) {
      return MediaTime{pts.value+static_cast<std::int64_t>(i)*duration.value,pts.timescale};
    };
    const bool whole = __int128(duration.value)*rate_ == __int128(kAacFrames)*duration.timescale;
    for (std::size_t i = 0; i < (whole ? 1 : count); ++i)
      if (!append(stamp(i),duration)) return false;
    if (whole && count > 1) {
      const __int128 end = __int128(runs_.back().end)+__int128(count-1)*kAacFrames;
      if (end > INT64_MAX) return false;
      runs_.back().end = static_cast<std::int64_t>(end);
      size_ += count-1;
      last_ = stamp(count-1);
    }
    return true;
  }
  // A packet whose exact extent another codec proved (WMA v2's superframe
  // counts); it must continue the previous packet without a gap. Its stamp is
  // not on the grid, so it is a run of its own.
  bool appendExtent(MediaTime observed, std::int64_t start, std::int64_t duration) {
    if (!follows(observed) || duration <= 0 || start > INT64_MAX-duration ||
        (size_ && start != runs_.back().end))
      return false;
    runs_.push_back({observed,start,start+duration,size_++});
    last_ = observed;
    return true;
  }
  // The caller has appended at least one packet and checked that the extended
  // end still fits (libavformat_media_source.mm does both before calling).
  void extendLast(std::int64_t frames) {
    assert(size_ && frames >= 0 && runs_.back().end <= INT64_MAX-frames);
    runs_.back().end += frames;
  }
  bool finish(bool exactTail = true) {
    if (!size_) return false;
    const auto tail = exactTail ? exactAudioFrameIndex(previousDuration_,rate_) : std::optional<std::int64_t>(kAacFrames);
    if (!tail || *tail <= 0) return false;
    runs_.back().end = back().start+std::min<std::int64_t>(*tail,kAacFrames);
    return true;
  }
  std::size_t size() const { return size_; }
  std::size_t runCount() const { return runs_.size(); }
  Packet packet(std::size_t index) const {
    const auto run = std::upper_bound(runs_.begin(),runs_.end(),index,
        [](std::size_t i,const Run& r){ return i < r.ordinal; })-1;
    return {start(run,index), index+1 == next(run) ? run->end-start(run,index)
                                                   : start(run,index+1)-start(run,index)};
  }
  Packet back() const { return packet(size_-1); }
  // The packet a stamp belongs to after any seek. Within a run it is the one
  // the stamp was within the jitter bound of when it was appended.
  std::optional<std::size_t> find(MediaTime observed) const {
    if (!observed.valid()) return std::nullopt;
    const auto after = std::upper_bound(runs_.begin(),runs_.end(),observed,
        [](MediaTime t,const Run& r){return compareMediaTime(t,r.first)==MediaTimeOrder::Less;});
    if (after == runs_.begin()) return std::nullopt;
    const auto run = after-1;
    if (compareMediaTime(run->first,observed)==MediaTimeOrder::Equal) return run->ordinal;
    const __int128 unit = __int128(kAacFrames)*observed.timescale;
    const __int128 offset = __int128(observed.value)*rate_-__int128(run->origin)*observed.timescale;
    const __int128 ordinal = (offset+unit/2)/unit;
    if (offset < 0 || ordinal == 0 || ordinal >= next(run)-run->ordinal ||
        !projectAacPacketGrid(observed,run->origin,static_cast<std::uint64_t>(ordinal),rate_))
      return std::nullopt;
    return run->ordinal+static_cast<std::size_t>(ordinal);
  }
  std::size_t indexAtFrame(std::int64_t frame) const {
    const auto after = std::upper_bound(runs_.begin(),runs_.end(),frame,
        [](std::int64_t f,const Run& r){ return f < r.origin; });
    if (after == runs_.begin()) return 0;
    const auto run = after-1;
    const auto ordinal = static_cast<std::uint64_t>(__int128(frame)-run->origin)/kAacFrames;
    const auto index = run->ordinal+static_cast<std::size_t>(std::min<std::uint64_t>(ordinal,next(run)-run->ordinal-1));
    return index+1 < next(run) && start(run,index+1) <= frame ? index+1 : index;
  }
  // A time to seek the container to for this packet: its stamp, or the grid
  // the stamp is within the jitter bound of.
  MediaTime seekStamp(std::size_t index) const {
    const auto run = std::upper_bound(runs_.begin(),runs_.end(),index,
        [](std::size_t i,const Run& r){ return i < r.ordinal; })-1;
    return index == run->ordinal ? run->first
        : MediaTime{run->origin+static_cast<std::int64_t>(index-run->ordinal)*kAacFrames,static_cast<std::int32_t>(rate_)};
  }
  MediaTime lastStamp() const { return last_; }
  MediaTime lastDuration() const { return previousDuration_; }
  std::uint32_t rate() const { return rate_; }
private:
  // Packet i of a run starts at origin + 1024 i and lasts until the next one.
  struct Run {
    MediaTime first;       // the stamp of its first packet, exactly
    std::int64_t origin;   // that packet's start
    std::int64_t end;      // where its last packet ends
    std::size_t ordinal;   // the number of packets before it
  };
  using Runs = std::vector<Run>;
  bool follows(MediaTime pts) const {
    return size_ != kMaximumAudioIndexScanPackets && pts.valid() &&
           (!size_ || compareMediaTime(pts,last_) == MediaTimeOrder::Greater);
  }
  std::size_t next(Runs::const_iterator run) const {
    return run+1 == runs_.end() ? size_ : (run+1)->ordinal;
  }
  // A run that an overlap ends may end before its last packet's place on the
  // grid, by less than the jitter bound. That packet keeps one frame, which
  // CoreMedia needs, and the trim in all is still the single shift.
  std::int64_t start(Runs::const_iterator run, std::size_t index) const {
    const auto grid = run->origin+static_cast<std::int64_t>(index-run->ordinal)*kAacFrames;
    return index+1 == next(run) ? std::min(grid,run->end-1) : grid;
  }

  std::uint32_t rate_;
  bool coarse_;
  std::size_t size_{};
  MediaTime last_{}, previousDuration_{};
  Runs runs_;
};

// The timeline of an ordinary MP4's track, from the runs of its own table. Null
// if the table, or AacPacketTimeline, does not take it.
inline std::shared_ptr<AacPacketTimeline> tabledAacTimeline(
    fmp4::Window& window, std::uint64_t fileBytes, std::uint32_t track, std::uint32_t rate,
    CancellationToken cancellation) {
  fmp4::SampleDurations table;
  if (fmp4::findSampleDurations(window, fileBytes, track, table) != fmp4::Status::Ok ||
      table.timescale > std::uint32_t{INT32_MAX}) return nullptr;
  const auto scale = static_cast<std::int32_t>(table.timescale);
  auto timeline = std::make_shared<AacPacketTimeline>(rate);
  std::int64_t time = 0;
  for (std::uint32_t count = 0, duration = 0;;) {
    const auto status = table.next(window, count, duration);
    if (status == fmp4::Status::End) break;
    if (status != fmp4::Status::Ok || cancellation.cancelled() ||
        !timeline->append({time,scale},{duration,scale},count)) return nullptr;
    time += std::int64_t{count}*duration;
  }
  return timeline->size() && timeline->size() == table.samples ? timeline : nullptr;
}
}
