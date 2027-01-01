// Caption jobs driven through PlayerController, with this executable copied
// into its own runtime/ directory as the fake FFmpeg and whisper-cli, and the
// Apple Speech C API faked below so no real speech engine is ever asked.
#include "fakes/mpv_runtime/injected_mpv_runtime.hpp"
#include "qt/audio_tracks.hpp"
#include "qt/caption_download_prompt.hpp"
#include "qt/mpv_video_item.hpp"
#include "qt/player_controller.hpp"
#include "support/expect.hpp"
#include "support/player_controller_access.hpp"
#include "support/process_wait.hpp"
#include "wamkit/include/WAMKit/WAMCaption.h"

#include <QEventLoop>
#include <QGuiApplication>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QUrl>

#include <algorithm>
#include <chrono>
#include <clocale>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using Access = wam::qt::PlayerControllerTestAccess;

// --- Apple Speech: reports itself unavailable, so Whisper runs. Nothing here
// ever prepares or starts it.
namespace {
int speech_capabilities = 0;  // 5: available after a download.
struct Speech {
  wam_caption_callback_v1 callback;
  void *context;
};
}  // namespace
extern "C" {
void *wam_caption_create_v1(wam_caption_callback_v1 callback, void *context) {
  return new Speech{callback, context};
}
void wam_caption_query_v1(void *session, uint64_t generation, const char *) {
  auto *speech = static_cast<Speech *>(session);
  speech->callback(speech->context, generation, WAM_CAPTION_CAPABILITIES, 0, 0, 0, speech_capabilities, "en_US");
}
void wam_caption_prepare_v1(void *, uint64_t, int32_t) { std::abort(); }
void wam_caption_start_v1(void *, uint64_t, const char *) { std::abort(); }
void wam_caption_cancel_v1(void *) {}
void wam_caption_finish_v1(void *session, uint64_t generation) {
  auto *speech = static_cast<Speech *>(session);
  speech->callback(speech->context, generation, WAM_CAPTION_FINISHED, 0, 0, 0, 0, "");
}
void wam_caption_release_v1(void *session) { delete static_cast<Speech *>(session); }
}

namespace {

#ifdef __APPLE__
int prompts = 0;
std::uintptr_t prompt_view = 0;
#endif

std::string readFile(const fs::path &path) {
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input), {}};
}

void writeFile(const fs::path &path, const std::string &contents) {
  std::ofstream(path, std::ios::binary) << contents;
}

// The fake transcriber finishes once the file named here exists.
constexpr char kRelease[] = "WAM_JOBS_TEST_RELEASE";

// An export half way through 3 seconds of output until it is released.
int fakeExport(const std::string &output) {
  std::cout << "frame=0\nout_time_us=N/A\nframe=45\nout_time_us=1500000\n" << std::flush;
  if (!waitForFile(std::getenv(kRelease), 30s))
    return 1;
  writeFile(output, "exported");
  return 0;
}

int fakeTool(int argc, char **argv) {
  if (fs::path(argv[0]).filename() == "ffmpeg") {
    const std::vector<std::string> arguments(argv + 1, argv + argc);
    const auto contains = [&](const char *wanted) {
      return std::find(arguments.begin(), arguments.end(), wanted) != arguments.end();
    };
    if (contains("framecrc"))
      return 0;  // The look at the source before an export.
    if (contains("-progress"))
      return fakeExport(arguments.back());
    if (arguments[arguments.size() - 2] == "-i") {  // The look at the result.
      std::cerr << "  Duration: 00:00:03.00, start: 0.000000\n";
      return 1;
    }
    writeFile(argv[argc - 1], "RIFF");
    for (int i = 1; i + 1 < argc; ++i)
      for (const auto &[option, name] : {std::pair{"-map", ".map"}, std::pair{"-i", ".input"}})
        if (std::string(argv[i]) == option)
          writeFile(std::getenv(kRelease) + std::string(name), argv[i + 1]);
    return 0;
  }
  if (std::string(argv[argc - 1]) == "-dl") {
    std::cerr << "whisper_full_with_state: auto-detected language: ru (p = 0.981536)\n";
    return 0;
  }
  if (!waitForFile(std::getenv(kRelease), 30s))
    return 1;
  for (int i = 1; i + 1 < argc; ++i)
    if (std::string(argv[i]) == "-l")
      writeFile(std::getenv(kRelease) + std::string(".language"), argv[i + 1]);
  for (int i = 1; i + 1 < argc; ++i)
    if (std::string(argv[i]) == "-of")
      writeFile(std::string(argv[i + 1]) + ".srt",
                "1\n00:00:00,000 --> 00:00:01,000\nHello from WAM\n\n");
  return 0;
}

