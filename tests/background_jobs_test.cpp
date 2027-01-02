// Caption jobs driven through PlayerController, with this executable copied
// into its own runtime/ directory as the fake FFmpeg and whisper-cli, and the
// Apple Speech C API faked below so no real speech engine is ever asked.
#include "fakes/mpv_runtime/injected_mpv_runtime.hpp"
#include "qt/app_settings.hpp"
#include "qt/audio_tracks.hpp"
#include "qt/caption_download_prompt.hpp"
#include "qt/mpv_video_item.hpp"
#include "qt/player_controller.hpp"
#include "qt/subtitle_sources.hpp"
#include "support/expect.hpp"
#include "support/indexed_film.hpp"
#include "support/player_controller_access.hpp"
#include "support/process_wait.hpp"
#include "translation/apple_translator.hpp"
#include "wamkit/include/WAMKit/WAMCaption.h"

#include <QEventLoop>
#include <QGuiApplication>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QUrl>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <clocale>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <span>
#include <string>
#include <thread>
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
  }, 60s);  // It ends as soon as it holds; a busy machine can take many seconds.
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
             readFile(scene.release.string() + ".map") == "0:3",
         "captions are made of the file and track the dialog asked about");
  expect(scene.controller.subtitleTracks().isEmpty() &&
             scene.controller.lastNotice().contains("first.mov"),
         "and are not attached to the one now playing");
}

// The fake FFmpeg finds next to no sound, and nothing at 20 s.
void sourceEndsEarly() {
  Scene scene;
  Access::setDuration(scene.controller, 20.0);
  scene.startCaptions(scene.root / "first.srt");
  scene.finishCaptions();
  expect(scene.controller.lastNotice().contains("cut short"),
         "captions that stop before the player's end say so");
}

void audioTrack() {
  Scene scene;
  Access::setActiveAudioTrack(scene.controller, 2);
  scene.startCaptions(scene.root / "first.srt");
  scene.finishCaptions();
  expect(readFile(scene.release.string() + ".map") == "0:3",
         "captions are made from the audio track that is playing");
}

