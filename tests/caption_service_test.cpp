#include "caption_service.hpp"
#include "jobs.hpp"
#include "support/expect.hpp"
#include "support/process_wait.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>

#ifndef _WIN32
#include <cerrno>
#include <csignal>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace std::chrono_literals;

static_assert(noexcept(std::declval<wam::CaptionService &>().cancel()),
              "caption cancellation must remain no-throw");

namespace {

#ifndef _WIN32
void exitSuccessfullyOnTerm(int) { _exit(0); }
#endif

std::string readFile(const fs::path &path) {
  std::ifstream input(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(input),
                     std::istreambuf_iterator<char>());
}

std::size_t captionTemporaryCount(const fs::path &directory) {
  std::size_t count = 0;
  for (const auto &entry : fs::directory_iterator(directory)) {
    const auto name = entry.path().filename().string();
    if (name.rfind(".wam-caption-", 0) == 0)
      ++count;
  }
  return count;
}

void writeFile(const fs::path &path, const std::string &contents) {
  std::ofstream output(path, std::ios::binary);
  output << contents;
  if (!output)
    throw std::runtime_error("could not write test file");
}

std::string toolName(const char *argv0) {
  return fs::path(argv0 ? argv0 : "").filename().string();
}

int runFakeCaptionTool(int argc, char **argv) {
  const std::string name = toolName(argv[0]);
  if (name.find("fake-ffmpeg") != std::string::npos) {
    if (argc < 2)
      return 2;
    const fs::path wav = argv[argc - 1];
    writeFile(wav, "RIFF-fake-16-kHz-mono-audio");
    if (const char *log = std::getenv("WAM_CAPTION_TEST_WAV_LOG"))
      writeFile(log, wav.string());
    // The source's drive went away partway: FFmpeg logs it and exits zero.
    if (name.find("unplugged") != std::string::npos)
      std::cerr << "[in#0/matroska,webm @ 0x9f9010000] Error during demuxing: "
                   "Input/output error\n";
    return 0;
  }
  if (name.find("fake-whisper") != std::string::npos) {
    bool cpu = false;
    for (int i=1;i<argc;++i) if (std::string(argv[i]) == "-ng") cpu = true;
    fs::path output_base;
    for (int i = 1; i + 1 < argc; ++i) {
      if (std::string(argv[i]) == "-of")
        output_base = argv[++i];
    }
    // Like the real one, it cannot do without its model.
    for (int i = 1; i + 1 < argc; ++i)
      if (std::string(argv[i]) == "-m" && !fs::exists(argv[i + 1])) {
        std::cerr << "error: failed to open '" << argv[i + 1] << "'\n";
        return 3;
      }
    // What each run was asked: its model, its language, and for what.
    if (const char *log = std::getenv("WAM_CAPTION_TEST_RUN_LOG")) {
      std::ofstream line(log, std::ios::app | std::ios::binary);
      for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "-m") line << fs::path(argv[i + 1]).stem().string();
        if (argument == "-l") line << " " << argv[i + 1];
        if (argument == "-dl" || argument == "-tr") line << " " << argument;
      }
      line << "\n";
    }
    if (std::string(argv[argc - 1]) == "-dl") {
      std::cerr << "whisper_full_with_state: auto-detected language: yue (p = 0.9)\n";
      return 0;
    }
    if (output_base.empty())
      return 3;
    for (int i = 1; i < argc; ++i)
      if (std::string(argv[i]) == "-tr") {
        std::cout << "[00:00:00.000 --> 00:00:02.000]  Said in English.\n"
                     "[00:00:02.000 --> 00:00:03.000]  And again.\n";
        writeFile(output_base.string() + ".srt", "1\n00:00:02,000 --> 00:00:03,000\n And again.\n\n");
        return 0;
      }
#ifndef _WIN32
    if (name.find("descendant") != std::string::npos &&
        (name.find("gpu") == std::string::npos || !cpu)) {
      signal(SIGTERM, exitSuccessfullyOnTerm);
      const pid_t descendant = fork();
      if (descendant < 0)
        return 4;
      if (descendant == 0) {
        signal(SIGTERM, SIG_IGN);
        if (const char *log =
                std::getenv("WAM_CAPTION_TEST_DESCENDANT_PID_LOG"))
          writeFile(log, std::to_string(getpid()));

        // More than the service's retained diagnostic cap also exceeds a
        // typical pipe buffer. Cancellation must keep draining while it waits
        // through the graceful process-group deadline.
        std::array<char, 4096> diagnostic{};
        diagnostic.fill('x');
        for (int block = 0; block < 32; ++block) {
          std::size_t written = 0;
          while (written < diagnostic.size()) {
            const ssize_t count =
                write(STDOUT_FILENO, diagnostic.data() + written,
                      diagnostic.size() - written);
            if (count > 0) {
              written += static_cast<std::size_t>(count);
            } else if (count < 0 && errno == EINTR) {
              continue;
            } else {
              break;
            }
          }
        }
        for (;;)
          pause();
      }
      for (;;)
        pause();
    }
#endif
    if (name.find("stream") != std::string::npos) {
      std::cerr << "[00:00:00.000 --> 00:00:59.000] diagnostic impostor\n" << std::flush;
      std::cout << "noise [00:00:00.000 --> 00:00:59.000] ignored\n";
      std::cout << "[00:00:00.000 --> 00:00:01.000]" << std::flush;
      std::this_thread::sleep_for(80ms);
      std::cout << " First sentence.\r\n" << std::flush;
      std::this_thread::sleep_for(80ms);
      std::cout << "[00:00:01.000 --> 00:00:02.000] Second sentence.\n" << std::flush;
      std::this_thread::sleep_for(80ms);
      std::cout << "[00:00:02.000 --> 00:00:03.000] EOF sentence." << std::flush;
    }
    // Runs until the cancellation under test terminates it.
    if (name.find("slow") != std::string::npos)
      for (;;)
        std::this_thread::sleep_for(1h);
    fs::path srt = output_base;
    srt += ".srt";
    // whisper-cli exits zero even when the disk filled up partway through its
    // SRT: every cue reached stdout, but the file stops early.
    if (name.find("cutoff") != std::string::npos) {
      std::cout << "[00:00:00.000 --> 00:00:01.000]  First sentence.\n"
                   "[00:00:01.000 --> 00:00:02.000]  Second sentence.\n";
      writeFile(srt, "1\n00:00:00,000 --> 00:00:01,000\n First sentence.\n\n"
                     "2\n00:00:01,000 --> 00:00:02,000\n Second se");
    } else if (name.find("stream") != std::string::npos)
      writeFile(srt, "1\n00:00:00,000 --> 00:00:01,000\n First sentence.\n\n"
                     "2\n00:00:01,000 --> 00:00:02,000\n Second sentence.\n\n"
                     "3\n00:00:02,000 --> 00:00:03,000\n EOF sentence.\n\n");
    else if (name.find("empty") != std::string::npos)
      writeFile(srt, "");
    else
      writeFile(srt, "1\n00:00:00,000 --> 00:00:01,000\nHello from WAM.\n");
    return 0;
  }
  return -1;
}

