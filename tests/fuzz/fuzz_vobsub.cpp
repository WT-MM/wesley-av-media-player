// VobSub bitmap subtitles (Matroska S_VOBSUB), down to RLE decode and
// palette expansion. Piece 0 (split on "FUZZ") is the .idx CodecPrivate,
// later pieces are SPU Blocks.
#include "fuzz_support.hpp"

#include "media/subtitle_bitmap.hpp"
#include "media/subtitle_vobsub.hpp"

namespace {

void checkContent(const wam::media::subtitles::BitmapSubtitleContent& content) {
  using namespace wam::media::subtitles;
  WAM_FUZZ_CHECK(content.cues.size() <= kMaximumBitmapCues);
  std::int64_t previous = INT64_MIN;
  for (const auto& cue : content.cues) {
    WAM_FUZZ_CHECK(cue.image.consistent() && !cue.image.empty());
    WAM_FUZZ_CHECK(cue.endNanoseconds > cue.startNanoseconds);
    WAM_FUZZ_CHECK(cue.startNanoseconds >= previous);
    previous = cue.startNanoseconds;
    std::vector<std::uint32_t> pixels;
    if (expandToBgra(cue.image, &pixels)) {
      WAM_FUZZ_CHECK(pixels.size() == cue.image.indices->size());
    }
  }
}

}  // namespace

WAM_FUZZ_TARGET(vobsub) {
  using namespace wam::media::subtitles::vobsub;
  const auto pieces = wam::fuzz::splitInput({data, size}, 256);
  TrackDecoder decoder(wam::fuzz::asText(pieces[0]));
  std::int64_t time = 0;
  for (std::size_t i = 1; i < pieces.size(); ++i) {
    // Alternate a container duration with none, which makes the SPU's own
    // stop command the end of the cue.
    static_cast<void>(decoder.appendBlock(pieces[i], time, (i & 1U) ? 0 : 2'000'000'000));
    time += 500'000'000;
  }
  checkContent(decoder.finish(time + 1'000'000'000));
  return 0;
}
