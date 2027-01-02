// On the native route a play() or pause() is applied by the session worker
// and reported back later (RunStateApplied); until then the controller's
// paused_ still holds the previous state. A seek issued in that window must
// commit the run state the user just requested, not the confirmed one --
// CommitReady restores whatever the commit carried, so a stale "paused"
// would leave a play()+seek paused, and a stale "playing" would resume a
// pause()+seek.
//
// Also here, on the same recording engine: file work the controller must not
// do on the GUI thread (sidecar discovery, screenshots).
#include "qt/player_controller.hpp"
#include "qt/screenshot.hpp"
#include "qt/subtitle_sources.hpp"
#include "support/process_wait.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>

#include <atomic>
#include <future>
#include <iostream>
#include <optional>
#include <thread>
#if !defined(Q_OS_WIN)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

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
  static void show(PlayerController &controller, double start, double duration) {
    controller.publishNativeFrameGeometry(start, duration);
  }
  static void end(PlayerController &controller) {
    controller.updatePosition(controller.duration());
    controller.updatePause(true);
    controller.updateIdle(true);
    controller.updateEof(true);
  }
  static void confirmPaused(PlayerController &controller, bool paused) {
    controller.updatePause(paused);
    controller.updateIdle(false);
    controller.updateEof(false);
  }
  static void load(PlayerController &controller, const QUrl &source, QSize size) {
    controller.updateSource(source);
    controller.updateVideoFacts({size.width(), 1}, {size.height(), 1}, false);
  }
  static void refreshSubtitles(PlayerController &controller) { controller.refreshSubtitleSources(); }
  static bool listBuilt(const PlayerController &controller) { return controller.subtitle_list_built_.has_value(); }
  static void listBuiltByMpv(PlayerController &controller) { controller.subtitle_list_built_->native = false; }
  static void setOpening(PlayerController &controller, const QUrl &source) {
    controller.setMediaPhase(PlayerController::MediaOpening{source});
  }
  static void finishOpening(PlayerController &controller) { controller.updateLoading(false); }
  static void routeOpen(PlayerController &controller, const QUrl &source) { controller.prepareRoutedOpenIntent(source); }
  static const SubtitleSources &subtitles(const PlayerController &controller) { return *controller.subtitles_; }
};

namespace {

// The native engine as the router presents it while it owns transport: a
// pause/play is accepted (and later reported); a seek records what it was
// asked for.
class RecordingNativeEngine final : public NativeEngine {
public:
  std::optional<bool> lastRunStatePaused;
  std::optional<bool> lastCommitPaused;
  int commits = 0;
  int opens = 0;

