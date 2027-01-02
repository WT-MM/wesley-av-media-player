// WAM's own container, subtitle and state code without the app around it, so
// its cost can be counted on a busy machine and with no window.
//   wam_core open <file> [seconds...]   open to first video sample, then exact seeks
//   wam_core demux <file>               every sample to the end
//   wam_core mkv-sub <file> <track>     one embedded text track, in the steps the app takes
//   wam_core mkv-pgs <file> <track>     one embedded bitmap track the same way, then every picture once
//   wam_core text <file>                a sidecar subtitle file
//   wam_core siblings <file>            the folder listing behind the play queue
//   wam_core state <file> <entries>     save and load a history
//   wam_core export <file> <out> <format 0-4> [ffmpeg]   WAM's whole export, its checks included
#include "media/matroska_subtitles.hpp"
#include <algorithm>
#include <vector>
#include "platform/macos/routed_media_source.hpp"
#include "jobs.hpp"
#include "play_queue.hpp"
#include "state_store.hpp"
#include <sys/resource.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <libproc.h>
#include <string>
#include <unistd.h>

using namespace wam;
using namespace wam::media;

static rusage_info_v6 last;
static std::uint64_t lastNs;
static void lap(const char* name, long long value = 0, bool goOn = false) {  // goOn: the step is not over
  rusage_info_v6 now{};
  const auto ns = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
  proc_pid_rusage(getpid(), RUSAGE_INFO_V6, reinterpret_cast<rusage_info_t*>(&now));
  if (name)
    std::printf("{\"record\":\"event\",\"event\":\"%s\",\"monotonic_ns\":%llu,\"value\":%lld,\"ms\":%.3f,\"minstr\":%.3f,\"footprint_mb\":%.2f}\n",
                name, ns, value, double(ns - lastNs) / 1e6, double(now.ri_instructions - last.ri_instructions) / 1e6, double(now.ri_phys_footprint) / 1048576);
  std::fflush(stdout);
  if (goOn) return;
  proc_pid_rusage(getpid(), RUSAGE_INFO_V6, reinterpret_cast<rusage_info_t*>(&last));
  lastNs = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
}
static long long firstPicture(MediaSource& source, MediaGeneration generation) {
  for (long long n = 1;; ++n) {
    auto read = source.readNext(generation);
    const auto* sample = std::get_if<MediaSample>(&read);
    if (sample == nullptr) return -1;
    if (sample->kind != MediaSampleKind::EncodedAudio) return n;
  }
}
// Captions as SubtitleSources::readMatroska has them: steps of 50 ms and twice
// as long each time, with what is there taken after every one.
template <typename Take, typename Count>
static auto readInSteps(matroska::SubtitleTrackReader& reader, Take take, Count count) {
  decltype(take(reader)) load{};
  bool more = true, any = false;
  for (auto budget = std::chrono::milliseconds(50); more; budget *= 2) {
    more = reader.readMore(budget);
    auto next = take(reader);
    if (!next.ok) return next;
    if (!next.unchanged) load = std::move(next);
    if (!any && count(load) > 0) lap("first_captions", count(load), true);
    any = any || count(load) > 0;
  }
  return load;
}
// A bitmap track holds its pictures (January 2027), or the places of its Blocks.
template <typename Load>
static long long blocksOf(const Load& load) {
  if constexpr (requires { load.track; }) return load.track ? (long long)load.track->size() : 0;
  else return (long long)load.content.cues.size();
}
template <typename Load>
static long long showEach(const Load& load) {
  long long shown = 0;
  if constexpr (requires { load.track; }) {
    for (std::size_t i = 0; load.track && i < load.track->size(); ++i) {
      const auto picture = load.track->picture(i);
      shown += picture && !picture->parts.empty() && picture->parts[0].image.consistent();
    }
  } else {
    for (const auto& cue : load.content.cues) shown += cue.image.consistent();
  }
  return shown;
}
int main(int argc, char** argv) {
  if (argc < 3) return 2;
  const std::string mode = argv[1], path = argv[2];
  if (std::getenv("GAP_WAIT")) sleep(1);  // time to attach `sample`
  lap(nullptr);
  if (mode == "open" || mode == "demux") {
    auto source = macos::createRoutedMediaSource();
    MediaSourceOpenOptions options;
    source->armOperation(1);
    const auto opened = source->openLocalFile(path, options, 1);
    lap(opened.status == MediaSourceOpenStatus::Ready ? "opened" : opened.error.c_str(), opened.preparedContext ? int(opened.preparedContext->backendKind()) : -1);
    if (opened.status != MediaSourceOpenStatus::Ready) return 1;
    if (mode == "demux") {
      long long n = 0, pictures = 0;
      bool ended = false;
      for (;; ++n) {
        auto read = source->readNext(1);
        if (std::holds_alternative<MediaEndOfStream>(read)) continue;
        const auto* sample = std::get_if<MediaSample>(&read);
        ended = std::holds_alternative<MediaSourceExhausted>(read);
        if (sample == nullptr) break;
        pictures += sample->kind != MediaSampleKind::EncodedAudio;
      }
      lap(ended ? "demuxed" : "demux_failed", n);
      lap("demuxed_pictures", pictures);
      return 0;
    }
    lap("first_sample", firstPicture(*source, 1));
    {  // again in a warm process: what the file costs, without the frameworks' first use
      auto second = macos::createRoutedMediaSource();
      second->armOperation(1);
      (void)second->openLocalFile(path, options, 1);
      lap("reopened", firstPicture(*second, 1));
    }
    for (int i = 3; i < argc; ++i) {
      const MediaGeneration generation = MediaGeneration(i);
      source->armOperation(generation);
      const auto seek = source->seek({generation, MediaTime{std::int64_t(std::atof(argv[i]) * 90000), 90000}, MediaSeekMode::Accurate});
      lap(seek.accepted ? "seek" : "seek_refused", firstPicture(*source, generation));
    }
  } else if (mode == "mkv-sub") {
    matroska::SubtitleTrackReader reader(path, std::strtoull(argv[3], nullptr, 10), subtitles::TextCodec::SubRip);
    const auto load = readInSteps(reader, [](auto& r) { return r.text(); }, [](const auto& l) { return (long long)l.cues.size(); });
    lap(load.ok ? "cues" : load.error.c_str(), (long long)load.cues.size());
  } else if (mode == "mkv-pgs") {
    matroska::SubtitleTrackReader reader(path, std::strtoull(argv[3], nullptr, 10), subtitles::TextCodec::Unknown);
    const auto load = readInSteps(reader, [](auto& r) { return r.bitmaps(subtitles::BitmapCodec::HdmvPgs); }, [](const auto& l) { return blocksOf(l); });
    lap(load.ok ? "pictures" : load.error.c_str(), blocksOf(load));
    lap("shown", showEach(load));
  } else if (mode == "text") {
    std::ifstream in(path, std::ios::binary);
    const std::string bytes{std::istreambuf_iterator<char>(in), {}};
    lap("read", (long long)bytes.size());
    lap("cues", (long long)subtitles::parseSubtitleFile(bytes, std::filesystem::path(path).extension().string()).cues.size());
  } else if (mode == "siblings") {
    lap("siblings", (long long)siblingMediaFiles(path).size());
  } else if (mode == "export") {
    EditOptions edit;
    edit.input = path;
    edit.output = argv[3];
    edit.format = ExportFormat(std::atoi(argv[4]));
    BackgroundJob job;
    job.startExport("gap", argc > 5 ? argv[5] : "/opt/homebrew/bin/ffmpeg", edit);
    job.wait();
    rusage children{}, self{};
    getrusage(RUSAGE_CHILDREN, &children);
    getrusage(RUSAGE_SELF, &self);
    std::error_code missing;
    lap(job.exitCode() == 0 ? "exported" : job.message().c_str(), (long long)std::filesystem::file_size(argv[3], missing));
    std::printf("{\"cpu_s\":%.2f,\"peak_mb\":%ld}\n", double(children.ru_utime.tv_sec + children.ru_stime.tv_sec + self.ru_utime.tv_sec + self.ru_stime.tv_sec) +
                double(children.ru_utime.tv_usec + children.ru_stime.tv_usec + self.ru_utime.tv_usec + self.ru_stime.tv_usec) / 1e6,
                std::max(children.ru_maxrss, self.ru_maxrss) >> 20);
  } else if (mode == "state") {
    StateStore store{std::filesystem::path(path)};
    const int entries = std::atoi(argv[3]);
    for (int i = 0; i < entries; ++i) store.remember("/Users/someone/Movies/A folder/Episode number " + std::to_string(i) + ".mkv", 100.0 + i);
    lap("filled", entries);
    store.save();
    lap("saved", (long long)std::filesystem::file_size(path));
    StateStore again{std::filesystem::path(path)};
    lap(again.load() ? "loaded" : "load_failed");
  }
}
