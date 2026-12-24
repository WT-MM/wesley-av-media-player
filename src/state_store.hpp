#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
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
// How long an unwatched YouTube download is kept, and the cache's size
// ceiling in decimal megabytes.
inline constexpr int kMinimumYouTubeKeepDays = 1;
inline constexpr int kMaximumYouTubeKeepDays = 365;
inline constexpr int kMinimumYouTubeCacheMb = 500;
inline constexpr int kMaximumYouTubeCacheMb = 1000000;
// The one network source whose resume position is kept: this key names the
// video, never an expiring stream URL.
inline constexpr const char* kYouTubeWatchPrefix = "https://www.youtube.com/watch?v=";
[[nodiscard]] inline bool isYouTubeWatchKey(std::string_view key) {
  if (!key.starts_with(kYouTubeWatchPrefix)) return false;
  key.remove_prefix(std::string_view(kYouTubeWatchPrefix).size());
  return key.size() == 11 && key.find_first_not_of(
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") == std::string_view::npos;
}
// The browsers yt-dlp's --cookies-from-browser can read on macOS (its
// SUPPORTED_BROWSERS, less the ones that do not ship for the Mac). Only these
// names ever reach yt-dlp; "" means off.
inline constexpr std::array<std::string_view, 6> kYouTubeCookieBrowsers{
    "brave", "chrome", "chromium", "edge", "firefox", "safari"};
[[nodiscard]] constexpr bool isYouTubeCookieBrowser(std::string_view name) {
  return std::ranges::find(kYouTubeCookieBrowsers, name) !=
         kYouTubeCookieBrowsers.end();
}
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
// volume and speed. Every field has an "unset" value, so a record only says
// what was actually chosen. `used` is LRU order, as ResumePosition's.
struct FileMemory {
  enum class Subtitle : int {
    Unset = 0,
    Off = 1,
    // The `subtitle_index`-th track the file itself carries.
    Embedded = 2,
    // A subtitle file beside the media, by file name (`subtitle_file`).
    File = 3,
  };
  // Audio track ordinal in the file, and the native backend's id for it
  // (0: not known). -1: unset.
  int audio_track = -1;
  std::uint64_t audio_native_id = 0;
  Subtitle subtitle = Subtitle::Unset;
  int subtitle_index = 0;
  std::string subtitle_file;
  double subtitle_delay = 0.0;
  // Percent, -1 unset.
  int volume = -1;
  // Playback rate, 0 unset.
  double speed = 0.0;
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
  // The ceiling every window's volume may be raised to, in percent. The
  // Preferences window offers 100/125/150/200/300/400 and the default is 200.
  // Bounded to [100, 400]:
  // 100 disables amplification entirely and 400 is the native gain stage's
  // own kMaximumGain (+12 dB), which nothing may exceed.
  int maximum_volume = 200;
  // YouTube links: whether a background copy is cached for offline replay,
  // how long an unwatched copy is kept, the cache's size ceiling (decimal
  // MB; 7.5 GB by default), and an explicit yt-dlp path (empty = search).
  bool youtube_cache = true;
  int youtube_keep_days = 2;
  int youtube_cache_limit_mb = 7500;
  std::string youtube_ytdlp_path;
  // The browser yt-dlp reads the YouTube sign-in from (kYouTubeCookieBrowsers),
  // for when YouTube asks to confirm the viewer is not a bot. Empty = off.
  std::string youtube_cookies_browser;
  // At the end of a file opened on its own, play the next media file in its
  // folder (natural order). Default on. Off still lists the folder for Next
  // File / Previous File; only the automatic advance stops.
  bool auto_advance = true;
  // Per-file memory (FileMemory) also restores the volume and the speed
  // when these are on. Both default off: a quiet file should not make the
  // next one quiet, and a lecture at 1.5x is not how a film should open.
  bool remember_volume = false;
  bool remember_speed = false;
  // The audio output device chosen for the whole app: CoreAudio's UID and
  // the name it had (for the menu while it is not connected). Empty: System
  // Default. Each at most kMaxDeviceTextBytes.
  std::string output_device_uid;
  std::string output_device_name;
  // File > Open Recent: local paths or canonical watch URLs, newest first, at most
  // StateStore::kMaxRecentFiles, each within kMaxSourceBytes.
  std::vector<std::string> recent_files;
  std::unordered_map<std::string, std::string> recent_titles;  // YouTube rows only
  // Remember the play queue between launches (Preferences), default off.
  // The queue last edited or followed by any window: paths or watch URLs, at
  // most StateStore::kMaxSavedQueue, and the index that was playing.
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
  void noteRecent(const std::string& source, const std::string& title = {});
  void forgetRecent(const std::string& source);
  void clearRecent() { state_.recent_files.clear(); state_.recent_titles.clear(); }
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
