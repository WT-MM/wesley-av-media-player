// MP4/MOV timed-text tracks, inventoried on every MP4 open and loaded when
// the user picks one: the moov walk (trak/mdia/minf/stbl, tx3g/c608/c708
// entries), then every tx3g track through stsz/stco/co64/stsc/stts and the
// tx3g sample decoder (styl spans included).
#include "fuzz_support.hpp"

#include "media/mp4_subtitles.hpp"

namespace {

using namespace wam::media;

void checkCues(const std::vector<subtitles::Cue>& cues) {
  for (const auto& cue : cues) {
    WAM_FUZZ_CHECK(cue.endNanoseconds > cue.startNanoseconds);
  }
}

}  // namespace

WAM_FUZZ_TARGET(mp4_subtitles) {
  const std::string_view bytes = wam::fuzz::asText({data, size});
  static_cast<void>(mp4::inspectMp4SubtitleTracksInMemory(bytes));
  const auto path = wam::fuzz::stage("wam-fuzz-mp4", {data, size});
  const auto inventory = mp4::inspectMp4SubtitleTracks(path);
  std::size_t loaded = 0;
  for (const auto& track : inventory.tracks) {
    if (track.kind != mp4::SubtitleTrackKind::Tx3gText || ++loaded > 4) continue;
    const auto load = mp4::loadMp4SubtitleTrack(path, track.trackId);
    WAM_FUZZ_CHECK(load.styles.empty() || load.styles.size() == load.cues.size());
    if (wam::fuzz::verbose()) std::fprintf(stderr, "tx3g track %u: %zu cues %s\n", track.trackId,
                                           load.cues.size(), load.error.c_str());
    checkCues(load.cues);
    for (std::size_t i = 0; i < load.styles.size(); ++i) {
      for (const auto& span : load.styles[i]) {
        WAM_FUZZ_CHECK(span.startByte < span.endByte &&
                       span.endByte <= load.cues[i].text.size());
      }
    }
  }
  std::error_code ignored;
  std::filesystem::remove(path, ignored);
  return 0;
}
