// WAM's own container, subtitle and state code without the app around it, so
// its cost can be counted on a busy machine and with no window.
//   wam_core open <file> [seconds...]   open to first video sample, then exact seeks
//   wam_core demux <file>               every sample to the end
//   wam_core mkv-sub <file> <track>     one embedded text track
//   wam_core mkv-pgs <file> <track>     one embedded bitmap track
//   wam_core pgs-one <width> <height>   decode one picture when it is due: a caption and a full screen
//   wam_core text <file>                a sidecar subtitle file
//   wam_core siblings <file>            the folder listing behind the play queue
//   wam_core state <file> <entries>     save and load a history
//   wam_core export <file> <out> <format 0-4> [ffmpeg]   WAM's whole export, its checks included
#include "media/matroska_subtitles.hpp"
#include "media/subtitle_pgs.hpp"
#include <algorithm>
#include <vector>
#include "platform/macos/routed_media_source.hpp"
#include "jobs.hpp"
#include "play_queue.hpp"
#include "state_store.hpp"
#include <sys/resource.h>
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
static void lap(const char* name, long long value = 0) {
  rusage_info_v6 now{};
  const auto ns = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
  proc_pid_rusage(getpid(), RUSAGE_INFO_V6, reinterpret_cast<rusage_info_t*>(&now));
  if (name)
    std::printf("{\"record\":\"event\",\"event\":\"%s\",\"monotonic_ns\":%llu,\"value\":%lld,\"ms\":%.3f,\"minstr\":%.3f,\"footprint_mb\":%.2f}\n",
                name, ns, value, double(ns - lastNs) / 1e6, double(now.ri_instructions - last.ri_instructions) / 1e6, double(now.ri_phys_footprint) / 1048576);
  std::fflush(stdout);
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
      long long n = 0;
      for (;; ++n) {
        auto read = source->readNext(1);
        if (std::holds_alternative<MediaEndOfStream>(read)) continue;
        if (!std::holds_alternative<MediaSample>(read)) break;
      }
      lap("demuxed", n);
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
    const auto load = matroska::loadMatroskaSubtitleTrack(path, std::strtoull(argv[3], nullptr, 10), subtitles::TextCodec::SubRip);
    lap(load.ok ? "cues" : load.error.c_str(), (long long)load.cues.size());
  } else if (mode == "mkv-pgs") {
    const auto load = matroska::loadMatroskaBitmapSubtitleTrack(path, std::strtoull(argv[3], nullptr, 10), subtitles::BitmapCodec::HdmvPgs);
    lap(load.ok ? "pictures" : load.error.c_str(), (long long)load.content.cues.size());
  } else if (mode == "pgs-one") {
    const unsigned screenWidth = unsigned(std::atoi(argv[2])), screenHeight = unsigned(std::atoi(argv[3]));
    const struct { const char* name; unsigned width, height; } shapes[] = {
        {"caption", screenWidth * 42 / 100, screenHeight * 83 / 1000}, {"full_screen", screenWidth, screenHeight}};
    for (const auto& shape : shapes) {
      std::srand(1);
      std::vector<std::uint8_t> rle;  // runs like text: gaps of 3 to 40, strokes of 2 to 9
      for (unsigned y = 0; y < shape.height; ++y) {
        for (unsigned x = 0; x < shape.width;) {
          const unsigned gap = std::min(3u + unsigned(std::rand()) % 38u, shape.width - x);
          rle.insert(rle.end(), {0, std::uint8_t(gap)});
          x += gap;
          const unsigned ink = std::min(2u + unsigned(std::rand()) % 8u, shape.width - x);
          rle.insert(rle.end(), ink, std::uint8_t(1 + std::rand() % 3));
          x += ink;
        }
        rle.insert(rle.end(), {0, 0});
      }
      std::vector<double> decode, expand;
      subtitles::BitmapImage image;
      for (int i = 0; i < 101; ++i) {
        auto pixels = std::make_shared<std::vector<std::uint8_t>>();
        std::string error;
        const auto a = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        if (!subtitles::pgs::decodeRunLength(rle, shape.width, shape.height, pixels.get(), &error)) { std::puts(error.c_str()); return 1; }
        const auto b = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        image.width = shape.width; image.height = shape.height; image.indices = pixels;
        std::vector<std::uint32_t> bgra;
        subtitles::expandToBgra(image, &bgra);
        decode.push_back(double(b - a) / 1e6);
        expand.push_back(double(clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - b) / 1e6);
      }
      std::sort(decode.begin(), decode.end());
      std::sort(expand.begin(), expand.end());
      std::printf("{\"event\":\"%s\",\"width\":%u,\"height\":%u,\"compressed_kb\":%.1f,\"indices_kb\":%.1f,\"decode_ms_best\":%.3f,\"decode_ms_median\":%.3f,\"to_bgra_ms_median\":%.3f}\n",
                  shape.name, shape.width, shape.height, double(rle.size()) / 1024, double(shape.width) * shape.height / 1024, decode[0], decode[50], expand[50]);
    }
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
