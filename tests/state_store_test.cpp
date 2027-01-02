#include "state_store.hpp"

#include <algorithm>
#include <barrier>
#include <chrono>
#include <thread>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <optional>
#include <string>

#include "support/expect.hpp"

namespace {

struct FakeCheckpointTimer {
  using Milliseconds = std::chrono::milliseconds;

  void mutate() {
    if (gate.request()) arm();
  }

  void advance(Milliseconds elapsed) {
    const Milliseconds target = now + elapsed;
    while (deadline && *deadline <= target) {
      now = *deadline;
      deadline.reset();
      ++wakeups;
      const bool rearm = gate.checkpoint([&] {
        ++save_calls;
        if (during_save) {
          const auto callback = std::move(during_save);
          during_save = {};
          callback();
        }
        return save_succeeds;
      });
      if (rearm) arm();
    }
    now = target;
  }

  void arm() {
    deadline = now + std::chrono::duration_cast<Milliseconds>(
                         wam::StateCheckpointGate::kInterval);
    ++arm_calls;
  }

  wam::StateCheckpointGate gate;
  Milliseconds now{0};
  std::optional<Milliseconds> deadline;
  std::function<void()> during_save;
  int arm_calls = 0;
  int wakeups = 0;
  int save_calls = 0;
  bool save_succeeds = true;
};
}  // namespace