struct TestDirectory {
  fs::path path;
  explicit TestDirectory(const fs::path &base) {
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    path = base / ("wam-caption-service-test-" + std::to_string(stamp));
    fs::create_directories(path);
  }
  ~TestDirectory() {
    std::error_code ignored;
    fs::remove_all(path, ignored);
  }
};

fs::path copyAsTool(const fs::path &test_executable, const fs::path &directory,
                    const std::string &name) {
#ifdef _WIN32
  const fs::path destination = directory / (name + ".exe");
#else
  const fs::path destination = directory / name;
#endif
  fs::copy_file(test_executable, destination,
                fs::copy_options::overwrite_existing);
#ifndef _WIN32
  fs::permissions(destination,
                  fs::perms::owner_exec | fs::perms::group_exec |
                      fs::perms::others_exec,
                  fs::perm_options::add);
#endif
  return destination;
}

wam::CaptionRequest requestFor(const fs::path &directory,
                               const fs::path &ffmpeg, const fs::path &whisper,
                               const std::string &output_name) {
  wam::CaptionRequest request;
  request.input = directory / "input media.wav";
  request.output_srt = directory / output_name;
  request.tools.ffmpeg = ffmpeg;
  request.tools.whisper = whisper;
  request.tools.model = directory / "model.bin";
  writeFile(request.input, "non-empty-media");
  writeFile(request.tools.model, "non-empty-model");
  request.options.threads = 2;
  request.options.prefer_apple = false;
  request.options.language = "en";
  return request;
}

// A model file as far as captionModelIsEnglishOnly reads it.
std::string modelHeader(int vocabulary) {
  std::string header;
  for (const std::uint32_t word : {0x67676d6cU, static_cast<std::uint32_t>(vocabulary)})
    for (int shift = 0; shift < 32; shift += 8)
      header += static_cast<char>(word >> shift);
  return header;
}

// The stretches come from all over the file, so music at the start does not
// decide the language.
void languageSample(const fs::path &directory) {
  constexpr std::uint32_t kSecond = 32000;
  const auto wav = directory / "long.wav", sample = directory / "sample.wav";
  const auto write = [&](std::uint32_t seconds) {
    const std::uint32_t length = seconds * kSecond;
    const auto number = [](std::uint32_t value) {
      std::string bytes;
      for (int shift = 0; shift < 32; shift += 8)
        bytes += static_cast<char>(value >> shift);
      return bytes;
    };
    std::string audio;
    for (std::uint32_t second = 0; second < seconds; ++second)
      audio.append(kSecond, static_cast<char>(second));
    // FFmpeg puts a LIST chunk before the audio.
    writeFile(wav, "RIFF" + number(length + 46) + "WAVEfmt " + number(16) + std::string(16, '\1') +
                       "LIST" + number(2) + "xx" + "data" + number(length) + audio);
  };
  write(100);
  expect(wam::captionLanguageSample(wav, sample), "a long file is sampled");
  const auto contents = readFile(sample);
  expect(contents.size() == 44 + 30 * kSecond, "the sample is the 30 seconds Whisper listens to");
  std::string heard;
  for (std::size_t i = 44; i < contents.size(); i += 3 * kSecond)
    heard += std::to_string(static_cast<int>(contents[i + kSecond])) + " ";
  expect(heard == "4 14 24 34 44 54 64 74 84 94 ", "it is taken from all over the file: " + heard);
  write(30);
  expect(!wam::captionLanguageSample(wav, sample), "a short file is heard whole");
  writeFile(wav, "not audio");
  expect(!wam::captionLanguageSample(wav, sample), "anything else is left to Whisper");
}

