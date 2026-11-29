// PGS bitmap subtitles (.sup sidecar and Matroska S_HDMV/PGS Blocks), down
// to RLE decode and palette expansion. The whole input is fed as a .sup
// stream, then split on "FUZZ" into Blocks.
#include "fuzz_support.hpp"

#include "media/subtitle_bitmap.hpp"
#include "media/subtitle_pgs.hpp"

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
      WAM_FUZZ_CHECK(pixels.size() == cue.image.indices.size());
    }
  }
}

}  // namespace

WAM_FUZZ_TARGET(pgs) {
  using namespace wam::media::subtitles::pgs;
  const std::span<const std::uint8_t> bytes(data, size);
  {
    TrackDecoder stream;
    static_cast<void>(stream.appendSupStream(bytes));
    checkContent(stream.finish(INT64_C(1) << 40));
  }
  TrackDecoder blocks;
  std::int64_t time = 0;
  for (const auto piece : wam::fuzz::splitInput(bytes, 256)) {
    static_cast<void>(blocks.appendBlock(piece, time));
    time += 500'000'000;
  }
  checkContent(blocks.finish(time + 1'000'000'000));
  return 0;
}