template <typename Predicate>
bool pump(Predicate predicate) {
  return waitUntil([&] {
    QCoreApplication::processEvents(QEventLoop::AllEvents);
    return predicate();
  }, 10s);
}

QUrl url(const fs::path &path) { return QUrl::fromLocalFile(QString::fromStdString(path.string())); }

struct Scene {
  QTemporaryDir directory;
  fs::path root = directory.path().toStdString();
  fs::path release = root / "release";
  fs::path first = root / "first.mov", second = root / "second.mov";
  wam::qt::PlayerController controller;

  Scene() {
    writeFile(first, "first media");
    writeFile(second, "second media");
    setenv(kRelease, release.c_str(), 1);
    Access::setSource(controller, url(first));
  }
  void startCaptions(const fs::path &srt) {
    controller.generateCaptionsTo(url(srt));
    require(pump([&] { return controller.captionTranscribing(); }), "captions did not start");
  }
  void finishCaptions() {
    writeFile(release, "go");
    expect(pump([&] { return !controller.captioning(); }), "the caption job did not end");
  }
};

// Moving on to the next file (auto-advance does this by itself) must not
// cancel the captions being made for the file before it.
void mediaChange() {
  {
    Scene scene;
    const auto srt = scene.root / "first.srt";
    scene.startCaptions(srt);
    Access::setSource(scene.controller, url(scene.second));
    scene.finishCaptions();
    expect(readFile(srt).find("Hello from WAM") != std::string::npos,
           "captions are saved for the file they were started on");
    expect(scene.controller.subtitleTracks().isEmpty(),
           "captions are not attached to another file");
    expect(scene.controller.captionStatus().contains("saved"), "the outcome is reported");
    expect(scene.controller.lastNotice().contains("first.mov"), "the notice names the file");
  }
  {
    Scene scene;
    scene.startCaptions(scene.root / "first.srt");
    Access::setSource(scene.controller, url(scene.second));
    Access::setSource(scene.controller, url(scene.first));
    scene.finishCaptions();
    expect(pump([&] { return scene.controller.captionTrackCommitted(); }),
           "captions attach again when the player returned to their file");
    expect(scene.controller.captionsVisible(), "and show");
  }
}

// The queue goes on to the next file while the save dialog is open.
void mediaChangeBeforeSaving() {
  Scene scene;
  Access::setActiveAudioTrack(scene.controller, 2, "es");
  scene.controller.generateCaptions();
  Access::setSource(scene.controller, url(scene.second));
  Access::setActiveAudioTrack(scene.controller, 0, "en");
  scene.startCaptions(scene.root / "first.srt");
  scene.finishCaptions();
  expect(readFile(scene.release.string() + ".language") == "es", "captions are in that file's language");
  expect(readFile(scene.release.string() + ".input") == scene.first.string() &&
             readFile(scene.release.string() + ".map") == "0:a:2",
         "captions are made of the file and track the dialog asked about");
  expect(scene.controller.subtitleTracks().isEmpty() &&
             scene.controller.lastNotice().contains("first.mov"),
         "and are not attached to the one now playing");
}

void audioTrack() {
  Scene scene;
  Access::setActiveAudioTrack(scene.controller, 2);
  scene.startCaptions(scene.root / "first.srt");
  scene.finishCaptions();
  expect(readFile(scene.release.string() + ".map") == "0:a:2",
         "captions are made from the audio track that is playing");
}

// The audio track's own tag is the language the captioner is told; the fake
// hears Russian in a track that has none.
void spokenLanguage() {
  struct Case { const char *tag, *chosen, *asked, *label; };
  for (const auto &[tag, chosen, asked, label] :
       {Case{"spa", nullptr, "es", "Spanish captions"}, {"nob", nullptr, "no", "Norwegian captions"},
        {"und", nullptr, "ru", "Russian captions"}, {"", nullptr, "ru", "Russian captions"},
        {"eng", "de", "de", "German captions"}, {"eng", "", "ru", "Russian captions"}}) {
    Scene scene;
    auto &controller = scene.controller;
    Access::setActiveAudioTrack(controller, 0, wam::qt::captionLanguageFromTag(QString::fromLatin1(tag)));
    if (chosen)
      controller.setCaptionLanguage(QString::fromLatin1(chosen));
    scene.startCaptions(scene.root / "first.srt");
    scene.finishCaptions();
    expect(readFile(scene.release.string() + ".language") == asked, "the captioner is told the language");
    expect(pump([&] { return controller.captionTrackCommitted(); }), "captions were not attached");
    expect(controller.subtitleTracks().value(0).toMap()["label"] == label &&
               controller.subtitleTracks().value(0).toMap()["language"] == asked,
           "the track names its language");
    expect(controller.detectedCaptionLanguage() == (std::string(asked) == "ru" ? "ru" : ""),
           "a language that was listened for is shown");
    Access::setActiveAudioTrack(controller, 1, "fr");
    expect(controller.captionLanguage() == "fr" && controller.detectedCaptionLanguage().isEmpty(),
           "another audio track starts from its own tag");
  }
}

