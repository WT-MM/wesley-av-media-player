// Unit tests for the Picture in Picture parking frame: size, aspect, the
// bottom-right corner of the visible frame, and the shrink-to-fit clamp.

#include "qt/picture_in_picture_geometry.hpp"
#include "support/expect.hpp"

#include <cmath>
#include <cstdio>

namespace {

void expectRect(wam::qt::PipRect actual, wam::qt::PipRect expected,
                const char *message) {
  constexpr double kTolerance = 1e-9;
  if (std::abs(actual.x - expected.x) <= kTolerance &&
      std::abs(actual.y - expected.y) <= kTolerance &&
      std::abs(actual.width - expected.width) <= kTolerance &&
      std::abs(actual.height - expected.height) <= kTolerance)
    return;
  char detail[256];
  std::snprintf(detail, sizeof detail, "%s (got %g,%g %gx%g; want %g,%g %gx%g)",
                message, actual.x, actual.y, actual.width, actual.height,
                expected.x, expected.y, expected.width, expected.height);
  expect(false, detail);
}

} // namespace

int main() {
  using wam::qt::pictureInPictureFrame;
  using wam::qt::PipRect;

  // A 1512x945 visible frame starting above a 37pt Dock, as on a laptop.
  const PipRect laptop{0, 37, 1512, 945};

  expectRect(pictureInPictureFrame(laptop, 16.0 / 9.0),
             {1512 - 20 - 360, 37 + 20, 360, 202.5},
             "16:9 parks 360 wide in the bottom-right corner");
  expectRect(pictureInPictureFrame(laptop, 9.0 / 16.0),
             {1512 - 20 - 202.5, 57, 202.5, 360},
             "portrait caps the long (vertical) edge at 360");
  expectRect(pictureInPictureFrame(laptop, 0.0),
             pictureInPictureFrame(laptop, 16.0 / 9.0),
             "unknown aspect falls back to 16:9");
  expectRect(pictureInPictureFrame(laptop, std::nan("")),
             pictureInPictureFrame(laptop, 16.0 / 9.0),
             "NaN aspect falls back to 16:9");

  // A secondary screen to the left of and below the main one: negative
  // origin, so the corner is relative to the visible frame, not to (0, 0).
  expectRect(pictureInPictureFrame({-1920, -1080, 1920, 1055}, 2.0),
             {-20 - 360, -1060, 360, 180},
             "corner follows a screen with a negative origin");

  // Too small for 360 + margins: shrink, aspect kept, still in the corner.
  expectRect(pictureInPictureFrame({0, 0, 300, 400}, 2.0),
             {20, 20, 260, 130},
             "narrow screen shrinks width to fit, aspect kept");
  expectRect(pictureInPictureFrame({0, 0, 800, 140}, 2.0),
             {800 - 20 - 200, 20, 200, 100},
             "short screen shrinks height to fit, aspect kept");

  if (failures == 0)
    std::puts("picture_in_picture_geometry: all tests passed");
  return failures == 0 ? 0 : 1;
}
