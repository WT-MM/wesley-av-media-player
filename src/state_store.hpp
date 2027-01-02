#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

namespace wam {

// The ranges of the persisted preferences, stated once: the loader,
// AppSettings, the controllers and the Preferences panel all clamp to these.
inline constexpr int kMinimumSeekStepSeconds = 1;
inline constexpr int kMaximumSeekStepSeconds = 60;
// 100% is unity: the lowest the maximum-volume setting may go, and the level
// a new window is capped at.
inline constexpr int kUnityVolumePercent = 100;
// The engines' own gain ceiling (the native gain stage's kMaximumGain, mpv's
// volume-max=400).
inline constexpr int kMaximumVolumePercent = 400;
// Text subtitles: size as a percentage of WAM's default (which already
// follows the window, and on top of which the system caption style scales),
// and a raise above the default bottom position in percent of the window's
// height. Steps are the menu's Bigger/Smaller and Raise/Lower.
inline constexpr int kMinimumSubtitleScalePercent = 50;
inline constexpr int kMaximumSubtitleScalePercent = 300;
inline constexpr int kSubtitleScaleStepPercent = 10;
inline constexpr int kMaximumSubtitleRaisePercent = 40;
inline constexpr int kSubtitleRaiseStepPercent = 2;

enum class AppearanceTheme {
  Light = 0,
  Dark = 1,
  System = 2,
};

// What the end of a video does (PersistentState::at_end), by the number the
// state file stores. An unknown one (a newer WAM's) reads as Stop.
enum class AtEnd {
  // The last frame stays on screen.
  Stop = 0,
  // The next media file in the folder plays, in natural order.
  Next = 1,
  // The video starts again.
  Loop = 2,
};
[[nodiscard]] constexpr AtEnd atEnd(int value) noexcept {
  return value == 1 ? AtEnd::Next : value == 2 ? AtEnd::Loop : AtEnd::Stop;
}

// A remembered resume position. `used` orders entries by recency (larger is
// newer) so a full cache evicts the least recently remembered entry; the file
// stores entries oldest first and load() renumbers them in that order.
struct ResumePosition {
  double seconds = 0.0;
  std::uint64_t used = 0;

  bool operator==(const ResumePosition&) const = default;
};

// What WAM remembers about one file besides its resume position: the audio
// and subtitle choice, the subtitle delay and (behind their preferences) the
// volume, speed and the viewer's turn of the picture. Every field has an "unset" value, so a record only says
// what was actually chosen. `used` is LRU order, as ResumePosition's.
struct FileMemory {
  enum class Subtitle : int {
    Unset = 0,
    Off = 1,
    // A track the file itself carries: `subtitle_number`.
    Embedded = 2,
    // A filename beside the media, or an absolute path to an external subtitle.
    File = 3,
    // The captions inside the video stream, listed once the first one plays.
    ClosedCaptions = 4,
  };
  // A track is known by its number in the file (media::AudioTrackInfo). Its
  // place among its kind counts only where the number is 0, which an older WAM
  // wrote, or is not in the file. Audio -1: unset.
  int audio_track = -1;
  std::uint64_t audio_number = 0;
  Subtitle subtitle = Subtitle::Unset;
  int subtitle_index = 0;
  // Saved as a record of its own (`subtitle`), like the loop below.
  std::uint64_t subtitle_number = 0;
  std::string subtitle_file;
  double subtitle_delay = 0.0;
  // Percent, -1 unset.
  int volume = -1;
  // Playback rate, 0 unset.
  double speed = 0.0;
  // The A-B loop in seconds, both -1 unset. Saved as a record of its own
  // (`loop`): an older WAM skips a record it does not know, and refuses a
  // `memory` record with more fields than it knows.
  double loop_start = -1.0;
  double loop_end = -1.0;
  // View > Rotate / Flip: 0, 90, 180 or 270 clockwise, and the mirrors. Also
  // a record of its own (`rotation`), only for a turned picture.
  int rotation = 0;
  bool flip_horizontal = false;
  bool flip_vertical = false;
  std::uint64_t used = 0;

