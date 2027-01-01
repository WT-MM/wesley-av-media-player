// judge <scratch file> <pairs> <name>=<implementation>...
//
// What bench.cpp leaves out: films of 2 to 80 Mbit/s, and reads that go to the
// disk. Every implementation walks the same film in turn, in an order that
// rotates, so that a busy machine disturbs all of them alike. Printed are the
// medians, and the quartiles of each run divided by the first
// implementation's run of the same turn.
#include "film.hpp"

#include <fcntl.h>
#include <libproc.h>
#include <pthread/qos.h>
#include <sys/mman.h>
#include <unistd.h>

#include <chrono>

extern "C" int thread_selfcounts(int kind, void* buffer, std::size_t size);

namespace {

using namespace mkw;

constexpr std::uint64_t kScratch{160ULL << 20U};
constexpr std::uint64_t kSlack{1U << 20U};
constexpr std::size_t kPayloadRead{65536};  // as the app's cursor copies a frame

[[noreturn]] void giveUp(const char* what) {
  std::fprintf(stderr, "judge: %s\n", what);
  std::exit(1);
}

// 160 MB that stand for any part of the film: reads cost what they cost in a
// file of its size, as long as one part is not read twice where it should not be.
class Disk {
 public:
  explicit Disk(const char* path) : file_(::open(path, O_RDWR | O_CREAT | O_TRUNC, 0600)) {
    if (file_ < 0) giveUp("no scratch file");
    ::unlink(path);
    std::vector<std::byte> block(1U << 20U);
    Random random(3);
    for (std::uint64_t at = 0; at < kScratch; at += block.size()) {
      for (std::size_t i = 0; i < block.size(); i += 8) {
        const std::uint64_t word = random.below(UINT64_MAX);
        std::memcpy(block.data() + i, &word, sizeof word);
      }
      if (::write(file_, block.data(), block.size()) != static_cast<ssize_t>(block.size())) giveUp("scratch file");
    }
    ::fsync(file_);
    map_ = ::mmap(nullptr, kScratch, PROT_READ, MAP_SHARED, file_, 0);
    if (map_ == MAP_FAILED) giveUp("mmap");
  }
  void read(std::uint64_t offset, std::byte* into, std::size_t size) const {
    const std::uint64_t at = std::min(offset % kScratch, kScratch - size);
    if (::pread(file_, into, size, static_cast<off_t>(at)) != static_cast<ssize_t>(size)) giveUp("pread");
  }
  // Out of the page cache. False if the system kept some of it.
  [[nodiscard]] bool forget() const {
    return ::msync(map_, kScratch, MS_INVALIDATE) == 0 && resident() < 64;
  }
  void remember() const {
    std::vector<std::byte> block(1U << 20U);
    for (std::uint64_t at = 0; at < kScratch; at += block.size()) read(at, block.data(), block.size());
  }

 private:
  [[nodiscard]] std::size_t resident() const {
    const std::size_t page = static_cast<std::size_t>(::getpagesize());
    std::vector<char> pages(kScratch / page);
    if (::mincore(map_, kScratch, pages.data()) != 0) giveUp("mincore");
    return static_cast<std::size_t>(std::count_if(pages.begin(), pages.end(), [](char bits) { return (bits & MINCORE_INCORE) != 0; }));
  }
  int file_;
  void* map_;
};

struct Lane {
  Film& film;
  const Disk& disk;
  std::uint64_t reads{0};
  std::uint64_t bytes{0};

  static std::int64_t read(void* self, std::uint64_t offset, std::uint8_t* into, std::size_t size) {
    auto& lane = *static_cast<Lane*>(self);
    auto* const bytes = reinterpret_cast<std::byte*>(into);
    lane.disk.read(offset, bytes, size);
    lane.film.headers(offset, {bytes, size});
    ++lane.reads;
    lane.bytes += size;
    return static_cast<std::int64_t>(size);
  }
  static std::int32_t cancelled(void*) { return 0; }
};

WalkMemory memory;
std::vector<std::byte> payload(kPayloadRead);

struct Walk {
  Walk(const Api& api, Lane& lane, std::uint64_t track) : api_(api) {
    const auto tracks = Film::tracks(track);
    std::memset(memory.state.data(), 0, api.stateSize());
    if (api.init(memory.state.data(), &kAppLimits, tracks.data(), tracks.size(), &Lane::read, &Lane::cancelled,
                 &lane, lane.film.size()) != MKW_OK) giveUp("init");
  }
  void enter(std::uint32_t scope, wam::media::ByteRange range) {
    static_cast<void>(api_.enter(memory.state.data(), scope, range.offset, range.size));
  }
  bool next() {
    const int status = api_.next(memory.state.data(), &event, memory.frames.data(), memory.frames.size());
    if (status != MKW_OK && status != MKW_END) giveUp("a walk failed");
    return status == MKW_OK;
  }
  mkw_event event{};

