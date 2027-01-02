#include "now_playing.hpp"

#include "app_settings.hpp"
#include "play_queue_controller.hpp"
#include "player_controller.hpp"

#include <QProcessEnvironment>

#include <algorithm>
#include <cmath>

namespace wam::qt {
namespace {

// A position this far from where the published state extrapolates to is a
// jump (seek, restart, open), not playback drift.
constexpr double kDiscontinuitySeconds = 1.5;

} // namespace

std::optional<RemoteCommand> remoteCommandNamed(QStringView name) {
  struct Row {
    const char *name;
    RemoteCommand command;
  };
  static constexpr Row rows[] = {
      {"play", RemoteCommand::Play},
      {"pause", RemoteCommand::Pause},
      {"toggle", RemoteCommand::TogglePlayPause},
      {"next", RemoteCommand::NextTrack},
      {"previous", RemoteCommand::PreviousTrack},
      {"position", RemoteCommand::ChangePlaybackPosition},
      {"skipforward", RemoteCommand::SkipForward},
      {"skipbackward", RemoteCommand::SkipBackward},
  };
  for (const Row &row : rows)
    if (name == QLatin1StringView(row.name))
      return row.command;
  return std::nullopt;
}

bool nowPlayingTestEnvironment() {
  const QStringList names = QProcessEnvironment::systemEnvironment().keys();
  return std::any_of(names.begin(), names.end(), [](const QString &name) {
    return name.startsWith(QLatin1String("WAM_TEST_")) ||
           name.startsWith(QLatin1String("WAM_NATIVE_BENCHMARK_"));
  });
}

#if !defined(Q_OS_MACOS)
std::unique_ptr<NowPlayingCenter> makeSystemNowPlayingCenter() { return {}; }
#endif

NowPlayingBridge::NowPlayingBridge(std::unique_ptr<NowPlayingCenter> center,
                                   const AppSettings &settings, QObject *parent)
    : QObject(parent), center_(std::move(center)), settings_(settings) {
  if (center_)
    center_->setHandler([this](RemoteCommand command, double argument) {
      return handle(command, argument);
    });
}

NowPlayingBridge::~NowPlayingBridge() {
  if (center_) {
    center_->setHandler({});
    if (published_)
      center_->clear();
  }
}

PlayerController *NowPlayingBridge::target() const { return player_; }

void NowPlayingBridge::follow(PlayerController *player, PlayQueueController *queue) {
  if (player == player_ && queue == queue_)
    return;
  for (const QMetaObject::Connection &connection : connections_)
    disconnect(connection);
  connections_.clear();
  player_ = player;
  queue_ = queue;
  if (player != nullptr) {
    for (auto signal : {&PlayerController::playingChanged, &PlayerController::durationChanged,
                        &PlayerController::mediaTitleChanged, &PlayerController::rateChanged,
                        &PlayerController::hasMediaChanged, &PlayerController::sourceChanged})
      connections_.push_back(connect(player, signal, this, &NowPlayingBridge::publish));
    // Every tick costs one subtraction; only a jump republishes.
    connections_.push_back(connect(player, &PlayerController::positionChanged, this,
                                   &NowPlayingBridge::checkDiscontinuity));
  }
  if (queue != nullptr)
    for (auto signal : {&PlayQueueController::changed, &PlayQueueController::canPreviousChanged})
      connections_.push_back(connect(queue, signal, this, &NowPlayingBridge::publish));
  connections_.push_back(connect(&settings_, &AppSettings::seekStepSecondsChanged, this,
                                 &NowPlayingBridge::publish));
  publish();
}

void NowPlayingBridge::publish() {
  if (!center_)
    return;
  PlayerController *player = player_;
  if (player == nullptr || !player->hasMedia()) {
    if (published_) {
      published_.reset();
      center_->clear();
    }
    return;
  }
  NowPlayingState state;
  state.title = player->mediaTitle();
  state.duration = player->duration();
  state.elapsed = player->position();
  state.rate = player->rate();
  state.playing = player->playing();
  state.canNext = queue_ && queue_->canNext();
  state.canPrevious = queue_ && queue_->canPrevious();
  state.skipInterval = settings_.seekStepSeconds();
  if (published_ && *published_ == state)
    return;
  published_ = state;
  since_published_.start();
  center_->publish(state);
}

void NowPlayingBridge::checkDiscontinuity() {
  PlayerController *player = player_;
  if (!published_ || player == nullptr)
    return;
  const double elapsed = since_published_.elapsed() / 1000.0;
  const double expected =
      published_->elapsed + (published_->playing ? published_->rate * elapsed : 0.0);
  if (std::abs(player->position() - expected) > kDiscontinuitySeconds)
    publish();
}

bool NowPlayingBridge::handle(RemoteCommand command, double argument) {
  PlayerController *player = player_;
  if (player == nullptr || !player->hasMedia())
    return false;
  switch (command) {
  case RemoteCommand::Play:
    player->play();
    return true;
  case RemoteCommand::Pause:
    player->pause();
    return true;
  case RemoteCommand::TogglePlayPause:
    player->togglePlayPause();
    return true;
  case RemoteCommand::NextTrack:
    return queue_ && queue_->next();
  case RemoteCommand::PreviousTrack:
    return queue_ && queue_->previous();
  case RemoteCommand::ChangePlaybackPosition:
    if (!std::isfinite(argument) || argument < 0.0)
      return false;
    player->seekTo(player->duration() > 0.0 ? std::min(argument, player->duration()) : argument);
    return true;
  case RemoteCommand::SkipForward:
    player->skipForward();
    return true;
  case RemoteCommand::SkipBackward:
    player->skipBackward();
    return true;
  }
  return false;
}

} // namespace wam::qt
