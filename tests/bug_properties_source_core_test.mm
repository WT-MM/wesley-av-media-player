// Property tests for fixed bugs in the shared custom-container source core
// (src/platform/macos/native_custom_source_core.hpp). Ledger:
// docs/bug-properties.md.
//
// The core is one template instantiated twice; every property here runs the
// same operations against both instantiations, MatroskaMediaSource and
// MpegTsMediaSource, over files generated from the same Content (see
// bug_properties_source_core_files.hpp) and written to a private folder under
// the system temporary directory, removed afterwards.

#include "platform/macos/matroska_media_source.hpp"
#include "platform/macos/mpegts_media_source.hpp"

#include "media/native_media_source.hpp"

#include "bug_properties_source_core_files.hpp"
#include "support/property.hpp"

#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <variant>

namespace {

using namespace wam::media;
using wam::macos::MatroskaMediaSource;
using wam::macos::MpegTsMediaSource;
using wam::test::Random;
using wam::test::forAll;
namespace files = wam::test::source_core;

// One unique folder for the run, removed at exit.
struct Scratch {
  std::filesystem::path root;
  Scratch() {
    root = std::filesystem::temp_directory_path() /
           ("wam-source-core-properties-" + std::to_string(::getpid()));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
  }
  ~Scratch() {
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
  }
  std::filesystem::path write(const char* name,
                              const std::vector<std::uint8_t>& bytes) const {
    const std::filesystem::path path = root / name;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    return path;
  }
};

const Scratch& scratch() {
  static const Scratch instance;
  return instance;
}

files::Content content(Random& random, std::ostream& describe) {
  files::Content made;
  made.pictures = static_cast<int>(random.range(10, 30));
  made.audio = random.chance(2, 3);
  made.videoDelayMilliseconds =
      made.audio && random.chance(1, 2) ? static_cast<int>(random.range(20, 160))
                                        : 0;
  describe << made.pictures << " pictures" << (made.audio ? " +audio" : "");
  if (made.videoDelayMilliseconds) {
    describe << " video " << made.videoDelayMilliseconds << " ms late";
  }
  return made;
}

template <class Source>
struct Container;
template <>
struct Container<MatroskaMediaSource> {
  static constexpr const char* kName = "matroska";
  static constexpr const char* kFile = "property.mkv";
  static std::vector<std::uint8_t> file(Random& random,
                                        const files::Content& made) {
    return files::matroskaFile(random, made);
  }
};
template <>
struct Container<MpegTsMediaSource> {
  static constexpr const char* kName = "mpeg-ts";
  static constexpr const char* kFile = "property.ts";
  static std::vector<std::uint8_t> file(Random& random,
                                        const files::Content& made) {
    return files::mpegTsFile(random, made);
  }
};

bool isCancelled(const MediaSourceReadResult& result, MediaGeneration g) {
  const auto* cancelled = std::get_if<MediaSourceCancelled>(&result);
  return cancelled != nullptr && cancelled->generation == g;
}

// SC-01 (B115, 9c5ccd2): the libavformat source kept a private generation
// algebra; the core now states it once for every route. Rule, for any
// sequence of arm / cancel / open / seek / read / close on either container:
//   * arm(g) succeeds exactly when g is above the high-water and nothing is
//     armed;
//   * an open or seek whose armed generation was cancelled is answered
//     Cancelled at entry and leaves the source closed;
//   * a read of any generation but the current one reads Cancelled;
//   * a read after the current generation was cancelled reads Cancelled and
//     withdraws the source;
//   * otherwise opens are Ready, seeks are accepted and reads never read
//     Cancelled;
// and stats() agrees with the model after every step.
template <class Source>
bool generationAlgebraHolds(Random& random, std::ostream& describe) {
  const files::Content made = content(random, describe);
  const auto path = scratch().write(Container<Source>::kFile,
                                    Container<Source>::file(random, made));
  const std::string name = Container<Source>::kName;
  Source source;
  MediaSourceOpenOptions options;
  // The model.
  MediaGeneration high = 0;          // arm high-water
  std::optional<MediaGeneration> armed;
  MediaGeneration open = 0;          // current generation, 0 when closed
  bool latched = false;              // the published operation was cancelled
  MediaTime duration{};
  const auto operation = [&]() -> MediaGeneration {
    return armed ? *armed : open;
  };
  bool ok = true;
  const auto fail = [&](const char* what) {
    describe << " !" << what;
    ok = false;
  };
  const int steps = static_cast<int>(random.range(8, 30));
  // Weighted so the interesting paths -- arm, cancel, then open/seek/read of
  // that generation -- occur often: 0-2 arm, 3-4 cancel, 5-8 open or seek,
  // 9-11 read, 12 close.
  static constexpr int kOp[] = {0, 0, 0, 1, 1, 2, 2, 2, 2, 4, 4, 4, 6};
  for (int step = 0; step < steps && ok; ++step) {
    switch (kOp[random.range(0, 12)]) {
      case 0: {  // arm a fresh or a stale generation
        const bool fresh = random.chance(4, 5) || high == 0;
        const MediaGeneration g =
            fresh ? high + 1 + random.range(0, 2)
                  : static_cast<MediaGeneration>(random.range(1, high));
        describe << " arm" << g;
        const bool expected = g > high && !armed;
        if (source.armOperation(g) != expected) fail("arm answer");
        if (expected) {
          high = g;
          armed = g;
          latched = false;
        }
        break;
      }
      case 1: {  // cancel the published operation or some other generation
        const MediaGeneration g =
            random.chance(3, 4) ? operation()
                                : static_cast<MediaGeneration>(
                                      random.range(0, high + 1));
        describe << " cancel" << g;
        source.requestCancel(g);
        if (g != 0 && g == operation()) latched = true;
        break;
      }
      case 2:
      case 3: {  // open, or seek, the armed generation (or an unarmed one)
        const bool seek = open != 0 && random.chance(2, 3);
        const MediaGeneration g = armed && random.chance(5, 6)
                                      ? *armed
                                      : high + 1;
        describe << (seek ? " seek" : " open") << g;
        if (seek) {
          const MediaTime target{
              random.range(0, duration.value * 9 / 10), duration.timescale};
          const auto outcome =
              source.seek({g, target, MediaSeekMode::Accurate});
          if (!armed || *armed != g) {
            if (outcome.accepted) fail("unarmed seek accepted");
            break;
          }
          armed.reset();
          if (latched) {
            if (outcome.accepted ||
                outcome.error != name + " seek was cancelled before entry") {
              fail("cancelled seek not refused at entry");
            }
            open = 0;
            latched = false;
          } else if (!outcome.accepted) {
            describe << " (" << outcome.error << ")";
            fail("seek refused");
          } else {
            open = g;
          }
          break;
        }
        const auto outcome = source.openLocalFile(path, options, g);
        if (!armed || *armed != g) {
          if (outcome.status != MediaSourceOpenStatus::Failed) {
            fail("unarmed open admitted");
          }
          break;
        }
        armed.reset();
        if (latched) {
          if (outcome.status != MediaSourceOpenStatus::Cancelled ||
              outcome.error != name + " open was cancelled before entry") {
            fail("cancelled open not refused at entry");
          }
          open = 0;
          latched = false;
        } else if (open != 0) {
          if (outcome.status != MediaSourceOpenStatus::Failed) {
            fail("open over an open source admitted");
          }
        } else if (outcome.status != MediaSourceOpenStatus::Ready ||
                   outcome.descriptor == nullptr) {
          describe << " (" << outcome.error << ")";
          fail("open refused");
        } else {
          open = g;
          duration = outcome.descriptor->duration;
        }
        break;
      }
      case 4:
      case 5: {  // read the current generation, or a stale / future one
        const bool current = open != 0 && random.chance(1, 2);
        const MediaGeneration stale[] = {
            open - 1, open + 1, armed.value_or(high + 1), high + 1, 0,
            static_cast<MediaGeneration>(random.range(0, high + 1))};
        const MediaGeneration g = current ? open : random.pick(stale);
        const int reads = static_cast<int>(random.range(1, 6));
        describe << " read" << g << 'x' << reads;
        for (int i = 0; i < reads && ok; ++i) {
          const MediaSourceReadResult result = source.readNext(g);
          if (open != 0 && latched && !armed) {
            // Any read observes the cancelled current generation and
            // withdraws the source.
            if (!isCancelled(result, g)) fail("cancelled generation read");
            open = 0;
            latched = false;
            break;
          } else if (g != open || open == 0) {
            if (!isCancelled(result, g)) fail("foreign generation read");
          } else if (std::holds_alternative<MediaSourceCancelled>(result)) {
            fail("live generation read Cancelled");
          }
        }
        break;
      }
      default:
        describe << " close";
        source.close();
        open = 0;
        armed.reset();
        latched = false;
        break;
    }
    const MediaSourceStats stats = source.stats();
    if (ok && (stats.open != (open != 0) || stats.generation != high)) {
      describe << " (stats open " << stats.open << " gen "
               << stats.generation << ")";
      fail("stats disagree with the model");
    }
  }
  source.close();
  return ok;
}

void generationAlgebraHoldsOnEveryContainer() {
  forAll("SC-01 matroska generation algebra", 0xB9200, 150,
         generationAlgebraHolds<MatroskaMediaSource>);
  forAll("SC-01 mpeg-ts generation algebra", 0xB9300, 150,
         generationAlgebraHolds<MpegTsMediaSource>);
}

// SC-02 (B214, 0e8f075): the origin clamp was hardened on one container only.
// Rule: for either container, an open (initial position) or a seek to any
// target T inside the timeline is admitted, and its reported decode start S
// satisfies 0 <= S <= T -- including when the first picture starts after T
// because the audio leads it (S is then T).
template <class Source>
bool originWindowHolds(Random& random, std::ostream& describe) {
  files::Content made = content(random, describe);
  const auto path = scratch().write(Container<Source>::kFile,
                                    Container<Source>::file(random, made));
  Source source;
  MediaSourceOpenOptions probe;
  if (!source.armOperation(1)) return false;
  const auto first = source.openLocalFile(path, probe, 1);
  if (first.status != MediaSourceOpenStatus::Ready || !first.descriptor) {
    describe << " !probe open: " << first.error;
    return false;
  }
  const MediaTime duration = first.descriptor->duration;
  source.close();
  const auto inWindow = [](MediaTime start, MediaTime target) {
    const auto low = compareMediaTime(MediaTime{0, 1}, start);
    const auto high = compareMediaTime(start, target);
    return start.valid() && low && *low != MediaTimeOrder::Greater && high &&
           *high != MediaTimeOrder::Greater;
  };
  // Targets before the first picture when it is late, anywhere otherwise.
  const auto target = [&] {
    const std::int64_t late =
        made.videoDelayMilliseconds * std::int64_t{duration.timescale} / 1000;
    const std::int64_t ceiling =
        random.chance(1, 2) && late > 0 ? late - 1 : duration.value * 9 / 10;
    return MediaTime{random.range(0, std::max<std::int64_t>(ceiling, 0)),
                     duration.timescale};
  };
  const MediaTime openAt = target();
  // Accurate only: it is the mode the session issues, and KeyFrame may
  // legitimately pick a later random access point.
  const MediaSeekMode mode = MediaSeekMode::Accurate;
  describe << " open@" << openAt.value << '/' << openAt.timescale;
  MediaSourceOpenOptions options;
  options.initialPosition = MediaSourceInitialPosition{openAt, mode};
  if (!source.armOperation(2)) return false;
  const auto opened = source.openLocalFile(path, options, 2);
  if (opened.status != MediaSourceOpenStatus::Ready) {
    describe << " !refused: " << opened.error;
    return false;
  }
  if (!inWindow(opened.actualDecodeStart, openAt)) {
    describe << " !start " << opened.actualDecodeStart.value << '/'
             << opened.actualDecodeStart.timescale;
    return false;
  }
  MediaGeneration g = 2;
  for (int i = 0; i < 3; ++i) {
    const MediaTime seekAt = target();
    describe << " seek@" << seekAt.value;
    if (!source.armOperation(++g)) return false;
    const auto sought = source.seek({g, seekAt, mode});
    if (!sought.accepted) {
      describe << " !refused: " << sought.error;
      return false;
    }
    if (!inWindow(sought.actualDecodeStart, seekAt)) {
      describe << " !start " << sought.actualDecodeStart.value;
      return false;
    }
  }
  source.close();
  return true;
}

void originWindowHoldsOnEveryContainer() {
  forAll("SC-02 matroska origin window", 0xB9400, 60,
         originWindowHolds<MatroskaMediaSource>);
  forAll("SC-02 mpeg-ts origin window", 0xB9500, 60,
         originWindowHolds<MpegTsMediaSource>);
}

}  // namespace

int main() {
  generationAlgebraHoldsOnEveryContainer();
  originWindowHoldsOnEveryContainer();
  if (failures == 0) {
    std::cout << "source core bug properties passed\n";
  }
  return failures == 0 ? 0 : 1;
}
