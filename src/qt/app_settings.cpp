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

bool AppSettings::speakSubtitles() const {
  return store_.state().speak_subtitles;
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

void AppSettings::setSpeakSubtitles(bool speak) {
  if (store_.state().speak_subtitles == speak)
    return;
  store_.state().speak_subtitles = speak;
  emit speakSubtitlesChanged();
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

int AppSettings::atEnd() const { return static_cast<int>(store_.state().at_end); }

bool AppSettings::rememberVolume() const { return store_.state().remember_volume; }
bool AppSettings::rememberSpeed() const { return store_.state().remember_speed; }
bool AppSettings::rememberRotation() const { return store_.state().remember_rotation; }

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

void AppSettings::setRememberRotation(bool enabled) {
  if (store_.state().remember_rotation == enabled)
    return;
  store_.state().remember_rotation = enabled;
  emit rememberRotationChanged();
  emit edited();
}

namespace {
// The resume position's key (window_manager.cpp's localStateKey).
std::string memoryKey(const QUrl &source) {
  if (!source.isLocalFile() || source.toLocalFile().isEmpty())
    return {};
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

void AppSettings::setAtEnd(int value) {
  store_.state().at_end = ::wam::atEnd(value);
  emit atEndChosen();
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

QString AppSettings::captionTranslation() const {
  return QString::fromStdString(store_.state().caption_translation);
}

void AppSettings::setCaptionTranslation(const QString &code) {
  if (captionTranslation() == code)
    return;
  store_.state().caption_translation = code.toStdString();
  emit captionTranslationChanged();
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

void AppSettings::noteRecentFile(const QString &path) {
  const auto before = store_.state().recent_files;
  store_.noteRecent(path.toStdString());
  if (store_.state().recent_files == before)
    return;
  emit recentFilesChanged();
  emit edited();
}

bool AppSettings::canClearRecentFiles() const {
  return !store_.state().recent_files.empty() || (has_system_recents_ && has_system_recents_());
}

void AppSettings::clearRecentFiles() {
  if (clear_system_recents_)
    clear_system_recents_();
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
