// The walk that the app runs, src/media/matroska_walk.hpp, behind mkw.h.
#include "media/matroska_walk.hpp"
#include "seam.hpp"

namespace {

using namespace wam::media::matroska;
static_assert(sizeof(wam::media::FrameRange) == sizeof(mkw_frame));
static_assert(std::uint32_t(Lacing::Xiph) == MKW_LACE_XIPH && std::uint32_t(Lacing::Ebml) == MKW_LACE_EBML);

int verdict(WalkStatus status) {
  constexpr std::array<int, 6> kVerdicts{MKW_OK, MKW_END, MKW_CANCELLED, MKW_IO, MKW_INVALID, MKW_LIMIT};
  return kVerdicts[status];
}

struct Tracks {
  std::array<TrackConstraint, MKW_MAX_TRACKS> all{};
  std::size_t count;
  explicit Tracks(std::span<const mkw_track> tracks) : count(tracks.size()) {
    std::transform(tracks.begin(), tracks.end(), all.begin(), [](const mkw_track& track) {
      return TrackConstraint{track.number, track.lacing_allowed != 0, track.selected != 0,
                             static_cast<std::size_t>(track.max_frame_bytes)};
    });
  }
};

struct AppWalk {
  BlockWalk walk;
  wam::media::CancellationToken cancellation;
  AppWalk(wam::media::SeekableByteReader& reader, wam::media::CancellationToken token, const mkw_limits& limits,
          std::span<const mkw_track> tracks)
      : walk(reader,
             WalkLimits{.maximumEncodedBlockBytes = limits.max_block_bytes,
                        .maximumCodecStateBytes = limits.max_codec_state_bytes,
                        .maximumElements = limits.max_elements,
                        .maximumLaceFrames = limits.max_frames,
                        .maximumReferences = limits.max_references,
                        .maximumElementSizeWidth = limits.max_size_width},
             std::span<const TrackConstraint>(Tracks(tracks).all.data(), tracks.size())),
        cancellation(token) {}

  int enter(std::uint32_t scope, std::uint64_t offset, std::uint64_t size) {
    return verdict(scope == MKW_CLUSTER_DATA ? walk.enterCluster({offset, size}) : walk.enterSegment({offset, size}));
  }
  int next(mkw_event& out, std::span<mkw_frame> frames) {
    WalkEvent event;
    const auto status = walk.next(event, {reinterpret_cast<wam::media::FrameRange*>(frames.data()), frames.size()}, cancellation);
    if (status != WalkOk) return verdict(status);
    const bool block = event.kind == WalkEvent::Kind::Block;
    out.kind = block ? MKW_BLOCK : MKW_CLUSTER;
    out.flags = (event.keyFrame ? MKW_KEY : 0U) | (event.simpleBlock ? MKW_SIMPLE : 0U) |
                (event.invisible ? MKW_INVISIBLE : 0U) | (event.discardable ? MKW_DISCARDABLE : 0U) |
                (event.duration ? MKW_HAS_DURATION : 0U) | (event.discardPaddingNanoseconds ? MKW_HAS_PADDING : 0U) |
                (event.codecState ? MKW_CODEC_STATE : 0U) | (event.blockAdditions ? MKW_ADDITIONS : 0U) |
                (event.unknownSize ? MKW_UNKNOWN_SIZE : 0U);
    out.offset = event.offset;
    out.track = event.track;
    out.duration = event.duration.value_or(0);
    out.discard_padding = event.discardPaddingNanoseconds.value_or(0);
    out.timestamp = event.timestamp;
    out.relative_time = event.relativeTimestamp;
    out.lacing = static_cast<std::uint32_t>(event.lacing);
    out.references = event.references;
    out.frame_count = event.frameCount;
    return MKW_OK;
  }
};

}  // namespace

MKW_EXPORT_WALK(AppWalk)
