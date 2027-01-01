// SBR that rides implicitly in AAC access units is known after a few of them.
// A seek before that must not let such a stream through; a seek after it has
// nothing left to ask, and asking loads a decoder each time. For a source and
// a file with one access unit in each sample.
#pragma once

#include "expect.hpp"
#include "media/codec/aac.hpp"
#include "media/native_media_source.hpp"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <string>

template <typename Source>
void testSeekAsksForSbrUntilItIsKnown(const std::filesystem::path& file) {
  using namespace wam::media;
  using namespace wam::media::codec;
  static std::size_t mostUnits;
  static bool present;
  const auto open = [&](bool withSbr) {
    auto source = std::make_unique<Source>();
    mostUnits = 0;
    present = withSbr;
    installAacSbrDetector([](std::span<const std::byte>,
                             std::span<const std::span<const std::byte>> units) {
      mostUnits = std::max(mostUnits, units.size());
      return present && units.size() == kAacSbrScanAccessUnits
                 ? AacSbrDetection::Present
                 : AacSbrDetection::Absent;
    });
    MediaSourceOpenOptions options;
    options.selection.requireVideo = true;
    expect(source->armOperation(1) &&
               source->openLocalFile(file, options, 1).status ==
                   MediaSourceOpenStatus::Ready,
           "the stream opens");
    expect(mostUnits > 0 && mostUnits < kAacSbrScanAccessUnits,
           "the open has read too few access units to know");
    return source;
  };
  // Seeks, reads to the end and returns what went wrong.
  const auto seek = [](Source& source, MediaGeneration generation) -> std::string {
    mostUnits = 0;
    if (!source.armOperation(generation)) return "not armed";
    const auto sought =
        source.seek({generation, MediaTime{1, 1}, MediaSeekMode::Accurate});
    if (!sought.accepted) return "refused: " + sought.error;
    for (;;) {
      const auto read = source.readNext(generation);
      if (const auto* failed = std::get_if<MediaSourceFailure>(&read)) return failed->error;
      if (std::holds_alternative<MediaSourceExhausted>(read)) return {};
      if (std::holds_alternative<MediaSourceCancelled>(read)) return "cancelled";
    }
  };
  auto source = open(true);
  for (const MediaGeneration generation : {2, 3}) {
    expect(seek(*source, generation).find(kHeAacDecoderDelayRefusal) != std::string::npos,
           "implicit SBR is refused after a seek that comes at once, and after "
           "a refusal");
  }
  source = open(false);
  expect(seek(*source, 2).empty() && mostUnits == kAacSbrScanAccessUnits,
         "a seek takes up a check that the open did not finish");
  expect(seek(*source, 3).empty() && mostUnits == 0,
         "a seek does not ask again what is known");
  installAacSbrDetector(nullptr);
}
