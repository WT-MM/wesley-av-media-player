#include "app_settings.hpp"

#include "scroll_gesture.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QStyleHints>

#include <algorithm>
#include <cmath>
#if defined(Q_OS_MACOS)
#include <sys/mount.h>
#include <sys/param.h>
#endif

namespace wam::qt {

static_assert(::wam::kUnityVolumePercent ==
              ScrollGestureModel::kDetentValue * 100.0);
static_assert(::wam::kMaximumVolumePercent ==
              ScrollGestureModel::kAbsoluteMaximumVolume * 100.0);

namespace {

::wam::AppearanceTheme appearanceTheme(int appearance) {
  switch (appearance) {
  case 1:
    return ::wam::AppearanceTheme::Dark;
  case 2:
    return ::wam::AppearanceTheme::System;
  case 0:
  default:
    return ::wam::AppearanceTheme::Light;
  }
}

void applyColorScheme(::wam::AppearanceTheme theme) {
  QStyleHints *style_hints = QGuiApplication::styleHints();
  if (!style_hints)
    return;
  switch (theme) {
  case ::wam::AppearanceTheme::Dark:
    style_hints->setColorScheme(Qt::ColorScheme::Dark);
    break;
  case ::wam::AppearanceTheme::System:
    style_hints->setColorScheme(Qt::ColorScheme::Unknown);
    break;
  case ::wam::AppearanceTheme::Light:
  default:
    style_hints->setColorScheme(Qt::ColorScheme::Light);
    break;
  }
}

int percent(double normalized) {
  return static_cast<int>(std::lround(normalized * 100.0));
}

} // namespace

AppSettings::AppSettings(::wam::StateStore &store, QObject *parent)
    : QObject(parent), store_(store) {
  // The saved appearance decides the process-wide colour scheme before any
  // window exists, so the very first window is painted in the right one rather
  // than flashing the default and correcting itself.
  applyColorScheme(store_.state().appearance_theme);
}

int AppSettings::appearance() const {
  return static_cast<int>(store_.state().appearance_theme);
}

int AppSettings::seekStepSeconds() const {
  return store_.state().seek_step_seconds;
}

bool AppSettings::windowHugsVideo() const {
  return store_.state().window_hugs_video;
}

bool AppSettings::preservePitch() const {
  return store_.state().preserve_pitch;
}

bool AppSettings::scrollGesturesEnabled() const {
  return store_.state().scroll_gestures;
}

double AppSettings::maximumVolume() const {
  return store_.state().maximum_volume / 100.0;
}

void AppSettings::setAppearance(int appearance) {
  const ::wam::AppearanceTheme theme = appearanceTheme(appearance);
  if (store_.state().appearance_theme == theme)
    return;
  store_.state().appearance_theme = theme;
  applyColorScheme(theme);
  emit appearanceChanged();
  emit edited();
}

void AppSettings::setSeekStepSeconds(int seconds) {
  const int bounded =
      std::clamp(seconds, ::wam::kMinimumSeekStepSeconds,
                 ::wam::kMaximumSeekStepSeconds);
  if (store_.state().seek_step_seconds == bounded)
    return;
  store_.state().seek_step_seconds = bounded;
  emit seekStepSecondsChanged();
  emit edited();
}

void AppSettings::setWindowHugsVideo(bool hugsVideo) {
  if (store_.state().window_hugs_video == hugsVideo)
    return;
  store_.state().window_hugs_video = hugsVideo;
  emit windowHugsVideoChanged();
  emit edited();
}

void AppSettings::setPreservePitch(bool preserve) {
  if (store_.state().preserve_pitch == preserve)
    return;
  store_.state().preserve_pitch = preserve;
  emit preservePitchChanged();
  emit edited();
}

void AppSettings::setScrollGesturesEnabled(bool enabled) {
  if (store_.state().scroll_gestures == enabled)
    return;
  store_.state().scroll_gestures = enabled;
  emit scrollGesturesEnabledChanged();
  emit edited();
}

void AppSettings::setMaximumVolume(double maximum) {
  if (!std::isfinite(maximum))
    return;
  const int bounded = std::clamp(percent(maximum), ::wam::kUnityVolumePercent,
                                 ::wam::kMaximumVolumePercent);
  if (store_.state().maximum_volume == bounded)
    return;
  store_.state().maximum_volume = bounded;
  emit maximumVolumeChanged();
  emit edited();
}

bool AppSettings::youtubeCacheEnabled() const {
  return store_.state().youtube_cache;
}

int AppSettings::youtubeKeepDays() const {
  return store_.state().youtube_keep_days;
}

double AppSettings::youtubeCacheLimitGb() const {
  return store_.state().youtube_cache_limit_mb / 1000.0;
}

QString AppSettings::youtubeYtDlpPath() const {
  return QString::fromStdString(store_.state().youtube_ytdlp_path);
}

void AppSettings::setYoutubeCacheEnabled(bool enabled) {
  if (store_.state().youtube_cache == enabled)
    return;
  store_.state().youtube_cache = enabled;
  emit youtubeCacheEnabledChanged();
  emit edited();
}

void AppSettings::setYoutubeKeepDays(int days) {
  const int bounded = std::clamp(days, ::wam::kMinimumYouTubeKeepDays,
                                 ::wam::kMaximumYouTubeKeepDays);
  if (store_.state().youtube_keep_days == bounded)
    return;
  store_.state().youtube_keep_days = bounded;
  emit youtubeKeepDaysChanged();
  emit edited();
}

void AppSettings::setYoutubeCacheLimitGb(double gigabytes) {
  if (!std::isfinite(gigabytes))
    return;
  const int bounded = static_cast<int>(
      std::clamp(std::llround(gigabytes * 1000.0),
                 static_cast<long long>(::wam::kMinimumYouTubeCacheMb),
                 static_cast<long long>(::wam::kMaximumYouTubeCacheMb)));
  if (store_.state().youtube_cache_limit_mb == bounded)
    return;
  store_.state().youtube_cache_limit_mb = bounded;
  emit youtubeCacheLimitGbChanged();
  emit edited();
}

void AppSettings::setYoutubeYtDlpPath(const QString &path) {
  const QString trimmed = path.trimmed();
  // The state file is line-oriented; a path that cannot be a line is not one.
  if (trimmed.contains(QLatin1Char('\n')) || trimmed.contains(QLatin1Char('\r')) ||
      trimmed.contains(QChar(0)) ||
      trimmed.size() > static_cast<qsizetype>(::wam::StateStore::kMaxSourceBytes))
    return;
  const std::string value = trimmed.toStdString();
  if (store_.state().youtube_ytdlp_path == value)
    return;
  store_.state().youtube_ytdlp_path = value;
  emit youtubeYtDlpPathChanged();
  emit edited();
}

QString AppSettings::youtubeCookiesBrowser() const {
  return QString::fromStdString(store_.state().youtube_cookies_browser);
}

QStringList AppSettings::youtubeCookieBrowsers() {
  QStringList names;
  for (const std::string_view name : ::wam::kYouTubeCookieBrowsers)
    names << QString::fromLatin1(name.data(), static_cast<qsizetype>(name.size()));
  return names;
}

void AppSettings::setYoutubeCookiesBrowser(const QString &browser) {
  const std::string value = browser.toStdString();
  // Off, or a name from the allow-list; anything else is refused.
  if (!value.empty() && !::wam::isYouTubeCookieBrowser(value))
    return;
  if (store_.state().youtube_cookies_browser == value)
    return;
  store_.state().youtube_cookies_browser = value;
  emit youtubeCookiesBrowserChanged();
  emit edited();
}

bool AppSettings::autoAdvance() const { return store_.state().auto_advance; }

bool AppSettings::rememberVolume() const { return store_.state().remember_volume; }
bool AppSettings::rememberSpeed() const { return store_.state().remember_speed; }

void AppSettings::setRememberVolume(bool enabled) {
  if (store_.state().remember_volume == enabled)
    return;
  store_.state().remember_volume = enabled;
  emit rememberVolumeChanged();
  emit edited();
}

void AppSettings::setRememberSpeed(bool enabled) {
  if (store_.state().remember_speed == enabled)
    return;
  store_.state().remember_speed = enabled;
  emit rememberSpeedChanged();
  emit edited();
}

namespace {
// The resume position's key (window_manager.cpp's localStateKey).
std::string memoryKey(const QUrl &source) {
  if (!source.isLocalFile()) {
    const auto key = source.toString().toStdString();
    return ::wam::isYouTubeWatchKey(key) ? key : std::string();
  }
  if (source.toLocalFile().isEmpty()) return {};
  return QFileInfo(source.toLocalFile()).absoluteFilePath().toUtf8().toStdString();
}
} // namespace

QString AppSettings::outputDeviceUid() const {
  return QString::fromStdString(store_.state().output_device_uid);
}

QString AppSettings::outputDeviceName() const {
  return QString::fromStdString(store_.state().output_device_name);
}

void AppSettings::setOutputDevice(const QString &uid, const QString &name) {
  std::string u = uid.toStdString();
  std::string n = uid.isEmpty() ? std::string() : name.toStdString();
  // Over the store's bound (or not storable on one line): System Default.
  const auto storable = [](const std::string &text) {
    return text.size() <= ::wam::StateStore::kMaxDeviceTextBytes &&
           text.find_first_of(std::string("\n\r\0", 3)) == std::string::npos;
  };
  if (!storable(u))
    u.clear(), n.clear();
  if (!storable(n))
    n.clear();
  auto &state = store_.state();
  if (state.output_device_uid == u && state.output_device_name == n)
    return;
  state.output_device_uid = std::move(u);
  state.output_device_name = std::move(n);
  emit edited();
}

std::optional<::wam::FileMemory> AppSettings::fileMemory(const QUrl &source) const {
  const std::string key = memoryKey(source);
  const ::wam::FileMemory *memory = key.empty() ? nullptr : store_.memoryFor(key);
  return memory ? std::optional(*memory) : std::nullopt;
}

void AppSettings::rememberFileMemory(const QUrl &source, const ::wam::FileMemory &memory) {
  if (const std::string key = memoryKey(source); !key.empty())
    store_.rememberFile(key, memory);
}

void AppSettings::setAutoAdvance(bool enabled) {
  if (store_.state().auto_advance == enabled)
    return;
  store_.state().auto_advance = enabled;
  emit autoAdvanceChanged();
  emit edited();
}

int AppSettings::subtitleScale() const { return store_.state().subtitle_scale; }
int AppSettings::subtitleRaise() const { return store_.state().subtitle_raise; }

void AppSettings::setSubtitleScale(int percent) {
  const int bounded = std::clamp(percent, ::wam::kMinimumSubtitleScalePercent,
                                 ::wam::kMaximumSubtitleScalePercent);
  if (store_.state().subtitle_scale == bounded)
    return;
  store_.state().subtitle_scale = bounded;
  emit subtitleAppearanceChanged();
  emit edited();
}

void AppSettings::setSubtitleRaise(int percent) {
  const int bounded = std::clamp(percent, 0, ::wam::kMaximumSubtitleRaisePercent);
  if (store_.state().subtitle_raise == bounded)
    return;
  store_.state().subtitle_raise = bounded;
  emit subtitleAppearanceChanged();
  emit edited();
}

bool AppSettings::rememberQueue() const { return store_.state().remember_queue; }

void AppSettings::setRememberQueue(bool enabled) {
  if (store_.state().remember_queue == enabled)
    return;
  store_.state().remember_queue = enabled;
  if (!enabled)
    store_.rememberQueue({}, 0);
  emit rememberQueueChanged();
  emit edited();
}

void AppSettings::noteQueue(const std::vector<std::string> &entries, int current) {
  if (!store_.state().remember_queue)
    return;
  const auto before = store_.state().saved_queue;
  const int before_current = store_.state().saved_queue_current;
  store_.rememberQueue(entries, current);
  if (store_.state().saved_queue != before || store_.state().saved_queue_current != before_current)
    emit edited();
}

QStringList AppSettings::recentFiles() const {
  QStringList files;
  for (const std::string &path : store_.state().recent_files)
    files.append(QString::fromStdString(path));
  return files;
}

QString AppSettings::recentTitle(const QString &path) const {
  const auto &titles = store_.state().recent_titles;
  if (auto it = titles.find(path.toStdString()); it != titles.end())
    return QString::fromStdString(it->second);
  return ::wam::isYouTubeWatchKey(path.toStdString()) ? path : QFileInfo(path).fileName();
}

void AppSettings::noteRecentFile(const QString &path, const QString &title) {
  const auto before = store_.state().recent_files;
  const QString oldTitle = recentTitle(path);
  store_.noteRecent(path.toStdString(), title.simplified().toStdString());
  if (store_.state().recent_files == before && oldTitle == recentTitle(path))
    return;
  emit recentFilesChanged();
  emit edited();
}

void AppSettings::clearRecentFiles() {
  if (store_.state().recent_files.empty())
    return;
  store_.clearRecent();
  emit recentFilesChanged();
  emit edited();
}

bool AppSettings::recentPathCheapToCheck(const QString &path, const QString &home,
                                         bool homeIsLocal) {
  static const char *const kMountedPrefixes[] = {"/Volumes/", "/net/", "/Network/",
                                                 "/System/Volumes/", "/private/var/automount/",
                                                 "/automount/", "/private/Network/"};
  if (!path.startsWith(QLatin1Char('/')))
    return false;
  for (const char *prefix : kMountedPrefixes)
    if (path.startsWith(QLatin1String(prefix)))
      return false;
  if (!homeIsLocal && !home.isEmpty() &&
      (path == home || path.startsWith(home + QLatin1Char('/'))))
    return false;
  return true;
}

bool AppSettings::recentFileAvailable(const QString &path) const {
  // The home directory's own volume, asked once: the state store already
  // lives there, so this cannot block longer than starting WAM did.
  static const bool homeIsLocal = [] {
#if defined(Q_OS_MACOS)
    struct statfs info {};
    return ::statfs(QFile::encodeName(QDir::homePath()).constData(), &info) != 0 ||
           (info.f_flags & MNT_LOCAL) != 0;
#else
    return true;
#endif
  }();
  // A path that might be on a network volume is shown as present rather
  // than stalling the menu; opening it reports a missing file honestly.
  if (!recentPathCheapToCheck(path, QDir::homePath(), homeIsLocal))
    return true;
  return QFileInfo(path).isFile();
}

double AppSettings::initialVolume() const {
  return std::clamp(store_.state().volume, 0, ::wam::kUnityVolumePercent) /
         100.0;
}

void AppSettings::rememberVolume(double volume) {
  if (!std::isfinite(volume))
    return;
  store_.state().volume =
      std::clamp(percent(volume), 0, ::wam::kMaximumVolumePercent);
  emit edited();
}

} // namespace wam::qt