  bool operator==(const FileMemory&) const = default;
};

// The bounds a FileMemory is clamped to, stated once.
// Ordinal in the route's inventory. mpv may expose more streams than the
// native demuxers admit. The maximum list length is a signed int.
inline constexpr int kMaximumRememberedTrack = std::numeric_limits<int>::max() - 1;
inline constexpr double kMaximumRememberedSubtitleDelay = 60.0;
inline constexpr double kMinimumRememberedSpeed = 0.25;
inline constexpr double kMaximumRememberedSpeed = 4.0;

struct PersistentState {
  int volume = 100;
  int performance_profile = 1;
  bool restore_positions = true;
  AppearanceTheme appearance_theme = AppearanceTheme::Light;
  // Left/Right arrow (and the transport's skip buttons) step by this many
  // seconds. Whole seconds only, clamped to [1, 60]; the Preferences window
  // offers 5/10/15/30 as one-click presets plus free entry across that range.
  int seek_step_seconds = 5;
  // QuickTime-style floating window: when true, the windowed (non-fullscreen)
  // frame is continuously kept at the current video's aspect ratio so
  // playback never shows letterbox bars, re-snapping after any resize that
  // would otherwise leave one. Default on, since that is the behavior the
  // Preferences window frames as the norm; off restores free-form resizing
  // where bars can appear. Fullscreen is unaffected either way.
  bool window_hugs_video = true;
  // Live playback only: when true, speeds other than 1x keep the original
  // pitch (time stretching); when false they behave like classic varispeed,
  // where pitch rises and falls with the speed. Default on. Quick Edit's
  // export-scoped preserve pitch is a separate, per-export choice and is
  // deliberately not this.
  bool preserve_pitch = true;
  // Pointer-scroll gestures over the video surface: vertical scroll changes
  // that window's volume, horizontal scroll sweeps its timeline. Default on,
  // matching VLC and IINA. Off leaves the video surface inert to the wheel;
  // the transport's own controls are unaffected either way.
  bool scroll_gestures = true;
  // Speak each new subtitle line through VoiceOver (an accessibility
  // announcement). Only ever acts while an assistive client is running, so
  // the default can be on.
  bool speak_subtitles = true;
  // The ceiling every window's volume may be raised to, in percent. The
  // Preferences window offers 100/125/150/200/300/400 and the default is 200.
  // Bounded to [100, 400]:
  // 100 disables amplification entirely and 400 is the native gain stage's
  // own kMaximumGain (+12 dB), which nothing may exceed.
  int maximum_volume = 200;
  // At the end of a file opened on its own. Whatever it is, the folder is
  // listed for Next File / Previous File.
  AtEnd at_end = AtEnd::Stop;
  // Per-file memory (FileMemory) also restores the volume, the speed and the
  // rotation when these are on. All default off: a quiet file should not make
  // the next one quiet, a lecture at 1.5x is not how a film should open, and
  // a file opens the way it says it is up.
  bool remember_volume = false;
  bool remember_speed = false;
  bool remember_rotation = false;
  // The audio output device chosen for the whole app: CoreAudio's UID and
  // the name it had (for the menu while it is not connected). Empty: System
  // Default. Each at most kMaxDeviceTextBytes.
  std::string output_device_uid;
  std::string output_device_name;
  // File > Open Recent: absolute local paths, newest first, at most
  // StateStore::kMaxRecentFiles, each within kMaxSourceBytes.
  std::vector<std::string> recent_files;
  // Remember the play queue between launches (Preferences), default off.
  // The queue last edited or followed by any window: absolute local paths, at
  // most StateStore::kMaxSavedQueue, and the index that was playing.
  // The language captions are also translated into (a kTranslationLanguages
  // code); empty for none.
  std::string caption_translation;
  int subtitle_scale = 100;
  int subtitle_raise = 0;
  bool remember_queue = false;
  std::vector<std::string> saved_queue;
  int saved_queue_current = 0;
  std::unordered_map<std::string, ResumePosition> positions;
  std::unordered_map<std::string, FileMemory> file_memories;

  bool operator==(const PersistentState&) const = default;
};

// Coalesces persistence work without owning a clock or event loop. The first
// mutation asks the caller to arm one timer. Mutations while that timer is
// armed do not restart it, so a continuously changing playhead still produces
// at most one checkpoint per interval. A mutation made re-entrantly by the
// save operation remains pending and asks for a fresh timer after the save.
class StateCheckpointGate {
 public:
  static constexpr auto kInterval = std::chrono::seconds(10);

