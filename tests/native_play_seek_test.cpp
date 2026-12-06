// On the native route a play() or pause() is applied by the session worker
// and reported back later (RunStateApplied); until then the controller's
// paused_ still holds the previous state. A seek issued in that window must
// commit the run state the user just requested, not the confirmed one --
// CommitReady restores whatever the commit carried, so a stale "paused"
// would leave a play()+seek paused, and a stale "playing" would resume a
// pause()+seek.
#include "qt/player_controller.hpp"

#include <QCoreApplication>

#include <iostream>
#include <optional>

namespace wam::qt {

class PlayerControllerTestAccess final {
public:
  static void install(PlayerController &controller, std::unique_ptr<NativeEngine> engine) {
    controller.native_ = std::move(engine);
  }
  static void reopen(PlayerController &controller) { controller.reopenNative(1, 2); }
  static void armLoop(PlayerController &controller) { controller.ab_loop_ = {1.0, 2.1}; }
  static void observe(PlayerController &controller, bool paused, double position, double duration) {
    controller.updateDuration(duration);
    controller.updatePosition(position);
    controller.updatePause(paused);
  }
};

namespace {

// The native engine as the router presents it while it owns transport: a
// pause/play is accepted (and later reported); a seek records what it was
// asked for.
class RecordingNativeEngine final : public NativeEngine {
public:
  std::optional<bool> lastRunStatePaused;
  std::optional<bool> lastCommitPaused;

  std::optional<bool> reopenPaused;
  bool open(const QUrl &, double, bool paused, std::optional<std::uint64_t>) override {
    reopenPaused = paused;
    return true;
  }
  QImage captureVideoFrame(QString *) override { return {}; }
  std::shared_ptr<const media::MediaSourceDescriptor> mediaDescriptor() const override { return {}; }
  QString fallbackReason() const override { return {}; }
  AudioTrackProbe audioTrackProbe() const noexcept override { return nullptr; }
  void setAudioOutputDevice(std::uint32_t) noexcept override {}
  bool stop() override { return true; }
  PauseDisposition setPaused(bool paused) override {
    lastRunStatePaused = paused; // applied later, asynchronously
    return PauseDisposition::NativeHandled;
  }
  PreviewHandoffDisposition preparePreviewHandoff() override { return PreviewHandoffDisposition::Unsupported; }
  PreviewDisposition previewFrame(double, std::uint64_t, std::uint64_t) override { return PreviewDisposition::Rejected; }
  SeekDisposition commitSeek(double, std::uint64_t, std::uint64_t, bool paused) override {
    lastCommitPaused = paused;
    return SeekDisposition::NativeHandled;
  }
  bool setGain(float) override { return true; }
  bool setMuted(bool) override { return true; }
  bool setRate(double) override { return true; }
  bool setPreservePitch(bool) override { return true; }
  bool nativeOwnsTransport() const noexcept override { return true; }
  bool presentsOutsideScene() const noexcept override { return true; }
  bool needsFallbackRenderContext() const noexcept override { return false; }
  bool acceptsFallbackPlaybackEvents() const noexcept override { return false; }
  QString playbackFailureText(const QString &fallback) const override { return fallback; }
  void attachSurface(MpvVideoItem *) noexcept override {}
  void detachSurface(MpvVideoItem *) noexcept override {}
  void fallbackOpenSucceeded(std::uint64_t, std::uint64_t, std::uint64_t) override {}
  void fallbackOpenFailed(std::uint64_t, std::uint64_t, std::uint64_t) override {}
  void fallbackStopCommandReply(std::uint64_t, int) override {}
  void fallbackIdleChanged(bool) override {}
  void fallbackRenderStateChanged() override {}
  void fallbackPlaybackFailed() override {}
  void beginFallbackEventDrain() noexcept override {}
  void endFallbackEventDrain() override {}
  void noteFallbackSeek(bool) noexcept override {}
  void notePreviewDemanded(std::uint64_t, std::uint64_t, double, bool) noexcept override {}
};

} // namespace
} // namespace wam::qt

int checkRunState() {
  int failures = 0;
  for (const bool startPaused : {true, false}) {
    std::cerr << "step: construct controller (startPaused=" << startPaused << ")\n";
    wam::qt::PlayerController controller;
    auto engine = std::make_unique<wam::qt::RecordingNativeEngine>();
    auto *recording = engine.get();
    std::cerr << "step: install and observe native engine\n";
    wam::qt::PlayerControllerTestAccess::install(controller, std::move(engine));
    // Natively open on a 20 s file at 2 s, confirmed paused or playing.
    wam::qt::PlayerControllerTestAccess::observe(controller, startPaused, 2.0, 20.0);
    // A final position tick can cross B after pause() has been accepted.
    if (!startPaused) {
      controller.pause();
      wam::qt::PlayerControllerTestAccess::armLoop(controller);
      wam::qt::PlayerControllerTestAccess::observe(controller, false, 2.2, 20.0);
      if (recording->lastCommitPaused.has_value()) {
        std::cerr << "FAIL: a late position tick wrapped a paused loop\n";
        ++failures;
      }
      controller.clearAbLoop();
    }
    // Request the opposite, then seek in the same turn: before the engine
    // reports the request back.
    std::cerr << (startPaused ? "step: play\n" : "step: pause\n");
    if (startPaused) controller.play(); else controller.pause();
    wam::qt::PlayerControllerTestAccess::reopen(controller);
    if (recording->reopenPaused != !startPaused) {
      std::cerr << "FAIL: audio reopen discarded the pending run state\n";
      ++failures;
    }
    std::cerr << "step: seek before confirmation\n";
    controller.seekRelative(5);
    const bool wanted = !startPaused;
    if (recording->lastRunStatePaused != wanted || recording->lastCommitPaused != wanted) {
      std::cerr << "FAIL: " << (startPaused ? "play()" : "pause()")
                << " then a seek commits paused="
                << (recording->lastCommitPaused ? (*recording->lastCommitPaused ? "true" : "false") : "none")
                << "\n";
      ++failures;
    }
    // The engine catching up must not change what a later seek carries.
    std::cerr << "step: confirm run state\n";
    wam::qt::PlayerControllerTestAccess::observe(controller, wanted, 7.0, 20.0);
    std::cerr << "step: seek after confirmation\n";
    controller.seekRelative(1);
    if (recording->lastCommitPaused != wanted) {
      std::cerr << "FAIL: once confirmed, a seek still carries the requested state\n";
      ++failures;
    }
    std::cerr << "step: destroy controller\n";
  }
  if (failures != 0) return 1;
  std::cout << "a seek carries the latest requested run state\n";
  return 0;
}

int main(int argc, char **argv) {
  int result;
  std::cerr << "step: construct QCoreApplication\n";
  {
    QCoreApplication app(argc, argv);
    result = checkRunState();
    std::cerr << "step: destroy QCoreApplication\n";
  }
  std::cerr << "step: process exit after QCoreApplication destruction\n";
  return result;
}
