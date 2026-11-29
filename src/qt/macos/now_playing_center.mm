// The macOS Now Playing adapter: MPNowPlayingInfoCenter for what is shown,
// MPRemoteCommandCenter for media keys, Control Center and the Touch Bar's
// successors. Thin on purpose; all policy is in NowPlayingBridge
// (src/qt/now_playing.cpp). Compiled with ARC.

#include "qt/now_playing.hpp"

#import <MediaPlayer/MediaPlayer.h>

#include <utility>
#include <vector>

namespace wam::qt {
namespace {

class SystemNowPlayingCenter final : public NowPlayingCenter {
public:
  ~SystemNowPlayingCenter() override {
    for (const auto &[command, token] : targets_)
      [command removeTarget:token];
    if (registered_)
      clear();
  }

  void setHandler(Handler handler) override { handler_ = std::move(handler); }

  void publish(const NowPlayingState &state) override {
    // Commands are registered with the first real publish, so a WAM that
    // never plays anything never asks for the media keys.
    registerCommands();
    for (const auto &[command, token] : targets_)
      command.enabled = YES;
    MPRemoteCommandCenter *commands = [MPRemoteCommandCenter sharedCommandCenter];
    commands.nextTrackCommand.enabled = state.canNext;
    commands.previousTrackCommand.enabled = state.canPrevious;
    commands.skipForwardCommand.preferredIntervals = @[ @(state.skipInterval) ];
    commands.skipBackwardCommand.preferredIntervals = @[ @(state.skipInterval) ];

    NSMutableDictionary *info = [NSMutableDictionary dictionary];
    info[MPMediaItemPropertyTitle] = state.title.toNSString();
    if (state.duration > 0.0)
      info[MPMediaItemPropertyPlaybackDuration] = @(state.duration);
    info[MPNowPlayingInfoPropertyElapsedPlaybackTime] = @(state.elapsed);
    info[MPNowPlayingInfoPropertyPlaybackRate] = @(state.playing ? state.rate : 0.0);
    info[MPNowPlayingInfoPropertyDefaultPlaybackRate] = @1.0;
    info[MPNowPlayingInfoPropertyMediaType] = @(MPNowPlayingInfoMediaTypeVideo);
    MPNowPlayingInfoCenter *center = [MPNowPlayingInfoCenter defaultCenter];
    center.nowPlayingInfo = info;
    center.playbackState = state.playing ? MPNowPlayingPlaybackStatePlaying
                                         : MPNowPlayingPlaybackStatePaused;
  }

  void clear() override {
    MPNowPlayingInfoCenter *center = [MPNowPlayingInfoCenter defaultCenter];
    center.nowPlayingInfo = nil;
    center.playbackState = MPNowPlayingPlaybackStateStopped;
    // With nothing to control, stop claiming the media keys; publish()
    // enables them again.
    for (const auto &[command, token] : targets_)
      command.enabled = NO;
  }

private:
  void add(MPRemoteCommand *command, RemoteCommand which) {
    id token = [command addTargetWithHandler:^MPRemoteCommandHandlerStatus(MPRemoteCommandEvent *event) {
      double argument = 0.0;
      if ([event isKindOfClass:[MPChangePlaybackPositionCommandEvent class]])
        argument = static_cast<MPChangePlaybackPositionCommandEvent *>(event).positionTime;
      if (!handler_)
        return MPRemoteCommandHandlerStatusNoActionableNowPlayingItem;
      return handler_(which, argument) ? MPRemoteCommandHandlerStatusSuccess
                                       : MPRemoteCommandHandlerStatusCommandFailed;
    }];
    targets_.emplace_back(command, token);
  }

  void registerCommands() {
    if (registered_)
      return;
    registered_ = true;
    MPRemoteCommandCenter *commands = [MPRemoteCommandCenter sharedCommandCenter];
    add(commands.playCommand, RemoteCommand::Play);
    add(commands.pauseCommand, RemoteCommand::Pause);
    add(commands.togglePlayPauseCommand, RemoteCommand::TogglePlayPause);
    add(commands.nextTrackCommand, RemoteCommand::NextTrack);
    add(commands.previousTrackCommand, RemoteCommand::PreviousTrack);
    add(commands.changePlaybackPositionCommand, RemoteCommand::ChangePlaybackPosition);
    add(commands.skipForwardCommand, RemoteCommand::SkipForward);
    add(commands.skipBackwardCommand, RemoteCommand::SkipBackward);
  }

  Handler handler_;
  bool registered_ = false;
  std::vector<std::pair<MPRemoteCommand *, id>> targets_;
};

} // namespace

std::unique_ptr<NowPlayingCenter> makeSystemNowPlayingCenter() {
  return std::make_unique<SystemNowPlayingCenter>();
}

} // namespace wam::qt
