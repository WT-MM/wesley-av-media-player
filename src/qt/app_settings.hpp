#pragma once

#include "state_store.hpp"

#include <QObject>
#include <QStringList>
#include <QUrl>

#include <functional>
#include <optional>

namespace wam::qt {

// The app-level preferences: one value each, persisted in the StateStore and
// live in every window at once. Controllers and QML (as `appSettings`) bind to
// this object; nothing copies a preference from one window to another.
class AppSettings final : public QObject {
  Q_OBJECT

  // 0 = light (default), 1 = dark, 2 = follow the operating system.
  Q_PROPERTY(int appearance READ appearance WRITE setAppearance NOTIFY
                 appearanceChanged)
  // Seconds skipped by the Left/Right arrow shortcuts and the transport's
  // skip buttons.
  Q_PROPERTY(int seekStepSeconds READ seekStepSeconds WRITE setSeekStepSeconds
                 NOTIFY seekStepSecondsChanged)
  Q_PROPERTY(int minimumSeekStepSeconds READ minimumSeekStepSeconds CONSTANT)
  Q_PROPERTY(int maximumSeekStepSeconds READ maximumSeekStepSeconds CONSTANT)
  // QuickTime-style floating window: the windowed frame hugs the video's
  // aspect ratio (no letterbox bars). See qml/Main.qml's re-snap machinery.
  Q_PROPERTY(bool windowHugsVideo READ windowHugsVideo WRITE setWindowHugsVideo
                 NOTIFY windowHugsVideoChanged)
  // LIVE PLAYBACK ONLY: at speeds other than 1x, true keeps the original
  // pitch (time stretching) and false is classic varispeed. Quick Edit's
  // Preserve pitch is a separate, export-scoped choice.
  Q_PROPERTY(bool preservePitch READ preservePitch WRITE setPreservePitch
                 NOTIFY preservePitchChanged)
  // Pointer-scroll gestures over the video surface (vertical = volume,
  // horizontal = timeline sweep).
  Q_PROPERTY(bool scrollGesturesEnabled READ scrollGesturesEnabled WRITE
                 setScrollGesturesEnabled NOTIFY scrollGesturesEnabledChanged)
  // Speak new subtitle lines through VoiceOver (see StateStore).
  Q_PROPERTY(bool speakSubtitles READ speakSubtitles WRITE setSpeakSubtitles
                 NOTIFY speakSubtitlesChanged)
  // The ceiling any window's volume may be raised to, normalized so 1.0 is
  // 100% (no amplification) and 4.0 is the engines' own gain ceiling.
  Q_PROPERTY(double maximumVolume READ maximumVolume WRITE setMaximumVolume
                 NOTIFY maximumVolumeChanged)
  // What the end of a video does: 0 stop, 1 play the next file in its folder,
  // 2 loop (wam::AtEnd). Announced on every choice, also of the value it had:
  // choosing takes over from a window's own Loop This Video or Repeat All.
  Q_PROPERTY(int atEnd READ atEnd WRITE setAtEnd NOTIFY atEndChosen)
  // File > Open Recent: absolute local paths, newest first.
  Q_PROPERTY(QStringList recentFiles READ recentFiles NOTIFY recentFilesChanged)
  // Per-file memory restores volume / speed / rotation too (FileMemory;
  // default off).
  Q_PROPERTY(bool rememberVolume READ rememberVolume WRITE setRememberVolume NOTIFY
                 rememberVolumeChanged)
  Q_PROPERTY(bool rememberSpeed READ rememberSpeed WRITE setRememberSpeed NOTIFY
                 rememberSpeedChanged)
  Q_PROPERTY(bool rememberRotation READ rememberRotation WRITE setRememberRotation
                 NOTIFY rememberRotationChanged)
  // Text subtitle size (percent of the default, clamped to
  // [kMinimumSubtitleScalePercent, kMaximumSubtitleScalePercent]) and raise
  // (percent of the window height, [0, kMaximumSubtitleRaisePercent]).
  Q_PROPERTY(int subtitleScale READ subtitleScale WRITE setSubtitleScale NOTIFY subtitleAppearanceChanged)
  Q_PROPERTY(int subtitleRaise READ subtitleRaise WRITE setSubtitleRaise NOTIFY subtitleAppearanceChanged)
  Q_PROPERTY(int minimumSubtitleScale READ minimumSubtitleScale CONSTANT)
  Q_PROPERTY(int maximumSubtitleScale READ maximumSubtitleScale CONSTANT)
  Q_PROPERTY(int subtitleScaleStep READ subtitleScaleStep CONSTANT)
  Q_PROPERTY(int maximumSubtitleRaise READ maximumSubtitleRaise CONSTANT)
  Q_PROPERTY(int subtitleRaiseStep READ subtitleRaiseStep CONSTANT)
  // The language captions are also translated into, as a code; "" for none.
  Q_PROPERTY(QString captionTranslation READ captionTranslation WRITE setCaptionTranslation
                 NOTIFY captionTranslationChanged)
  // Remember the play queue between launches (default off).
  Q_PROPERTY(bool rememberQueue READ rememberQueue WRITE setRememberQueue NOTIFY
                 rememberQueueChanged)

public:
  explicit AppSettings(::wam::StateStore &store, QObject *parent = nullptr);