// The audio track's own tag is the language the captioner is told; the fake
// hears Russian in a track that has none.
void spokenLanguage() {
  struct Case { const char *tag, *chosen, *asked, *label; };
  for (const auto &[tag, chosen, asked, label] :
       {Case{"spa", nullptr, "es", "Spanish captions"}, Case{"nob", nullptr, "no", "Norwegian captions"},
        Case{"und", nullptr, "ru", "Russian captions"}, Case{"", nullptr, "ru", "Russian captions"},
        Case{"eng", "de", "de", "German captions"}, Case{"eng", "", "ru", "Russian captions"}}) {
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

struct FakeTranslator final : wam::Translator {
  // Holds every batch back until a test lets it go, but for so many.
  std::atomic<bool> held{false};
  std::atomic<int> through{0};
  Readiness readiness(const std::string &, const std::string &,
                      const wam::detail::CancellationFlag &) override { return Readiness::Ready; }
  std::string identify(const std::string &) override { return "es"; }
  Result translate(const std::vector<std::string> &texts, const std::string &from, const std::string &to,
                   const wam::detail::CancellationFlag &cancellation) override {
    const bool waits = through-- <= 0;
    while (waits && held && !cancellation.requested())
      std::this_thread::sleep_for(2ms);
    Result result;
    for (const auto &text : texts)
      result.texts.push_back(text == "Adiós." ? "" : from + ">" + to + " " + text);
    return result;
  }
};

QString label(const wam::qt::PlayerController &controller, int index) {
  return controller.subtitleTracks().value(index).toMap()["label"].toString();
}
int trackId(const wam::qt::PlayerController &controller, int index) {
  return controller.subtitleTracks().value(index).toMap()["id"].toInt();
}

// Captions and their translation become two tracks and two files, and the next
// open finds both.
void translatedCaptions() {
  Scene scene;
  auto &controller = scene.controller;
  wam::StateStore store(scene.root / "state.tsv");
  wam::qt::AppSettings settings(store);
  controller.bindSettings(settings);
  Access::setTranslator(controller, std::make_shared<FakeTranslator>());
  Access::setActiveAudioTrack(controller, 0, "es");
  expect(controller.captionTranslation().isEmpty(), "nothing is translated unasked");
  settings.setCaptionTranslation("de");
  expect(controller.captionTranslation() == "de" && controller.captionTranslationNote().isEmpty(), "the choice is kept");
  scene.startCaptions(scene.root / "first.srt");
  scene.finishCaptions();
  expect(pump([&] { return controller.subtitleTracks().size() == 2; }), "captions and translation are tracks");
  expect(label(controller, 0) == "Spanish captions" && label(controller, 1) == "German, translated from Spanish",
         "named for what they are");
  expect(controller.activeSubtitleTrack() == trackId(controller, 1), "and the translation shows");
  expect(readFile(scene.root / "first.de.srt").find("es>de Hello from WAM") != std::string::npos, "it is saved");
  const auto sidecars = wam::qt::SubtitleSources::findSidecars(scene.first);
  expect(sidecars.size() == 2 && sidecars[0].filename() == "first.srt" && sidecars[1].filename() == "first.de.srt",
         "the next open finds both");
  expect(controller.fileMemory().subtitle_file == "first.de.srt", "and shows the translation again");

  // The save dialog was about this file, whatever plays by the time it closes.
  controller.generateCaptions();
  Access::setSource(controller, url(scene.second));
  Access::setActiveAudioTrack(controller, 0, "de");
  controller.generateCaptionsTo(url(scene.root / "later.srt"));
  expect(pump([&] { return !controller.captioning(); }) && fs::exists(scene.root / "later.de.srt"),
         "the translation is of the file the dialog asked about");

  // What is offered follows the speech and the system.
  Access::setActiveAudioTrack(controller, 1, "sw");
  const auto offered = [&] {
    QStringList codes;
    for (const auto &each : controller.captionTranslations())
      codes << each.toMap()["code"].toString();
    return codes;
  };
  expect(offered() == QStringList({"", "en"}) && controller.captionTranslationNote().contains("Swahili") &&
             controller.captionTranslation().isEmpty(), "Swahili only goes into English, and that is said");
  Access::setActiveAudioTrack(controller, 1, "de");
  expect(!offered().contains("de") && offered().size() > 10, "German is not offered for German");
  Access::setTranslator(controller, nullptr);
  expect(offered() == QStringList({"", "en"}) && !controller.captionTranslationNote().isEmpty(),
         "without Apple Translation there is English");
  Access::setActiveAudioTrack(controller, 1, "en");
  expect(offered() == QStringList({""}) && !controller.captionTranslationNote().isEmpty(), "and nothing for English speech");
}

// Subtitles that exist become a track in another language, and nothing else.
void translatedSubtitles() {
  using Cues = std::vector<wam::media::subtitles::Cue>;
  Scene scene;
  auto &controller = scene.controller;
  const auto fake = std::make_shared<FakeTranslator>();
  // This test has no libwam-translation beside it. Where the system could
  // translate, that is what has to be said.
  const bool able = wam::systemHasAppleTranslation();
  expect(!controller.translationObstacle().isEmpty(), "a system without Translation says so");
  for (const QString &why : {controller.translationObstacle(), controller.captionTranslationNote()})
    expect(able ? !why.contains("macOS") && why.contains("missing") : !why.contains("missing"),
           "the reason given is the real one: " + why.toStdString());
  Access::setTranslator(controller, fake);
  auto &tracks = Access::subtitles(controller);
  const auto none = controller.translationObstacle();
  expect(!none.isEmpty(), "there is nothing to translate yet");
  const int original = tracks.updateGenerated(900, scene.root / "first.es.srt", "Dialogue", "spa",
      std::make_shared<const Cues>(Cues{{0, 2'000'000'000, "Hola."}}));
  controller.selectSubtitleTrack(original);
  expect(controller.translationObstacle().isEmpty(), "text can be translated");
  const auto files = [&] { return std::distance(fs::directory_iterator(scene.root), fs::directory_iterator{}); };
  const auto before = files();
  const auto translate = [&] {
    controller.translateSubtitles("de");
    expect(pump([&] { return !controller.captioning(); }), "the translation did not end");
  };
  translate();
  expect(controller.subtitleTracks().size() == 2 && label(controller, 1) == "German, translated from Spanish" &&
             controller.activeSubtitleTrack() == trackId(controller, 1) && controller.subtitleText() == "es>de Hola.",
         "the translation is a track, and shows");
  expect(files() == before, "no file is written");
  expect(controller.fileMemory().subtitle_file == "first.es.srt", "the next open shows what it was made from");
  controller.selectSubtitleTrack(original);
  translate();
  expect(controller.subtitleTracks().size() == 2 && controller.activeSubtitleTrack() == trackId(controller, 1),
         "asked again, the same translation shows");

  // A line it had nothing for is mentioned where the user will see it.
  const int partly = tracks.updateGenerated(901, scene.root / "other.es.srt", "Other", "spa",
      std::make_shared<const Cues>(Cues{{0, 2'000'000'000, "Hola."}, {2'000'000'000, 3'000'000'000, "Adiós."}}));
  controller.selectSubtitleTrack(partly);
  translate();
  expect(controller.lastNotice().contains("1 line") && controller.captionStatus().contains("still in Spanish"),
         "lines left over are mentioned: " + controller.captionStatus().toStdString());
  tracks.removeSource(trackId(controller, 3));
  tracks.removeSource(partly);

  // A cancel takes the unfinished track away and puts the original back.
  controller.selectSubtitleTrack(original);
  fake->held = true;
  controller.translateSubtitles("fr");
  expect(controller.captioning() && controller.translatingSubtitles() && !controller.translationObstacle().isEmpty(),
         "a translation is a job like captioning");
  controller.cancelCaptioning();
  expect(pump([&] { return !controller.captioning(); }), "a cancelled translation did not end");
  expect(controller.subtitleTracks().size() == 2 && controller.activeSubtitleTrack() == original &&
             controller.lastError().isEmpty(), "a cancel leaves things as they were");

  // Another file ends it: its result would belong to nothing.
  controller.translateSubtitles("fr");
  Access::setSource(controller, url(scene.second));
  expect(pump([&] { return !controller.captioning(); }), "a translation outlived its file");
  expect(controller.subtitleTracks().isEmpty(), "and left a track on the next one");
  fake->held = false;

  // Pictures and live captions have no text to give.
  wam::qt::SubtitleSources::Source bitmap;
  bitmap.bitmapCodec = wam::media::subtitles::BitmapCodec::HdmvPgs;
  tracks.setEmbeddedTracks({bitmap});
  tracks.setActiveId(1);
  const auto pictures = controller.translationObstacle();
  wam::qt::SubtitleSources::Source live;
  live.closedCaptions = true;
  tracks.setEmbeddedTracks({live});
  const auto closed = controller.translationObstacle();
  expect(pictures.contains("pictures") && closed.contains("Closed captions"), "why not is said");
  controller.translateSubtitles("de");
  expect(!controller.captioning() && controller.lastNotice().startsWith(closed), "and nothing is started");
}

// A Matroska file with one subtitle track, number 2, in Spanish.
void writeSpanishFilm(const fs::path &path) {
  const auto film = indexedFilm({.named = [](std::size_t caption) { return caption % 3 != 1; },
                                 .count = {},
                                 .payload = [](std::size_t caption) {
                                   const auto text = "Hola " + std::to_string(caption) + "."; // a sentence each
                                   const auto bytes = std::as_bytes(std::span(text));
                                   return Bytes(bytes.begin(), bytes.end());
                                 }});
  writeFile(path, std::string(reinterpret_cast<const char *>(film.data()), film.size()));
}

// Native playback gives up and mpv takes over, which lists the same tracks. A
// translation still belongs to the track it was made from.
void translatedAcrossRoutes() {
  using Kind = wam::FileMemory::Subtitle;
  Scene scene;
  auto &controller = scene.controller;
  const auto fake = std::make_shared<FakeTranslator>();
  Access::setTranslator(controller, fake);
  writeSpanishFilm(scene.first);
  std::vector<wam::qt::SubtitleSources::Source> native(2), mpv(2);
  for (int i = 0; i < 2; ++i) {
    native[i].number = mpv[i].number = i == 0 ? 7 : 2;
    native[i].codec = wam::media::subtitles::TextCodec::SubRip;
    native[i].filePath = scene.first;
    mpv[i].mpvSid = i + 1;
    native[i].language = mpv[i].language = i == 0 ? "eng" : "spa";
  }
  const auto remembersOriginal = [&] {
    const auto memory = controller.fileMemory();
    return memory.subtitle == Kind::Embedded && memory.subtitle_index == 1;
  };
  Access::listSubtitles(controller, true, native);
  controller.selectSubtitleTrack(2);
  controller.translateSubtitles("de");
  expect(pump([&] { return !controller.captioning(); }), "the translation did not end");
  expect(label(controller, 2).startsWith("German") && controller.activeSubtitleTrack() == trackId(controller, 2) &&
             remembersOriginal(), "a translation is shown, and its original remembered");

  Access::listSubtitles(controller, false, mpv);
  expect(controller.activeSubtitleTrack() == trackId(controller, 2) && remembersOriginal(),
         "and they are after the route changed: " + std::to_string(int(controller.fileMemory().subtitle)));
  controller.selectSubtitleTrack(2);
  controller.translateSubtitles("de");
  expect(!controller.captioning() && controller.activeSubtitleTrack() == trackId(controller, 2),
         "it is not made a second time");

  // The route changes while one is being made, which is then cancelled.
  Access::listSubtitles(controller, true, native);
  controller.selectSubtitleTrack(2);
  fake->held = true;
  fake->through = 1;
  controller.translateSubtitles("fr");
  expect(pump([&] { return controller.subtitleTracks().size() == 4; }) && controller.captioning() &&
             controller.activeSubtitleTrack() == trackId(controller, 3), "the unfinished translation is not shown");
  Access::listSubtitles(controller, false, mpv);
  controller.cancelCaptioning();
  expect(pump([&] { return !controller.captioning(); }), "a cancelled translation did not end");
  expect(controller.subtitleTracks().size() == 3 && controller.activeSubtitleTrack() == 2,
         "a cancel goes back to the original, not to none: " + std::to_string(controller.activeSubtitleTrack()));

  // Without the original there is nothing to remember, least of all "off".
  controller.selectSubtitleTrack(trackId(controller, 2));
  Access::listSubtitles(controller, true, {});
  expect(controller.fileMemory().subtitle == Kind::Unset, "subtitles nobody turned off are not remembered as off");
  controller.selectSubtitleTrack(wam::qt::SubtitleSources::kOffId);
  expect(controller.fileMemory().subtitle == Kind::Off, "those somebody did are");
}

// mpv lists tracks that WAM's readers leave out, so a place in one list is
// another track in the other. The number finds the chosen one again, when mpv
// takes over and when the file is opened the next time. An older WAM only wrote
// the place.
void rememberedByNumber() {
  using Kind = wam::FileMemory::Subtitle;
  const auto track = [](std::uint64_t number, const char *language) {
    wam::qt::SubtitleSources::Source source;
    source.number = number;
    source.label = source.language = QString::fromLatin1(language);
    return source;
  };
  Scene scene;
  auto &controller = scene.controller;
  const auto shown = [&] {
    const auto *source = Access::subtitles(controller).find(controller.activeSubtitleTrack());
    return source ? source->number : 0;
  };
  Access::listSubtitles(controller, true, {track(5, "eng"), track(9, "spa")});
  controller.selectSubtitleTrack(2);
  const auto memory = controller.fileMemory();
  expect(memory.subtitle == Kind::Embedded && memory.subtitle_number == 9 && memory.subtitle_index == 1,
         "the number is remembered, and the place for an older WAM");
  auto listed = std::vector{track(3, "jpn"), track(5, "eng"), track(9, "spa")};
  for (int i = 0; i < 3; ++i) listed[i].mpvSid = i + 1;
  Access::listSubtitles(controller, false, listed);
  expect(shown() == 9, "mpv goes on with the same subtitles: " + std::to_string(shown()));
  const auto restores = [&](wam::FileMemory wanted) {
    controller.selectSubtitleTrack(wam::qt::SubtitleSources::kOffId);
    Access::restoreSubtitle(controller, wanted);
    return shown();
  };
  expect(restores(memory) == 9, "the next time too: " + std::to_string(shown()));
  auto older = memory;
  older.subtitle_number = 0;
  expect(restores(older) == 5, "without a number the place counts");
  auto gone = memory;
  gone.subtitle_number = 77;
  expect(restores(gone) == 5, "and with one that the file does not have");
}

// A film's own track shows its first captions before the rest is read. Asked
// for then, a translation is still of the whole track.
void translatedWhileReading() {
  Scene scene;
  auto &controller = scene.controller;
  Access::setTranslator(controller, std::make_shared<FakeTranslator>());
  writeSpanishFilm(scene.first);
  wam::qt::SubtitleSources::Source source;
  source.number = 2;
  source.codec = wam::media::subtitles::TextCodec::SubRip;
  source.filePath = scene.first;
  source.language = "spa";
  auto &tracks = Access::subtitles(controller);
  tracks.setEmbeddedTracks({source});
  bool asked = false, reading = false;
  QObject::connect(&tracks, &wam::qt::SubtitleSources::cuesChanged, [&] {
    if (!tracks.hasCues() || std::exchange(asked, true))
      return;
    reading = tracks.loading() && tracks.textAt(6.2) == "Hola 3."; // 4 is not in the index
    controller.translateSubtitles("de");
  });
  controller.selectSubtitleTrack(tracks.sources().front().id);
  expect(pump([&] { return asked && !tracks.loading() && !controller.captioning(); }), "the translation did not end");
  const auto *made = tracks.find(controller.activeSubtitleTrack());
  expect(reading && made && made->generatedCues && made->generatedCues->size() == kFilmCaptions &&
             made->generatedCues->at(4).text == "es>de Hola 4.",
         "a track still being read is translated in full");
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
  sourceEndsEarly();
  audioTrack();
  spokenLanguage();
  translatedCaptions();
  translatedSubtitles();
  rememberedByNumber();
  translatedAcrossRoutes();
  translatedWhileReading();
  destinationTakenMeanwhile();
  exportProgress();
#ifdef __APPLE__
  downloadQuestion();
#endif
  if (failures == 0)
    std::cout << "background job checks passed\n";
  return failures == 0 ? 0 : 1;
}