 private:
  const Api& api_;
};

struct Sample {
  double value[6]{};  // Minstr, Mcycles, reads, KiB asked, KiB from the disk, ms
};
constexpr const char* kColumns[]{"Minstr", "Mcycles", "reads", "KiB read", "KiB disk", "ms"};

std::uint64_t diskBytes() {
  rusage_info_v4 usage{};
  ::proc_pid_rusage(::getpid(), RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&usage));
  return usage.ri_diskio_bytesread;
}

// Adds what `body` spends to `sample`.
template <typename Body>
void spend(Sample& sample, Lane& lane, const Body& body) {
  std::uint64_t before[2]{};
  std::uint64_t after[2]{};
  const std::uint64_t reads = lane.reads;
  const std::uint64_t bytes = lane.bytes;
  const std::uint64_t disk = diskBytes();
  const auto start = std::chrono::steady_clock::now();
  thread_selfcounts(1, before, sizeof before);
  body();
  thread_selfcounts(1, after, sizeof after);
  const std::chrono::duration<double, std::milli> time = std::chrono::steady_clock::now() - start;
  sample.value[0] += static_cast<double>(after[0] - before[0]) / 1e6;
  sample.value[1] += static_cast<double>(after[1] - before[1]) / 1e6;
  sample.value[2] += static_cast<double>(lane.reads - reads);
  sample.value[3] += static_cast<double>(lane.bytes - bytes) / 1024;
  sample.value[4] += static_cast<double>(diskBytes() - disk) / 1024;
  sample.value[5] += time.count();
}

using Scenario = void (*)(const Api&, Lane&, Sample&);

// Both lanes, headers only, everything in the page cache.
void playback(const Api& api, Lane& lane, Sample& sample) {
  spend(sample, lane, [&] {
    for (const std::uint64_t track : {1U, 2U}) {
      Walk walk(api, lane, track);
      for (const auto& cluster : lane.film.clusters) {
        walk.enter(MKW_CLUSTER_DATA, cluster);
        while (walk.next()) {}
      }
    }
  });
}

// Calls `part` for runs of Clusters that fit the scratch file, each of them
// out of the page cache.
template <typename Part>
void coldParts(Lane& lane, const Part& part) {
  const auto& clusters = lane.film.clusters;
  for (std::size_t first = 0; first < clusters.size();) {
    std::size_t last = first;
    while (last + 1 < clusters.size() &&
           clusters[last + 1].offset + clusters[last + 1].size - clusters[first].offset < kScratch - kSlack) ++last;
    if (!lane.disk.forget()) giveUp("the scratch file stays in the page cache");
    part(first, last);
    first = last + 1;
  }
}

// One pass over the Segment for the text track: what a subtitle load does.
void coldScan(const Api& api, Lane& lane, Sample& sample) {
  coldParts(lane, [&](std::size_t first, std::size_t last) {
    const auto& clusters = lane.film.clusters;
    const std::uint64_t from = clusters[first].offset - 12;
    spend(sample, lane, [&] {
      Walk walk(api, lane, 3);
      walk.enter(MKW_SEGMENT_DATA, {from, clusters[last].offset + clusters[last].size - from});
      while (walk.next()) {}
    });
  });
}

// The video lane with its frames, read as the app's cursor reads them. Twenty
// seconds are enough: the frames cost the same for everyone.
void coldPlayback(const Api& api, Lane& lane, Sample& sample) {
  const auto& clusters = lane.film.clusters;
  constexpr std::size_t kClusters{4};
  for (std::size_t part = 0; part < 5; ++part) {
    if (!lane.disk.forget()) giveUp("the scratch file stays in the page cache");
    spend(sample, lane, [&] {
      Walk walk(api, lane, 1);
      for (std::size_t i = part * kClusters; i < (part + 1) * kClusters; ++i) {
        walk.enter(MKW_CLUSTER_DATA, clusters[i]);
        while (walk.next()) {
          const mkw_frame frame = memory.frames[0];
          for (std::uint64_t at = 0; at < frame.size; at += kPayloadRead) {
            lane.disk.read(frame.offset + at, payload.data(), std::min<std::uint64_t>(kPayloadRead, frame.size - at));
          }
        }
      }
    });
  }
}

