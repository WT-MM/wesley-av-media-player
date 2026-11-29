#pragma once

#include <QElapsedTimer>
#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringView>

#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace wam::qt {

class AppSettings;
class PlayerController;
class PlayQueueController;

// What the system's Now Playing surface (Control Center, the lock screen,
// media keys) is told about the file WAM is playing.
struct NowPlayingState {
  QString title;
  double duration = 0.0;
  // Seconds into the file when published. The system extrapolates from
  // `rate` while `playing`, so this is republished only on discontinuities
  // (seeks, opens, state changes), never per position tick.
  double elapsed = 0.0;
  double rate = 1.0;
  bool playing = false;
  bool canNext = false;
  bool canPrevious = false;
  double skipInterval = 5.0;

  bool operator==(const NowPlayingState &) const = default;
};

enum class RemoteCommand {
  Play,
  Pause,
  TogglePlayPause,
  NextTrack,
  PreviousTrack,
  ChangePlaybackPosition, // argument: seconds
  SkipForward,
  SkipBackward,
};
[[nodiscard]] std::optional<RemoteCommand> remoteCommandNamed(QStringView name);

// The platform adapter: MPNowPlayingInfoCenter + MPRemoteCommandCenter on
// macOS (src/qt/macos/now_playing_center.mm), a recording fake in test
// launches. A handler returns false when nothing could act on the command.
class NowPlayingCenter {
public:
  using Handler = std::function<bool(RemoteCommand, double)>;
  virtual ~NowPlayingCenter() = default;
  virtual void setHandler(Handler handler) = 0;
  virtual void publish(const NowPlayingState &state) = 0;
  virtual void clear() = 0;
};

// The real system centre; null where there is none. Never called in a test
// launch (WindowManager hands those the fake): the owner's media keys must
// not be taken by a scripted run.
[[nodiscard]] std::unique_ptr<NowPlayingCenter> makeSystemNowPlayingCenter();
// True when any WAM_TEST_* or WAM_NATIVE_BENCHMARK_* variable is set: a test
// or probe launch even when its seams are off (no valid run identity), so it
// gets the fake rather than the owner's media keys.
[[nodiscard]] bool nowPlayingTestEnvironment();

class RecordingNowPlayingCenter final : public NowPlayingCenter {
public:
  void setHandler(Handler handler) override { handler_ = std::move(handler); }
  void publish(const NowPlayingState &state) override {
    current = state;
    ++publishes;
  }
  void clear() override {
    current.reset();
    ++clears;
  }
  bool inject(RemoteCommand command, double argument) {
    return handler_ && handler_(command, argument);
  }

  std::optional<NowPlayingState> current;
  int publishes = 0;
  int clears = 0;

private:
  Handler handler_;
};

// App-level: publishes one window's playback (the target WindowManager
// picks) and routes remote commands to it.
class NowPlayingBridge final : public QObject {
  Q_OBJECT

public:
  NowPlayingBridge(std::unique_ptr<NowPlayingCenter> center,
                   const AppSettings &settings, QObject *parent = nullptr);
  ~NowPlayingBridge() override;

  // Follow this window's controller and queue; null clears Now Playing.
  void follow(PlayerController *player, PlayQueueController *queue);
  [[nodiscard]] PlayerController *target() const;
  [[nodiscard]] NowPlayingCenter *center() const { return center_.get(); }

private:
  void publish();
  void checkDiscontinuity();
  bool handle(RemoteCommand command, double argument);

  std::unique_ptr<NowPlayingCenter> center_;
  const AppSettings &settings_;
  QPointer<PlayerController> player_;
  QPointer<PlayQueueController> queue_;
  std::vector<QMetaObject::Connection> connections_;
  std::optional<NowPlayingState> published_;
  QElapsedTimer since_published_;
};

} // namespace wam::qt
