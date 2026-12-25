// Matroska embedded subtitle tracks, which run on every Matroska open
// (inventory) and when the user picks a track (load): the header pass, then
// every text track through the cue loader (SRT/ASS/SSA/WebVTT Block payloads)
// and every bitmap track through the PGS/VobSub decoders, CodecPrivate .idx
// palette included.
#include "fuzz_support.hpp"

#include "media/matroska_subtitles.hpp"

namespace {

using namespace wam::media;

void checkCues(const std::vector<subtitles::Cue>& cues) {
  for (const auto& cue : cues) {
    WAM_FUZZ_CHECK(cue.endNanoseconds > cue.startNanoseconds);
  }
}

}  // namespace

WAM_FUZZ_TARGET(matroska_subtitles) {
  wam::fuzz::MemoryReader reader({data, size});
  const auto inventory = matroska::inspectMatroskaSubtitleTracks(reader);
  if (!inventory.valid) return 0;
  std::size_t loaded = 0;
  for (const auto& track : inventory.tracks) {
    if (++loaded > 4) break;
    wam::fuzz::MemoryReader trackReader({data, size});
    if (track.bitmapCodec != subtitles::BitmapCodec::Unknown) {
      const auto load =
          matroska::loadMatroskaBitmapSubtitleTrack(trackReader, track.number, track.bitmapCodec);
      if (wam::fuzz::verbose()) std::fprintf(stderr, "bitmap track %llu: %zu cues %s\n",
          static_cast<unsigned long long>(track.number), load.content.cues.size(), load.error.c_str());
      for (const auto& cue : load.content.cues) {
        WAM_FUZZ_CHECK(cue.image.consistent());
        WAM_FUZZ_CHECK(cue.endNanoseconds > cue.startNanoseconds);
      }
    } else {
      const auto load = matroska::loadMatroskaSubtitleTrack(trackReader, track.number, track.codec);
      if (wam::fuzz::verbose()) std::fprintf(stderr, "text track %llu: %zu cues %s\n",
          static_cast<unsigned long long>(track.number), load.cues.size(), load.error.c_str());
      checkCues(load.cues);
    }
  }
  return 0;
}