// 20 seeks as in bench.cpp, each of them to a place nobody has read.
void coldSeeks(const Api& api, Lane& lane, Sample& sample) {
  const auto& clusters = lane.film.clusters;
  constexpr std::size_t kSeeks{20};
  for (std::size_t seek = 1; seek <= kSeeks; ++seek) {
    const std::size_t at = seek * clusters.size() / (kSeeks + 1);
    const auto into = static_cast<std::int32_t>(seek * 237 % Film::kClusterMilliseconds);
    if (!lane.disk.forget()) giveUp("the scratch file stays in the page cache");
    spend(sample, lane, [&] {
      Walk video(api, lane, 1);
      video.enter(MKW_CLUSTER_DATA, clusters[at]);
      static_cast<void>(video.next());
      Walk audio(api, lane, 2);
      audio.enter(MKW_CLUSTER_DATA, clusters[at - 1]);
      while (audio.next()) {}
      audio.enter(MKW_CLUSTER_DATA, clusters[at]);
      while (audio.next() && audio.event.relative_time + 22 < into) {}
    });
  }
}

double at(std::vector<double> values, double part) {
  std::sort(values.begin(), values.end());
  return values[static_cast<std::size_t>(part * static_cast<double>(values.size() - 1) + 0.5)];
}

struct Named {
  explicit Named(const std::string& argument)
      : name(argument.substr(0, argument.find('='))), api(argument.substr(argument.find('=') + 1)) {}
  std::string name;
  Api api;
};

void compare(const std::string& title, Film& film, const Disk& disk, Scenario scenario, std::size_t pairs,
             const std::vector<std::unique_ptr<Named>>& all) {
  std::vector<std::vector<Sample>> samples(all.size(), std::vector<Sample>(pairs));
  for (std::size_t turn = 0; turn < pairs; ++turn) {
    for (std::size_t i = 0; i < all.size(); ++i) {
      const std::size_t who = (i + turn) % all.size();
      Lane lane{film, disk};
      scenario(all[who]->api, lane, samples[who][turn]);
    }
  }
  std::vector<std::vector<std::string>> table{{title}};
  for (const char* column : kColumns) table[0].push_back(column);
  for (const char* column : {"instr/first", "cycles/first", "ms/first"}) table[0].push_back(column);
  for (std::size_t who = 0; who < all.size(); ++who) {
    std::vector<std::string> row{"  " + all[who]->name};
    const auto column = [&](std::size_t index, bool ratio) {
      std::vector<double> values;
      for (std::size_t turn = 0; turn < pairs; ++turn) {
        values.push_back(samples[who][turn].value[index] / (ratio ? samples[0][turn].value[index] : 1.0));
      }
      return values;
    };
    for (std::size_t i = 0; i < 6; ++i) row.push_back(trial::grouped(static_cast<std::uint64_t>(at(column(i, false), 0.5) + 0.5)));
    for (const std::size_t i : {0U, 1U, 5U}) {
      const auto ratios = column(i, true);
      char text[64];
      std::snprintf(text, sizeof text, "%.2f [%.2f %.2f]", at(ratios, 0.5), at(ratios, 0.25), at(ratios, 0.75));
      row.push_back(text);
    }
    table.push_back(row);
  }
  trial::printTable(table);
  std::fflush(stdout);
}

}  // namespace

int main(int count, char** arguments) {
  if (count < 4) {
    std::fprintf(stderr, "judge <scratch file> <pairs> <name>=<implementation>...\n");
    return 2;
  }
  ::pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
  const Disk disk(arguments[1]);
  const auto pairs = static_cast<std::size_t>(std::atoi(arguments[2]));
  std::vector<std::unique_ptr<Named>> all;
  for (int i = 3; i < count; ++i) all.push_back(std::make_unique<Named>(arguments[i]));
  const char* const only = std::getenv("JUDGE_ONLY");
  for (const std::uint32_t scale : {1U, 4U, 12U, 38U}) {
    Film film(FilmKind::Plain, 1800, scale);
    const double megabits = static_cast<double>(film.size()) * 8 / 1800 / 1e6;
    char rate[32];
    std::snprintf(rate, sizeof rate, "%.0f Mbit/s", megabits);
    const std::pair<const char*, Scenario> scenarios[]{{"warm walk", playback},
                                                       {"cold playback", coldPlayback},
                                                       {"cold seeks", coldSeeks},
                                                       {"cold scan", coldScan}};
    for (const auto& [name, scenario] : scenarios) {
      if (only != nullptr && std::strstr(only, name) == nullptr) continue;
      if (scenario == playback) disk.remember();
      const std::size_t turns = scenario == coldScan ? std::max<std::size_t>(3, pairs / 3) : pairs;
      compare(std::string(rate) + ", " + name, film, disk, scenario, turns, all);
    }
  }
  return 0;
}
