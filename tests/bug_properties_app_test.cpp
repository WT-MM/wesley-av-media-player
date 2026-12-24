// Property tests for fixed bugs in the application core (no Qt, no GUI).
// Ledger: docs/bug-properties.md.

#include "caption_backend.hpp"
#include "jobs.hpp"
#include "qt/macos_video_service_identity.hpp"
#include "media/environment_truth.hpp"
#include "state_store.hpp"

#include "support/property.hpp"

#include <algorithm>
#include <cmath>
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
using wam::CaptionSegment;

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

// A-05 (B136 identity half, 61b8571): a VideoToolbox helper leaked per launch
// because cleanup could not name the helper this process owns. Rule: the
// launchctl parser returns a pid only for this process's own videodecoder
// service running the real executable, and then exactly the pid stated in the
// domain block -- never self, never 0 or 1, never a pid that an inherited
// environment value spells out, and nothing for another process's service.
void videoServiceIdentityIsOwnedBySelf() {
  forAll("A-05 the helper pid parsed is one this process owns", 0xB3100, 6000,
         [](Random& random, std::ostream& describe) {
    const int self = static_cast<int>(random.range(2, 99999));
    const int other = static_cast<int>(random.range(2, 99999));
    const bool ownHeader = random.chance(4, 5);
    const bool ownDomain = random.chance(4, 5);
    const bool realProgram = random.chance(5, 6);
    const int pid = random.chance(1, 8)
                        ? random.pick((const int[]){0, 1, -4})
                        : random.chance(1, 10) ? self
                                               : static_cast<int>(random.range(2, 99999));
    const std::string service(wam::qt::videoServiceName);
    std::string text = "pid/" + std::to_string(ownHeader ? self : other) + "/" +
                       service + " = {\n\tactive count = 1\n";
    // Inherited environment values may hold anything, newlines included.
    const int noise = static_cast<int>(random.range(0, 3));
    for (int i = 0; i < noise; ++i) {
      text += "\tenvironment = {\n\t\tVAR" + std::to_string(i) + " => x";
      if (random.chance(1, 2)) {
        text += "\n\tpid = " + std::to_string(random.range(2, 99999));
      }
      if (random.chance(1, 2)) {
        text += "\n\tdomain = pid/" + std::to_string(self) + " [spoof]\n\tpid = " +
                std::to_string(random.range(2, 99999));
      }
      text += "\n\t}\n";
    }
    text += "\tprogram = " +
            (realProgram ? std::string(wam::qt::videoServiceExecutable)
                         : std::string("/tmp/VTDecoderXPCService")) +
            "\n";
    text += "\tdomain = pid/" + std::to_string(ownDomain ? self : other) +
            " [100004]\n\tstate = running\n\tpid = " + std::to_string(pid) +
            "\n}\n";
    const bool owned = (ownHeader || other == self) && (ownDomain || other == self);
    const std::optional<int> want =
        owned && realProgram && pid > 1 && pid != self ? std::optional{pid}
                                                       : std::nullopt;
    const auto got = wam::qt::ownedVideoServicePid(text, self);
    describe << "self " << self << " header " << ownHeader << " domain "
             << ownDomain << " program " << realProgram << " pid " << pid
             << " noise " << noise << " -> " << got.value_or(-1);
    return got == want;
  });
}