  [[nodiscard]] int appearance() const;
  [[nodiscard]] int seekStepSeconds() const;
  [[nodiscard]] static constexpr int minimumSeekStepSeconds() {
    return ::wam::kMinimumSeekStepSeconds;
  }
  [[nodiscard]] static constexpr int maximumSeekStepSeconds() {
    return ::wam::kMaximumSeekStepSeconds;
  }
  [[nodiscard]] bool windowHugsVideo() const;
  [[nodiscard]] bool preservePitch() const;
  [[nodiscard]] bool scrollGesturesEnabled() const;
  [[nodiscard]] bool speakSubtitles() const;
  [[nodiscard]] double maximumVolume() const;
  [[nodiscard]] int atEnd() const;
  [[nodiscard]] QStringList recentFiles() const;
  void noteRecentFile(const QString &path);
  void setSystemRecentDocuments(std::function<bool()> hasDocuments, std::function<void()> clear) {
    has_system_recents_ = std::move(hasDocuments);
    clear_system_recents_ = std::move(clear);
  }
  Q_INVOKABLE bool canClearRecentFiles() const;
  Q_INVOKABLE void clearRecentFiles();
  // Whether an Open Recent row is worth enabling. Paths under /Volumes
  // (external and network mounts) are assumed present rather than stat()ed
  // on the GUI thread, where an unreachable server would freeze the menu.
  Q_INVOKABLE bool recentFileAvailable(const QString &path) const;
  // Whether `path` may be stat()ed on the GUI thread: not under a mount
  // point or automounter (/Volumes, /net, /Network, /System/Volumes, autofs),
  // and not under a home directory that is itself on a network volume.
  [[nodiscard]] static bool recentPathCheapToCheck(const QString &path, const QString &home,
                                                   bool homeIsLocal);

  void setAppearance(int appearance);
  void setSeekStepSeconds(int seconds);
  void setWindowHugsVideo(bool hugsVideo);
  void setPreservePitch(bool preserve);
  void setScrollGesturesEnabled(bool enabled);
  void setSpeakSubtitles(bool speak);
  void setMaximumVolume(double maximum);
  void setAtEnd(int value);
  [[nodiscard]] int subtitleScale() const;
  [[nodiscard]] int subtitleRaise() const;
  void setSubtitleScale(int percent);
  void setSubtitleRaise(int percent);
  static constexpr int minimumSubtitleScale() { return ::wam::kMinimumSubtitleScalePercent; }
  static constexpr int maximumSubtitleScale() { return ::wam::kMaximumSubtitleScalePercent; }
  static constexpr int subtitleScaleStep() { return ::wam::kSubtitleScaleStepPercent; }
  static constexpr int maximumSubtitleRaise() { return ::wam::kMaximumSubtitleRaisePercent; }
  static constexpr int subtitleRaiseStep() { return ::wam::kSubtitleRaiseStepPercent; }
  [[nodiscard]] QString captionTranslation() const;
  void setCaptionTranslation(const QString &code);
  [[nodiscard]] bool rememberQueue() const;
  // Off also forgets the saved queue.
  void setRememberQueue(bool enabled);
  // While rememberQueue is on: the queue to restore next launch.
  void noteQueue(const std::vector<std::string> &entries, int current);

  // Volume is per window and deliberately not a live setting: each window
  // keeps its own level, and the store records whichever window set one
  // last, boost included. A NEW window starts at that level capped at 100%,
  // so it never blasts at a boost chosen in another window or session.
  [[nodiscard]] bool rememberVolume() const;
  [[nodiscard]] bool rememberSpeed() const;
  [[nodiscard]] bool rememberRotation() const;
  void setRememberVolume(bool enabled);
  void setRememberSpeed(bool enabled);
  void setRememberRotation(bool enabled);
  // A local file's per-file memory, keyed like its resume position (the
  // absolute path). Empty for anything that is not a local file.
  [[nodiscard]] std::optional<::wam::FileMemory> fileMemory(const QUrl &source) const;
  void rememberFileMemory(const QUrl &source, const ::wam::FileMemory &memory);
  // The app's audio output device (AudioOutputModel); empty: System Default.
  [[nodiscard]] QString outputDeviceUid() const;
  [[nodiscard]] QString outputDeviceName() const;
  void setOutputDevice(const QString &uid, const QString &name);

  [[nodiscard]] double initialVolume() const;
  void rememberVolume(double volume);

signals:
  void appearanceChanged();
  void seekStepSecondsChanged();
  void windowHugsVideoChanged();
  void preservePitchChanged();
  void scrollGesturesEnabledChanged();
  void speakSubtitlesChanged();
  void maximumVolumeChanged();
  void atEndChosen();
  void recentFilesChanged();
  void rememberVolumeChanged();
  void rememberSpeedChanged();
  void rememberRotationChanged();
  void rememberQueueChanged();
  void subtitleAppearanceChanged();
  void captionTranslationChanged();
  // Any persisted value changed; the store needs a checkpoint.
  void edited();

private:
  std::function<bool()> has_system_recents_;
  std::function<void()> clear_system_recents_;
  ::wam::StateStore &store_;
};

} // namespace wam::qt
