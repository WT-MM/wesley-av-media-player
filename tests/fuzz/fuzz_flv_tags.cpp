// The tags of an FLV, driven the way a libavformat open drives them: a walk of
// both streams, then each alone with seeks, and the file's end read backwards.
// A large window and one of a few dozen bytes must not differ, a seek must land
// where a full list of the samples says, and a file that can be read to its
// end must end when its tail says so.
#include "fuzz_support.hpp"

#include "media/flv_tags.hpp"

#include <algorithm>

namespace {

using namespace wam::media;
using flv::Kind;
using flv::Status;

struct Read {
  Status status{};
  std::vector<flv::Sample> samples;
  std::vector<flv::FragmentStart> starts;
};

Read walk(wam::fuzz::MemoryReader& reader, std::uint64_t begin, std::size_t memoryBytes,
          std::uint64_t ahead, std::span<const Kind> lanes) {
  Read read;
  std::vector<std::byte> memory(memoryBytes);
  flv::Window window(reader, memory);
  flv::Walk walk(window, begin, reader.size(), lanes, ahead);
  flv::Sample sample;
  while ((read.status = walk.next(sample, {})) == Status::Ok) {
    WAM_FUZZ_CHECK(sample.lane < lanes.size() && sample.size != 0);
    WAM_FUZZ_CHECK(sample.offset < reader.size() && sample.size <= reader.size() - sample.offset);
    read.samples.push_back(sample);
    if (sample.opensFragment) read.starts.push_back(walk.fragment(sample));
  }
  if (lanes.size() != 1 || read.status != Status::End || read.starts.empty()) return read;
  const auto first = static_cast<std::size_t>(
      std::find_if(read.samples.begin(), read.samples.end(), [](const auto& s) { return s.key; }) -
      read.samples.begin());
  for (std::size_t i = 0; i < 8; ++i) {
    const std::int64_t time = read.samples[i * (read.samples.size() - 1) / 7].decodeTime +
                              static_cast<std::int64_t>(i % 3) - 1;
    std::size_t want = first;
    for (std::size_t k = 0; k < read.samples.size(); ++k) {
      const auto& candidate = read.samples[k];
      // What shows before it decodes breaks the caller's promise to seek().
      if (candidate.compositionOffset < 0) return read;
      if (candidate.key && candidate.decodeTime + candidate.compositionOffset <= time) want = k;
    }
    WAM_FUZZ_CHECK(walk.seek(read.starts, time, 0, {}) == Status::Ok);
    WAM_FUZZ_CHECK(walk.next(sample, {}) == Status::Ok && sample.offset == read.samples[want].offset);
  }
  return read;
}

}  // namespace

WAM_FUZZ_TARGET(flv_tags) {
  wam::fuzz::MemoryReader reader({data, size});
  std::vector<std::byte> memory(4096);
  flv::Window window(reader, memory);
  const std::uint64_t begin = flv::firstTag(window);
  if (begin == 0) return 0;
  constexpr Kind both[]{Kind::Avc, Kind::Aac};
  for (const auto lanes : {std::span<const Kind>(both), std::span(both).first(1), std::span(both).last(1)}) {
    const Read large = walk(reader, begin, 65536, 0, lanes);
    const Read narrow = walk(reader, begin, 20, 1, lanes);
    WAM_FUZZ_CHECK(large.status == narrow.status && large.samples.size() == narrow.samples.size());
    WAM_FUZZ_CHECK(std::equal(large.samples.begin(), large.samples.end(), narrow.samples.begin(),
                              [](const flv::Sample& a, const flv::Sample& b) {
                                return a.offset == b.offset && a.decodeTime == b.decodeTime && a.key == b.key;
                              }));
    flv::Ends ends;
    if (flv::readEnds(window, begin, reader.size(), lanes, ends) != Status::Ok || large.status != Status::End) continue;
    flv::Ends read;
    for (const auto& sample : large.samples) {
      auto& end = lanes[sample.lane] == Kind::Avc ? read.picture : read.sound;
      end = std::max(end, sample.decodeTime + sample.compositionOffset);
    }
    // Pictures can be reordered further than any decoder allows.
    WAM_FUZZ_CHECK(ends.sound == read.sound && ends.picture <= read.picture);
  }
  return 0;
}