// The percentage is of the file being made: 6 seconds of the source at 2x are
// 3 seconds of output. A source of unknown length has none.
void exportProgress() {
  for (const bool known : {true, false}) {
    Scene scene;
    auto &controller = scene.controller;
    Access::setPhaseLoaded(controller);
    if (known) {
      Access::setDuration(controller, 20.0);
      controller.setTrimIn(4.0);
      controller.setTrimOut(10.0);
    }
    controller.setExportSpeed(2.0);
    bool percentage = false;
    QObject::connect(&controller, &wam::qt::PlayerController::exportStatusChanged,
                     [&] { percentage |= controller.exportStatus().contains('%'); });
    controller.exportSelectionTo(url(scene.root / "out.mp4"));
    require(controller.exporting(), "the export did not start");
    if (known)
      expect(pump([&] { return controller.exportStatus().contains("(50%)"); }),
             "the sheet says half of the output is written");
    else
      waitUntil([&] { QCoreApplication::processEvents(QEventLoop::AllEvents); return false; }, 1s);
    writeFile(scene.release, "go");
    expect(pump([&] { return !controller.exporting(); }), "the export did not end");
    expect(controller.exportStatus().startsWith("Saved"), "the last word is where it was saved");
    expect(percentage == known, "a percentage only of a known length");
  }
}

// Another window can save to the same name while this job runs.
void destinationTakenMeanwhile() {
  Scene scene;
  const auto srt = scene.root / "first.srt";
  scene.startCaptions(srt);
  writeFile(srt, "captions from another window");
  scene.finishCaptions();
  expect(readFile(srt) == "captions from another window",
         "a file that appeared since the save dialog is not replaced");
  expect(readFile(scene.root / "first 2.srt").find("Hello from WAM") != std::string::npos,
         "the new captions get a numbered name");
  expect(scene.controller.lastNotice().contains("first 2.srt"), "and the notice says which");
}

#ifdef __APPLE__
// The question belongs in the window that is captioning, not in the active
// one, and it waits for that window instead of answering itself.
void downloadQuestion() {
  speech_capabilities = 5;
  Scene scene;
  QQuickWindow other, own;
  other.requestActivate();
  scene.controller.generateCaptionsTo(url(scene.root / "first.srt"));
  expect(!waitUntil([&] {
    QCoreApplication::processEvents(QEventLoop::AllEvents);
    return prompts != 0 || scene.controller.captionTranscribing();
  }, 1s), "without its window, the job neither asks nor goes on");
  wam::qt::MpvVideoItem item(own.contentItem());
  item.setController(&scene.controller);
  expect(pump([&] { return prompts == 1; }) && prompt_view == own.winId(),
         "the question appears in the window that is captioning");
  scene.finishCaptions();
  item.setController(nullptr);
  speech_capabilities = 0;
}
#endif

}  // namespace

#ifdef __APPLE__
// Stands in for the AppKit sheet and declines.
void wam::showCaptionDownloadPrompt(std::uintptr_t view, const std::string &,
                                    std::function<void(bool)> completion) {
  ++prompts;
  prompt_view = view;
  completion(false);
}
#endif

int main(int argc, char **argv) {
  const auto self = fs::absolute(argv[0]);
  if (self.parent_path().filename() == "runtime")
    return fakeTool(argc, argv);
  const auto runtime = self.parent_path() / "runtime";
  fs::create_directories(runtime / "models");
  for (const char *name : {"ffmpeg", "whisper-cli"})
    fs::copy_file(self, runtime / name, fs::copy_options::overwrite_existing);
  writeFile(runtime / "models/ggml-base.bin", "model");

  QGuiApplication app(argc, argv);
  std::setlocale(LC_NUMERIC, "C");
  mediaChange();
  mediaChangeBeforeSaving();
  audioTrack();
  spokenLanguage();
  destinationTakenMeanwhile();
  exportProgress();
#ifdef __APPLE__
  downloadQuestion();
#endif
  if (failures == 0)
    std::cout << "background job checks passed\n";
  return failures == 0 ? 0 : 1;
}