// The older English model goes on captioning English, and says so for the rest.
void englishOnlyModel(const fs::path &directory, const fs::path &ffmpeg, const fs::path &whisper) {
  const auto run = [&](int vocabulary, const std::string &language) {
    auto request = requestFor(directory, ffmpeg, whisper, "language.srt");
    writeFile(request.tools.model, modelHeader(vocabulary));
    request.options.language = language;
    wam::CaptionService service;
    expect(service.start(request), "language request refused");
    service.wait();
    return service.status();
  };
  auto status = run(51864, "auto");
  expect(status.succeeded() && status.language == "en" && !status.language_detected,
         "the English model captions English without listening for another language");
  status = run(51864, "es");
  expect(!status.succeeded() && status.error.find("Spanish") != std::string::npos,
         "the English model refuses Spanish by name");
  status = run(51865, "es");
  expect(status.succeeded() && status.language == "es", "the multilingual model does not");
}

// What the system would answer, and how often it was asked.
struct FakeTranslator final : wam::Translator {
  Readiness ready = Readiness::Ready;
  std::atomic<int> batches{0};
  std::function<void()> during = [] {};
  std::string failure;
  std::string unknown = "-";  // A sentence it has nothing for.
  // Asked this many times, the system stops answering, for as long as Apple's
  // was seen not to.
  std::atomic<int> silent_after{1000};
  std::atomic<bool> waiting{false};
  Readiness readiness(const std::string &, const std::string &,
                      const wam::detail::CancellationFlag &cancellation) override {
    if (silent_after-- > 0) return ready;
    waiting = true;
    waitUntil([&] { return cancellation.requested(); }, 9s);
    waiting = false;
    return Readiness::NoAnswer;
  }
  std::string identify(const std::string &text) override {
    return text.find("Hola") != std::string::npos ? "es" : "";
  }
  Result translate(const std::vector<std::string> &texts, const std::string &from, const std::string &to,
                   const wam::detail::CancellationFlag &) override {
    ++batches;
    during();
    if (!failure.empty()) return {{}, failure};
    Result result;
    for (const auto &text : texts)
      result.texts.push_back(text == unknown ? "" : from + ">" + to + " " + text);
    return result;
  }
};

// Runs a request, answering a question about a language pack with `answer`.
wam::CaptionStatus finish(wam::CaptionRequest request, const std::function<void(wam::CaptionService &)> &answer = {}) {
  wam::CaptionService service;
  expect(service.start(std::move(request)), "translation request refused");
  const bool ended = waitUntil([&] {
    if (answer && service.status().needsLanguagePack()) answer(service);
    return service.finished();
  }, 30s);
  expect(ended, "the translation did not end");
  service.cancel();
  service.wait();
  return service.status();
}

// The better model writes the captions; the one that ships goes on listening
// for the language and translating.
void betterModel(const fs::path &directory, const fs::path &ffmpeg, const fs::path &whisper) {
  const auto log = directory / "runs.log";
  bool keep = true;
#ifdef _WIN32
  _putenv_s("WAM_CAPTION_TEST_RUN_LOG", log.string().c_str());
#else
  setenv("WAM_CAPTION_TEST_RUN_LOG", log.c_str(), 1);
#endif
  const auto runs = [&](const fs::path &better) {
    fs::remove(log);
    auto request = requestFor(directory, ffmpeg, whisper, "better.srt");
    request.options.language = "auto";
    request.options.prefer_apple = !better.empty(); // It is not asked beside a better model.
    request.translate_to = "en";
    request.tools.better_model = better;
    fs::remove(directory / "better.bin");
    if (!better.empty() && keep) writeFile(better, "better");
    const auto status = finish(std::move(request));
    expect(status.succeeded() && status.engine == wam::CaptionEngine::Whisper && status.language == "yue",
           "captions with a chosen model: " + status.error);
    return readFile(log);
  };
  const auto with = runs(directory / "better.bin"), without = runs({});
  // Deleted in Preferences after the job began: the captions are made anyway.
  keep = false;
  const auto deleted = runs(directory / "better.bin");
  expect(deleted == without, "without its model the base model does it: " + deleted);
  expect(with == "model auto -dl\nbetter yue\nmodel zh -tr\n", "the better model only transcribes: " + with);
  expect(without == "model auto -dl\nmodel zh\nmodel zh -tr\n", "the base model takes Cantonese as Chinese: " + without);
#ifdef _WIN32
  _putenv_s("WAM_CAPTION_TEST_RUN_LOG", "");
#else
  unsetenv("WAM_CAPTION_TEST_RUN_LOG");
#endif
}

