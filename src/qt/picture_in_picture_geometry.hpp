#pragma once

#include <algorithm>

namespace wam::qt {

// A rectangle in AppKit screen coordinates: origin at the BOTTOM-left, y up.
// Plain doubles rather than NSRect or QRectF so the arithmetic below links
// neither AppKit nor Qt and is proved by tests/picture_in_picture_geometry_test.cpp
// without a GUI.
struct PipRect {
  double x{}, y{}, width{}, height{};
};

// The frame Picture in Picture parks a window at (macos_window_chrome.mm's
// MacWindowChrome::setPictureInPicture): the video's aspect ratio, 16:9 when
// it is unknown, with the LONG edge at `size` points -- so a landscape video
// is `size` wide and a portrait one `size` tall rather than a screen-tall
// strip -- in the bottom-right corner of `visible` (a screen's visibleFrame,
// so clear of the menu bar and the Dock), inset by `margin`. On a screen too
// small to hold that plus both margins it shrinks, aspect preserved, to fit.
//
// The width:height ratio is exactly the one snapToVideoAspectRatio would snap
// to, so "Window Hugs Video" finds the parked frame already on-aspect and
// leaves it alone.
[[nodiscard]] inline PipRect pictureInPictureFrame(PipRect visible,
                                                   double aspect,
                                                   double size = 360.0,
                                                   double margin = 20.0) {
  if (!(aspect > 0.0)) // also catches NaN
    aspect = 16.0 / 9.0;
  double width = aspect >= 1.0 ? size : size * aspect;
  double height = width / aspect;
  const double room_width = std::max(1.0, visible.width - 2.0 * margin);
  const double room_height = std::max(1.0, visible.height - 2.0 * margin);
  const double scale = std::min({1.0, room_width / width, room_height / height});
  width *= scale;
  height *= scale;
  return {visible.x + visible.width - margin - width, visible.y + margin,
          width, height};
}

} // namespace wam::qt
