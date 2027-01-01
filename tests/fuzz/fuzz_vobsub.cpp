// VobSub bitmap subtitles (Matroska S_VOBSUB), down to RLE decode. Piece 0 (split on "FUZZ") is the .idx CodecPrivate,
// later pieces are SPU Blocks.
#include "fuzz_support.hpp"

#include "media/subtitle_bitmap.hpp"
#include "media/subtitle_vobsub.hpp"

WAM_FUZZ_TARGET(vobsub) {
  using namespace wam::media::subtitles;
  const auto pieces = wam::fuzz::splitInput({data, size}, 256);
  vobsub::IdxMetadata idx;
  static_cast<void>(vobsub::parseIdxMetadata(wam::fuzz::asText(pieces[0]), &idx, nullptr));
  for (std::size_t i = 1; i < pieces.size(); ++i) {
    // Alternate a container duration with none, which makes the SPU's own
    // stop command the end of the caption.
    const BitmapPicture picture = vobsub::decodePicture(pieces[i], idx, 0, (i & 1U) ? 0 : 2'000'000'000);
    WAM_FUZZ_CHECK(picture.parts.size() <= 1);
    for (const auto& part : picture.parts) {
      WAM_FUZZ_CHECK(part.image.consistent() && !part.image.indices.empty());
    }
  }
  return 0;
}
