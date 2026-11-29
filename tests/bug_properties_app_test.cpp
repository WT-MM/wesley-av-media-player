// Property tests for fixed bugs in the application core (no Qt, no GUI).
// Ledger: docs/bug-properties.md.

#include "jobs.hpp"
#include "media/environment_truth.hpp"
#include "state_store.hpp"

#include "support/property.hpp"

#include <cstdio>
#include <filesystem>
#include <map>
#include <string>
#include <unistd.h>
#include <vector>

namespace {
// setenv/unsetenv are POSIX; MinGW has only the _putenv_s family.
void setVariable(const char* name, const char* value) {
#ifdef _WIN32
  _putenv_s(name, value);
#else
  setenv(name, value, 1);
#endif
}
void unsetVariable(const char* name) {
#ifdef _WIN32
  _putenv_s(name, "");
#else
  unsetenv(name);
#endif
}
}  // namespace

namespace {

using wam::test::Random;
using wam::test::forAll;

std::filesystem::path scratch(const char* name) {
  return std::filesystem::temp_directory_path() /
         ("wam-bug-properties-" + std::to_string(getpid()) + "-" + name);
}

// A-01 (03cfadb, #43): at 200 entries the resume cache erased an arbitrary
// entry -- usually the one just inserted -- so most newly watched files never
// got a resume point. Rule: over any sequence of remember, forget, save and
// reload, the store holds exactly the 200 most recently remembered files; in
// particular the file just remembered is always there.
void resumeCacheEvictsLeastRecentlyUsed() {
  const std::filesystem::path path = scratch("state.tsv");
  forAll("A-01 the resume cache keeps the most recently used files", 0xA101,
         25, [&](Random& random, std::ostream& describe) {
    std::filesystem::remove(path);
    auto store = std::make_unique<wam::StateStore>(path);
    std::map<std::string, std::pair<double, std::uint64_t>> model;
    std::uint64_t clock = 0;
    const int universe = static_cast<int>(random.range(150, 420));
    const int steps = static_cast<int>(random.range(300, 1200));
    describe << steps << " steps over " << universe << " files";
    for (int step = 0; step < steps; ++step) {
      const std::string source =
          "/media/file " + std::to_string(random.range(0, universe - 1)) +
          ".mkv";
      const auto action = random.range(0, 99);
      if (action < 88) {
        const double seconds = static_cast<double>(random.range(5, 9000));
        store->remember(source, seconds);
        model[source] = {seconds, ++clock};
        if (model.size() > wam::StateStore::kMaxPositions) {
          auto oldest = model.begin();
          for (auto it = model.begin(); it != model.end(); ++it) {
            if (it->second.second < oldest->second.second) {
              oldest = it;
            }
          }
          model.erase(oldest);
        }
        if (store->positionFor(source) != seconds) {
          describe << "; step " << step << ": " << source
                   << " was not kept after being remembered";
          return false;
        }
      } else if (action < 94) {
        store->forget(source);
        model.erase(source);
      } else {
        if (!store->save()) {
          describe << "; save failed";
          return false;
        }
        store = std::make_unique<wam::StateStore>(path);
        if (!store->load()) {
          describe << "; load failed";
          return false;
        }
      }
      if (store->state().positions.size() != model.size()) {
        describe << "; step " << step << ": " << store->state().positions.size()
                 << " entries for " << model.size();
        return false;
      }
    }
    for (const auto& [source, entry] : model) {
      if (store->positionFor(source) != entry.first) {
        describe << "; " << source << " lost or wrong at the end";
        return false;
      }
    }
    return true;
  });
  std::filesystem::remove(path);
}

#ifndef _WIN32
// POSIX paths and PATH syntax: the rule is about a macOS GUI launch.
// A-02 (2680b9d): a GUI launch could not find ffmpeg or whisper -- the search
// fell back to a bare name resolved through PATH, and LaunchServices gives an
// app a PATH with no Homebrew prefix. Rule: whatever PATH and argv[0] are, a
// tool installed in any standard prefix is found, as an absolute path, and an
// earlier candidate always wins over a later one.
void toolsResolveWithoutThePath() {
  forAll("A-02 tools resolve from the standard prefixes without PATH", 0xA201,
         300, [](Random& random, std::ostream& describe) {
    constexpr const char* kPaths[] = {"/usr/bin:/bin:/usr/sbin:/sbin", "",
                                      "/nonexistent", "relative/bin:."};
    constexpr const char* kArgv0[] = {
        "/Applications/WAM.app/Contents/MacOS/WAM", "WAM", "./build/wam",
        "/Users/someone/build/WAM.app/Contents/MacOS/WAM"};
    constexpr const char* kPrefixes[] = {"/opt/homebrew/bin", "/usr/local/bin",
                                         "/opt/local/bin"};
    constexpr const char* kTools[] = {"ffmpeg", "whisper-cli", "ffprobe"};
    const char* environment = random.pick(kPaths);
    const char* argv0 = random.pick(kArgv0);
    const char* tool = random.pick(kTools);
    const std::filesystem::path installed =
        std::filesystem::path(random.pick(kPrefixes)) / tool;
    setVariable("PATH", environment);
    describe << tool << " installed at " << installed << ", PATH=\""
             << environment << "\", argv0 " << argv0;
    const wam::ToolSearch search = wam::executableSearch("Tool", tool, argv0);
    const std::filesystem::path found = wam::resolveTool(
        search, [&](const std::filesystem::path& p) { return p == installed; });
    if (found != installed || !found.is_absolute()) {
      describe << " -> " << found;
      return false;
    }
    // First accepted candidate wins, for any accepted subset.
    if (search.candidates.empty()) {
      return false;
    }
    std::vector<bool> accepted(search.candidates.size());
    std::size_t first = accepted.size();
    for (std::size_t i = 0; i < accepted.size(); ++i) {
      accepted[i] = random.chance(1, 4);
      if (accepted[i] && first == accepted.size()) {
        first = i;
      }
    }
    const std::filesystem::path chosen = wam::resolveTool(
        search, [&](const std::filesystem::path& p) {
          for (std::size_t i = 0; i < accepted.size(); ++i) {
            if (search.candidates[i] == p && accepted[i]) {
              return true;
            }
          }
          return false;
        });
    return first == accepted.size()
               ? chosen.empty()
               : chosen == search.candidates[first];
  });
}
#endif

// A-03 (3aab57e): the export staging file was always ".mp4", and FFmpeg picks
// its muxer from the path it is handed, so a WebM export would have been
// muxed as MP4 and renamed. Rule: for every export format and any destination
// name, the staging file sits beside the destination and has the
// destination's extension.
void stagingFilesKeepTheDestinationExtension() {
  const std::filesystem::path directory = scratch("export");
  std::filesystem::create_directories(directory);
  forAll("A-03 an export staging file has its destination's extension", 0xA301,
         200, [&](Random& random, std::ostream& describe) {
    constexpr const char* kStems[] = {"clip", "my clip", "a.b.c", ".hidden",
                                      "trailer.final", "x"};
    const auto format = static_cast<wam::ExportFormat>(random.range(0, 7));
    const std::string extension = wam::exportFormatExtension(format);
    if (extension.empty()) {
      return true;  // not an export format
    }
    const std::filesystem::path destination =
        directory / (std::string(random.pick(kStems)) +
                     (extension[0] == '.' ? "" : ".") + extension);
    describe << destination.filename();
    std::string error;
    const std::filesystem::path staging =
        wam::reserveExportStagingFile(destination, &error);
    describe << " -> " << staging.filename() << ' ' << error;
    const bool same = !staging.empty() &&
                      staging.extension() == destination.extension() &&
                      staging.parent_path() == destination.parent_path() &&
                      staging != destination;
    wam::removeExportStagingFile(staging);
    return same;
  });
  std::filesystem::remove_all(directory);
}

// A-04 (4ca0360, #38): WAM_NATIVE_BENCHMARK_TELEMETRY=true switched the Qt
// stream on but left three other opt-in readers off, because those accepted
// only "1". Rule: every opt-in variable reads through one function, which
// answers the same for every spelling of yes -- 1, true, yes, on -- whatever
// the variable is called, and no for anything else.
void optInVariablesAgreeOnTruth() {
  forAll("A-04 every opt-in variable accepts the same spellings of yes", 0xA401,
         500, [](Random& random, std::ostream& describe) {
    constexpr const char* kNames[] = {"WAM_NATIVE_BENCHMARK_TELEMETRY",
                                      "WAM_LATE_FRAME_TRACE",
                                      "WAM_BUG_PROPERTY_PROBE"};
    constexpr const char* kYes[] = {"1", "true", "TRUE", "yes", "YES", "on",
                                    "ON"};
    constexpr const char* kNo[] = {"",    "0",  "false", "no",   "off", "2",
                                   "11",  " 1", "1 ",    "tru",  "y",   "enable"};
    const char* name = random.pick(kNames);
    const bool yes = random.chance(1, 2);
    const char* value = yes ? random.pick(kYes) : random.pick(kNo);
    describe << name << "=\"" << value << '"';
    setVariable(name, value);
    const bool read = wam::wamEnvironmentTruth(name);
    unsetVariable(name);
    return read == yes && !wam::wamEnvironmentTruth(name);
  });
}

}  // namespace

int main() {
  optInVariablesAgreeOnTruth();
  resumeCacheEvictsLeastRecentlyUsed();
#ifndef _WIN32
  toolsResolveWithoutThePath();
#endif
  stagingFilesKeepTheDestinationExtension();
  if (failures != 0) {
    std::cerr << failures << " application bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "application bug properties hold\n";
  return EXIT_SUCCESS;
}
