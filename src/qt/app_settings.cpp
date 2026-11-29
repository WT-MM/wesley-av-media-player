#include "app_settings.hpp"

#include "scroll_gesture.hpp"

#include <QGuiApplication>
#include <QStyleHints>

#include <algorithm>
#include <cmath>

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