void translation(const fs::path &directory, const fs::path &ffmpeg, const fs::path &whisper) {
  using Readiness = wam::Translator::Readiness;
  using Cues = std::vector<wam::media::subtitles::Cue>;
  const auto translator = std::make_shared<FakeTranslator>();
  Cues shown;
  wam::CaptionTranslation last;
  int number = 0;
  // Captions in Spanish, and what becomes of them in `to`.
  const auto request = [&](const std::string &to, std::shared_ptr<wam::Translator> with) {
    auto made = requestFor(directory, ffmpeg, whisper, "film" + std::to_string(++number) + ".srt");
    made.options.language = "es";
    made.translate_to = to;
    made.translator = std::move(with);
    made.committed = [](const fs::path &, const std::string &) {
      return Cues{{0, 2'000'000'000, "Hola a"}, {2'000'000'000, 3'500'000'000, "todos."}};
    };
    made.translated = [&](Cues cues, const wam::CaptionTranslation &translation) {
      shown = std::move(cues);
      last = translation;
    };
    shown.clear();
    last = {};
    return made;
  };
  const auto film = [&](const std::string &ending) {
    return directory / ("film" + std::to_string(number) + ending);
  };

  auto status = finish(request("de", translator));
  expect(status.succeeded() && status.warning.empty(), "captions and translation: " + status.error + status.warning);
  expect(readFile(film(".srt")).find("Hello from WAM") != std::string::npos, "the captions stay as they were made");
  expect(readFile(film(".de.srt")) == "1\n00:00:00,000 --> 00:00:02,000\nes>de Hola\n\n"
                                      "2\n00:00:02,000 --> 00:00:03,500\na todos.\n\n",
         "the translation is saved beside them: " + readFile(film(".de.srt")));
  expect(last.complete && last.saved == film(".de.srt") && last.from == "es" && shown.size() == 2, "and delivered");

  auto taken = request("de", translator);
  writeFile(film(".de.srt"), "somebody's own");
  status = finish(std::move(taken));
  expect(readFile(film(".de.srt")) == "somebody's own" && readFile(film(".de 2.srt")).find("es>de") != std::string::npos &&
             status.warning.find(".de 2.srt") != std::string::npos,
         "a file nobody was asked about is never replaced: " + status.warning);

  // Without Apple Translation there is still English, straight from the speech.
  status = finish(request("en", nullptr));
  expect(readFile(film(".en.srt")) == "1\n00:00:00,000 --> 00:00:02,000\nSaid in English.\n\n"
                                      "2\n00:00:02,000 --> 00:00:03,000\nAnd again.\n\n" &&
             status.warning.empty(), "Whisper translates into English: " + status.warning);
  status = finish(request("de", nullptr));
  expect(status.succeeded() && !fs::exists(film(".de.srt")) && fs::exists(film(".srt")) &&
             status.warning.find("only into English") != std::string::npos,
         "and into nothing else, which is said: " + status.warning);
  auto swahili = request("de", translator);
  swahili.options.language = "sw";
  status = finish(std::move(swahili));
  expect(status.warning.find("Swahili") != std::string::npos, "nor does Apple know every language: " + status.warning);
  status = finish(request("es", translator));
  expect(status.succeeded() && status.warning.empty() && !last.complete, "Spanish is not translated into Spanish");

  // Chinese was heard, the other script is wanted, and Apple has no such pair.
  // English in another spelling is nothing to speak of.
  translator->ready = Readiness::Unsupported;
  for (const auto &[spoken, wanted, said] : {std::tuple{"zh", "zh-TW", "Chinese (Traditional)"}, std::tuple{"en", "en-GB", ""}}) {
    auto variant = request(wanted, translator);
    variant.options.language = spoken;
    status = finish(std::move(variant));
    expect(status.succeeded() && !last.complete && !fs::exists(film(std::string(".") + wanted + ".srt")) &&
               status.warning.empty() == std::string(said).empty() && status.warning.find(said) != std::string::npos,
           std::string("why ") + wanted + " is missing is said where it matters: " + status.warning);
  }
  translator->ready = Readiness::Ready;

  // A language the system has to download first.
  translator->ready = Readiness::NeedsDownload;
  int questions = 0;
  status = finish(request("de", translator), [&](wam::CaptionService &service) {
    ++questions;
    expect(service.status().pack_from == "es" && service.status().pack_to == "de", "the question names both languages");
    translator->ready = Readiness::Ready;
    service.respondToDownload(true);
  });
  expect(questions >= 1 && fs::exists(film(".de.srt")), "translates once it is there");
  translator->ready = Readiness::NeedsDownload;
  const auto decline = [](wam::CaptionService &service) { service.respondToDownload(true); };
  status = finish(request("de", translator), decline);
  expect(status.succeeded() && fs::exists(film(".srt")) && !fs::exists(film(".de.srt")) &&
             status.warning.find("Translation Languages") != std::string::npos,
         "without it the captions are kept, and where to add it is said: " + status.warning);
  status = finish(request("en", translator), decline);
  expect(readFile(film(".en.srt")).find("Said in English") != std::string::npos && status.warning.empty(),
         "but English does not need it");
  translator->ready = Readiness::NoAnswer;
  status = finish(request("de", translator));
  expect(status.succeeded() && status.warning.find("not answering") != std::string::npos &&
             status.warning.find("cannot be translated") == std::string::npos,
         "a system that is busy has not said no: " + status.warning);
  translator->ready = Readiness::Ready;

  // Whatever goes wrong with a translation, the captions are kept.
  translator->failure = "No.";
  status = finish(request("de", translator));
  expect(status.succeeded() && fs::exists(film(".srt")) && status.warning.find("No.") != std::string::npos,
         "a failed translation leaves the captions: " + status.warning);
  translator->failure.clear();
  {
    auto stopped = request("de", translator);
    wam::CaptionService service;
    translator->during = [&] { service.cancel(); };
    expect(service.start(std::move(stopped)), "cancel request refused");
    service.wait();
    translator->during = [] {};
    expect(service.status().succeeded() && fs::exists(film(".srt")) && !fs::exists(film(".de.srt")) && !last.complete,
           "and so does a cancel");
  }
  expect(captionTemporaryCount(directory) == 0, "no staging file is left");

  // Closing the window or quitting waits for the worker, so a system that does
  // not answer must not hold it: not at the first question, nor after a pack.
  for (const int answered : {0, 1}) {
    translator->ready = Readiness::NeedsDownload;
    translator->silent_after = answered;
    auto stuck = request("de", translator);
    wam::CaptionService service;
    expect(service.start(std::move(stuck)), "stuck request refused");
    expect(waitUntil([&] {
      if (service.status().needsLanguagePack()) service.respondToDownload(true);
      return translator->waiting.load();
    }, 20s), "the system was not asked");
    const auto closed = std::chrono::steady_clock::now();
    service.cancel();
    service.wait();
    expect(std::chrono::steady_clock::now() - closed < 2s && service.status().cancelled(),
           "a cancel ends the wait for Apple's answer");
  }
  translator->silent_after = 1000;
  translator->ready = Readiness::Ready;

  // Subtitles that exist already: nothing is saved.
  const auto existing = [&](Cues cues, const std::string &language) {
    auto made = request("de", translator);
    made.options.language = language;
    made.subtitles = [cues](const wam::detail::CancellationFlag &) {
      if (cues.empty()) throw std::runtime_error("They could not be read.");
      return cues;
    };
    return finish(std::move(made), decline);
  };
  const Cues spanish{{5, 9, "Hola."}};
  status = existing(spanish, "auto");
  expect(status.succeeded() && status.language == "es" && last.complete && last.saved.empty() &&
             shown.size() == 1 && shown[0].text == "es>de Hola." && shown[0].endNanoseconds == 9 && !fs::exists(film(".srt")),
         "subtitles are translated without a file");
  translator->unknown = "Adiós.";
  status = existing({{5, 9, "Hola."}, {9, 12, "Adiós."}}, "es");
  expect(status.succeeded() && shown.size() == 2 && shown[1].text == "Adiós." &&
             status.warning == "1 line could not be translated and is still in Spanish.",
         "a line left in the old language is not passed over in silence: " + status.warning);
  translator->unknown = "Hola a todos.";
  status = finish(request("de", translator));
  expect(status.succeeded() && !fs::exists(film(".de.srt")) && status.warning.find("without a translation") != std::string::npos,
         "a translation of nothing is none: " + status.warning);
  translator->unknown = "-";
  expect(existing({{5, 9, "?"}}, "auto").error.find("language") != std::string::npos, "an unknown language is an error");
  expect(existing(spanish, "de").error.find("already in German") != std::string::npos, "German is not translated into German");
  const auto swahili_text = existing(spanish, "sw").error;
  expect(swahili_text.find("Swahili") != std::string::npos && swahili_text.find("English") == std::string::npos,
         "text has no way into English: " + swahili_text);
  const auto script = [&] {
    auto made = request("zh-TW", translator);
    made.options.language = "zh";
    made.subtitles = [](const wam::detail::CancellationFlag &) { return Cues{{5, 9, "你好。"}}; };
    return finish(std::move(made)).error;
  };
  translator->ready = Readiness::Unsupported;
  expect(script().find("does not turn Chinese into") != std::string::npos, "subtitles in the other script are not the same: " + script());
  translator->ready = Readiness::Ready;
  expect(script().empty(), "and are translated once Apple can");
  expect(existing({}, "es").error.find("could not be read") != std::string::npos, "the reason is passed on");
  translator->ready = Readiness::NeedsDownload;
  expect(existing(spanish, "es").error.find("Translation Languages") != std::string::npos, "a missing language is an error");

  expect(wam::translatedCaptionPath("/a/film.srt", "es", "zh-TW") == fs::path("/a/film.zh-TW.srt") &&
             wam::translatedCaptionPath("/a/film.es.srt", "es", "en") == fs::path("/a/film.en.srt") &&
             wam::translatedCaptionPath("/a/mr.bo.srt", "es", "en") == fs::path("/a/mr.bo.en.srt"),
         "the translation is named for the film and its language");
}
// Only bounds a failure: macOS checks each tool copied here before its first
// run, which took 3.5 s on a Mac that was otherwise idle.
constexpr auto kSlowStart = 20s;

void waitForStage(wam::CaptionService &service, wam::CaptionStage stage) {
  if (!waitUntil([&] {
        const auto status = service.status();
        return status.stage == stage || status.finished();
      }, kSlowStart))
    throw std::runtime_error("caption service did not reach expected stage");
}

} // namespace

// Time asleep is not a stall. Nothing here can put the Mac to sleep, but one
// that has slept since it started has clocks that disagree (one that has not,
// such as a CI runner, cannot tell).
void watchdogIgnoresSleep() {
#ifdef __APPLE__
  const std::chrono::nanoseconds awake(clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
  expect(wam::detail::captionWatchdogNow() - awake < 1s,
         "the stall watchdog must not count time asleep");
#endif
}

int main(int argc, char **argv) {
  const int fake_result = runFakeCaptionTool(argc, argv);
  if (fake_result >= 0)
    return fake_result;

  try {
    watchdogIgnoresSleep();
    TestDirectory temporary(fs::temp_directory_path());
    const fs::path this_executable = fs::weakly_canonical(argv[0]);
    const auto fake_ffmpeg =
        copyAsTool(this_executable, temporary.path, "fake-ffmpeg");
    const auto fake_whisper =
        copyAsTool(this_executable, temporary.path, "fake-whisper");
    const auto empty_whisper =
        copyAsTool(this_executable, temporary.path, "fake-whisper-empty");
    const auto slow_whisper =
        copyAsTool(this_executable, temporary.path, "fake-whisper-slow");
#ifndef _WIN32
    const auto descendant_whisper = copyAsTool(
        this_executable, temporary.path, "fake-whisper-descendant");
#endif

    languageSample(temporary.path);
    englishOnlyModel(temporary.path, fake_ffmpeg, fake_whisper);
    translation(temporary.path, fake_ffmpeg, fake_whisper);
    betterModel(temporary.path, fake_ffmpeg, fake_whisper);

    const fs::path awkward = temporary.path / "media ' ; & $ file.mov";
    const fs::path awkward_wav = temporary.path / "audio ' ; & $ file.wav";
    const auto audio_arguments =
        wam::captionAudioArguments(awkward, awkward_wav);
    const auto has = [](const std::vector<std::string> &args,
                        std::string_view value) {
      return std::find(args.begin(), args.end(), value) != args.end();
    };
    expect(has(audio_arguments, awkward.string()),
          "the input path is passed as one unquoted argument");
    expect(has(audio_arguments, "-nostdin"),
          "FFmpeg command must not read from the app's input");

    const fs::path wav_log = temporary.path / "wav-path.log";
#ifdef _WIN32
    _putenv_s("WAM_CAPTION_TEST_WAV_LOG", wav_log.string().c_str());
#else
    setenv("WAM_CAPTION_TEST_WAV_LOG", wav_log.c_str(), 1);
#endif

    // Metal is the default; opting out to CPU adds -ng and changes no other argv.
    {
      wam::CaptionOptions options;
      auto args = wam::captionWhisperArguments("model","audio","output",options);
      expect(!has(args, "-ng"),"default must use Metal");
      options.use_gpu=false;
      auto cpu = wam::captionWhisperArguments("model","audio","output",options);
      expect(has(cpu, "-ng"),"CPU opt-out must pass -ng");
      cpu.erase(std::find(cpu.begin(), cpu.end(), "-ng"));
      expect(cpu == args,"CPU opt-out changed argv beyond -ng");
    }
#ifndef _WIN32
    // No real GPU required: hung Metal leader + TERM-ignoring descendant must
    // be killed as a group, then exactly one CPU retry must publish the SRT.
    {
      const auto gpu = copyAsTool(this_executable,temporary.path,"fake-whisper-gpu-descendant");
      const auto log = temporary.path/"watchdog-descendant.pid";
      setenv("WAM_CAPTION_TEST_DESCENDANT_PID_LOG",log.c_str(),1);
      auto request=requestFor(temporary.path,fake_ffmpeg,gpu,"watchdog.srt");
      // The window never expires in real time; the test expires it by
      // skewing the watchdog clock once the descendant exists.
      constexpr unsigned kWindowMs = 60'000;
      request.options.use_gpu=true; request.options.gpu_watchdog_ms=kWindowMs;
      wam::CaptionService service;
      expect(service.start(request),"watchdog request refused");
      const bool descendant_started = waitForFile(log, kSlowStart);
      expect(descendant_started,"GPU descendant not started");
      const auto expired=std::chrono::steady_clock::now();
      wam::detail::captionWatchdogClockSkewMs += kWindowMs;
      service.wait();
      wam::detail::captionWatchdogClockSkewMs = 0;
      expect(service.succeeded(),"watchdog CPU retry must succeed");
      expect(std::chrono::steady_clock::now()-expired < 3s,"watchdog wedged");
      expect(descendant_started &&
             waitForProcessExit(static_cast<pid_t>(std::stol(readFile(log))),1s),
             "watchdog leaked descendant");
      expect(readFile(request.output_srt).find("Hello from WAM")!=std::string::npos,"retry not committed");
      unsetenv("WAM_CAPTION_TEST_DESCENDANT_PID_LOG");
    }
#endif

    {
      auto request = requestFor(temporary.path, fake_ffmpeg, fake_whisper,
                                "missing-model.srt");
      request.tools.model = temporary.path / "missing-model.bin";
      wam::CaptionService service;
      expect(service.start(request), "missing model request starts validation");
      service.wait();
      const auto error = service.status().error;
      expect(error.find("caption model") != std::string::npos && error.size() < 100,
            "missing model has a short actionable explanation");
      expect(error.find(temporary.path.string()) == std::string::npos,
            "model search paths stay out of the user error");
    }

    // Fragmented stdout and an unterminated final line are consumed once,
    // in order. Timestamp-shaped stderr cannot poison the watchdog watermark.
    {
      auto tool = copyAsTool(this_executable,temporary.path,"fake-whisper-stream");
      auto request = requestFor(temporary.path,fake_ffmpeg,tool,"stream.srt");
      std::vector<wam::CaptionSegment> delivered;
      const auto caller = std::this_thread::get_id();
      bool offMain = true, beforeCommit = false;
      wam::CaptionService service;
      request.live_segments = [&](auto segments, const std::string&) {
        offMain &= std::this_thread::get_id() != caller;
        expect(service.status().stage == wam::CaptionStage::Transcribing,"segment must arrive during backend transcription");
        beforeCommit |= !fs::exists(request.output_srt);
        delivered = std::move(segments);
      };
      expect(service.start(request),"stream request refused"); service.wait();
      expect(service.succeeded() && offMain && beforeCommit,"live delivery missing");
      expect(delivered.size()==3 && delivered[0].text=="First sentence." &&
            delivered[1].start==1 && delivered[2].text=="EOF sentence.",
            "fragmented stdout must yield ordered live segments exactly once");
    }

    // A valid tool exit is followed by SRT verification and an output commit.
    {
      auto request = requestFor(temporary.path, fake_ffmpeg, fake_whisper,
                                "captions without extension");
      writeFile(request.output_srt.string() + ".srt", "old captions");
      wam::CaptionService service;
      expect(service.start(request), "valid caption request should start");
      expect(!service.start(request),
            "a second concurrent request must be refused");
      expect(waitUntil([&] { return service.finished(); }, kSlowStart),
             "caption worker did not publish completion");
      expect(captionTemporaryCount(temporary.path) == 0,
            "terminal status was published before staging cleanup");
      expect(!fs::exists(fs::path(readFile(wav_log))),
            "terminal status was published before audio cleanup");
      service.wait();
      const auto status = service.status();
      expect(status.stage == wam::CaptionStage::Completed,
            "valid caption pipeline should complete");
      expect(status.succeeded() && status.finished() && !status.running(),
            "successful status flags are inconsistent");
      expect(status.progress == 1.0f, "successful progress must reach one");
      expect(status.output_srt.extension() == ".srt",
            "service should normalize the SRT extension");
      expect(readFile(status.output_srt).find("Hello from WAM") !=
                std::string::npos,
            "generated SRT was not committed");
      // The save dialog asked about the name without its extension.
      expect(readFile(request.output_srt.string() + ".srt") == "old captions" &&
                 status.output_srt.filename() == "captions without extension 2.srt",
             "a file nobody was asked about must not be replaced");
      expect(status.warning.find("captions without extension 2.srt") != std::string::npos,
             "the warning must name the file really saved");
      expect(captionTemporaryCount(temporary.path) == 0,
            "successful captioning leaked a staging file");
      const fs::path used_wav = readFile(wav_log);
      expect(!used_wav.empty() && !fs::exists(used_wav),
            "temporary WAV was not cleaned up");
    }

    // No-overwrite mode still commits atomically when the destination is free.
    {
      auto request = requestFor(temporary.path, fake_ffmpeg, fake_whisper,
                                "no-overwrite-success.srt");
      request.options.overwrite = false;
      wam::CaptionService service;
      expect(service.start(request), "no-overwrite request should start");
      service.wait();
      const auto status = service.status();
      expect(status.stage == wam::CaptionStage::Completed && status.succeeded(),
            "no-overwrite request should commit to a free destination");
      expect(readFile(request.output_srt).find("Hello from WAM") !=
                std::string::npos,
            "no-overwrite commit did not save the generated SRT");
      expect(captionTemporaryCount(temporary.path) == 0,
            "no-overwrite captioning leaked a staging file");
    }

    // No-overwrite mode must preserve an existing destination.
    {
      auto request = requestFor(temporary.path, fake_ffmpeg, fake_whisper,
                                "no-overwrite-existing.srt");
      request.options.overwrite = false;
      writeFile(request.output_srt, "keep existing captions");
      wam::CaptionService service;
      expect(service.start(request),
            "existing no-overwrite request should validate asynchronously");
      service.wait();
      const auto status = service.status();
      expect(status.stage == wam::CaptionStage::Failed && !status.succeeded(),
            "no-overwrite request must fail for an existing destination");
      expect(readFile(request.output_srt) == "keep existing captions",
            "no-overwrite request modified an existing destination");
      expect(captionTemporaryCount(temporary.path) == 0,
            "failed no-overwrite request leaked a staging file");
    }

    // A zero exit code cannot turn a missing/empty SRT into success.
    {
      auto request = requestFor(temporary.path, fake_ffmpeg, empty_whisper,
                                "empty-output.srt");
      writeFile(request.output_srt, "existing captions must survive");
      wam::CaptionService service;
      expect(service.start(request), "empty-output request should start");
      service.wait();
      const auto status = service.status();
      expect(status.stage == wam::CaptionStage::Failed && !status.succeeded(),
            "empty SRT must fail even when whisper exits zero");
      expect(status.error.find("non-empty SRT") != std::string::npos,
            "empty SRT failure should be actionable");
      expect(readFile(request.output_srt) == "existing captions must survive",
            "invalid staged SRT must not modify an existing output");
      expect(captionTemporaryCount(temporary.path) == 0,
            "failed captioning leaked a staging file");
    }

    // Nor can FFmpeg's hide that the source stopped being readable.
    {
      const auto unplugged_ffmpeg =
          copyAsTool(this_executable, temporary.path, "fake-ffmpeg-unplugged");
      auto request = requestFor(temporary.path, unplugged_ffmpeg, fake_whisper,
                                "unplugged-output.srt");
      writeFile(request.output_srt, "existing captions must survive");
      wam::CaptionService service;
      expect(service.start(request), "unplugged request should start");
      service.wait();
      const auto status = service.status();
      expect(status.stage == wam::CaptionStage::Failed &&
                 status.error.find("read to the end") != std::string::npos,
            "a source read error must fail with its cause");
      expect(readFile(request.output_srt) == "existing captions must survive",
            "a partly read source must not replace existing captions");
    }

    // Nor can it turn an SRT that a full disk cut off into success.
    {
      const auto cutoff_whisper =
          copyAsTool(this_executable, temporary.path, "fake-whisper-cutoff");
      auto request = requestFor(temporary.path, fake_ffmpeg, cutoff_whisper,
                                "cutoff-output.srt");
      writeFile(request.output_srt, "existing captions must survive");
      wam::CaptionService service;
      expect(service.start(request), "cut-off request should start");
      service.wait();
      const auto status = service.status();
      expect(status.stage == wam::CaptionStage::Failed,
            "an SRT missing the end of its last cue must fail");
      expect(status.error.find("free space") != std::string::npos,
            "a cut-off SRT failure should name the likely cause");
      expect(readFile(request.output_srt) == "existing captions must survive",
            "a cut-off SRT must not replace existing captions");
      expect(captionTemporaryCount(temporary.path) == 0,
            "cut-off captioning leaked a staging file");
    }

    // Validation is also asynchronous and reports the precise bad resource.
    {
      auto request = requestFor(temporary.path, fake_ffmpeg, fake_whisper,
                                "validation.srt");
      request.input = temporary.path / "missing-input.mov";
      wam::CaptionService service;
      expect(service.start(request), "invalid request should enter validation");
      service.wait();
      const auto status = service.status();
      expect(status.stage == wam::CaptionStage::Failed,
            "missing input should fail validation");
      expect(status.error.find("Input media was not found") != std::string::npos,
            "missing input error should identify the input");
    }

    // Cancellation terminates the active child process and still performs WAV
    // cleanup. This also keeps CaptionService destruction bounded.
    {
      auto request = requestFor(temporary.path, fake_ffmpeg, slow_whisper,
                                "cancelled.srt");
      writeFile(request.output_srt, "existing captions must survive cancel");
      wam::CaptionService service;
      expect(service.start(request), "cancellable request should start");
      waitForStage(service, wam::CaptionStage::Transcribing);
      const auto started = std::chrono::steady_clock::now();
      service.cancel();
      service.wait();
      const auto elapsed = std::chrono::steady_clock::now() - started;
      const auto status = service.status();
      expect(status.stage == wam::CaptionStage::Cancelled && status.cancelled(),
            "cancelled request should have terminal cancelled state");
      expect(elapsed < 2s, "cancelling a caption subprocess took too long");
      expect(readFile(request.output_srt) ==
                "existing captions must survive cancel",
            "cancelled captions must not modify an existing output");
      expect(captionTemporaryCount(temporary.path) == 0,
            "cancelled captioning leaked a staging file");
      const fs::path used_wav = readFile(wav_log);
      expect(!used_wav.empty() && !fs::exists(used_wav),
            "cancelled request leaked its temporary WAV");

      auto retry = requestFor(temporary.path, fake_ffmpeg, fake_whisper,
                              "retry-after-cancel.srt");
      expect(service.start(retry),
            "caption service should be reusable after cancellation");
      service.wait();
      const auto retry_status = service.status();
      expect(retry_status.stage == wam::CaptionStage::Completed &&
                retry_status.succeeded(),
            "caption reuse must clear the previous cancellation request");
      expect(readFile(retry.output_srt).find("Hello from WAM") !=
                std::string::npos,
            "caption reuse did not commit the retry output");
    }

#ifndef _WIN32
    // A cooperative tool leader can exit zero on TERM while a descendant
    // ignores TERM and keeps the diagnostic pipe open. Keep the leader
    // unreaped until the final whole-group kill, then leave no descendant.
    {
      const fs::path descendant_log = temporary.path / "descendant.pid";
      setenv("WAM_CAPTION_TEST_DESCENDANT_PID_LOG", descendant_log.c_str(), 1);
      auto request = requestFor(temporary.path, fake_ffmpeg,
                                descendant_whisper, "descendant-cancel.srt");
      writeFile(request.output_srt, "preserve captions during group cancel");
      wam::CaptionService service;
      expect(service.start(request), "descendant caption request should start");
      waitForStage(service, wam::CaptionStage::Transcribing);
      expect(waitForFile(descendant_log, kSlowStart),
            "caption descendant should report its PID");
      const pid_t descendant =
          static_cast<pid_t>(std::stol(readFile(descendant_log)));
      const pid_t descendant_group = getpgid(descendant);
      expect(descendant_group > 0 && descendant_group != getpgrp(),
            "caption helper must be isolated from the test runner group");

      const auto started = std::chrono::steady_clock::now();
      service.cancel();
      service.cancel();
      service.wait();
      const auto elapsed = std::chrono::steady_clock::now() - started;
      const auto status = service.status();
      const bool descendant_gone = waitForProcessExit(descendant, 1s);
      if (!descendant_gone)
        kill(descendant, SIGKILL);

      expect(status.stage == wam::CaptionStage::Cancelled && status.cancelled(),
            "descendant caption request should finish as cancelled");
      expect(descendant_gone,
            "caption cancellation must kill a TERM-ignoring descendant");
      expect(elapsed < 2s,
            "repeated caption cancellation must not extend the deadline");
      expect(readFile(request.output_srt) ==
                "preserve captions during group cancel",
            "descendant cancellation must preserve an existing output");
      expect(captionTemporaryCount(temporary.path) == 0,
            "descendant cancellation leaked a staging file");
      unsetenv("WAM_CAPTION_TEST_DESCENDANT_PID_LOG");
    }
#endif

#ifdef __APPLE__
    // Cloud placeholders report a logical size but can block indefinitely on
    // their first read. WAM must fail before starting FFmpeg and explain how
    // to make the media locally available. Some non-APFS test volumes reject
    // SF_DATALESS, in which case this platform-specific assertion is skipped.
    {
      auto request =
          requestFor(temporary.path, fake_ffmpeg, fake_whisper, "dataless.srt");
      struct stat information {};
      if (::chflags(request.input.c_str(), SF_DATALESS) == 0 &&
          ::stat(request.input.c_str(), &information) == 0 &&
          (information.st_flags & SF_DATALESS) != 0) {
        wam::CaptionService service;
        expect(service.start(request), "dataless request should validate");
        service.wait();
        const auto status = service.status();
        expect(status.stage == wam::CaptionStage::Failed && !status.succeeded(),
              "dataless media must fail before extraction");
        expect(status.error.find("not downloaded") != std::string::npos,
              "dataless error should tell the user to download the media");
      }
    }
#endif

    if (failures != 0)
      return 1;
    std::cout << "caption service tests passed\n";
    return 0;
  } catch (const std::exception &exception) {
    std::cerr << "caption service test failed: " << exception.what() << '\n';
    return 1;
  }
}
