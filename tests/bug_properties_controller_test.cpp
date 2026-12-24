// Property tests for fixed PlayerController bugs, over the controller the
// lazy-controller test drives (tests/support/player_controller_access.hpp,
// fake mpv runtime, no window, no engine started). Ledger:
// docs/bug-properties.md.

#include "support/player_controller_access.hpp"

#include "media/media_time.hpp"
#include "qt/app_settings.hpp"
#include "qt/subtitle_sources.hpp"
#include "state_store.hpp"

#include "support/property.hpp"

#include <QCoreApplication>
#include <QTemporaryDir>

#include <algorithm>
#include <clocale>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string_view>
#include <filesystem>
#include <limits>
#include <map>
#include <string>
#include <vector>

namespace {

using wam::qt::PlayerController;
using Access = wam::qt::PlayerControllerTestAccess;
using wam::test::Random;
using wam::test::forAll;

// Durations as a container states them: whole milliseconds, a 90 kHz tick
// count, or an exact frame count at a common rate.
double randomDuration(Random& random) {
  switch (random.range(0, 2)) {
    case 0:
      return static_cast<double>(random.range(1, 20'000'000)) / 1000.0;
    case 1:
      return static_cast<double>(random.range(1, 1'800'000'000)) / 90000.0;
    default:
      return static_cast<double>(random.range(1, 500'000)) * 1001.0 / 30000.0;
  }
}

bool onGrid(double value, double grid) {
  const double scaled = value * grid;
  return std::floor(scaled) == scaled;
}

// K-01 (B328, B330): a 1/8 s end guard made the last 1/8 s of every
// clip unreachable, and unsnapped targets failed the native preflight with
// "cannot represent this exact target".
// Rule: for any duration, presentable ceiling and requested time, the native
// target is the largest point of the 1/64 s grid that is at or below the
// (clamped) request and strictly below the seek limit -- so it is always an
// exactly representable media time, and a request at or past the end lands
// on the last grid point before the limit.
void nativeTargetIsLargestGridPointBelowLimit(PlayerController& controller) {
  forAll("K-01 native seek target is exactly the last 1/64 s point inside "
         "the limit",
         0xB7001, 4000, [&](Random& random, std::ostream& describe) {
    const double duration = randomDuration(random);
    const double ceiling =
        random.chance(1, 3) ? duration * random.unit() : 0.0;
    double request = 0.0;
    switch (random.range(0, 3)) {
      case 0: request = duration * random.unit(); break;
      case 1: request = duration - random.unit() * 0.25; break;
      case 2: request = duration + random.unit() * 10.0; break;
      default: request = -random.unit(); break;
    }
    Access::setDuration(controller, duration);
    Access::setNativeSeekCeiling(controller, ceiling);
    const double target = Access::exactNativeSeekTarget(controller, request);
    describe.precision(17);
    describe << "duration " << duration << " ceiling " << ceiling
             << " request " << request << " -> " << target;
    const double limit =
        ceiling > 0.0 && ceiling < duration ? ceiling : duration;
    // Largest k/64 with k/64 <= clamp(request) and k/64 < limit, else 0.
    const double clamped = std::clamp(request, 0.0, duration);
    long double best = std::floor(static_cast<long double>(clamped) * 64.0L);
    while (best > 0 && best / 64.0L >= static_cast<long double>(limit)) {
      best -= 1.0L;
    }
    const double wanted = best > 0 ? static_cast<double>(best / 64.0L) : 0.0;
    // Exactly `wanted`: below an off-grid limit the snap once stepped one
    // grid point further (NEW-3).
    if (target != wanted) {
      describe << ", wanted " << wanted;
      return false;
    }
    if (target != 0.0 &&
        (!wam::media::exactNonnegativeMediaTime(target) || target >= limit)) {
      describe << ", not an admissible exact target";
      return false;
    }
    return true;
  });
}

// K-02 (B265, 3aab57e): the backward frame step floored onto its grid, so
// whenever a frame's start was itself dyadic (every 15th frame at 30 fps)
// it returned the same instant and the step did nothing.
// Rule: at any frame rate below 4096 fps and any frame of the clip, a
// backward step from a frame's start lands strictly inside the previous
// frame, and a forward step from it inside the next one; both on the 2^-12 s
// grid.
void frameStepsLandInTheNeighbouringFrame(PlayerController& controller) {
  struct Rate { std::int64_t numerator, denominator; };
  constexpr Rate kRates[] = {{24000, 1001}, {24, 1},  {25, 1},
                             {30000, 1001}, {30, 1},  {50, 1},
                             {60000, 1001}, {60, 1},  {120, 1},
                             {240, 1},      {1000, 1}};
  forAll("K-02 a frame step lands inside the neighbouring frame", 0xB7101,
         4000, [&](Random& random, std::ostream& describe) {
    const Rate rate = random.pick(kRates);
    const std::int64_t frames = random.range(3, 400'000);
    const double duration = static_cast<double>(frames) *
                            static_cast<double>(rate.denominator) /
                            static_cast<double>(rate.numerator);
    // Frame i starts at i * den / num (exactly as a container stamps it,
    // rounded once to double).
    const std::int64_t index = random.chance(1, 3)
                                   ? 15 * random.range(1, frames / 15 - 1 > 1
                                                                ? frames / 15 - 1
                                                                : 1)
                                   : random.range(1, frames - 2);
    const auto start = [&](std::int64_t i) {
      return static_cast<double>(i) * static_cast<double>(rate.denominator) /
             static_cast<double>(rate.numerator);
    };
    Access::setDuration(controller, duration);
    Access::setNativeSeekCeiling(controller, 0.0);
    const double here = start(index);
    // stepFrame passes this frame's start backward and the next frame's
    // start (this start + duration) forward.
    const double back = Access::frameStepTarget(controller, here, false);
    const double ahead =
        Access::frameStepTarget(controller, start(index + 1), true);
    describe.precision(17);
    describe << rate.numerator << '/' << rate.denominator << " fps, frame "
             << index << " at " << here << ": back " << back << ", ahead "
             << ahead;
    const bool backInside = back >= start(index - 1) && back < here;
    const bool aheadInside = ahead >= start(index + 1) &&
                             ahead < start(index + 2);
    return backInside && aheadInside && onGrid(back, 4096.0) &&
           onGrid(ahead, 4096.0);
  });
}

// K-03 (B038, 03cfadb): any window in the Opening state was claimable, so a
// multi-file open superseded each pending open with the next file and only
// the last one stayed open.
// Rule: dispatching any sequence of opens (with repeats, stops and
// completions in between) the way WindowManager::openUrl does -- the first
// claimable window, else a new one -- a window is claimable for u exactly
// when it is empty or already opening u, so every distinct file in flight
// has its own window and a repeat claims the window already opening it.
void everyOpenGetsItsOwnWindow() {
  forAll("K-03 a multi-file open gives each file its own window", 0xB7201,
         300, [](Random& random, std::ostream& describe) {
    std::vector<std::unique_ptr<PlayerController>> windows;
    // Model: per window, empty / opening(url) / loaded.
    struct Model { int phase{0}; int file{-1}; };
    std::vector<Model> model;
    const int steps = static_cast<int>(random.range(2, 14));
    for (int step = 0; step < steps; ++step) {
      const int action = static_cast<int>(random.range(0, 5));
      if (action <= 3 || windows.empty()) {
        const int file = static_cast<int>(random.range(0, 5));
        const QUrl url =
            QUrl::fromLocalFile(QStringLiteral("/media/u%1.mkv").arg(file));
        describe << " open u" << file;
        std::size_t claim = windows.size();
        for (std::size_t i = 0; i < windows.size(); ++i) {
          const bool wanted =
              model[i].phase == 0 || (model[i].phase == 1 && model[i].file == file);
          if (windows[i]->claimableFor(url) != wanted) {
            describe << ": window " << i << " claimable "
                     << windows[i]->claimableFor(url) << ", model " << wanted;
            return false;
          }
          if (wanted && claim == windows.size()) {
            claim = i;
          }
        }
        // A pending open of another file is never superseded.
        if (claim != windows.size() && model[claim].phase == 1 &&
            model[claim].file != file) {
          describe << ": superseded the open of u" << model[claim].file;
          return false;
        }
        if (claim == windows.size()) {
          windows.push_back(std::make_unique<PlayerController>());
          model.push_back({});
        }
        Access::setPhaseOpening(*windows[claim], url);
        model[claim] = {1, file};
      } else if (action == 4) {
        const auto i = static_cast<std::size_t>(
            random.range(0, static_cast<std::int64_t>(windows.size()) - 1));
        describe << " loaded#" << i;
        if (model[i].phase == 1) {
          Access::setPhaseLoaded(*windows[i]);
          model[i].phase = 2;
        }
      } else {
        const auto i = static_cast<std::size_t>(
            random.range(0, static_cast<std::int64_t>(windows.size()) - 1));
        describe << " stop#" << i;
        Access::setPhaseEmpty(*windows[i]);
        model[i] = {};
      }
    }
    return true;
  });
}

// K-04 (B046, 03cfadb): a file opened during a horizontal scroll sweep got
// the previous file's sweep target as a seek when the gesture settled.
// Rule: for any sequence of wheel deltas, opens and stops, a sweep never
// outlives the media it was computed for: after an open or a stop no
// gesture is live, and settling then requests no seek.
void sweepNeverOutlivesItsMedia(wam::qt::AppSettings& settings,
                                const QString& folder) {
  forAll("K-04 a scroll sweep ends with its media", 0xB7301, 300,
         [&](Random& random, std::ostream& describe) {
    PlayerController controller;
    controller.bindSettings(settings);
    int seeks = 0;
    QObject::connect(&controller, &PlayerController::seekRequested,
                     [&seeks] { ++seeks; });
    Access::setSource(controller,
                      QUrl::fromLocalFile(folder + QStringLiteral("/a.mp4")));
    Access::setDuration(controller, 600.0);
    const int steps = static_cast<int>(random.range(2, 20));
    for (int step = 0; step < steps; ++step) {
      const int action = static_cast<int>(random.range(0, 5));
      if (action <= 3) {
        const double dx = static_cast<double>(random.range(-400, 400));
        const double dy = random.chance(1, 5)
                              ? static_cast<double>(random.range(-400, 400))
                              : 0.0;
        const int phase = static_cast<int>(random.range(0, 4));
        describe << " wheel(" << dx << ',' << dy << ",p" << phase << ')';
        static_cast<void>(
            controller.scrollGesture(dx, dy, 0.0, 0.0, false, phase));
        continue;
      }
      const bool stop = action == 5;
      describe << (stop ? " stop" : " open");
      if (stop) {
        controller.stop();
      } else {
        static_cast<void>(controller.open(QUrl::fromLocalFile(
            folder + QStringLiteral("/b%1.mp4").arg(step))));
      }
      if (controller.scrollGestureActive()) {
        describe << ": a gesture is still live";
        return false;
      }
      const int before = seeks;
      controller.settleScrollGesture();
      if (seeks != before) {
        describe << ": settling sought the new media";
        return false;
      }
      // Continue on media again.
      Access::setSource(controller, QUrl::fromLocalFile(
          folder + QStringLiteral("/c%1.mp4").arg(step)));
      Access::setDuration(controller, 600.0);
    }
    return true;
  });
}


// K-05 (B020, 03cfadb): on the mpv route a new lineage (stop, owner error,
// core replacement) left an open scrub gesture behind; its in-flight seek
// was never aborted and a later abort could reach the replacement core.
// Rule: for any interleaving of drag, preview, release, seek progress,
// replies, restarts and timeouts, starting a new lineage ends the gesture --
// no scrub, no armed watchdog -- and nothing from the old lineage (a reply,
// a restart, a timeout for any old command id) revives one or retires the
// next gesture's command.
void newLineageEndsTheScrub() {
  forAll("K-05 a new mpv lineage ends the scrub gesture", 0xB7401, 150,
         [](Random& random, std::ostream& describe) {
    PlayerController controller;
    if (!Access::initializeEngine(controller)) {
      describe << "no libmpv client";
      return false;
    }
    const auto ready = Access::makeRendererReady(controller);
    std::uint64_t serial = 200;
    const auto seed = [&] {
      ++serial;
      Access::seedCommittedMedia(
          controller,
          QUrl(QStringLiteral("wam-test://scrub/lineage-%1").arg(serial)),
          serial, ready, static_cast<std::int64_t>(serial), 1, 2, 0, true);
      Access::setDuration(controller, 600.0);
      Access::setCachedTransportState(controller, 10.0, random.chance(1, 2),
                                      false, false);
    };
    seed();
    std::vector<std::uint64_t> old;  // command ids of retired lineages
    std::vector<std::uint64_t> seen;  // command ids of this lineage
    const int steps = static_cast<int>(random.range(4, 30));
    for (int step = 0; step < steps; ++step) {
      const double t = static_cast<double>(random.range(0, 5990)) / 10.0;
      const std::uint64_t now = Access::scrubCommand(controller);
      if (now != 0 && (seen.empty() || seen.back() != now)) {
        seen.push_back(now);
      }
      switch (random.range(0, 9)) {
        case 0: describe << " begin"; controller.beginScrub(); break;
        case 1: describe << " preview(" << t << ')'; controller.previewSeekTo(t); break;
        case 2: describe << " release(" << t << ')'; controller.endScrub(t); break;
        case 3: describe << " seek-started"; Access::scrubSeekStarted(controller); break;
        case 4: describe << " reply"; Access::scrubCommandReply(controller, now); break;
        case 5: describe << " restart(" << t << ')'; Access::scrubRestart(controller, t); break;
        case 6: describe << " playback-restart"; Access::scrubPlaybackRestart(controller); break;
        case 7: describe << " timeout"; Access::scrubTimeout(controller, now); break;
        default: {
          describe << " NEW-LINEAGE";
          Access::startNewLineage(controller);
          old.insert(old.end(), seen.begin(), seen.end());
          seen.clear();
          if (Access::hasScrub(controller) ||
              Access::scrubTimeoutActive(controller) ||
              Access::scrubCommand(controller) != 0) {
            describe << ": the gesture survived its lineage";
            return false;
          }
          seed();
          break;
        }
      }
      // Old-lineage traffic changes nothing.
      if (!old.empty() && random.chance(1, 2)) {
        const std::uint64_t stale = old[static_cast<std::size_t>(
            random.range(0, static_cast<std::int64_t>(old.size()) - 1))];
        const bool had = Access::hasScrub(controller);
        const std::uint64_t before = Access::scrubCommand(controller);
        describe << " stale(" << stale << ')';
        Access::scrubCommandReply(controller, stale);
        Access::scrubTimeout(controller, stale);
        if (Access::hasScrub(controller) != had ||
            Access::scrubCommand(controller) != before) {
          describe << ": a retired lineage's command " << stale
                   << " moved the live gesture";
          return false;
        }
      }
    }
    controller.stop();
    return true;
  });
}

// K-06 (B034, 03cfadb): a pending frame step stayed armed after a refused or
// failed settle; the next drawn frame (the first after Play) fired it and
// paused playback by itself.
// Rule: for any sequence of frame steps (each settle accepted, refused,
// handed to compatibility, failing or landing during submission), frame
// proofs, failures (of the armed commit or a stale one) and invalidations, a
// step is armed exactly while the settle it was armed with is the live,
// accepted commit.
void frameStepArmedOnlyByItsLiveSettle() {
  forAll("K-06 a frame step stays armed only by its own live settle", 0xB7501,
         600, [](Random& random, std::ostream& describe) {
    PlayerController controller;
    Access::setDuration(controller, 600.0);
    Access::NativeSeekProbe probe;
    bool armed = false;
    std::uint64_t armedGesture = 0;
    std::uint64_t armedRequest = 0;
    // The last frame proof, as the controller keeps it; a step settles first
    // unless the position lies inside it.
    bool known = false;
    double frameStart = 0.0;
    const auto provenNow = [&] {
      const double position = controller.position();
      return known && position >= frameStart && position - frameStart < 0.04;
    };
    const int steps = static_cast<int>(random.range(2, 25));
    for (int step = 0; step < steps; ++step) {
      switch (random.range(0, 5)) {
        case 0:
        case 1: {
          probe = {};
          const int outcome = static_cast<int>(random.range(0, 4));
          switch (outcome) {
            case 0: Access::acceptNativeSubmission(probe); break;
            case 1: Access::rejectNativeSubmission(probe); break;
            case 2: Access::useCompatibilitySubmission(probe); break;
            case 3: Access::failNativeSubmissionSynchronously(probe, controller); break;
            default: Access::completeNativeSubmissionSynchronously(probe, controller); break;
          }
          const bool forward = random.chance(1, 2);
          const bool proven = provenNow();
          describe << " step" << (forward ? '+' : '-') << "/o" << outcome
                   << (proven ? "/proven" : "");
          Access::stepNativeFrame(controller, forward, probe);
          // An unproven frame settles first and arms the step for that
          // settle; a proven one dispatches the neighbour directly.
          armed = !proven && outcome == 0 && probe.submissions == 1;
          armedGesture = probe.gesture;
          armedRequest = probe.request;
          break;
        }
        case 2: {
          const double position =
              static_cast<double>(random.range(0, 5000)) / 10.0;
          const bool inside = random.chance(2, 3);
          const double start = inside ? position - 0.01 : position + 1.0;
          describe << " proof(" << position << (inside ? ",in)" : ",out)");
          Access::setCachedPlaybackState(controller, position, true);
          Access::publishFrameGeometry(controller, start, 0.04);
          known = true;
          frameStart = start;
          break;
        }
        case 3: {
          const bool stale = random.chance(1, 2);
          describe << (stale ? " fail(stale)" : " fail(armed)");
          Access::failNativeSeek(controller, armedGesture,
                                 armedRequest + (stale ? 7 : 0));
          if (!stale) {
            armed = false;
          }
          break;
        }
        case 4: {
          describe << " fail(live)";
          const std::uint64_t gesture = Access::nativeSeekGesture(controller);
          const std::uint64_t request = Access::nativeSeekRequest(controller);
          Access::failNativeSeek(controller, gesture, request);
          if (gesture == armedGesture && request == armedRequest) {
            armed = false;
          }
          break;
        }
        default:
          describe << " invalidate";
          Access::invalidateNativeSeek(controller);
          armed = false;
          known = false;
          break;
      }
      if (Access::frameStepArmed(controller) != armed) {
        describe << ": armed " << Access::frameStepArmed(controller)
                 << ", model " << armed;
        return false;
      }
      if (armed && (!Access::hasNativeSeek(controller) ||
                    Access::nativeSeekGesture(controller) != armedGesture ||
                    Access::nativeSeekRequest(controller) != armedRequest)) {
        describe << ": armed without its own live settle";
        return false;
      }
    }
    return true;
  });
}

using wam::qt::SubtitleSources;

// Names drawn to collide. With `positional`, also names that are exactly a
// positional suffix the disambiguation writes ("English (Track 1)"), which
// is NEW-4.
SubtitleSources::Source embeddedTrack(Random& random, std::size_t ordinal,
                                      bool positional = false) {
  static const char* const kNames[] = {"English", "English", "French",
                                       "English (SDH)", "Track 2", "Signs",
                                       "English (Default)", "English (Forced)"};
  static const char* const kPositional[] = {"English (Track 1)",
                                            "English (Track 2)",
                                            "English (1)", "English (2)"};
  SubtitleSources::Source source;
  source.label = QString::fromLatin1(positional && random.chance(1, 3)
                                         ? random.pick(kPositional)
                                         : random.pick(kNames));
  source.origin = SubtitleSources::Origin::Embedded;
  source.defaultFlag = random.chance(1, 3);
  source.forcedFlag = random.chance(1, 4);
  source.matroskaTrack = ordinal;
  return source;
}

// K-07 (B275, b912289): same-language subtitle tracks had indistinguishable
// menu labels.
// Rule: for any embedded track list (names drawn to collide, including names
// that already look like a disambiguating suffix) and any loaded or
// generated files added before or after it, every menu label is distinct,
// and a label that collided with nothing is left exactly as given.
void subtitleLabelsAreDistinct(bool positional) {
  forAll(positional ? "NEW-4 subtitle labels stay distinct even against "
                      "positional-looking names"
                    : "K-07 subtitle menu labels are pairwise distinct",
         0xB7601, 2000, [&](Random& random, std::ostream& describe) {
    SubtitleSources sources;
    std::vector<QString> given;
    std::vector<QString> fileLabels;
    const auto addFile = [&](int index) {
      static const char* const kFiles[] = {"English", "French", "movie.srt",
                                           "English (Default)", "Signs",
                                           "English (Track 1)"};
      const QString label = QString::fromLatin1(
          kFiles[random.range(0, positional ? 5 : 4)]);
      const auto origin = random.chance(1, 3)
                              ? SubtitleSources::Origin::Generated
                              : SubtitleSources::Origin::External;
      const std::filesystem::path path =
          "/subs/file" + std::to_string(index) + ".srt";
      describe << " file(" << label.toStdString() << ')';
      fileLabels.push_back(label);
      static_cast<void>(sources.addFileSource(path, origin, label, 0));
    };
    int files = 0;
    for (int i = random.range(0, 2); i > 0; --i) addFile(files++);
    std::vector<SubtitleSources::Source> tracks;
    for (std::size_t n = random.range(0, 7), i = 1; i <= n; ++i) {
      tracks.push_back(embeddedTrack(random, i, positional));
      describe << " track(" << tracks.back().label.toStdString()
               << (tracks.back().forcedFlag ? ",F" : "")
               << (tracks.back().defaultFlag ? ",D" : "") << ')';
    }
    for (const auto& track : tracks) given.push_back(track.label);
    sources.setEmbeddedTracks(tracks);
    for (int i = random.range(0, 2); i > 0; --i) addFile(files++);
    const auto& list = sources.sources();
    for (std::size_t a = 0; a < list.size(); ++a) {
      for (std::size_t b = a + 1; b < list.size(); ++b) {
        if (list[a].label == list[b].label) {
          describe << ": two rows read \"" << list[a].label.toStdString()
                   << '"';
          return false;
        }
      }
    }
    // A label no other source shares is untouched. (Names that look like a
    // suffix -- "English (Default)" -- can legitimately collide with one the
    // disambiguation wrote, so only plain names are held to this.)
    for (const auto& source : list) {
      if (source.origin != SubtitleSources::Origin::Embedded) continue;
      const QString& original = given[source.matroskaTrack - 1];
      const auto same = std::count(given.begin(), given.end(), original) +
                        std::count(fileLabels.begin(), fileLabels.end(),
                                   original);
      if (same == 1 && !original.endsWith(QLatin1Char(')')) &&
          source.label != original) {
        describe << ": \"" << original.toStdString() << "\" became \""
                 << source.label.toStdString() << '"';
        return false;
      }
    }
    return true;
  });
}

// K-08 (B282, bf94f3d): on the compatibility route a sub-added file comes
// back in mpv's track list, and the sidecar copy carried across the rebuild
// listed it twice.
// Rule: for any sequence of file adds (repeats included) and track-list
// rebuilds whose external entries name any of those files, every file
// appears exactly once, keeping its origin.
void everySubtitleFileListedOnce() {
  forAll("K-08 every subtitle file is listed exactly once", 0xB7701, 2000,
         [](Random& random, std::ostream& describe) {
    SubtitleSources sources;
    std::map<std::string, SubtitleSources::Origin> added;
    const int steps = static_cast<int>(random.range(1, 12));
    for (int step = 0; step < steps; ++step) {
      const std::string name = "/subs/s" + std::to_string(random.range(0, 4)) +
                               ".srt";
      if (random.chance(1, 2)) {
        const auto origin = random.chance(1, 3)
                                ? SubtitleSources::Origin::Generated
                                : SubtitleSources::Origin::External;
        describe << " add " << name;
        static_cast<void>(sources.addFileSource(name, origin, {}, 0));
        added.emplace(name, origin);
        continue;
      }
      // An mpv track-list rebuild: some embedded tracks plus the external
      // tracks mpv now reports, each a sub-added file.
      std::vector<SubtitleSources::Source> tracks;
      for (std::size_t n = random.range(0, 3), i = 1; i <= n; ++i) {
        tracks.push_back(embeddedTrack(random, i));
        tracks.back().mpvSid = static_cast<std::int64_t>(i);
      }
      describe << " rebuild[";
      for (const auto& [path, origin] : added) {
        if (!random.chance(1, 2)) continue;
        SubtitleSources::Source external;
        external.origin = origin;
        external.filePath = path;
        external.label = QString::fromStdString(path);
        external.mpvSid = static_cast<std::int64_t>(tracks.size()) + 1;
        tracks.push_back(external);
        describe << ' ' << path;
      }
      describe << " ]";
      sources.setEmbeddedTracks(std::move(tracks));
    }
    for (const auto& [path, origin] : added) {
      int seen = 0;
      for (const auto& source : sources.sources()) {
        if (source.filePath == path) {
          ++seen;
          if (source.origin != origin) {
            describe << ": " << path << " changed origin";
            return false;
          }
        }
      }
      if (seen != 1) {
        describe << ": " << path << " listed " << seen << " times";
        return false;
      }
    }
    return true;
  });
}

// K-09 (B039, 03cfadb): user-action errors (a subtitle file, an export, a
// caption request) raised while a native open was in flight went through
// setLastError and emptied the player as if the open had failed.
// Rule: in any media phase, every refused user action reports an error and
// leaves the source and the media phase -- an open in flight stays in
// flight -- exactly as they were.
void userActionErrorsNeverFailTheOpen(const QString& folder) {
  forAll("K-09 a refused user action never fails the open in flight",
         0xB7801, 600, [&](Random& random, std::ostream& describe) {
    PlayerController controller;
    const QUrl media = QUrl::fromLocalFile(
        folder + QStringLiteral("/absent-%1.mkv").arg(random.range(0, 99)));
    Access::setSource(controller, media);
    const int phase = static_cast<int>(random.range(0, 2));
    if (phase == 0) {
      Access::setPhaseOpening(controller, media);
    } else if (phase == 1) {
      Access::setPhaseLoaded(controller);
    }
    describe << "phase " << phase;
    const QUrl remote(QStringLiteral("https://example.invalid/x.srt"));
    const int steps = static_cast<int>(random.range(1, 6));
    for (int step = 0; step < steps; ++step) {
      const bool wasLoading = controller.loading();
      const QUrl before = controller.source();
      int errors = 0;
      const auto connection = QObject::connect(
          &controller, &PlayerController::lastErrorChanged,
          [&errors] { ++errors; });
      switch (random.range(0, 4)) {
        case 0: describe << " subtitle(remote)";
          static_cast<void>(controller.loadSubtitleFile(remote)); break;
        case 1: describe << " export(no folder)";
          controller.exportSelectionTo(QUrl::fromLocalFile(
              folder + QStringLiteral("/none/out.mp4"))); break;
        case 2: describe << " export(remote)";
          controller.exportSelectionTo(remote); break;
        case 3: describe << " export(local)";
          controller.exportSelectionTo(QUrl::fromLocalFile(
              folder + QStringLiteral("/out.mp4"))); break;
        default: describe << " captions(remote)";
          controller.generateCaptionsTo(remote); break;
      }
      QObject::disconnect(connection);
      if (errors == 0 || controller.lastError().isEmpty()) {
        describe << ": no error reported";
        return false;
      }
      if (controller.source() != before || controller.loading() != wasLoading ||
          (phase == 0 && !controller.claimableFor(media))) {
        describe << ": the open was failed (source "
                 << controller.source().toString().toStdString()
                 << ", loading " << controller.loading() << ')';
        return false;
      }
    }
    return true;
  });
}

// A YouTube stream plays through a local file of WAM's own, which holds no
// video. Export and Generate Captions say so before asking where to save;
// a cached download is a local file like any other.
void aStreamIsNotALocalFile(const QString& folder) {
  for (const bool streaming : {true, false}) {
    PlayerController controller;
    Access::setResolved(controller, {QUrl::fromLocalFile(folder + (streaming ? "/a.edl" : "/a.mp4")),
                                     QUrl("https://www.youtube.com/watch?v=aaaaaaaaaaa"), "A", streaming});
    int panels = 0;
    QObject::connect(&controller, &PlayerController::exportSelectionRequested, [&panels] { ++panels; });
    QObject::connect(&controller, &PlayerController::generateCaptionsRequested, [&panels] { ++panels; });
    controller.exportSelection();
    const bool exportTold = controller.lastError().startsWith("Save network media locally");
    controller.generateCaptions();
    const bool captionsTold = controller.lastError().startsWith("Save network media locally");
    expect(panels == (streaming ? 0 : 2) && exportTold == streaming && captionsTold == streaming,
           streaming ? "a stream is refused before the save panels" : "a cached download gets both save panels");
  }
}

}  // namespace

int main(int argc, char** argv) {
  QCoreApplication app(argc, argv);
  // libmpv refuses a non-C numeric locale, which QCoreApplication sets.
  std::setlocale(LC_NUMERIC, "C");
  QTemporaryDir dir;
  wam::StateStore store(std::filesystem::path(dir.path().toStdString()) /
                        "state.tsv");
  wam::qt::AppSettings settings(store);
  {
    PlayerController controller;
    nativeTargetIsLargestGridPointBelowLimit(controller);
    frameStepsLandInTheNeighbouringFrame(controller);
  }
  everyOpenGetsItsOwnWindow();
  sweepNeverOutlivesItsMedia(settings, dir.path());
  newLineageEndsTheScrub();
  frameStepArmedOnlyByItsLiveSettle();
  subtitleLabelsAreDistinct(false);
  subtitleLabelsAreDistinct(true);
  everySubtitleFileListedOnce();
  userActionErrorsNeverFailTheOpen(dir.path());
  aStreamIsNotALocalFile(dir.path());
  if (failures != 0) {
    std::cerr << failures << " controller bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "controller bug properties hold\n";
  return EXIT_SUCCESS;
}
