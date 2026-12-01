#pragma once

// Generated container files for bug_properties_source_core_test.mm. Each is
// written by its own translation unit, which reuses that container's existing
// test muxer through the `#define main` include trick (the two muxers cannot
// share one unit).

#include "support/property.hpp"

#include <cstdint>
#include <ostream>
#include <vector>

namespace wam::test::source_core {

// The content both containers are generated from: a 30 fps H.264 GOP
// sequence, optionally with AAC audio that leads the first picture by
// `videoDelayMilliseconds` (the late-video-origin shape).
struct Content {
  int pictures{0};
  bool audio{false};
  int videoDelayMilliseconds{0};
};

std::vector<std::uint8_t> matroskaFile(Random& random, const Content& content);
std::vector<std::uint8_t> mpegTsFile(Random& random, const Content& content);

}  // namespace wam::test::source_core
