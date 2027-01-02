// MP4 subtitle table defects the fuzz campaign found, replayed from its
// minimized inputs (tests/fixtures/mp4-subtitles).
//
// operator new is replaced so an allocation of more than 1 GiB aborts: macOS
// overcommits, so a 32 GB reserve "succeeds" and would otherwise pass here.
#include "media/mp4_subtitles.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <new>

#include "support/expect.hpp"

void* operator new(std::size_t bytes) {
  if (bytes > (std::size_t{1} << 30)) {
    std::fprintf(stderr, "FAIL: allocation of %zu bytes\n", bytes);
    std::abort();
  }
  if (void* p = std::malloc(bytes == 0 ? 1 : bytes)) return p;
  throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

int main(int argc, char** argv) {
  using namespace wam::media::mp4;
  require(argc == 2, "usage: wam_mp4_subtitle_findings_test <fixture directory>");
  const std::filesystem::path fixtures = argv[1];

  // An stts delta of 2.7e9 ticks at a 1 MHz timescale: ticks * 1e9 passed 2^64
  // and wrapped into a cue ending before it started.
  std::size_t cues = 0;
  const auto wrap = fixtures / "finding-cue-time-wrap.mp4";
  for (const auto& track : inspectMp4SubtitleTracks(wrap).tracks) {
    for (const auto& cue : loadMp4SubtitleTrack(wrap, track.trackId).cues) {
      ++cues;
      expect(cue.startNanoseconds >= 0 && cue.endNanoseconds > cue.startNanoseconds,
             "every cue has a positive extent");
    }
  }
  expect(cues > 0, "the cue-time input still yields cues");

  // An stco entry count of 0xFFFFFFFF was reserved as stated (32 GB) before
  // the box bounded it. The load must finish without that allocation.
  const auto reserve = fixtures / "finding-stco-reserve.mp4";
  const auto inventory = inspectMp4SubtitleTracks(reserve);
  expect(!inventory.tracks.empty(), "the chunk-count input still has a track");
  for (const auto& track : inventory.tracks)
    static_cast<void>(loadMp4SubtitleTrack(reserve, track.trackId));

  return failures == 0 ? 0 : 1;
}