// A-06 (B165 revision half, aba6c6f): live caption text regressed -- a late
// volatile result replaced final text. Rule: over any stream of segment
// updates (volatile or final, half-open ranges, multi-byte text, some
// invalid), the store stays sorted and pairwise disjoint; a final segment
// once stored is never removed or changed; an invalid update or one that
// overlaps final text changes nothing; any other update removes exactly the
// volatile segments it overlaps and is stored itself unless empty.
void captionRevisionsNeverRegressFinalText() {
  forAll("A-06 caption revisions never replace final text", 0xB3110, 2000,
         [](Random& random, std::ostream& describe) {
    std::vector<CaptionSegment> store;
    const int steps = static_cast<int>(random.range(1, 60));
    const auto overlaps = [](const CaptionSegment& a, const CaptionSegment& b) {
      return a.start < b.end && a.end > b.start;
    };
    for (int step = 0; step < steps; ++step) {
      CaptionSegment update;
      update.start = static_cast<double>(random.range(0, 20)) +
                     (random.chance(1, 4) ? 0.5 : 0.0);
      update.end = update.start + static_cast<double>(random.range(0, 4)) +
                   (random.chance(1, 4) ? 0.25 : 0.0);
      if (random.chance(1, 20)) update.start = -1;
      if (random.chance(1, 30)) update.end = std::nan("");
      update.final = random.chance(1, 3);
      update.text = random.chance(1, 8)
                        ? std::string()
                        : random.pick((const char* const[]){"ok", "caf\xC3\xA9",
                                                            "\xE6\x97\xA5\xE6\x9C\xAC",
                                                            "a\xF0\x9F\x99\x82"}) +
                              std::to_string(step);
      describe << '[' << update.start << ',' << update.end << ')'
               << (update.final ? "F" : "v") << update.text.size() << ' ';
      const bool validUpdate = std::isfinite(update.start) &&
                               std::isfinite(update.end) && update.start >= 0 &&
                               update.end > update.start;
      const bool blocked = std::any_of(store.begin(), store.end(), [&](auto& s) {
        return s.final && overlaps(s, update);
      });
      std::vector<CaptionSegment> want;
      if (!validUpdate || blocked) {
        want = store;
      } else {
        for (const auto& s : store) {
          if (s.final || !overlaps(s, update)) want.push_back(s);
        }
        if (!update.text.empty()) want.push_back(update);
        std::stable_sort(want.begin(), want.end(),
                         [](auto& a, auto& b) { return a.start < b.start; });
      }
      reviseCaptionSegments(store, update);
      const auto same = [](const CaptionSegment& a, const CaptionSegment& b) {
        return a.start == b.start && a.end == b.end && a.text == b.text &&
               a.final == b.final;
      };
      if (!std::equal(store.begin(), store.end(), want.begin(), want.end(), same)) {
        describe << "-> store differs";
        return false;
      }
      for (std::size_t i = 1; i < store.size(); ++i) {
        if (store[i - 1].end > store[i].start) {
          describe << "-> overlap";
          return false;
        }
      }
    }
    return true;
  });
}

// A-07 (B335 string half, e81b5e7): the varispeed export filter used an
// asetrate expression ffmpeg cannot evaluate (sample_rate*N), so every
// pitch-shifted export exited 234. Rule: for any requested speed the export
// retimes by the clamped speed alone: the varispeed chain pins 48 kHz and
// relabels it as round(48000 * speed) with a plain integer, the
// pitch-preserving chain is atempo stages each within [0.5, 2] whose product
// is the speed, and the export command carries the chain its pitch choice
// names.
void exportAudioRetimeIsAPlainFilterChain() {
  forAll("A-07 export audio retime is a plain ffmpeg filter chain", 0xB3120,
         3000, [](Random& random, std::ostream& describe) {
    double speed = std::exp2(random.unit() * 10.0 - 5.0);
    if (random.chance(1, 8)) speed = random.pick((const double[]){1.0, 2.0, 0.5, 16.0, 0.0625});
    const double clamped = std::clamp(speed, 0.0625, 16.0);
    describe << "speed " << speed;
    const std::string vari = wam::varispeedFilter(speed);
    const std::string want =
        "aresample=48000,asetrate=" +
        std::to_string(std::lround(48000.0 * clamped)) + ",aresample=48000";
    if (vari != want) {
      describe << " -> varispeed '" << vari << "'";
      return false;
    }
    const std::string tempo = wam::atempoFilter(speed);
    double product = 1.0;
    std::size_t at = 0;
    while (at < tempo.size()) {
      if (tempo.compare(at, 7, "atempo=") != 0) {
        describe << " -> atempo '" << tempo << "'";
        return false;
      }
      std::size_t used = 0;
      const double stage = std::stod(tempo.substr(at + 7), &used);
      if (stage < 0.5 || stage > 2.0) {
        describe << " -> stage " << stage;
        return false;
      }
      product *= stage;
      at += 7 + used;
      if (at < tempo.size() && tempo[at++] != ',') return false;
    }
    if (std::abs(product / clamped - 1.0) > 1e-4) {
      describe << " -> atempo product " << product;
      return false;
    }
    wam::EditOptions options;
    options.input = "/media/in.mov";
    options.output = "/media/out.mp4";
    options.in_seconds = 1.0;
    options.out_seconds = 5.0;
    options.speed = speed;
    options.preserve_pitch = random.chance(1, 2);
    if (wam::exportUsesStreamCopy(options)) return true;
    const auto command = wam::buildExportProcess("/usr/bin/ffmpeg", options);
    const auto audio = std::find(command.arguments.begin(),
                                 command.arguments.end(), "-filter:a");
    return audio != command.arguments.end() && audio + 1 != command.arguments.end() &&
           ("," + *(audio + 1) + ",").find("," + (options.preserve_pitch ? tempo : vari) + ",") !=
               std::string::npos;
  });
}

}  // namespace

int main() {
  videoServiceIdentityIsOwnedBySelf();
  captionRevisionsNeverRegressFinalText();
  exportAudioRetimeIsAPlainFilterChain();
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
