#include "media/subtitle_bitmap.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace wam::media::subtitles {
namespace {

[[nodiscard]] std::uint8_t clampToByte(int value) noexcept {
  if (value < 0) {
    return 0;
  }
  if (value > 255) {
    return 255;
  }
  return static_cast<std::uint8_t>(value);
}

}  // namespace

BitmapCodec bitmapCodecFromMatroskaCodecId(std::string_view codecId) noexcept {
  // Matroska CodecIDs are ASCII and case-sensitive by spec; real muxers emit
  // exactly these two. A trailing NUL is tolerated because CodecPrivate-adjacent
  // string elements are occasionally NUL-padded.
  while (!codecId.empty() && codecId.back() == '\0') {
    codecId.remove_suffix(1);
  }
  if (codecId == "S_HDMV/PGS") {
    return BitmapCodec::HdmvPgs;
  }
  if (codecId == "S_VOBSUB") {
    return BitmapCodec::VobSub;
  }
  return BitmapCodec::Unknown;
}

std::uint32_t ycrcbToArgb(std::uint8_t y, std::uint8_t cr, std::uint8_t cb,
                          std::uint8_t alpha) noexcept {
  // BT.601 limited range (16..235 luma, 16..240 chroma), the conversion both
  // HDMV presentation graphics and DVD sub-pictures specify. Fixed-point in
  // 1/256 units so the result is bit-identical on every host.
  const int yy = (static_cast<int>(y) - 16) * 298;
  const int ccr = static_cast<int>(cr) - 128;
  const int ccb = static_cast<int>(cb) - 128;
  const int r = (yy + 409 * ccr + 128) >> 8;
  const int g = (yy - 100 * ccb - 208 * ccr + 128) >> 8;
  const int b = (yy + 516 * ccb + 128) >> 8;
  return (static_cast<std::uint32_t>(alpha) << 24) |
         (static_cast<std::uint32_t>(clampToByte(r)) << 16) |
         (static_cast<std::uint32_t>(clampToByte(g)) << 8) |
         static_cast<std::uint32_t>(clampToByte(b));
}

bool cropToVisible(PlacedBitmap* bitmap) noexcept {
  BitmapImage& image = bitmap->image;
  if (!image.consistent()) {
    return false;
  }
  // Which palette entries are visible, once: a table beats a shift per pixel.
  std::array<bool, 256> visible{};
  for (std::size_t i = 0; i < visible.size(); ++i) {
    visible[i] = (image.palette[i] >> 24) != 0;
  }
  const auto isVisible = [&visible](std::uint8_t index) { return visible[index]; };
  const std::size_t width = image.width;
  const auto first =
      std::find_if(image.indices.begin(), image.indices.end(), isVisible);
  if (first == image.indices.end()) {
    return false;
  }
  const auto last =
      std::find_if(image.indices.rbegin(), image.indices.rend(), isVisible);
  const std::size_t top =
      static_cast<std::size_t>(first - image.indices.begin()) / width;
  const std::size_t bottom =
      static_cast<std::size_t>(image.indices.rend() - last - 1) / width;
  // Only what may still widen the box is looked at.
  std::size_t left = width;
  std::size_t right = 0;
  for (std::size_t row = top; row <= bottom; ++row) {
    const std::uint8_t* const line = image.indices.data() + row * width;
    left = static_cast<std::size_t>(std::find_if(line, line + left, isVisible) - line);
    for (std::size_t col = width; col-- > right;) {
      if (isVisible(line[col])) {
        right = col;
        break;
      }
    }
  }
  const std::size_t newWidth = right - left + 1;
  for (std::size_t row = top; row <= bottom; ++row) {
    std::memmove(image.indices.data() + (row - top) * newWidth,
                 image.indices.data() + row * width + left, newWidth);
  }
  image.width = static_cast<std::uint32_t>(newWidth);
  image.height = static_cast<std::uint32_t>(bottom - top + 1);
  image.indices.resize(newWidth * image.height);
  bitmap->x += static_cast<std::int32_t>(left);
  bitmap->y += static_cast<std::int32_t>(top);
  return true;
}

}  // namespace wam::media::subtitles