  [[nodiscard]] bool request() noexcept {
    dirty_ = true;
    if (timer_armed_ || saving_) return false;
    timer_armed_ = true;
    return true;
  }

  template <typename Save>
  [[nodiscard]] bool checkpoint(Save&& save) {
    timer_armed_ = false;
    dirty_ = false;
    saving_ = true;

    bool succeeded = false;
    try {
      succeeded = static_cast<bool>(save());
    } catch (...) {
      // The caller never sees a `true` asking it to arm, so record no timer;
      // the next request() arms one for the still-dirty state.
      saving_ = false;
      dirty_ = true;
      throw;
    }

    saving_ = false;
    if (!succeeded) dirty_ = true;
    if (!dirty_) return false;
    timer_armed_ = true;
    return true;
  }

  // Shutdown cannot wait for another timer. Run at least once so the caller
  // can capture live state, then repeat synchronously only when that capture
  // itself caused another mutation. This makes the final successful save an
  // exact snapshot of everything observed before event-loop shutdown.
  template <typename Save>
  [[nodiscard]] bool flushNow(Save&& save) {
    timer_armed_ = false;
    auto&& operation = save;
    do {
      dirty_ = false;
      saving_ = true;

      bool succeeded = false;
      try {
        succeeded = static_cast<bool>(operation());
      } catch (...) {
        saving_ = false;
        dirty_ = true;
        throw;
      }

      saving_ = false;
      if (!succeeded) {
        dirty_ = true;
        return false;
      }
    } while (dirty_);
    return true;
  }

  [[nodiscard]] bool timerArmed() const noexcept { return timer_armed_; }
  [[nodiscard]] bool dirty() const noexcept { return dirty_; }

 private:
  bool dirty_ = false;
  bool timer_armed_ = false;
  bool saving_ = false;
};

class StateStore {
 public:
  static constexpr std::size_t kMaxPositions = 200;
  static constexpr std::size_t kMaxSourceBytes = 4096;
  static constexpr std::size_t kMaxRecentFiles = 10;
  // Per-file memories: at most this many, and at most this many bytes of
  // their keys and file names together; the least recently used go first.
  static constexpr std::size_t kMaxFileMemories = 200;
  static constexpr std::size_t kMaxFileMemoryBytes = 256U * 1024U;
  static constexpr std::size_t kMaxDeviceTextBytes = 512;
  // With the positions, still inside kMaxFileBytes at kMaxSourceBytes each.
  static constexpr std::size_t kMaxSavedQueue = 200;
  static constexpr std::uintmax_t kMaxFileBytes = 2U * 1024U * 1024U;

  explicit StateStore(std::filesystem::path path = defaultPath());

  static std::filesystem::path defaultPath();
  bool load();
  bool save() const;
  bool dirty() const;
  double positionFor(const std::string& source) const;
  void remember(const std::string& source, double seconds);
  void forget(const std::string& source);
  // Moves `source` to the front of the recent files (adding it, dropping the
  // oldest past the cap). Network URLs and unstorable paths are ignored.
  void noteRecent(const std::string& source);
  void forgetRecent(const std::string& source);
  void clearRecent() { state_.recent_files.clear(); }
  // nullptr when nothing is remembered for `source`.
  const FileMemory* memoryFor(const std::string& source) const;
  // Stores `memory` (clamped) as the newest entry; network URLs and
  // unstorable keys are ignored.
  void rememberFile(const std::string& source, FileMemory memory);
  void forgetFile(const std::string& source) { state_.file_memories.erase(source); }
  // The same clamps load() applies: what a stored memory may hold.
  static FileMemory clamped(FileMemory memory);
  // Records the queue to remember: past kMaxSavedQueue, a window that still
  // holds `current`; network URLs and unstorable paths are dropped.
  void rememberQueue(const std::vector<std::string>& entries, int current);

  PersistentState& state() { return state_; }
  const PersistentState& state() const { return state_; }
  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
  PersistentState state_;
  mutable PersistentState persisted_state_;
  mutable bool rewrite_required_ = false;
  std::uint64_t next_use_ = 1;
  std::uint64_t next_memory_use_ = 1;
};

}  // namespace wam
