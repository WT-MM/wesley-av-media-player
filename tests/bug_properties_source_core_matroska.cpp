// Matroska files for bug_properties_source_core_test.mm, written by the
// fixture builder in matroska_demuxer_test.cpp (its main renamed).
#define main wamMatroskaDemuxerExamplesMain
#include "matroska_demuxer_test.cpp"  // NOLINT(bugprone-suspicious-include)
#undef main

#include "bug_properties_source_core_files.hpp"

namespace wam::test::source_core {

// The builder lays five pictures (one keyframe, 40 ms apart) per Cluster, so
// `pictures` rounds up to whole Clusters; Clusters are one GOP apart and the
// first starts `videoDelayMilliseconds` in, after audio from tick 0.
std::vector<std::uint8_t> matroskaFile(Random&, const Content& content) {
  FixtureSpec spec;
  spec.includeSubtitleTrack = false;
  spec.includeAudioTrack = content.audio;
  spec.clusterTimestamps.clear();
  const int clusters = std::max(1, (content.pictures + 4) / 5);
  for (int i = 0; i < clusters; ++i) {
    spec.clusterTimestamps.push_back(
        static_cast<std::uint64_t>(content.videoDelayMilliseconds + 200 * i));
  }
  spec.durationTicks =
      static_cast<double>(spec.clusterTimestamps.back() + 200);
  const Fixture fixture = buildFixture(spec);
  std::vector<std::uint8_t> out;
  out.reserve(fixture.bytes.size());
  for (const auto byte : fixture.bytes) {
    out.push_back(static_cast<std::uint8_t>(byte));
  }
  return out;
}

}  // namespace wam::test::source_core
