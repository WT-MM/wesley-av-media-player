// bench <oracle> <noop> <scratch file> <name>=<implementation>...
//
// One table: what each implementation spends on the same walks, beside the
// floor and beside the app's own functions. Instructions first, because the
// machine is shared; cycles and time are the best of a few runs.
#include "film.hpp"

#include "media/matroska_demuxer.hpp"
#include "media/matroska_subtitles.hpp"

#include <fcntl.h>
#include <unistd.h>

namespace {

using namespace mkw;
using trial::Cost;
using trial::Reader;

constexpr int kRepeats{3};
constexpr std::uint64_t kScratchBytes{32ULL << 20U};
// Floors with 4 KiB and 64 KiB pages cost the same cycles or more.
constexpr std::uint64_t kPage{16384};

using Body = std::function<void(Reader&)>;

[[noreturn]] void giveUp(const std::string& what) {
  std::fprintf(stderr, "bench: %s\n", what.c_str());
  std::exit(1);
}

// ---- the walks ------------------------------------------------------------

WalkMemory memory[2];

std::uint64_t drain(Walker& walker) {
  std::uint64_t events = 0;
  int status = MKW_OK;
  while ((status = walker.next()) == MKW_OK) ++events;
  if (status != MKW_END) giveUp("a walk did not reach its end");
  return events;
}

// Both lanes, every Cluster, as the app's video and audio cursors do.
void playback(const Api& api, Film& film, Reader& reader) {
  for (const std::uint64_t track : {1U, 2U}) {
    const auto tracks = Film::tracks(track);
    Walker walker(api, reader, film.size(), tracks, kAppLimits, memory[0]);
    std::uint64_t events = 0;
    for (const auto& cluster : film.clusters) {
      static_cast<void>(walker.enter(MKW_CLUSTER_DATA, cluster.offset, cluster.size));
      events += drain(walker);
    }
    if (events != (track == 1 ? film.videoBlocks : film.audioBlocks)) giveUp("playback missed Blocks");
  }
}

// 200 seeks: prove the keyframe, then find the audio Block of the target
// from one Cluster back, as MatroskaPreparedAsset::planGeneration does.
constexpr std::uint64_t kSeeks{200};
std::uint64_t seekTarget(const Film& film, std::uint64_t seek) {
  return seek * film.clusters.size() * Film::kClusterMilliseconds / (kSeeks + 1U);
}
void seeks(const Api& api, Film& film, Reader& reader) {
  const auto one = Film::tracks(1);
  const auto two = Film::tracks(2);
  for (std::uint64_t seek = 1; seek <= kSeeks; ++seek) {
    const std::uint64_t target = seekTarget(film, seek);
    const auto& cluster = film.clusters[target / Film::kClusterMilliseconds];
    const auto& before = film.clusters[target / Film::kClusterMilliseconds - 1];
    Walker video(api, reader, film.size(), one, kAppLimits, memory[0]);
    static_cast<void>(video.enter(MKW_CLUSTER_DATA, cluster.offset, cluster.size));
    if (video.next() != MKW_OK || (video.event.flags & MKW_KEY) == 0) giveUp("no keyframe");
    Walker audio(api, reader, film.size(), two, kAppLimits, memory[1]);
    static_cast<void>(audio.enter(MKW_CLUSTER_DATA, before.offset, before.size));
    static_cast<void>(drain(audio));
    static_cast<void>(audio.enter(MKW_CLUSTER_DATA, cluster.offset, cluster.size));
    const auto into = static_cast<std::int32_t>(target % Film::kClusterMilliseconds);
    while (audio.next() == MKW_OK && audio.event.relative_time + 22 < into) {}
  }
}

void subtitles(const Api& api, Film& film, Reader& reader) {
  const auto tracks = Film::tracks(3);
  Walker walker(api, reader, film.size(), tracks, kAppLimits, memory[0]);
  static_cast<void>(walker.enter(MKW_SEGMENT_DATA, film.segment.offset, film.segment.size));
  if (drain(walker) != film.cues + film.clusters.size()) giveUp("the subtitle load missed cues");
}

// The app's own functions read the same film through the same counter.
class FilmReader final : public wam::media::SeekableByteReader {
 public:
  explicit FilmReader(Film& film) : film_(film) {}
  std::uint64_t size() const noexcept override { return film_.size(); }
  bool readAt(std::uint64_t offset, std::span<std::byte> destination) noexcept override {
    return reader->read(offset, destination.data(), destination.size()) ==
           static_cast<std::int64_t>(destination.size());
  }
  Reader* reader{nullptr};