  std::optional<bool> reopenPaused;
  double openedAt = -1.0;
  bool open(const QUrl &, double at, bool paused, std::optional<std::uint64_t>) override {
    openedAt = at;
    reopenPaused = paused;
    ++opens;
    return true;
  }
  VideoFrameTask captureVideoFrame(QString *) override {
    return [](QString *) {
      QImage picture(64, 36, QImage::Format_RGBA8888);
      picture.fill(Qt::red);
      return picture;
    };
  }
  std::shared_ptr<const media::MediaSourceDescriptor> mediaDescriptor() const override { return {}; }
  QString fallbackReason() const override { return {}; }
  AudioTrackProbe audioTrackProbe() const noexcept override { return nullptr; }
  OutputDevice sessionOutput() const noexcept override { return bound; }
  OutputDevice bound;
  // The session takes its device some time after open(), while the file loads.
  void prepareSession(const PlayerController &controller) { bound = controller.nativeOutput(); }
  bool stop() override { return true; }
  PauseDisposition setPaused(bool paused) override {
    lastRunStatePaused = paused; // applied later, asynchronously
    return pauseDisposition;
  }
  PauseDisposition pauseDisposition = PauseDisposition::NativeHandled;
  PreviewHandoffDisposition preparePreviewHandoff() override { return PreviewHandoffDisposition::Unsupported; }
  PreviewDisposition previewFrame(double, std::uint64_t, std::uint64_t) override { return PreviewDisposition::Rejected; }
  SeekDisposition commitSeek(double, std::uint64_t, std::uint64_t, bool paused) override {
    lastCommitPaused = paused;
    ++commits;
    return SeekDisposition::NativeHandled;
  }
  bool setGain(float) override { return true; }
  bool setMuted(bool) override { return true; }
  bool setRate(double) override { return true; }
  bool setPreservePitch(bool) override { return true; }
  bool ownsTransport = true;
  bool nativeOwnsTransport() const noexcept override { return ownsTransport; }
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

#define CHECK(condition) \
  if (!(condition)) { std::cerr << "FAIL: line " << __LINE__ << ": " #condition "\n"; return 1; }

template <typename Predicate> bool processUntil(Predicate done) {
  return waitUntil([&] { QCoreApplication::processEvents(); return done(); }, std::chrono::seconds(5));
}

// Space (or a media key) pressed again before the engine reports the first
// press undoes it: each press turns round what the user last asked for.
int checkToggle() {
  using Access = wam::qt::PlayerControllerTestAccess;
  using Pause = wam::qt::NativeEngine::PauseDisposition;
  const QUrl movie = QUrl::fromLocalFile(QStringLiteral("/movie.mp4"));
  for (const bool startPaused : {true, false}) {
    wam::qt::PlayerController controller;
    auto engine = std::make_unique<wam::qt::RecordingNativeEngine>();
    auto *recording = engine.get();
    Access::install(controller, std::move(engine));
    Access::observe(controller, startPaused, 2.0, 20.0);
    Access::confirmPaused(controller, startPaused);

    controller.togglePlayPause();
    CHECK(recording->lastRunStatePaused == !startPaused);
    controller.togglePlayPause();
    CHECK(recording->lastRunStatePaused == startPaused);
    // The engine reports both presses late, one after the other.
    Access::confirmPaused(controller, !startPaused);
    Access::confirmPaused(controller, startPaused);
    CHECK(controller.paused() == startPaused);
    controller.togglePlayPause();
    CHECK(recording->lastRunStatePaused == !startPaused);
    controller.togglePlayPause();

    // During a seek that has not landed, and during a drag: the seek carries
    // what was asked for last.
    controller.seekTo(5.0);
    CHECK(recording->lastCommitPaused == startPaused);
    controller.togglePlayPause();
    CHECK(recording->lastRunStatePaused == !startPaused);
    controller.togglePlayPause();
    CHECK(recording->lastRunStatePaused == startPaused);
    controller.beginScrub();
    controller.togglePlayPause();
    controller.togglePlayPause();
    controller.togglePlayPause();
    controller.endScrub(7.0);
    CHECK(recording->lastCommitPaused == !startPaused);
  }

  // At the end Space starts over, also when the play() that got there was
  // never confirmed; pressed again while that replay seeks, it pauses.
  for (const bool pending : {false, true}) {
    wam::qt::PlayerController controller;
    auto engine = std::make_unique<wam::qt::RecordingNativeEngine>();
    auto *recording = engine.get();
    Access::install(controller, std::move(engine));
    Access::observe(controller, false, 19.0, 20.0);
    if (pending) controller.play();
    Access::end(controller);
    controller.togglePlayPause();
    CHECK(recording->commits == 1 && recording->lastCommitPaused == false);
    controller.togglePlayPause();
    CHECK(recording->lastRunStatePaused == true);
    controller.togglePlayPause();
    CHECK(recording->lastRunStatePaused == false && recording->commits == 1);
  }

  // A file still opening is on its way to playing: Space holds it, again lets
  // it go. So too while the compatibility engine is being started for it.
  for (const auto disposition : {Pause::NotOwned, Pause::NativeHandled, Pause::FallbackHandled}) {
    wam::qt::PlayerController controller;
    auto engine = std::make_unique<wam::qt::RecordingNativeEngine>();
    auto *recording = engine.get();
    recording->pauseDisposition = disposition;
    Access::install(controller, std::move(engine));
    CHECK(controller.open(movie) && controller.loading());
    controller.togglePlayPause();
    CHECK(recording->lastRunStatePaused == true);
    controller.togglePlayPause();
    CHECK(recording->lastRunStatePaused == false);
  }
  return 0;
}

// Switching the audio track re-opens the file where it was, its edits kept.
// Opening that file again before the switch lands is a fresh start.
int checkOpenDuringSwitch() {
  using Access = wam::qt::PlayerControllerTestAccess;
  const QUrl movie = QUrl::fromLocalFile(QStringLiteral("/movie.mp4"));
  // The native route lands a switch itself. mpv names the tracks some time
  // after it has loaded, and the switch waits for that.
  enum class At { Opening, WaitingForMpv };
  for (const At at : {At::Opening, At::WaitingForMpv}) {
    wam::qt::PlayerController controller;
    auto engine = std::make_unique<wam::qt::RecordingNativeEngine>();
    auto *recording = engine.get();
    Access::install(controller, std::move(engine));
    Access::load(controller, movie, {64, 36});
    Access::observe(controller, false, 5.0, 20.0);
    controller.setTrimIn(3.0);
    Access::reopen(controller);
    CHECK(controller.audioTrackSwitching() && !controller.trackSwitchPicture().isEmpty());
    Access::routeOpen(controller, movie);
    CHECK(controller.trimIn() == 3.0 && controller.position() == 5.0);
    Access::finishOpening(controller);
    CHECK(!controller.audioTrackSwitching());

    Access::reopen(controller);
    if (at == At::WaitingForMpv) {
      recording->ownsTransport = false;
      Access::finishOpening(controller);
      CHECK(controller.audioTrackSwitching());
    }
    int told = 0;
    QObject::connect(&controller, &wam::qt::PlayerController::activeAudioTrackChanged, &controller, [&told] { ++told; });
    CHECK(controller.open(movie));
    Access::routeOpen(controller, movie);
    CHECK(controller.trimIn() == 0.0 && controller.position() == 0.0);
    CHECK(!controller.audioTrackSwitching() && told == 1);
    CHECK(controller.trackSwitchPicture().isEmpty());
  }
  return 0;
}

// A session takes its output device while the file loads. Wherever the choice
// changes around that, the sound ends up on the device the menu ticks.
int checkOutputDevice() {
  using Access = wam::qt::PlayerControllerTestAccess;
  const QUrl movie = QUrl::fromLocalFile(QStringLiteral("/movie.mp4"));
  const auto choose = [](wam::qt::PlayerController &controller, std::uint32_t device) {
    controller.setAudioOutput(QStringLiteral("coreaudio/%1").arg(device), device);
  };
  for (const bool chosenBack : {true, false}) {
    wam::qt::PlayerController controller;
    auto engine = std::make_unique<wam::qt::RecordingNativeEngine>();
    auto *recording = engine.get();
    Access::install(controller, std::move(engine));
    choose(controller, 5);
    CHECK(controller.open(movie));
    choose(controller, 6);
    recording->prepareSession(controller);
    if (chosenBack) choose(controller, 5);
    Access::finishOpening(controller);
    // Chosen back to 5, the session on 6 is replaced by one on 5. Left at 6,
    // it already plays where it should.
    CHECK(recording->opens == (chosenBack ? 2 : 1));
    if (chosenBack) recording->prepareSession(controller);
    Access::finishOpening(controller);
    CHECK(recording->opens == (chosenBack ? 2 : 1));
    CHECK(recording->bound.device == (chosenBack ? 5 : 6) && recording->bound.pinned);
  }
  return 0;
}

// A slow folder must not hold up the GUI thread: discovery returns to the
// event loop first, and its result is still attached if the route changed
// while it ran.
int checkSidecarDiscovery() {
  using Access = wam::qt::PlayerControllerTestAccess;
  QTemporaryDir dir(QDir::currentPath() + "/native-sidecar-XXXXXX");
  CHECK(dir.isValid());
  QFile sidecar(dir.filePath("movie.srt"));
  CHECK(sidecar.open(QIODevice::WriteOnly) &&
        sidecar.write("1\n00:00:00,000 --> 00:00:10,000\nSidecar\n") > 0);
  sidecar.close();
  QFile broken(dir.filePath("broken.srt"));
  CHECK(broken.open(QIODevice::WriteOnly) && broken.write("no cues here") > 0);
  broken.close();
  for (const bool changeRoute : {false, true}) {
    wam::qt::PlayerController controller;
    auto engine = std::make_unique<wam::qt::RecordingNativeEngine>();
    auto *recording = engine.get();
    Access::install(controller, std::move(engine));
    const auto &tracks = Access::subtitles(controller);
    Access::load(controller, QUrl::fromLocalFile(dir.filePath("movie.mp4")), {64, 36});
    Access::refreshSubtitles(controller);
    CHECK(tracks.sources().empty());
    if (changeRoute) {
      recording->ownsTransport = false;
      static_cast<void>(waitUntil([] { QCoreApplication::processEvents(); return false; },
                                  std::chrono::milliseconds(300)));
      CHECK(tracks.sources().empty());
      recording->ownsTransport = true;
      Access::refreshSubtitles(controller);
    }
    CHECK(processUntil([&] { return tracks.sources().size() == 1; }));
    CHECK(tracks.activeId() == tracks.sources().front().id);
    // A file that turns out not to be subtitles gives the selection back.
    const int chosen = tracks.activeId();
    controller.loadSubtitleFile(QUrl::fromLocalFile(dir.filePath("broken.srt")));
    CHECK(processUntil([&] { return !controller.lastError().isEmpty(); }));
    CHECK(tracks.activeId() == chosen);
  }
  // The list is rebuilt for another route while the folder is being read. Putting
  // the selection back is not the user's choice: the sidecar is still selected.
  {
    wam::qt::PlayerController controller;
    Access::install(controller, std::make_unique<wam::qt::RecordingNativeEngine>());
    const auto &tracks = Access::subtitles(controller);
    Access::load(controller, QUrl::fromLocalFile(dir.filePath("movie.mp4")), {64, 36});
    Access::refreshSubtitles(controller);
    CHECK(processUntil([&] { return Access::listBuilt(controller); }));
    Access::listBuiltByMpv(controller);
    Access::refreshSubtitles(controller);
    CHECK(processUntil([&] { return tracks.sources().size() == 1; }));
    CHECK(tracks.activeId() == tracks.sources().front().id);
  }
  // Files dropped with the media win over its own sidecar, also when the same
  // media is dropped again while its folder is still being read.
  QFile chosen(dir.filePath("chosen.srt"));
  CHECK(chosen.open(QIODevice::WriteOnly) &&
        chosen.write("1\n00:00:00,000 --> 00:00:10,000\nChosen\n") > 0);
  chosen.close();
  for (const bool reopen : {false, true}) {
    wam::qt::PlayerController controller;
    Access::install(controller, std::make_unique<wam::qt::RecordingNativeEngine>());
    const auto &tracks = Access::subtitles(controller);
    const QUrl movie = QUrl::fromLocalFile(dir.filePath("movie.mp4"));
    Access::load(controller, movie, {64, 36});
    if (!reopen)
      controller.setDroppedSubtitles({chosen.filesystemFileName()});
    Access::refreshSubtitles(controller);
    if (reopen) {
      Access::setOpening(controller, movie);
      controller.setDroppedSubtitles({chosen.filesystemFileName()});
      static_cast<void>(waitUntil([] { QCoreApplication::processEvents(); return false; },
                                  std::chrono::milliseconds(300)));
      CHECK(tracks.sources().empty());
      Access::finishOpening(controller);
    }
    CHECK(processUntil([&] { return tracks.sources().size() == 2; }));
    const auto *active = tracks.find(tracks.activeId());
    CHECK(active != nullptr && active->filePath == chosen.filesystemFileName());
  }
  return 0;
}

#if !defined(Q_OS_WIN)
// A media file on a share that has stopped answering: opening this pipe waits
// until it has a writer. One comes when answer() is called, or after five
// seconds, so that a caller that waits for the file fails instead of hanging.
class StalledFile final {
public:
  explicit StalledFile(const QString &path) : path_(path.toUtf8()) {
    made = ::mkfifo(path_.constData(), 0600) == 0;
    server_ = std::thread([this, asked = ask_.get_future()] {
      gave_up = asked.wait_for(std::chrono::seconds(5)) == std::future_status::timeout;
      writer_ = ::open(path_.constData(), O_RDWR | O_CLOEXEC);
      answered = true;
    });
  }
  ~StalledFile() {
    answer();
    server_.join();
    ::close(writer_);
  }
  void answer() {
    if (!std::exchange(told_, true)) ask_.set_value();
  }
  bool made = false;
  std::atomic<bool> answered = false;
  std::atomic<bool> gave_up = false;

private:
  QByteArray path_;
  std::promise<void> ask_;
  bool told_ = false;
  int writer_ = -1;
  std::thread server_;
};

// The container's own subtitle tracks are read off the GUI thread, and what
// the user does meanwhile stands.
int checkStalledInventory() {
  using Access = wam::qt::PlayerControllerTestAccess;
  QTemporaryDir dir(QDir::currentPath() + "/native-stalled-XXXXXX");
  CHECK(dir.isValid());
  for (const char *name : {"stalled.srt", "other.srt", "chosen.srt"}) {
    QFile file(dir.filePath(name));
    CHECK(file.open(QIODevice::WriteOnly) && file.write("1\n00:00:00,000 --> 00:00:10,000\nLine\n") > 0);
  }
  const QUrl stalled = QUrl::fromLocalFile(dir.filePath("stalled.mp4"));
  enum class Meanwhile { Nothing, SubtitleChosen, OtherFileOpened };
  for (const Meanwhile meanwhile : {Meanwhile::Nothing, Meanwhile::SubtitleChosen, Meanwhile::OtherFileOpened}) {
    QFile::remove(stalled.toLocalFile());
    StalledFile share(stalled.toLocalFile());
    CHECK(share.made);
    wam::qt::PlayerController controller;
    Access::install(controller, std::make_unique<wam::qt::RecordingNativeEngine>());
    const auto &tracks = Access::subtitles(controller);
    const auto activeName = [&tracks] {
      const auto *active = tracks.find(tracks.activeId());
      return active ? active->filePath.filename().string() : std::string();
    };
    Access::load(controller, stalled, {64, 36});
    int remembered = 0;
    QObject::connect(&controller, &wam::qt::PlayerController::fileMemoryChanged, &controller,
                     [&remembered] { ++remembered; });
    for (int frame = 0; frame < 3; ++frame) Access::refreshSubtitles(controller);
    CHECK(!share.answered);
    CHECK(!Access::listBuilt(controller) && tracks.sources().empty());
    // No subtitles yet is not "subtitles off", and is not remembered as that.
    controller.setVolume(0.5);
    CHECK(remembered == 0);
    if (meanwhile == Meanwhile::SubtitleChosen) {
      CHECK(controller.loadSubtitleFile(QUrl::fromLocalFile(dir.filePath("chosen.srt"))));
      CHECK(activeName() == "chosen.srt");
    } else if (meanwhile == Meanwhile::OtherFileOpened) {
      Access::load(controller, QUrl::fromLocalFile(dir.filePath("other.mp4")), {64, 36});
      Access::refreshSubtitles(controller);
      CHECK(processUntil([&] { return tracks.sources().size() == 1; }));
      CHECK(activeName() == "other.srt" && !share.answered);
    }
    share.answer();
    if (meanwhile == Meanwhile::OtherFileOpened) {
      static_cast<void>(waitUntil([] { QCoreApplication::processEvents(); return false; },
                                  std::chrono::milliseconds(300)));
      CHECK(tracks.sources().size() == 1 && activeName() == "other.srt");
      continue;
    }
    const bool chosen = meanwhile == Meanwhile::SubtitleChosen;
    CHECK(processUntil([&] { return tracks.sources().size() == (chosen ? 2u : 1u); }));
    CHECK(Access::listBuilt(controller) && !share.gave_up);
    CHECK(activeName() == (chosen ? "chosen.srt" : "stalled.srt"));
    CHECK(remembered > 0 && controller.fileMemory().subtitle == ::wam::FileMemory::Subtitle::File);
  }
  return 0;
}
#endif

// Encoding and placing a screenshot happens after the command returns.
int checkScreenshot() {
  using Access = wam::qt::PlayerControllerTestAccess;
  QTemporaryDir home(QDir::currentPath() + "/native-screenshot-XXXXXX");
  CHECK(home.isValid() && QDir(home.path()).mkdir("Desktop"));
  // Never the real Desktop: both names of the home folder point at the test's.
  qputenv("HOME", home.path().toUtf8());
  qputenv("CFFIXED_USER_HOME", home.path().toUtf8());
  const QDir desktop = wam::qt::screenshot::defaultDirectory();
  if (desktop.path() != home.filePath("Desktop")) {
    std::cout << "screenshot check skipped: the Desktop cannot be redirected here\n";
    return 0;
  }

  const auto saved = [&desktop] { return desktop.entryList({"*.png"}, QDir::Files); };
  {
    wam::qt::PlayerController controller;
    Access::install(controller, std::make_unique<wam::qt::RecordingNativeEngine>());
    Access::load(controller, QUrl::fromLocalFile(home.filePath("movie.mp4")), {64, 36});
    controller.saveScreenshot();
    CHECK(controller.lastNotice().isEmpty());
    CHECK(processUntil([&] { return !controller.lastNotice().isEmpty(); }));
    CHECK(controller.lastNotice().startsWith("Screenshot saved"));
    CHECK(saved().size() == 1 && QImage(desktop.filePath(saved().first())).size() == QSize(64, 36));
    controller.saveScreenshot();
  }
  // Closing the window or quitting right after the command still saves it.
  wam::qt::screenshot::finishWrites();
  CHECK(saved().size() == 2);
  return 0;
}

// The last picture stands in for all of the sound after it: picture to 60 s,
// sound to 90 s. Play starts over only from the end of that sound.
int checkPlayAfterTheLastPicture() {
  using Access = wam::qt::PlayerControllerTestAccess;
  for (const double position : {70.0, 80.0, 89.97}) {
    wam::qt::PlayerController controller;
    auto engine = std::make_unique<wam::qt::RecordingNativeEngine>();
    const auto *recording = engine.get();
    Access::install(controller, std::move(engine));
    Access::observe(controller, true, position, 90.0);
    Access::show(controller, 59.967, position + 1.0 / 30 - 59.967);
    controller.play();
    const bool over = recording->commits == 1;
    if (recording->lastRunStatePaused != false || over != (position > 89)) {
      std::cerr << "FAIL: Play at " << position << " s of 90 " << (over ? "starts over" : "goes on") << '\n';
      return 1;
    }
  }
  return 0;
}

// A file that had ended is being opened again for another track or device.
// The session on its way starts at the end: Play must start the file over.
int checkPlayDuringReopen() {
  using Access = wam::qt::PlayerControllerTestAccess;
  const QUrl movie = QUrl::fromLocalFile(QStringLiteral("/movie.mp4"));
  for (const bool ended : {true, false}) {
    for (const bool routed : {true, false}) {
      wam::qt::PlayerController controller;
      auto engine = std::make_unique<wam::qt::RecordingNativeEngine>();
      const auto *recording = engine.get();
      Access::install(controller, std::move(engine));
      Access::load(controller, movie, {64, 36});
      Access::observe(controller, true, 5.0, 20.0);
      if (ended) Access::end(controller);
      Access::reopen(controller);
      CHECK(recording->openedAt >= (ended ? 19.9 : 5.0) && recording->reopenPaused == true);
      if (routed) Access::routeOpen(controller, movie);
      controller.togglePlayPause();
      CHECK(recording->opens == (ended ? 2 : 1) && recording->commits == 0);
      CHECK(recording->openedAt == (ended ? 0.0 : 5.0) && controller.position() == recording->openedAt);
      CHECK(recording->reopenPaused == !ended);
      // Held and let go before it lands: that start stands.
      Access::routeOpen(controller, movie);
      controller.togglePlayPause();
      CHECK(recording->lastRunStatePaused == true);
      controller.togglePlayPause();
      CHECK(recording->lastRunStatePaused == false && recording->opens == (ended ? 2 : 1));
    }
  }
  return 0;
}

// WAM opens a file again by itself for another audio track or device, and for
// the compatibility route: the picture stays as the viewer turned it. An open
// by the viewer starts upright.
int checkTurnAcrossReopens() {
  using Access = wam::qt::PlayerControllerTestAccess;
  wam::qt::PlayerController controller;
  Access::install(controller, std::make_unique<wam::qt::RecordingNativeEngine>());
  const QUrl file = QUrl::fromLocalFile(QStringLiteral("/turned.mp4"));
  Access::load(controller, file, {320, 180});
  Access::observe(controller, false, 2.0, 20.0);
  controller.rotateVideo(1);
  controller.flipVideo(true);
  Access::reopen(controller);
  Access::routeOpen(controller, file);
  if (controller.videoRotation() != 90 || !controller.videoFlipHorizontal()) {
    std::cerr << "FAIL: a re-open of WAM's own turned the picture back\n";
    return 1;
  }
  controller.open(file);
  if (controller.videoRotation() != 0 || controller.videoFlipHorizontal()) {
    std::cerr << "FAIL: the viewer's own open did not start upright\n";
    return 1;
  }
  return 0;
}

int main(int argc, char **argv) {
  int result;
  std::cerr << "step: construct QCoreApplication\n";
  {
    QCoreApplication app(argc, argv);
    result = checkRunState();
    if (result == 0) result = checkPlayAfterTheLastPicture();
    if (result == 0) result = checkPlayDuringReopen();
    if (result == 0) result = checkTurnAcrossReopens();
    if (result == 0) result = checkToggle();
    if (result == 0) result = checkOpenDuringSwitch();
    if (result == 0) result = checkOutputDevice();
    if (result == 0) result = checkSidecarDiscovery();
#if !defined(Q_OS_WIN)
    if (result == 0) result = checkStalledInventory();
#endif
    if (result == 0) result = checkScreenshot();
    std::cerr << "step: destroy QCoreApplication\n";
  }
  std::cerr << "step: process exit after QCoreApplication destruction\n";
  return result;
}
