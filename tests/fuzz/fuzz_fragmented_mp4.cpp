// The fragment tables of an MP4, driven the way a libavformat open drives them:
// moov -> a walk of every sample of the first two tracks -> seeks within each.
// Read twice, through a large window and one of a few hundred bytes, which must
// not differ; a seek must land where a full list of the samples says.
#include "fuzz_support.hpp"

#include "media/fragmented_mp4.hpp"

#include <algorithm>

namespace {

using namespace wam::media;

struct Read {
  fmp4::Status status{fmp4::Status::BadBox};
  std::vector<fmp4::Sample> samples;
  std::vector<fmp4::FragmentStart> starts;
};

Read walk(wam::fuzz::MemoryReader& reader, ByteRange moov, std::size_t memoryBytes,
          std::size_t from, std::size_t lanes) {
  Read read;
  std::vector<std::byte> memory(memoryBytes);
  fmp4::Window window(reader, memory);
  fmp4::Movie movie;
  read.status = fmp4::readMovie(window, moov, movie);
  if (read.status != fmp4::Status::Ok || from + lanes > movie.count) return read;
  fmp4::Walk walk(window, moov.offset + moov.size, reader.size(), {movie.tracks.data() + from, lanes}, &movie);
  std::int64_t last[2]{INT64_MIN, INT64_MIN};
  fmp4::Sample sample;
  while ((read.status = walk.next(sample, {})) == fmp4::Status::Ok) {
    WAM_FUZZ_CHECK(sample.lane < lanes && sample.size != 0 && sample.duration != 0);
    WAM_FUZZ_CHECK(sample.offset < reader.size() && sample.size <= reader.size() - sample.offset);
    WAM_FUZZ_CHECK(sample.decodeTime >= 0 && sample.decodeTime > last[sample.lane]);
    WAM_FUZZ_CHECK(walk.contiguousAfter(1024) <= 1024 + std::uint64_t{UINT32_MAX});
    last[sample.lane] = sample.decodeTime;
    read.samples.push_back(sample);
    if (sample.opensFragment) read.starts.push_back(walk.fragment(sample));
  }
  if (lanes != 1 || read.status != fmp4::Status::End || read.samples.empty()) return read;
  for (std::size_t i = 0; i < 8; ++i) {
    const auto& chosen = read.samples[i * (read.samples.size() - 1) / 7];
    const std::int64_t time = chosen.decodeTime + static_cast<std::int64_t>(i % 3) - 1;
    const std::int64_t delay = static_cast<std::int64_t>(i % 2) * 5;
    std::size_t want = 0;
    for (std::size_t k = 0; k < read.samples.size(); ++k) {
      const auto& candidate = read.samples[k];
      // What shows before it decodes breaks the caller's promise to seek().
      if (candidate.compositionOffset + delay < 0) return read;
      if (candidate.key && candidate.decodeTime + candidate.compositionOffset + delay <= time) want = k;
    }
    WAM_FUZZ_CHECK(walk.seek(read.starts, time, delay, {}) == fmp4::Status::Ok);
    WAM_FUZZ_CHECK(walk.next(sample, {}) == fmp4::Status::Ok && sample.offset == read.samples[want].offset &&
                   sample.decodeTime == read.samples[want].decodeTime);
  }
  return read;
}

}  // namespace

WAM_FUZZ_TARGET(fragmented_mp4) {
  const auto be32 = [&](std::size_t at) {
    return std::uint32_t{data[at]} << 24 | std::uint32_t{data[at + 1]} << 16 |
           std::uint32_t{data[at + 2]} << 8 | data[at + 3];
  };
  ByteRange moov;
  for (std::size_t at = 0; at + 8 <= size;) {
    const std::size_t length = be32(at);
    if (length < 8 || length > size - at) break;
    if (std::memcmp(data + at + 4, "moov", 4) == 0) {
      moov = {at, length};
      break;
    }
    at += length;
  }
  if (moov.size == 0) return 0;
  wam::fuzz::MemoryReader reader({data, size});
  for (const auto& [from, lanes] : {std::pair<std::size_t, std::size_t>{0, 2}, {0, 1}, {1, 1}}) {
    const Read large = walk(reader, moov, 65536, from, lanes);
    const Read narrow = walk(reader, moov, 300, from, lanes);
    WAM_FUZZ_CHECK(large.status == narrow.status && large.samples.size() == narrow.samples.size());
    WAM_FUZZ_CHECK(std::equal(large.samples.begin(), large.samples.end(), narrow.samples.begin(),
                              [](const fmp4::Sample& a, const fmp4::Sample& b) {
                                return a.offset == b.offset && a.decodeTime == b.decodeTime && a.key == b.key;
                              }));
  }
  return 0;
}
