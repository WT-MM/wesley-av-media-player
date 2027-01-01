#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

// Neutral bitmap-subtitle types: the palettised image a bitmap subtitle codec
// produces, the timed cue that carries it, and the track-level content record
// that names the coordinate space those cues are positioned in.
//
// Deliberately free of Qt and of Apple frameworks, exactly as subtitle_text.hpp
// is, so the PGS and VobSub decoders are pure, testable and reusable from the
// Matroska lane, the Qt controller and a unit test without dragging a toolkit
// behind them.
//
// A track is never held as pictures: 1,500 captions are 120 MB of them. What is
// kept is where each Block lies in the file (BitmapTrack in
// matroska_subtitles.hpp), and a Block is read and decoded when it is about to
// be shown. That takes a fraction of a millisecond, or some 15 ms for a picture
// that fills a 4K screen.
namespace wam::media::subtitles {

enum class BitmapCodec : std::uint8_t {
  Unknown,
  HdmvPgs,  // S_HDMV/PGS  -- Blu-ray presentation graphics
  VobSub,   // S_VOBSUB    -- DVD sub-picture units
};

// Matroska CodecID -> bitmap codec. Unknown for anything that is not a bitmap
// subtitle codec, which is how the text codecs are declined here (they are
// handled by textCodecFromMatroskaCodecId in subtitle_text.hpp). The two
// predicates are exclusive: no CodecID is accepted by both.
[[nodiscard]] BitmapCodec bitmapCodecFromMatroskaCodecId(
    std::string_view codecId) noexcept;

[[nodiscard]] constexpr bool isBitmapCodec(BitmapCodec codec) noexcept {
  return codec != BitmapCodec::Unknown;
}

// Palette entries are 0xAARRGGBB, straight (NOT premultiplied) alpha. Straight
// is what both formats specify -- PGS carries alpha as its own palette field
// and VobSub carries a separate 4-bit contrast value -- and premultiplying is
// the renderer's business, not the decoder's.
using BitmapPalette = std::array<std::uint32_t, 256>;

struct BitmapImage {
  std::uint32_t width{0};
  std::uint32_t height{0};
  // width * height palette indices, row-major, no padding.
  std::vector<std::uint8_t> indices;
  BitmapPalette palette{};

  // True when `indices` is exactly width*height. Every decoder guarantees this
  // on success; a test asserts it rather than trusting it.
  [[nodiscard]] bool consistent() const noexcept {
    return indices.size() ==
           static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  }
};

// A bitmap with its top-left corner within BitmapPicture's canvas.
struct PlacedBitmap {
  std::int32_t x{0};
  std::int32_t y{0};
  BitmapImage image;
};

// What one Block of a track puts on the screen.
//
// `canvasWidth/Height` is the coordinate space of the parts -- the PGS
// presentation composition's declared video size, or the VobSub .idx "size:"
// line. It is NOT necessarily the video's coded size (a 1920x1080 PGS track is
// legal over a 1920x816 letterboxed encode), so the renderer must scale by this
// and not by the video.
struct BitmapPicture {
  std::uint32_t canvasWidth{0};
  std::uint32_t canvasHeight{0};
  // In the order they are drawn. None: the Block clears the screen.
  std::vector<PlacedBitmap> parts;
  std::int64_t startNanoseconds{0};
  // The next Block ends it in any case.
  std::int64_t endNanoseconds{std::numeric_limits<std::int64_t>::max()};
};

// One bitmap's pixel count. 4096x2160 is beyond any real presentation graphic.
inline constexpr std::size_t kMaximumBitmapPixels{4096U * 2160U};
// Longest duration a caption may claim from its own payload. Both formats can
// encode "no stop" as a maximal delay -- a VobSub stop delay of 0xFFFF is 745
// seconds -- and a caption stuck on screen for twelve minutes is worse than one
// clipped at thirty seconds. A container-supplied BlockDuration is trusted
// ahead of this and is not clamped.
inline constexpr std::int64_t kMaximumBitmapCueDurationNanoseconds{
    30LL * 1'000'000'000LL};

// Cuts a bitmap down to its visible pixels, moving x and y to match, so that a
// mostly empty object does not carry a screen of nothing to the renderer. False
// when nothing in it is visible: both formats routinely carry such objects (a
// display set that only moves a window, a VobSub packet whose area is empty).
[[nodiscard]] bool cropToVisible(PlacedBitmap* bitmap) noexcept;

// BT.601 limited-range YCrCb -> 0xAARRGGBB, the conversion both formats
// specify for their palettes.
[[nodiscard]] std::uint32_t ycrcbToArgb(std::uint8_t y, std::uint8_t cr,
                                        std::uint8_t cb,
                                        std::uint8_t alpha) noexcept;

}  // namespace wam::media::subtitles