 private:
  Film& film_;
};

// ---- rows -----------------------------------------------------------------

std::vector<std::vector<std::string>> table;

struct Scenario {
  const char* name;
  Film* film;
  void (*walk)(const Api&, Film&, Reader&);
};

Cost measured(Film& film, const Body& body, int descriptor, Reader* totals) {
  return trial::measure(descriptor >= 0 ? 2 : kRepeats, [&] {
    Reader reader(film);
    reader.descriptor = descriptor;
    reader.descriptorBytes = kScratchBytes;
    body(reader);
    if (!reader.broken.empty()) giveUp(reader.broken);
    if (totals != nullptr) {
      totals->reads = reader.reads;
      totals->bytes = reader.bytes;
    }
  });
}

Body replay(const std::vector<Reader::Request>& trace) {
  return [&trace](Reader& reader) {
    static std::byte into[MKW_MAX_READ];
    for (const auto& request : trace) {
      static_cast<void>(reader.read(request.offset, into, static_cast<std::size_t>(request.size)));
    }
  };
}

std::uint64_t less(std::uint64_t value, std::uint64_t part) { return value > part ? value - part : 0; }

// The budgets of CONTRACT.md. Today's code is measured, not judged.
struct Spent {
  std::uint64_t reads;
  std::uint64_t bytes;
  std::uint64_t allocations;
  std::uint64_t state;
  std::uint64_t stack;
  std::string copies;
};
int overBudget{0};
void judge(const std::string& who, const char* where, const Spent& spent, const Spent& floor) {
  const auto hold = [&](const char* what, std::uint64_t value, std::uint64_t most) {
    if (value <= most) return;
    ++overBudget;
    std::printf("over budget: %s, %s: %s %s, at most %s\n", who.c_str(), where, what,
                trial::grouped(value).c_str(), trial::grouped(most).c_str());
  };
  hold("allocations", spent.allocations, 0);
  hold("reads", spent.reads, 2U * floor.reads);
  hold("bytes read", spent.bytes, 4U * floor.bytes);
  hold("state bytes", spent.state, 32U << 10U);
  hold("stack bytes", spent.stack, 8U << 10U);
  hold("large copies", spent.copies == "0" || spent.copies == "not counted" ? 0 : 1, 0);
}

// "own" is the implementation without the reader, which is measured by
// replaying its reads; "+kernel" gives every read a real pread of its length.
Spent row(const std::string& name, Film& film, const Body& body, int scratch,
          std::uint64_t stateBytes, const std::string& copies) {
  Reader totals(film);
  std::vector<Reader::Request> trace;
  {
    Reader reader(film);
    reader.trace = &trace;
    body(reader);
  }
  const Cost whole = measured(film, body, -1, &totals);
  const Cost reading = measured(film, replay(trace), -1, nullptr);
  const Cost kernel = measured(film, body, scratch, nullptr);
  const auto text = [](std::uint64_t value) { return trial::grouped(value); };
  const bool floor = stateBytes == 0 && copies.empty();
  table.push_back({"  " + name, text(totals.reads), text(totals.bytes >> 10U),
                   floor ? "0" : text(less(whole.instructions, reading.instructions) / 1000U),
                   floor ? "0" : text(less(whole.cycles, reading.cycles) / 1000U),
                   text(kernel.instructions / 1'000'000U), text(kernel.cycles / 1'000'000U),
                   text(kernel.nanoseconds / 1'000'000U), text(whole.allocations), text(whole.heapPeak),
                   stateBytes == 0 ? "-" : text(stateBytes),
                   floor ? "-" : text(less(whole.stackPeak, reading.stackPeak)),
                   copies.empty() ? "-" : copies});
  return {totals.reads, totals.bytes, whole.allocations, stateBytes,
          less(whole.stackPeak, reading.stackPeak), copies};
}

// The oracle reads no byte it does not need: what it read, with the reads
// that fall into one page made one.
std::vector<Reader::Request> unavoidable(const Api& oracle, const Scenario& scenario) {
  std::vector<Reader::Request> exact;
  Reader reader(*scenario.film);
  reader.trace = &exact;
  scenario.walk(oracle, *scenario.film, reader);
  std::vector<Reader::Request> merged;
  for (const auto& request : exact) {
    if (!merged.empty()) {
      auto& last = merged.back();
      if (request.offset >= last.offset && request.offset / kPage == last.offset / kPage) {
        last.size = std::max(last.size, request.offset + request.size - last.offset);
        continue;
      }
    }
    merged.push_back(request);
  }
  return merged;
}

std::string largeCopies(const std::string& path, const Scenario& scenario) {
  const std::string counting = path.substr(0, path.rfind('.')) + ".counting.dylib";
  if (!std::filesystem::exists(counting)) return "not counted";
  const Api api(counting);
  Reader reader(*scenario.film);
  const std::uint64_t before = *api.copies;
  scenario.walk(api, *scenario.film, reader);
  return trial::grouped(*api.copies - before);
}

int scratchFile(const char* path) {
  const int file = ::open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
  if (file < 0) giveUp("no scratch file");
  ::unlink(path);
  std::vector<std::byte> page(kPage, std::byte{0x5A});
  for (std::uint64_t at = 0; at < kScratchBytes; at += kPage) {
    if (::write(file, page.data(), page.size()) != static_cast<ssize_t>(page.size())) giveUp("scratch file");
  }
  return file;
}

struct Named {
  explicit Named(const std::string& argument)
      : name(argument.substr(0, argument.find('='))),
        path(argument.substr(argument.find('=') + 1)), api(path) {}
  std::string name;
  std::string path;
  Api api;
};

// Walks too short to hide the cost of starting one.
void smallInputs(const std::vector<std::unique_ptr<Named>>& implementations) {
  table.push_back({"2,000 small inputs, no kernel"});
  std::vector<Case> small;
  for (std::uint64_t seed = 0; seed < 2000; ++seed) {
    trial::Stream ignored;
    small.push_back(generated(seed, ignored));
  }
  for (const auto& item : implementations) {
    std::uint64_t reads = 0;
    std::uint64_t bytes = 0;
    const Cost cost = trial::measure(kRepeats, [&] {
      reads = bytes = 0;
      for (const Case& input : small) {
        trial::MemorySource source(input.bytes);
        Reader reader(source);
        Walker walker(item->api, reader, source.size(), input.tracks, input.limits, memory[0]);
        static_cast<void>(walker.enter(input.scope, input.offset, input.size));
        static_cast<void>(drain(walker));
        reads += reader.reads;
        bytes += reader.bytes;
      }
    });
    table.push_back({"  " + item->name + " (with reader)", trial::grouped(reads), trial::grouped(bytes >> 10U),
                     trial::grouped(cost.instructions / 1000U), trial::grouped(cost.cycles / 1000U)});
  }
}

void seamCost(const Api& noop, Film& film) {
  constexpr std::uint64_t kCalls{1'000'000};
  std::uint64_t perCall[2]{};
  for (const std::uint32_t scope : {MKW_CLUSTER_DATA, MKW_SEGMENT_DATA}) {
    Reader reader(film);
    const auto tracks = Film::tracks(1);
    Walker walker(noop, reader, film.size(), tracks, kAppLimits, memory[0]);
    perCall[scope] = trial::measure(kRepeats, [&] {
      static_cast<void>(walker.enter(scope, 0, kCalls));
      static_cast<void>(drain(walker));
    }).instructions / kCalls;
  }
  const std::uint64_t perRead = trial::measure(kRepeats, [&] {
    Reader reader(film);
    std::byte byte{};
    for (std::uint64_t i = 0; i < kCalls; ++i) static_cast<void>(reader.read(0, &byte, 1));
  }).instructions / kCalls;
  std::printf("the seam, inside \"own\" of every implementation: %s instructions per event, %s per read\n",
              trial::grouped(perCall[0]).c_str(), trial::grouped(less(perCall[1], perCall[0] + perRead)).c_str());
}

}  // namespace

