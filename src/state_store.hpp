#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>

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
// The browsers yt-dlp's --cookies-from-browser can read on macOS (its
// SUPPORTED_BROWSERS, less the ones that do not ship for the Mac). Only these
// names ever reach yt-dlp; "" means off.
inline constexpr std::array<std::string_view, 6> kYouTubeCookieBrowsers{
    "brave", "chrome", "chromium", "edge", "firefox", "safari"};
[[nodiscard]] constexpr bool isYouTubeCookieBrowser(std::string_view name) {
  return std::ranges::find(kYouTubeCookieBrowsers, name) !=
         kYouTubeCookieBrowsers.end();
}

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
  std::unordered_map<std::string, ResumePosition> positions;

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
      saving_ = false;
      dirty_ = true;
      timer_armed_ = true;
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
  [[nodiscard]] bool saving() const noexcept { return saving_; }

 private:
  bool dirty_ = false;
  bool timer_armed_ = false;
  bool saving_ = false;
};

class StateStore {
 public:
  static constexpr std::size_t kMaxPositions = 200;
  static constexpr std::size_t kMaxSourceBytes = 4096;
  static constexpr std::uintmax_t kMaxFileBytes = 2U * 1024U * 1024U;

  explicit StateStore(std::filesystem::path path = defaultPath());

  static std::filesystem::path defaultPath();
  bool load();
  bool save() const;
  bool dirty() const;
  double positionFor(const std::string& source) const;
  void remember(const std::string& source, double seconds);
  void forget(const std::string& source);

  PersistentState& state() { return state_; }
  const PersistentState& state() const { return state_; }
  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
  PersistentState state_;
  mutable PersistentState persisted_state_;
  mutable bool rewrite_required_ = false;
  std::uint64_t next_use_ = 1;
};

}  // namespace wam
