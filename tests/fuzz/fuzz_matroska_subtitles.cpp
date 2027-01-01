// Matroska embedded subtitle tracks, which run on every Matroska open
// (inventory) and when the user picks a track (load): the header pass, then
// every text track through the cue loader (SRT/ASS/SSA/WebVTT Block payloads)
// and every bitmap track through the PGS/VobSub decoders, CodecPrivate .idx
// palette included. Text tracks are then read in steps from the middle of the
// film, and without the index: no index may cost a caption.
#include "fuzz_support.hpp"

#include "media/matroska_subtitles.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <tuple>

namespace {

using namespace wam::media;

void checkCues(const std::vector<subtitles::Cue>& cues) {
  for (const auto& cue : cues) {
    WAM_FUZZ_CHECK(cue.endNanoseconds > cue.startNanoseconds);
  }
}

using Key = std::tuple<std::int64_t, std::int64_t, std::string>;

std::vector<Key> sorted(const std::vector<subtitles::Cue>& cues) {
  std::vector<Key> keys;
  for (const auto& cue : cues)
    keys.emplace_back(cue.startNanoseconds, cue.endNanoseconds, cue.text);
  std::sort(keys.begin(), keys.end());
  return keys;
}

// The same file with a SeekHead that does not name this element.
std::vector<std::uint8_t> without(std::vector<std::uint8_t> file, std::array<std::uint8_t, 4> id) {
  constexpr std::array<std::uint8_t, 4> kCluster{0x1F, 0x43, 0xB6, 0x75};
  const auto head = std::search(file.begin(), file.end(), kCluster.begin(), kCluster.end());
  const std::array<std::uint8_t, 7> seek{0x53, 0xAB, 0x84, id[0], id[1], id[2], id[3]};
  for (auto at = file.begin(); (at = std::search(at, head, seek.begin(), seek.end())) != head;)
    at[6] ^= 1;
  return file;
}

// The writer's count is believed, so without it: an index, whatever it says,
// must leave every caption that the walk alone finds.
void checkIndexLosesNothing(std::span<const std::uint8_t> file, const matroska::SubtitleTrackInfo& track) {
  const auto uncounted = without({file.begin(), file.end()}, {0x12, 0x54, 0xC3, 0x67});
  const auto unindexed = without(uncounted, {0x1C, 0x53, 0xBB, 0x6B});
  wam::fuzz::MemoryReader walked(unindexed);
  const auto all = matroska::loadMatroskaSubtitleTrack(walked, track.number, track.codec);
  wam::fuzz::MemoryReader indexed(uncounted);
  matroska::SubtitleTrackReader reader(indexed, track.number, track.codec,
                                       static_cast<std::int64_t>(file.size() % 64) * 1'000'000'000);
  std::vector<subtitles::Cue> cues;
  std::size_t step = 0;
  for (bool more = true; more;) {
    more = reader.readMore({});
    if (more && !std::has_single_bit(++step)) continue;  // each look costs all captions so far
    auto load = reader.text();
    if (!load.ok || load.truncated || !all.ok || all.truncated) return;
    checkCues(load.cues);
    if (!load.unchanged) cues = std::move(load.cues);
  }
  const auto expected = sorted(all.cues), found = sorted(cues);
  WAM_FUZZ_CHECK(std::includes(found.begin(), found.end(), expected.begin(), expected.end()));
}

// The pictures of a bitmap track, in an order that jumps back and forth.
void checkPictures(wam::fuzz::MemoryReader& file, const matroska::SubtitleTrackInfo& track) {
  matroska::SubtitleTrackReader reader(file, track.number, subtitles::TextCodec::Unknown);
  while (reader.readMore(std::chrono::hours(1))) {
  }
  const auto load = reader.bitmaps(track.bitmapCodec);
  const std::size_t blocks = load.track ? load.track->size() : 0;
  std::size_t parts = 0;
  for (std::size_t i = 0; i < std::min<std::size_t>(blocks, 64); ++i) {
    const std::size_t block = i * 7'919 % blocks;
    const auto picture = load.track->picture(block);
    WAM_FUZZ_CHECK(picture.has_value());
    parts += picture->parts.size();
    for (const auto& part : picture->parts) {
      WAM_FUZZ_CHECK(part.image.consistent() && !part.image.indices.empty());
    }
    WAM_FUZZ_CHECK(load.track->at(load.track->startOf(block)) >= block);
  }
  if (wam::fuzz::verbose()) std::fprintf(stderr, "bitmap track %llu: %zu blocks, %zu parts %s\n",
      static_cast<unsigned long long>(track.number), blocks, parts, load.error.c_str());
}

}  // namespace

WAM_FUZZ_TARGET(matroska_subtitles) {
  wam::fuzz::MemoryReader reader({data, size});
  const auto inventory = matroska::inspectMatroskaSubtitleTracks(reader);
  if (!inventory.valid) return 0;
  std::size_t loaded = 0;
  for (const auto& track : inventory.tracks) {
    if (++loaded > 4) break;
    wam::fuzz::MemoryReader trackReader({data, size});
    if (track.bitmapCodec != subtitles::BitmapCodec::Unknown) {
      checkPictures(trackReader, track);
    } else {
      const auto load = matroska::loadMatroskaSubtitleTrack(trackReader, track.number, track.codec);
      if (wam::fuzz::verbose()) std::fprintf(stderr, "text track %llu: %zu cues %s\n",
          static_cast<unsigned long long>(track.number), load.cues.size(), load.error.c_str());
      checkCues(load.cues);
      checkIndexLosesNothing({data, size}, track);
    }
  }
  return 0;
}