int main() {
  {
    FakeCheckpointTimer idle;
    idle.advance(std::chrono::seconds(30));
    expect(idle.arm_calls == 0, "blank idle state never arms persistence");
    expect(idle.wakeups == 0, "blank idle 30 seconds has zero timer wakeups");
    expect(idle.save_calls == 0, "blank idle 30 seconds has zero save calls");
  }

  {
    FakeCheckpointTimer active;
    active.mutate();
    active.advance(std::chrono::seconds(5));
    for (int mutation = 0; mutation < 100; ++mutation) active.mutate();
    expect(active.arm_calls == 1,
           "active mutations coalesce without restarting the timer");
    active.advance(std::chrono::seconds(5));
    expect(active.wakeups == 1 && active.save_calls == 1,
           "coalesced mutations produce one checkpoint at ten seconds");
    expect(!active.deadline && !active.gate.timerArmed(),
           "successful checkpoint returns to a fully idle state");
  }

  {
    FakeCheckpointTimer during_save;
    during_save.mutate();
    during_save.during_save = [&] { during_save.mutate(); };
    during_save.advance(std::chrono::seconds(10));
    expect(during_save.save_calls == 1 && during_save.deadline,
           "mutation during save is retained and rearms one timer");
    during_save.advance(std::chrono::seconds(9));
    expect(during_save.save_calls == 1,
           "mutation during save cannot force an early second write");
    during_save.advance(std::chrono::seconds(1));
    expect(during_save.save_calls == 2,
           "mutation during save is persisted at the next checkpoint");
  }

  {
    FakeCheckpointTimer after_save;
    after_save.mutate();
    after_save.advance(std::chrono::seconds(10));
    after_save.mutate();
    expect(after_save.deadline && after_save.arm_calls == 2,
           "mutation immediately after save arms a fresh checkpoint");
    after_save.advance(std::chrono::seconds(10));
    expect(after_save.save_calls == 2,
           "post-save mutation is not lost");
  }

  {
    FakeCheckpointTimer failed;
    failed.save_succeeds = false;
    failed.mutate();
    failed.advance(std::chrono::seconds(10));
    expect(failed.save_calls == 1 && failed.deadline,
           "failed checkpoint remains dirty and retries after ten seconds");
    failed.save_succeeds = true;
    failed.advance(std::chrono::seconds(10));
    expect(failed.save_calls == 2 && !failed.deadline,
           "successful retry clears a failed checkpoint");
  }

  {
    wam::StateCheckpointGate quitting;
    expect(quitting.request(), "quit-time mutation initially arms a timer");
    int flush_calls = 0;
    expect(quitting.flushNow([&] {
             ++flush_calls;
             if (flush_calls == 1) (void)quitting.request();
             return true;
           }),
           "quit-time exact flush succeeds");
    expect(flush_calls == 2,
           "quit-time flush includes a mutation made during its first save");
    expect(!quitting.dirty() && !quitting.timerArmed(),
           "quit-time exact flush leaves no pending checkpoint");
  }

  {
    wam::StateCheckpointGate clean_quit;
    int captures = 0;
    expect(clean_quit.flushNow([&] {
             ++captures;
             return true;
           }),
           "clean quit-time capture succeeds without an armed timer");
    expect(captures == 1,
           "quit always captures live state exactly once when stable");

    wam::StateCheckpointGate failed_quit;
    expect(failed_quit.request(), "failed quit test starts dirty");
    expect(!failed_quit.flushNow([] { return false; }),
           "quit-time save failure is reported");
    expect(failed_quit.dirty() && !failed_quit.timerArmed(),
           "quit-time save failure remains explicitly dirty");
  }

  const auto path = std::filesystem::current_path() / "wam-state-test.tsv";
  std::error_code error;
  std::filesystem::remove(path, error);

  {
    wam::StateStore only_dirty(path);
    wam::StateCheckpointGate gate;
    int disk_writes = 0;
    const auto save_if_dirty = [&] {
      if (!only_dirty.dirty()) return true;
      ++disk_writes;
      return only_dirty.save();
    };

    expect(gate.request(), "clean logical mutation arms one checkpoint");
    expect(!gate.checkpoint(save_if_dirty),
           "clean checkpoint completes without a rearm");
    expect(disk_writes == 0 && !std::filesystem::exists(path),
           "checkpoint performs no disk write while state remains clean");

    only_dirty.state().volume = 91;
    expect(gate.request(), "actual state mutation arms one checkpoint");
    expect(!gate.checkpoint(save_if_dirty),
           "dirty checkpoint completes after its disk write");
    expect(disk_writes == 1 && std::filesystem::exists(path),
           "dirty state produces exactly one disk write");
    std::filesystem::remove(path, error);
  }

  {
    wam::StateStore saved(path);
    saved.remember("last", 42);
    wam::FileMemory remembered;
    remembered.audio_track = 2;
    remembered.subtitle = wam::FileMemory::Subtitle::Off;
    saved.rememberFile("last", remembered);
    require(saved.save(), "save the truncation fixture");
    bool rejected_all = true;
    for (auto size = std::filesystem::file_size(path); size > 0; --size) {
      std::filesystem::resize_file(path, size - 1);
      wam::StateStore truncated(path);
      if (truncated.load() || !truncated.dirty() ||
          !truncated.state().positions.empty() || !truncated.state().file_memories.empty()) {
        rejected_all = false;
        break;
      }
    }
    expect(rejected_all, "every proper prefix of a saved snapshot requires repair");
  }

  {
    std::ofstream(path) << "volume 64\nseek_step 2";
    wam::StateStore legacy(path);
    expect(!legacy.load() && legacy.state().volume == 64 &&
               legacy.state().seek_step_seconds == wam::PersistentState{}.seek_step_seconds,
           "only complete preferences are recovered from a torn legacy record");
  }

  {
    wam::StateStore first_writer(path), second_writer(path);
    first_writer.remember("first", 10);
    second_writer.remember("second", 20);
    std::barrier start(2);
    for (int round = 0; round < 16; ++round) {
      bool first_saved = false;
      std::thread writer([&] {
        start.arrive_and_wait();
        first_saved = first_writer.save();
      });
      start.arrive_and_wait();
      const bool second_saved = second_writer.save();
      writer.join();
      wam::StateStore result(path);
      require(std::filesystem::exists(path), "concurrent saves leave state on disk");
      require(result.load(), "a complete state file survives concurrent saves");
      expect(first_saved && second_saved, "both concurrent saves succeed");
      expect(result.state() == first_writer.state() ||
                 result.state() == second_writer.state(),
             "concurrent saves publish one writer's whole snapshot");
    }
  }

  wam::PersistentState matching_left;
  wam::PersistentState matching_right;
  expect(matching_left == matching_right, "identical persistent states compare equal");
  matching_right.volume = 99;
  expect(matching_left != matching_right,
         "persistent state equality detects preference changes");

  wam::StateStore first(path);
  expect(!first.dirty(), "new state starts clean");
  first.state().volume = 73;
  first.state().performance_profile = 0;
  first.state().appearance_theme = wam::AppearanceTheme::Dark;
  first.state().caption_translation = "zh-TW";
  first.state().seek_step_seconds = 15;
  first.state().window_hugs_video = false;
  first.state().preserve_pitch = false;
  first.state().scroll_gestures = false;
  first.state().speak_subtitles = false;
  first.state().maximum_volume = 400;
  first.state().at_end = wam::AtEnd::Loop;
  first.remember("/tmp/a file.mp4", 42.5);
  first.remember("https://example.com/live", 30.0);
  expect(first.dirty(), "state mutation becomes dirty");
  expect(first.save(), "state saves");
  expect(!first.dirty(), "successful save clears dirty state");

  wam::StateStore second(path);
  expect(second.load(), "state loads");
  expect(!second.dirty(), "successful load establishes clean state");
  expect(second.state().volume == 73, "volume round trips");
  expect(second.state().performance_profile == 0, "profile round trips");
  expect(second.state().caption_translation == "zh-TW",
         "the language captions are translated into survives");
  expect(second.state().appearance_theme == wam::AppearanceTheme::Dark,
         "theme round trips");
  expect(second.state().seek_step_seconds == 15, "seek step round trips");
  expect(second.state().window_hugs_video == false,
         "window hugs video round trips");
  expect(second.state().preserve_pitch == false,
         "preserve pitch round trips");
  expect(second.state().scroll_gestures == false,
         "scroll gestures round trips");
  expect(second.state().speak_subtitles == false,
         "speak subtitles round trips");
  expect(second.state().maximum_volume == 400,
         "maximum volume round trips");
  expect(second.state().at_end == wam::AtEnd::Loop, "what the end of a video does round trips");
  expect(second.positionFor("/tmp/a file.mp4") == 42.5, "position round trips");
  expect(second.positionFor("https://example.com/live") == 0.0,
         "network positions are not persisted");

  {
    std::ofstream legacy(path, std::ios::trunc);
    legacy << "volume 55\nprofile 2\nrestore 1\n";
  }
  wam::StateStore legacy(path);
  expect(legacy.load(), "legacy state loads");
  expect(legacy.state().appearance_theme == wam::AppearanceTheme::Light,
         "legacy state defaults to light theme");
  expect(legacy.state().seek_step_seconds == 5,
         "legacy state without seek_step defaults to five seconds");
  expect(legacy.state().window_hugs_video == true,
         "legacy state without hugs_video defaults on");
  expect(legacy.state().preserve_pitch == true,
         "legacy state without preserve_pitch defaults on");
  expect(legacy.state().scroll_gestures == true,
         "legacy state without scroll_gestures defaults on");
  expect(legacy.state().speak_subtitles == true,
         "legacy state without speak_subtitles defaults on");
  expect(legacy.state().maximum_volume == 200,
         "legacy state without max_volume defaults to 200 percent");
  expect(legacy.state().at_end == wam::AtEnd::Stop,
         "legacy state without at_end stops at the end of a file");
  {
    std::ofstream old_default(path, std::ios::trunc);
    old_default << "volume 80\nauto_advance 1\nposition \"/m/a.mp4\" 12\n";
  }
  wam::StateStore upgraded(path);
  expect(upgraded.load() && upgraded.state().at_end == wam::AtEnd::Stop && upgraded.state().positions.size() == 1,
         "the old default that every file carries is not taken for a choice");
  for (const int stored : {-1, 0, 1, 2, 3}) {
    { std::ofstream file(path, std::ios::trunc); file << "volume 80\nat_end " << stored << '\n'; }
    wam::StateStore ends(path);
    const auto meant = stored == 1 ? wam::AtEnd::Next : stored == 2 ? wam::AtEnd::Loop : wam::AtEnd::Stop;
    expect(ends.load() && ends.state().at_end == meant, "at_end " + std::to_string(stored));
  }

  {
    std::ofstream out_of_range(path, std::ios::trunc);
    out_of_range << "volume 80\nseek_step 999\n";
  }
  wam::StateStore out_of_range(path);
  expect(out_of_range.load(), "out-of-range seek step still loads");
  expect(out_of_range.state().seek_step_seconds == 60,
         "seek step above the bound clamps to sixty seconds");

  {
    std::ofstream max_volume(path, std::ios::trunc);
    // 500% is above the native gain stage's own ceiling and 50% is below the
    // "no amplification" floor; both are bounded rather than rejected. The
    // 350% volume proves the volume record is not clamped to 200 on the way
    // in, which would silently un-boost a window the user had pushed there
    // under a 400% maximum.
    max_volume << "volume 350\nmax_volume 500\n";
  }
  wam::StateStore max_volume_high(path);
  expect(max_volume_high.load(), "out-of-range max volume still loads");
  expect(max_volume_high.state().maximum_volume == 400,
         "max volume above the engine ceiling clamps to 400 percent");
  expect(max_volume_high.state().volume == 350,
         "a boosted level inside the widened range survives a round trip");

  {
    std::ofstream max_volume(path, std::ios::trunc);
    max_volume << "volume 80\nmax_volume 50\n";
  }
  wam::StateStore max_volume_low(path);
  expect(max_volume_low.load(), "below-range max volume still loads");
  expect(max_volume_low.state().maximum_volume == 100,
         "max volume below unity clamps to 100 percent");

  {
    std::ofstream below_range(path, std::ios::trunc);
    below_range << "volume 81\nseek_step 0\n";
  }
  wam::StateStore below_range(path);
  expect(below_range.load(), "below-range seek step still loads");
  expect(below_range.state().seek_step_seconds == 1,
         "seek step below the bound clamps to one second");

  {
    std::ofstream numeric(path, std::ios::trunc);
    numeric << "theme 2\n";
  }
  wam::StateStore numeric(path);
  expect(numeric.load(), "numeric theme state loads");
  expect(numeric.state().appearance_theme == wam::AppearanceTheme::System,
         "numeric system theme remains compatible");

  {
    std::ofstream invalid(path, std::ios::trunc);
    invalid << "theme ultraviolet\nvolume 61\n";
  }
  wam::StateStore invalid(path);
  expect(!invalid.load(), "invalid theme reports a corrupt state file");
  expect(invalid.state().appearance_theme == wam::AppearanceTheme::Light,
         "invalid theme safely falls back to light");
  expect(invalid.state().volume == 61,
         "invalid theme does not prevent later settings from loading");
  expect(invalid.state().positions.empty(),
         "corrupt state discards expendable resume positions");
  expect(invalid.dirty(), "corrupt state is marked for canonical rewrite");

  {
    std::ofstream bounded(path, std::ios::trunc);
    bounded << "volume 64\nprofile 2\nrestore 0\ntheme dark\n";
    for (std::size_t index = 0; index < wam::StateStore::kMaxPositions;
         ++index)
      bounded << "position \"/tmp/" << index << ".mp4\" " << index << '\n';
  }
  wam::StateStore bounded(path);
  expect(bounded.load(), "maximum-size position cache loads");
  expect(bounded.state().positions.size() == wam::StateStore::kMaxPositions,
         "load accepts exactly the save position bound");

  {
    std::ofstream excessive(path, std::ios::trunc);
    excessive << "volume 65\nprofile 0\nrestore 0\ntheme system\n";
    for (std::size_t index = 0; index <= wam::StateStore::kMaxPositions;
         ++index)
      excessive << "position \"/tmp/" << index << ".mkv\" " << index
                << '\n';
  }
  wam::StateStore excessive(path);
  expect(!excessive.load(), "excess position records are rejected");
  expect(excessive.state().volume == 65,
         "position overflow preserves volume preference");
  expect(excessive.state().performance_profile == 0,
         "position overflow preserves performance preference");
  expect(!excessive.state().restore_positions,
         "position overflow preserves restore preference");
  expect(excessive.state().appearance_theme == wam::AppearanceTheme::System,
         "position overflow preserves appearance preference");
  expect(excessive.state().positions.empty(),
         "position overflow discards the entire resume cache");

  {
    std::ofstream corrupt(path, std::ios::trunc);
    corrupt << "volume 66\nposition \"unterminated 42\ntheme dark\nprofile 2\n";
  }
  wam::StateStore corrupt(path);
  expect(!corrupt.load(), "malformed position reports corrupt input");
  expect(corrupt.state().volume == 66,
         "malformed position preserves earlier core preferences");
  expect(corrupt.state().appearance_theme == wam::AppearanceTheme::Dark,
         "malformed position does not block later core preferences");
  expect(corrupt.state().performance_profile == 2,
         "parsing continues after a bounded malformed record");
  expect(corrupt.state().positions.empty(),
         "malformed cache does not retain partial positions");

  {
    std::ofstream oversized(path, std::ios::trunc | std::ios::binary);
    oversized << "volume 67\nprofile 0\nrestore 0\ntheme system\n";
    const std::string chunk(4096, 'x');
    std::uintmax_t written = 0;
    while (written <= wam::StateStore::kMaxFileBytes) {
      oversized.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
      written += chunk.size();
    }
  }
  wam::StateStore oversized(path);
  expect(!oversized.load(), "oversized state file is rejected");
  expect(oversized.state().volume == 67,
         "oversized cache preserves volume preference");
  expect(oversized.state().performance_profile == 0,
         "oversized cache preserves performance preference");
  expect(!oversized.state().restore_positions,
         "oversized cache preserves restore preference");
  expect(oversized.state().appearance_theme == wam::AppearanceTheme::System,
         "oversized cache preserves appearance preference");

  {
    std::ofstream first_load(path, std::ios::trunc);
    first_load << "volume 68\nprofile 2\ntheme dark\n"
                  "position \"/tmp/old.mp4\" 18\n";
  }
  wam::StateStore repeated(path);
  expect(repeated.load(), "first load for repeated-load reset succeeds");
  expect(repeated.positionFor("/tmp/old.mp4") == 18.0,
         "first repeated load installs its resume cache");
  {
    std::ofstream second_load(path, std::ios::trunc);
    second_load << "profile 0\n";
  }
  expect(repeated.load(), "second load on one store succeeds");
  expect(repeated.state().volume == 100,
         "second load resets an omitted volume to its default");
  expect(repeated.state().performance_profile == 0,
         "second load installs its replacement profile");
  expect(repeated.state().appearance_theme == wam::AppearanceTheme::Light,
         "second load resets an omitted theme to its default");
  expect(repeated.state().seek_step_seconds == 5,
         "second load resets an omitted seek step to its default");
  expect(repeated.state().window_hugs_video == true,
         "second load resets an omitted hugs_video to its default");
  expect(repeated.state().preserve_pitch == true,
         "second load resets an omitted preserve_pitch to its default");
  expect(repeated.state().scroll_gestures == true,
         "second load resets an omitted scroll_gestures to its default");
  expect(repeated.state().positions.empty(),
         "second load replaces rather than accumulates positions");
  expect(!repeated.dirty(),
         "successful replacement load establishes a clean baseline");

  {
    const std::string decoded_source(wam::StateStore::kMaxSourceBytes + 1U,
                                     '\\');
    std::ofstream decoded_oversize(path, std::ios::trunc);
    decoded_oversize << "position " << std::quoted(decoded_source)
                     << " 30\nvolume 69\n";
  }
  wam::StateStore decoded_oversize(path);
  expect(!decoded_oversize.load(),
         "4097-byte decoded source is rejected within the line budget");
  expect(decoded_oversize.state().positions.empty(),
         "oversize decoded source cannot enter the resume cache");
  expect(decoded_oversize.state().volume == 69,
         "oversize decoded source preserves later core preferences");

  {
    std::ofstream carriage_source(path, std::ios::trunc | std::ios::binary);
    carriage_source << "volume 70\nposition \"/tmp/movie\rprofile 0.mp4\" 30\n"
                       "theme dark\n";
  }
  wam::StateStore carriage_source(path);
  expect(!carriage_source.load(),
         "literal carriage return in a decoded source is rejected");
  expect(carriage_source.state().positions.empty(),
         "carriage-return source cannot enter the resume cache");
  expect(carriage_source.state().volume == 70 &&
             carriage_source.state().appearance_theme ==
                 wam::AppearanceTheme::Dark,
         "carriage-return rejection preserves core preference recovery");

  {
    std::ofstream nul_source(path, std::ios::trunc | std::ios::binary);
    constexpr char prefix[] = "volume 71\nposition \"/tmp/movie";
    constexpr char suffix[] = "theme dark.mp4\" 30\n";
    nul_source.write(prefix, static_cast<std::streamsize>(sizeof(prefix) - 1U));
    nul_source.put('\0');
    nul_source.write(suffix, static_cast<std::streamsize>(sizeof(suffix) - 1U));
  }
  wam::StateStore nul_source(path);
  expect(!nul_source.load(), "literal NUL in a source record is rejected");
  expect(nul_source.state().positions.empty(),
         "NUL source cannot enter the resume cache");
  expect(nul_source.state().volume == 71,
         "NUL rejection preserves core preferences parsed beforehand");

  {
    std::ofstream comma_decimal(path, std::ios::trunc);
    comma_decimal << "volume 72\nposition \"/tmp/comma.mp4\" 12,5\n"
                     "theme system\n";
  }
  wam::StateStore comma_decimal(path);
  expect(!comma_decimal.load(),
         "classic-locale parser rejects comma decimal syntax");
  expect(comma_decimal.state().positions.empty(),
         "comma decimal cannot enter the resume cache");
  expect(comma_decimal.state().volume == 72 &&
             comma_decimal.state().appearance_theme ==
                 wam::AppearanceTheme::System,
         "comma decimal rejection preserves core preference recovery");

  {
    std::ofstream numeric_suffix(path, std::ios::trunc);
    numeric_suffix << "volume 74\nposition \"/tmp/suffix.mp4\" 12seconds\n"
                      "profile 0\n";
  }
  wam::StateStore numeric_suffix(path);
  expect(!numeric_suffix.load(), "numeric suffix is rejected");
  expect(numeric_suffix.state().positions.empty(),
         "suffixed number cannot enter the resume cache");
  expect(numeric_suffix.state().volume == 74 &&
             numeric_suffix.state().performance_profile == 0,
         "numeric suffix rejection preserves core preference recovery");

  wam::StateStore non_finite(path);
  non_finite.remember("/tmp/not-a-position.mp4",
                      std::numeric_limits<double>::quiet_NaN());
  expect(non_finite.state().positions.empty(),
         "non-finite resume position is ignored");

  wam::StateStore injected(path);
  injected.remember("/tmp/movie\nvolume 0\n.mp4", 30.0);
  injected.remember("/tmp/movie\rprofile 0.mp4", 30.0);
  injected.remember(std::string("/tmp/movie\0theme dark.mp4", 25), 30.0);
  expect(injected.state().positions.empty(),
         "line delimiters and NUL cannot enter the resume cache");
  injected.state().positions["/tmp/direct\nrestore 0\n.mp4"].seconds = 30.0;
  expect(!injected.save(),
         "direct LF mutation cannot serialize an injected record");
  expect(injected.dirty(), "failed LF serialization remains dirty");
  injected.state().positions.clear();
  injected.state().positions["/tmp/direct\rprofile 0.mp4"].seconds = 30.0;
  expect(!injected.save(),
         "direct CR mutation cannot serialize an injected record");
  expect(injected.dirty(), "failed CR serialization remains dirty");
  injected.state().positions.clear();
  injected.state().positions[std::string("/tmp/direct\0theme dark.mp4", 26)]
      .seconds = 30.0;
  expect(!injected.save(),
         "direct NUL mutation cannot serialize an injected record");
  expect(injected.dirty(), "failed NUL serialization remains dirty");

  {
    wam::StateStore recency(path);
    const auto key = [](std::size_t index) {
      return "/tmp/resume-" + std::to_string(index) + ".mp4";
    };
    for (std::size_t index = 0; index < wam::StateStore::kMaxPositions;
         ++index)
      recency.remember(key(index), 10.0 + static_cast<double>(index));
    recency.remember(key(0), 99.0);
    recency.remember(key(1000), 20.0);
    expect(recency.positionFor(key(1000)) == 20.0,
           "a full resume cache keeps the position just remembered");
    expect(recency.positionFor(key(0)) == 99.0,
           "refreshing an entry protects it from eviction");
    expect(recency.positionFor(key(1)) == 0.0,
           "a full resume cache evicts the least recently remembered entry");
    expect(recency.state().positions.size() ==
               wam::StateStore::kMaxPositions,
           "eviction keeps the cache at its bound");
    expect(recency.save(), "recency cache saves");

    wam::StateStore reloaded(path);
    expect(reloaded.load(), "recency cache loads");
    reloaded.remember(key(1001), 30.0);
    expect(reloaded.positionFor(key(1001)) == 30.0 &&
               reloaded.positionFor(key(2)) == 0.0 &&
               reloaded.positionFor(key(1000)) == 20.0,
           "recency order survives a save and load");
  }

  {
    // Open Recent: newest first, deduplicated, capped, local only.
    wam::StateStore recent(path);
    for (int i = 0; i < 14; ++i) recent.noteRecent("/m/" + std::to_string(i) + ".mkv");
    recent.noteRecent("/m/5.mkv");
    recent.noteRecent("https://example.com/live.m3u8");
    recent.noteRecent(std::string(wam::StateStore::kMaxSourceBytes + 1U, 'x'));
    recent.noteRecent("/m/with\nnewline.mkv");
    const auto& files = recent.state().recent_files;
    expect(files.size() == wam::StateStore::kMaxRecentFiles, "recent files are capped");
    expect(files.front() == "/m/5.mkv" && files[1] == "/m/13.mkv" && files.back() == "/m/4.mkv",
           "a reopened file moves to the front and the oldest fall off");
    recent.forgetRecent("/m/13.mkv");
    expect(files.size() == wam::StateStore::kMaxRecentFiles - 1 && files[1] == "/m/12.mkv",
           "a missing file can be pruned");
    recent.noteRecent("/m/a \"quoted\" \\ name.mkv");
    expect(recent.save(), "recent files save");
    wam::StateStore loaded(path);
    expect(loaded.load() && loaded.state().recent_files == recent.state().recent_files,
           "recent files round trip in order, quotes and backslashes included");
    loaded.clearRecent();
    expect(loaded.state().recent_files.empty() && loaded.dirty(), "Clear Menu empties the list");
  }

  {
    // Corrupt recent records: each invalidates the cache data, keeps prefs.
    const std::string oversize(wam::StateStore::kMaxSourceBytes + 1U, 'r');
    const std::string cases[] = {
        "volume 61\nrecent \"" + oversize + "\"\nposition \"/m/p.mkv\" 30\n",
        "volume 61\nrecent \"/m/unterminated.mkv\nposition \"/m/p.mkv\" 30\n",
        "volume 61\nrecent \"/m/a.mkv\" trailing\nposition \"/m/p.mkv\" 30\n",
        "volume 61\nrecent \"\"\nposition \"/m/p.mkv\" 30\n",
    };
    for (const std::string& text : cases) {
      { std::ofstream corrupt(path, std::ios::trunc | std::ios::binary); corrupt << text; }
      wam::StateStore corrupt(path);
      expect(!corrupt.load(), "a corrupt recent record fails the load");
      expect(corrupt.state().recent_files.empty() && corrupt.state().positions.empty(),
             "a corrupt recent record discards the cache data");
      expect(corrupt.state().volume == 61, "a corrupt recent record keeps preferences");
    }
    {
      std::ofstream many(path, std::ios::trunc);
      for (std::size_t i = 0; i <= wam::StateStore::kMaxRecentFiles; ++i)
        many << "recent \"/m/" << i << ".mkv\"\n";
    }
    wam::StateStore many(path);
    expect(!many.load() && many.state().recent_files.empty(),
           "more recent records than WAM ever writes are rejected");
  }

  {
    // Per-file memory: round trip, LRU caps, clamps on load, corrupt records.
    wam::StateStore store(path);
    wam::FileMemory memory;
    memory.audio_track = 1;
    memory.audio_number = 0x101;
    memory.subtitle = wam::FileMemory::Subtitle::File;
    memory.subtitle_file = "movie \"fr\".srt";
    memory.subtitle_delay = -1.5;
    memory.volume = 70;
    memory.speed = 1.25;
    memory.loop_start = 3.25;
    memory.loop_end = 9.5;
    memory.rotation = 270;
    memory.flip_vertical = true;
    store.state().remember_volume = true;
    store.state().remember_rotation = true;
    store.rememberFile("/m/movie.mkv", memory);
    wam::FileMemory own;
    own.subtitle = wam::FileMemory::Subtitle::Embedded;
    own.subtitle_index = 1;
    own.subtitle_number = 18446744073709551615U;
    store.rememberFile("/m/own.mkv", own);
    wam::FileMemory off;
    off.subtitle = wam::FileMemory::Subtitle::Off;
    store.rememberFile("/m/other.mp4", off);
    store.rememberFile("https://example.com/a.mp4", memory);
    expect(store.state().file_memories.size() == 3, "network sources are not remembered");
    expect(store.save(), "memories save");
    wam::StateStore loaded(path);
    expect(loaded.load(), "memories load");
    const wam::FileMemory* back = loaded.memoryFor("/m/movie.mkv");
    expect(back && back->audio_track == 1 && back->audio_number == 0x101 &&
               back->subtitle == wam::FileMemory::Subtitle::File &&
               back->subtitle_file == "movie \"fr\".srt" && back->subtitle_delay == -1.5 &&
               back->volume == 70 && back->speed == 1.25 && back->loop_start == 3.25 &&
               back->loop_end == 9.5 && back->rotation == 270 && !back->flip_horizontal && back->flip_vertical,
           "a memory round-trips every field");
    const wam::FileMemory* numbered = loaded.memoryFor("/m/own.mkv");
    expect(numbered && numbered->subtitle_index == 1 && numbered->subtitle_number == own.subtitle_number,
           "a subtitle track keeps its number");
    {
      std::ifstream saved(path);
      const std::string text{std::istreambuf_iterator<char>(saved), {}};
      expect(text.find("memory \"/m/own.mkv\" -1 0 2 1 0 -1 0 \"\"\nsubtitle \"/m/own.mkv\" 18446744073709551615\n") !=
                 std::string::npos,
             "in a record of its own, which an older WAM passes over");
    }
    expect(loaded.memoryFor("/m/other.mp4") &&
               loaded.memoryFor("/m/other.mp4")->subtitle == wam::FileMemory::Subtitle::Off,
           "an Off subtitle choice round-trips");
    expect(loaded.memoryFor("/m/other.mp4") && loaded.memoryFor("/m/other.mp4")->loop_end == -1.0,
           "a file without a loop has none after a reload");
    {
      // An older WAM refuses a memory record with a field it does not know,
      // and every resume position with it. It skips a whole unknown record.
      std::ifstream saved(path);
      const std::string text{std::istreambuf_iterator<char>(saved), {}};
      expect(text.find("1.25 \"movie \\\"fr\\\".srt\"\nloop \"/m/movie.mkv\" 3.25 9.5\n"
                       "rotation \"/m/movie.mkv\" 270 0 1\n") != std::string::npos &&
                 text.find("rotation \"/m/other.mp4\"") == std::string::npos,
             "the loop and the turn are records of their own after the memory's: " + text);
    }
    expect(loaded.state().remember_volume && !loaded.state().remember_speed && loaded.state().remember_rotation,
           "the remember preferences round-trip");
    expect(!loaded.dirty(), "a loaded memory store is clean");
    loaded.rememberFile("/m/other.mp4", *loaded.memoryFor("/m/other.mp4"));
    expect(!loaded.dirty(), "re-remembering the newest memory unchanged keeps the store clean");

    memory.subtitle_file = "line\nbreak.srt";
    loaded.rememberFile("/m/movie.mkv", memory);
    loaded.state().remember_speed = true;
    expect(loaded.save(), "a subtitle basename cannot block the settings checkpoint");
    wam::StateStore reopened(path);
    expect(reopened.load() && reopened.state().remember_speed, "unrelated preference survives");
    const auto* sanitized = reopened.memoryFor("/m/movie.mkv");
    expect(sanitized && sanitized->audio_track == 1 && sanitized->subtitle_file.empty() &&
               sanitized->subtitle == wam::FileMemory::Subtitle::Unset,
           "only the unrepresentable subtitle choice is discarded");

    // The output device choice round-trips; an unterminated one is corrupt.
    loaded.state().output_device_uid = "AppleUSBAudioEngine:Vendor:Thing:1234:1,2";
    loaded.state().output_device_name = "Desk \"DAC\"";
    expect(loaded.save(), "the output device saves");
    wam::StateStore device(path);
    expect(device.load() && device.state().output_device_uid == "AppleUSBAudioEngine:Vendor:Thing:1234:1,2" &&
               device.state().output_device_name == "Desk \"DAC\"",
           "the output device round-trips");
    { std::ofstream bad(path, std::ios::trunc); bad << "volume 61\noutput_device \"x\n"; }
    wam::StateStore badDevice(path);
    expect(!badDevice.load() && badDevice.state().output_device_uid.empty() && badDevice.state().volume == 61,
           "a corrupt output device record is dropped, preferences kept");

    // Count cap: the least recently used goes first.
    wam::StateStore many(path);
    for (std::size_t i = 0; i < wam::StateStore::kMaxFileMemories + 5; ++i)
      many.rememberFile("/m/" + std::to_string(i) + ".mkv", off);
    many.rememberFile("/m/0.mkv", off);  // 0..4 were evicted; this evicts 5
    expect(many.state().file_memories.size() == wam::StateStore::kMaxFileMemories,
           "memories are capped by count");
    expect(!many.memoryFor("/m/1.mkv") && !many.memoryFor("/m/5.mkv") && many.memoryFor("/m/6.mkv") &&
               many.memoryFor("/m/0.mkv"),
           "the least recently used memory is evicted first");
    for (const auto& [key, memory] : many.state().file_memories)
      many.remember(key, 123.125);
    expect(many.save(), "full track and position caches save");
    const auto savedBytes = std::filesystem::file_size(path);
    std::cout << "200 remembered files and positions: " << savedBytes << " bytes\n";
    wam::StateStore full(path);
    expect(savedBytes < wam::StateStore::kMaxFileBytes / 8 && full.load() &&
               full.state().file_memories.size() == 200 && full.state().positions.size() == 200,
           "200 remembered files fit comfortably and reload from a framed snapshot");
    // Byte cap: long keys evict by size before the count cap is reached.
    wam::StateStore big(path);
    const std::string folder(3000, 'd');
    for (int i = 0; i < 150; ++i) big.rememberFile("/" + folder + "/" + std::to_string(i), off);
    std::size_t bytes = 0;
    for (const auto& [key, value] : big.state().file_memories) bytes += key.size() + value.subtitle_file.size() + 64;
    expect(bytes <= wam::StateStore::kMaxFileMemoryBytes && big.state().file_memories.size() < 150 &&
               big.memoryFor("/" + folder + "/149"),
           "memories are capped by bytes, newest kept");

#ifdef _WIN32
    big.rememberQueue({"C:/Videos/first.mkv", "D:/Videos/second.mp4"}, 1);
    expect(big.save() && big.load() && big.state().saved_queue.size() == 2 &&
               big.state().saved_queue_current == 1, "drive-letter queue entries survive reopening");
#endif

    // Clamps on load: out-of-range numbers are pulled into range.
    {
      std::ofstream clamp(path, std::ios::trunc);
      clamp << "memory \"/m/c.mkv\" 9223372036854775807 7 2 2147483647 -99 9000 99 \"\"\n"
            << "memory \"/m/d.mkv\" -5 3 3 0 0 -7 0 \"../escape.srt\"\n"
            << "subtitle \"/m/c.mkv\" x\nsubtitle \"/m/d.mkv\" 4\nsubtitle \"/m/unknown.mkv\" 4\n"
            << "loop \"/m/c.mkv\" 9 3\nloop \"/m/d.mkv\" -1 3\nloop \"/m/unknown.mkv\" 1 3\n";
    }
    wam::StateStore clamps(path);
    expect(clamps.load(), "clamped memories still load");
    const wam::FileMemory* c = clamps.memoryFor("/m/c.mkv");
    expect(c && c->audio_track == wam::kMaximumRememberedTrack &&
               c->subtitle == wam::FileMemory::Subtitle::Embedded &&
               c->subtitle_number == 0 &&
               c->subtitle_index == wam::kMaximumRememberedTrack && c->subtitle_delay == -60.0 &&
               c->volume == wam::kMaximumVolumePercent && c->speed == 4.0 && c->loop_end == -1.0,
           "memory fields are clamped on load");
    const wam::FileMemory* d = clamps.memoryFor("/m/d.mkv");
    expect(d && d->audio_track == -1 && d->audio_number == 0 &&
               d->subtitle_number == 0 &&
               d->subtitle == wam::FileMemory::Subtitle::Unset && d->subtitle_file.empty() &&
               d->volume == -1 && d->speed == 0.0 && d->loop_start == -1.0 && d->loop_end == -1.0,
           "a subtitle path that leaves the folder is dropped, unset stays unset");

    // A turn WAM does not make, or cannot read, is none. It costs only itself.
    for (const char* turn : {"90 1 0", "45 0 0", "-90 0 0", "450 0 0", "x 0 0", "90", "90 0", "90 0 0 1", "90 2 7", ""}) {
      {
        std::ofstream turned(path, std::ios::trunc);
        turned << "volume 61\nposition \"/m/t.mkv\" 30\nmemory \"/m/t.mkv\" 1 2 0 0 0 80 1 \"\"\nrotation \"/m/t.mkv\" "
               << turn << "\nrotation \"/m/unknown.mkv\" 90 0 0\n";
      }
      wam::StateStore turned(path);
      expect(turned.load() && turned.state().positions.size() == 1, std::string("loads with the turn ") + turn);
      const wam::FileMemory* t = turned.memoryFor("/m/t.mkv");
      const bool good = std::string_view(turn) == "90 1 0";
      expect(t && t->volume == 80 && t->rotation == (good || std::string_view(turn) == "90 2 7" ? 90 : 0) &&
                 t->flip_horizontal == good && !t->flip_vertical,
             std::string("the turn ") + turn + " is read as meant or not at all");
    }

    // Corrupt records: the cache data goes, preferences stay.
    const std::string corrupt_cases[] = {
        "volume 61\nmemory \"/m/a.mkv\" 1 2 3\nposition \"/m/p.mkv\" 30\n",
        "volume 61\nmemory \"/m/a.mkv\" 1 2 0 0 nan 1 1 \"\"\n",
        "volume 61\nmemory \"/m/a.mkv\" 1 -2 0 0 0 1 1 \"\"\n",
        "volume 61\nmemory \"/m/a.mkv\" 1 2 0 0 0 1 1 \"\" extra\n",
        "volume 61\nmemory \"/m/a.mkv\" 1 2 0 0 0 1 1 \"unterminated\n",
        "volume 61\nmemory \"\" 1 2 0 0 0 1 1 \"\"\n",
        "volume 61\nmemory \"/m/a.mkv\" 1 2 0 0 0 1 1 \"\"\nloop \"/m/a.mkv\" 1\n",
    };
    for (const std::string& text : corrupt_cases) {
      { std::ofstream corrupt(path, std::ios::trunc | std::ios::binary); corrupt << text; }
      wam::StateStore corrupt(path);
      expect(!corrupt.load(), "a corrupt memory record fails the load: " + text);
      expect(corrupt.state().file_memories.empty() && corrupt.state().positions.empty(),
             "a corrupt memory record discards the cache data");
      expect(corrupt.state().volume == 61, "a corrupt memory record keeps preferences");
    }
    {
      std::ofstream excess(path, std::ios::trunc);
      for (std::size_t i = 0; i <= wam::StateStore::kMaxFileMemories; ++i)
        excess << "memory \"/m/" << i << ".mkv\" -1 0 1 0 0 -1 0 \"\"\n";
    }
    wam::StateStore excess(path);
    expect(!excess.load() && excess.state().file_memories.empty(),
           "more memory records than WAM ever writes are rejected");
  }

  {
    // The remembered queue: off by default, capped around the playing entry,
    // local paths only, and dropped with the other cache data on corruption.
    wam::StateStore queue(path);
    expect(!queue.state().remember_queue && queue.state().saved_queue.empty(),
           "the queue is not remembered by default");
    std::vector<std::string> entries;
    for (std::size_t i = 0; i < wam::StateStore::kMaxSavedQueue + 50; ++i)
      entries.push_back("/q/" + std::to_string(i) + ".mkv");
    entries.insert(entries.begin() + 3, "https://example.com/stream.m3u8");
    entries.insert(entries.begin() + 4, "/q/with\nnewline.mkv");
    queue.state().remember_queue = true;
    queue.rememberQueue(entries, static_cast<int>(entries.size()) - 1);
    const auto& saved = queue.state().saved_queue;
    expect(saved.size() == wam::StateStore::kMaxSavedQueue, "the saved queue is capped");
    expect(saved[static_cast<std::size_t>(queue.state().saved_queue_current)] == entries.back(),
           "the capped window keeps the playing entry");
    expect(std::none_of(saved.begin(), saved.end(),
                        [](const std::string& s) { return s.front() != '/' || s.find('\n') != std::string::npos; }),
           "URLs and unstorable paths are not saved");
    expect(queue.save(), "the queue saves");
    wam::StateStore loaded(path);
    expect(loaded.load() && loaded.state().remember_queue && loaded.state().saved_queue == saved &&
               loaded.state().saved_queue_current == queue.state().saved_queue_current,
           "the queue round trips with its playing index");
    {
      std::ofstream corrupt(path, std::ios::trunc);
      corrupt << "volume 33\nremember_queue 1\nqueue_current 1\nqueue \"/q/a.mkv\"\nqueue \"relative.mkv\"\n";
    }
    wam::StateStore corrupt(path);
    expect(!corrupt.load() && corrupt.state().saved_queue.empty() && corrupt.state().volume == 33 &&
               corrupt.state().remember_queue,
           "a corrupt queue record drops the queue and keeps preferences");
    {
      std::ofstream stale(path, std::ios::trunc);
      stale << "queue_current 9\nqueue \"/q/a.mkv\"\n";
    }
    wam::StateStore stale(path);
    expect(stale.load() && stale.state().saved_queue_current == 0, "an out-of-range playing index clamps");
  }

  std::filesystem::remove(path, error);
  std::cout << "state store tests passed\n";
  return failures == 0 ? 0 : 1;
}
