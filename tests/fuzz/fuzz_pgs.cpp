// PGS bitmap subtitles (Matroska S_HDMV/PGS Blocks), down to RLE decode. The
// input is split on "FUZZ" into Blocks.
#include "fuzz_support.hpp"

#include "media/subtitle_bitmap.hpp"
#include "media/subtitle_pgs.hpp"

// A decoder follows a state from Block to Block, so a picture has to
// be the same whether the film was played up to it or entered at the last
// display set that needs none before it.
WAM_FUZZ_TARGET(pgs) {
  using namespace wam::media::subtitles;
  const auto pieces = wam::fuzz::splitInput({data, size}, 256);
  pgs::Decoder played;
  std::size_t entry = 0;
  for (std::size_t i = 0; i < pieces.size(); ++i) {
    static_cast<void>(played.apply(pieces[i]));
    const auto composition = pgs::compositionOf(pieces[i]);
    if (composition && composition->state != pgs::CompositionState::Normal) entry = i;
    const BitmapPicture picture = played.picture();
    std::size_t pixels = 0;
    for (const auto& part : picture.parts) {
      WAM_FUZZ_CHECK(part.image.consistent() && !part.image.indices.empty());
      pixels += part.image.indices.size();
    }
    WAM_FUZZ_CHECK(pixels <= 2 * kMaximumBitmapPixels);
    if (i % 8 != 7 && i + 1 != pieces.size()) continue;
    pgs::Decoder entered;
    for (std::size_t j = entry; j <= i; ++j) static_cast<void>(entered.apply(pieces[j]));
    const BitmapPicture again = entered.picture();
    WAM_FUZZ_CHECK(again.parts.size() == picture.parts.size());
    for (std::size_t j = 0; j < again.parts.size(); ++j) {
      WAM_FUZZ_CHECK(again.parts[j].x == picture.parts[j].x && again.parts[j].y == picture.parts[j].y &&
                     again.parts[j].image.indices == picture.parts[j].image.indices &&
                     again.parts[j].image.palette == picture.parts[j].image.palette);
    }
  }
  return 0;
}
