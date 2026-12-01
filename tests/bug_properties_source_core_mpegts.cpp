// MPEG-TS files for bug_properties_source_core_test.mm, written with the
// H.264 and ADTS generators of bug_properties_mpegts_test.cpp (its main
// renamed).
#define main wamMpegTsBugPropertiesMain
#include "bug_properties_mpegts_test.cpp"  // NOLINT(bugprone-suspicious-include)
#undef main

#include "bug_properties_source_core_files.hpp"

namespace wam::test::source_core {

// One PES per picture, 30 fps, GOPs of 3..8; first PTS well clear of the
// 33-bit wrap (NEW-1/NEW-2 are not this file's subject). Audio, when present,
// starts `videoDelayMilliseconds` before the first picture.
std::vector<std::uint8_t> mpegTsFile(Random& random, const Content& content) {
  Stream stream;
  int untilKey = 0;
  for (int i = 0; i < content.pictures; ++i) {
    const bool key = untilKey == 0;
    untilKey = key ? static_cast<int>(random.range(3, 8)) : untilKey - 1;
    stream.units.push_back(makeAccessUnit(random, key, i == 0));
  }
  const std::uint64_t lead =
      static_cast<std::uint64_t>(content.videoDelayMilliseconds) * 90;
  stream.firstPts = 900'000 + lead;
  ts::Mux out;
  if (content.audio) {
    out.tables(kVideoPid, {{0x1B, kVideoPid}, {0x0F, kAudioPid}});
  } else {
    out.tables(kVideoPid, {{0x1B, kVideoPid}});
  }
  const std::uint64_t end =
      stream.firstPts + stream.units.size() * kFrameTicks;
  std::uint64_t audio = stream.firstPts - lead;
  const auto writeAudio = [&] {
    const Bytes frame =
        adtsFrame(random, static_cast<std::size_t>(random.range(60, 400)));
    out.write(kAudioPid, ts::pes(0xC0, audio, std::nullopt, frame));
  };
  for (std::size_t k = 0; k < stream.units.size(); ++k) {
    const std::uint64_t pts = stream.firstPts + k * kFrameTicks;
    out.write(kVideoPid, ts::pes(0xE0, pts, std::nullopt, stream.units[k].bytes),
              pts - 63'000, stream.units[k].key);
    // Audio is muxed 100 ms behind the pictures, as real muxers interleave
    // it: the audio cursor starts at the video random access point's byte
    // offset and needs a priming window of audio ahead of any seek floor.
    for (; content.audio && audio + 9'000 < pts + kFrameTicks && audio < end;
         audio += kAudioFrameTicks) {
      writeAudio();
    }
  }
  for (; content.audio && audio < end; audio += kAudioFrameTicks) {
    writeAudio();
  }
  const Bytes bytes = out.take();
  std::vector<std::uint8_t> file;
  file.reserve(bytes.size());
  for (const std::byte byte : bytes) {
    file.push_back(static_cast<std::uint8_t>(byte));
  }
  return file;
}

}  // namespace wam::test::source_core