int main(int count, char** arguments) {
  if (count < 4) {
    std::fprintf(stderr, "bench <oracle> <noop> <scratch file> <name>=<implementation>...\n");
    return 2;
  }
  const Api oracle(arguments[1]);
  const Api noop(arguments[2]);
  const int scratch = scratchFile(arguments[3]);
  std::vector<std::unique_ptr<Named>> implementations;
  for (int i = 4; i < count; ++i) implementations.push_back(std::make_unique<Named>(arguments[i]));

  Film plain(FilmKind::Plain);
  Film laced(FilmKind::Laced);
  std::printf("film: 2 h, %s MiB, %s Clusters, %s video + %s audio Blocks + %s cues; laced film: %s audio Blocks of 8 frames\n",
              trial::grouped(plain.size() >> 20U).c_str(), trial::grouped(plain.clusters.size()).c_str(),
              trial::grouped(plain.videoBlocks).c_str(), trial::grouped(plain.audioBlocks).c_str(),
              trial::grouped(plain.cues).c_str(), trial::grouped(laced.audioBlocks).c_str());

  using namespace wam::media;
  auto appReader = std::make_shared<FilmReader>(plain);
  Reader opening(plain);
  appReader->reader = &opening;
  const auto prepared = matroska::prepareMatroska(appReader, "film.mkv", MediaSourceOpenOptions{});
  if (!prepared.asset) giveUp("the app refuses the film: " + prepared.message);
  const auto& asset = *prepared.asset;
  const auto planAt = [&](std::int64_t milliseconds) {
    const auto plan = asset.planGeneration({milliseconds, 1000}, MediaSeekMode::Accurate);
    if (!plan.plan) giveUp("the app refuses a seek: " + plan.message);
    return *plan.plan;
  };
  const Body appPlayback = [&](Reader& reader) {
    appReader->reader = &reader;
    const auto plan = planAt(0);
    for (const bool video : {true, false}) {
      const auto cursor = video ? asset.makeVideoCursor(plan) : asset.makeAudioCursor(plan);
      std::uint64_t samples = 0;
      for (;; ++samples) {
        const auto sample = cursor->readNext();
        if (std::holds_alternative<matroska::MatroskaCursorEnd>(sample)) break;
        if (const auto* failed = std::get_if<matroska::MatroskaCursorFailure>(&sample)) giveUp(failed->message);
      }
      if (samples != (video ? plain.videoBlocks : plain.audioBlocks)) giveUp("the app's cursor missed Blocks");
    }
  };
  const Body appSeeks = [&](Reader& reader) {
    appReader->reader = &reader;
    for (std::uint64_t seek = 1; seek <= kSeeks; ++seek) {
      static_cast<void>(planAt(static_cast<std::int64_t>(seekTarget(plain, seek))));
    }
  };
  const Body appSubtitles = [&](Reader& reader) {
    appReader->reader = &reader;
    const auto load = matroska::loadMatroskaSubtitleTrack(*appReader, 3, subtitles::TextCodec::SubRip);
    if (!load.ok || load.cues.size() != plain.cues) giveUp("the app's subtitle load missed cues");
  };

  const std::pair<Scenario, Body> scenarios[]{{{"playback, both lanes", &plain, playback}, appPlayback},
                                              {{"playback, laced audio", &laced, playback}, {}},
                                              {{"200 seeks", &plain, seeks}, appSeeks},
                                              {{"subtitle load", &plain, ::subtitles}, appSubtitles}};
  table.push_back({"", "reads", "KiB read", "own kinstr", "own kcycles", "Minstr+kernel", "Mcycles+kernel", "ms",
                   "allocs", "heap B", "state B", "stack B", "copies>=256B"});
  for (const auto& [scenario, app] : scenarios) {
    table.push_back({scenario.name});
    const auto needed = unavoidable(oracle, scenario);
    const Spent floor = row("floor", *scenario.film, replay(needed), scratch, 0, {});
    for (const auto& item : implementations) {
      const Spent spent = row(
          item->name, *scenario.film,
          [&, walk = scenario.walk, film = scenario.film](Reader& reader) { walk(item->api, *film, reader); },
          scratch, item->api.stateSize(), largeCopies(item->path, scenario));
      if (item->name != "today") judge(item->name, scenario.name, spent, floor);
    }
    if (app) static_cast<void>(row("the app's function", *scenario.film, app, scratch, 0, "not counted"));
  }
  smallInputs(implementations);
  trial::printTable(table);
  seamCost(noop, plain);
  return overBudget == 0 ? 0 : 1;
}
