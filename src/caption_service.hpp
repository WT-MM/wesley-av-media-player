#pragma once

#include "cancellation.hpp"
#include "caption_backend.hpp"
#include "keep_awake.hpp"
#include "translation/translator.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <optional>

#include <filesystem>
#include <mutex>
#include <string>
#include <thread>

namespace wam {

// Captioning is deliberately modelled separately from BackgroundJob.  A
// successful whisper process is not sufficient: CaptionService only reports
// success after the requested, non-empty SRT has been committed to disk.
enum class CaptionStage {
  Idle,
  Validating,
  ExtractingAudio,
  Transcribing,
  AwaitingDownloadConsent,
  PreparingEngine,
  VerifyingOutput,
  // The system can download the languages a translation needs, and wants to ask.
  AwaitingLanguagePack,
  Translating,
  Completed,
  Failed,
  Cancelled,
};

struct CaptionTools {
  std::filesystem::path ffmpeg;
  std::filesystem::path whisper;
  std::filesystem::path model;
  // The better model the user downloaded, when there is one. It transcribes
  // every language; `model` still listens for the language and translates,
  // which the better one (large-v3-turbo) was not trained to do.
  std::filesystem::path better_model = {};
};

// Resolves the tools through wam::executableSearch / wam::captionModelSearch
// (see jobs.hpp): packaged runtime, development runtime, environment override,
// standard install prefixes, then PATH. A bare executable name survives here
// only when nothing matched; the request re-runs the same search so the
// failure can name every location that was tried.
CaptionTools findCaptionTools(const char *argv0);

struct CaptionOptions {
  // Zero selects a conservative value based on the machine's CPU count.
  unsigned threads = 0;
  // Metal is the default: the bake-off (docs/captions/ASR_BAKEOFF.md) measured
  // it 5.9x faster than the CPU path per 300 s file at 1/55 of the CPU time and
  // equal accuracy. whisper.cpp's Metal backend can still become
  // uninterruptibly stuck on some macOS/driver combinations, so the caption
  // worker watches for caption-time progress, kills a stalled process group and
  // retries once on the Accelerate/BLAS CPU path.
  bool use_gpu = true;
  bool prefer_apple = true;
  // Testable no-caption-progress deadline; applies whenever use_gpu is set.
  unsigned gpu_watchdog_ms = 30000;
  bool overwrite = true;
  // The language being spoken, as a kCaptionLanguages code. "auto" listens to
  // the audio first; CaptionStatus::language then says what it heard.
  std::string language = "auto";
  // Whisper only: writes what is said in English instead.
  bool translate = false;
};

// Where a translation comes from and goes to, and how far it is.
struct CaptionTranslation {
  std::string from, to;
  bool complete = false;
  // The file it was saved to; empty until then, and for subtitles that were
  // only to be shown.
  std::filesystem::path saved;
};

struct CaptionRequest {
  std::filesystem::path input;
  std::filesystem::path output_srt;
  // Which of the input's audio streams to caption, by FFmpeg's name for it
  // behind "0:" (media::AudioTrackInfo::stream).
  std::string audio_stream = "a:0";
  // How long the player says the input is, in seconds; 0 when it cannot.
  double duration = 0.0;
  CaptionTools tools;
  CaptionOptions options;
  // Also translate the captions into this kTranslationLanguages code, and save
  // them beside the captions. `translator` takes the text; without one, or for
  // a language it does not know, Whisper translates the speech into English.
  std::string translate_to;
  std::shared_ptr<Translator> translator;
  // Seconds; asked from the worker, because what is on screen comes first.
  std::function<double()> playhead;
  // Translate these subtitles instead of captioning `input`; options.language
  // is theirs. Nothing is saved. Throws the reason when they cannot be read.
  std::function<std::vector<media::subtitles::Cue>(const detail::CancellationFlag &)> subtitles;
  // Worker-only callbacks, given the language the captions are in. Consumers
  // must queue/coalesce delivery to the UI. `committed` returns what was saved.
  std::function<void(std::vector<CaptionSegment>, const std::string &language)> live_segments;
  std::function<std::vector<media::subtitles::Cue>(const std::filesystem::path &,
                                                   const std::string &language)> committed;
  std::function<void(std::vector<media::subtitles::Cue>, const CaptionTranslation &)> translated;
};

constexpr bool captionStageIsTerminal(CaptionStage stage) noexcept {
  switch (stage) {
    case CaptionStage::Idle:
    case CaptionStage::Validating:
    case CaptionStage::ExtractingAudio:
    case CaptionStage::Transcribing:
    case CaptionStage::AwaitingDownloadConsent:
    case CaptionStage::PreparingEngine:
    case CaptionStage::VerifyingOutput:
    case CaptionStage::AwaitingLanguagePack:
    case CaptionStage::Translating:
      return false;
    case CaptionStage::Completed:
    case CaptionStage::Failed:
    case CaptionStage::Cancelled:
      return true;
  }
  return false;
}

// A request runs Idle -> working stages -> one terminal stage. The terminal
// stage is published before the worker's cleanup ends; `retired` then marks
// the request finished (always with a terminal stage).
struct CaptionStatus {
  CaptionStage stage = CaptionStage::Idle;
  float progress = 0.0f;
  bool retired = false;
  std::string message;
  std::string error;
  // Set with a successful request whose captions are not all they seem.
  std::string warning;
  CaptionEngine engine = CaptionEngine::Whisper;
  unsigned engine_preparations = 0;
  std::string download_locale;
  // The language the captions are in, once it is known.
  std::string language;
  bool language_detected = false;
  // What AwaitingLanguagePack is about.
  std::string pack_from, pack_to;
  std::vector<CaptionSegment> segments;
  std::filesystem::path output_srt;

  bool running() const noexcept { return stage != CaptionStage::Idle && !retired; }
  bool finished() const noexcept { return retired; }
  bool succeeded() const noexcept { return stage == CaptionStage::Completed; }
  bool cancelled() const noexcept { return stage == CaptionStage::Cancelled; }
  bool needsDownloadConsent() const noexcept {
    return stage == CaptionStage::AwaitingDownloadConsent;
  }
  bool needsLanguagePack() const noexcept {
    return stage == CaptionStage::AwaitingLanguagePack;
  }
};

// The argument vectors CaptionService executes directly, without a command
// shell, so user paths cannot become shell syntax.
std::vector<std::string> captionAudioArguments(const std::filesystem::path &input,
                                               const std::filesystem::path &wav,
                                               const std::string &audio_stream = "a:0");
std::vector<std::string>
captionWhisperArguments(const std::filesystem::path &model,
                        const std::filesystem::path &wav,
                        const std::filesystem::path &output_base,
                        const CaptionOptions &options = {});

// Whisper's own "say which language this is and stop".
std::vector<std::string>
captionDetectionArguments(const std::filesystem::path &model,
                          const std::filesystem::path &wav,
                          const CaptionOptions &options = {});
// Writes a 30 second WAV of short stretches from all over `wav`, which is all
// Whisper listens to when it names a language: the first 30 seconds of a film
// are often music. False when `wav` is no longer than that, or not one of ours.
bool captionLanguageSample(const std::filesystem::path &wav,
                           const std::filesystem::path &sample);
// A text subtitle stream by FFmpeg's name for it ("3", "s:1"), as SubRip. Blocks
// on FFmpeg. Throws the reason when it cannot be read.
std::string readSubtitleStream(const std::filesystem::path &input, const std::string &stream,
                               const detail::CancellationFlag &cancellation);

// "movie.en.srt" beside "movie.srt", which is how players find a sidecar; the
// captions' own language is replaced when their name ends in it ("movie.es.srt").
std::filesystem::path translatedCaptionPath(const std::filesystem::path &captions,
                                            const std::string &from, const std::string &to);
// Whether the model knows nothing but English, from its header. WAM shipped
// such a model before, and WAM_WHISPER_MODEL can name one.
bool captionModelIsEnglishOnly(const std::filesystem::path &model);

class AppleCaptionBackend;

class CaptionService {
public:
  CaptionService();
  ~CaptionService();
  CaptionService(const CaptionService &) = delete;
  CaptionService &operator=(const CaptionService &) = delete;

  // Returns false only when another request is still active. Validation and all
  // media work happen on the worker thread; callers should poll status().
  bool start(CaptionRequest request);
  void cancel() noexcept;
  // The answer to either question: whether to download the speech language, or
  // that the system's own question about a language pack has been answered.
  void respondToDownload(bool consent) noexcept;
  void wait();

  CaptionStatus status() const;
  // UI polling skips a turn if the worker is publishing a snapshot.
  std::optional<CaptionStatus> tryStatus() const;
  bool running() const;
  bool finished() const;
  bool succeeded() const;

private:
  void run(CaptionRequest request,
           const detail::CancellationFlag &cancellation) noexcept;
  void translateSubtitles(const CaptionRequest &request,
                          const detail::CancellationFlag &cancellation);
  // Why `from` cannot be translated as text now; empty when it can. Asks for
  // the languages when the system has them to download.
  std::string prepareTranslator(const CaptionRequest &request, const std::string &from,
                                const detail::CancellationFlag &cancellation);
  std::string translateText(const CaptionRequest &request, const std::string &from,
                            std::vector<media::subtitles::Cue> &cues,
                            const detail::CancellationFlag &cancellation);
  // Publishes the question and waits for respondToDownload(). Empty: cancelled.
  std::optional<bool> ask(CaptionStage question, std::string message,
                          const detail::CancellationFlag &cancellation);
  void warn(const std::string &warning);
  void update(CaptionStage stage, float progress, std::string message);
  void complete(const std::filesystem::path &output);
  void fail(std::string error);
  void cancelled();
  void retire();

  mutable std::mutex status_mutex_;
  CaptionStatus status_;
  mutable std::mutex worker_mutex_;
  std::thread worker_;
  detail::CancellationFlag cancellation_;
  std::unique_ptr<AppleCaptionBackend> apple_;
  enum class DownloadReply { Pending, Consent, Refuse };
  // Pending until respondToDownload(); cancel() also wakes the waiting worker.
  std::mutex download_mutex_;
  std::condition_variable download_changed_;
  DownloadReply download_reply_ = DownloadReply::Pending;
  // Length of the extracted audio, for the progress of its transcription.
  double audio_seconds_ = 0;
  // The download prompt is shown at most once per service, and so is the one
  // for a translation Whisper can make instead.
  bool download_asked_ = false;
  bool pack_asked_ = false;
  // Worker-only. Let go of while a question waits: that is not work.
  std::optional<KeepAwake> awake_;
};

#if defined(WAM_NATIVE_TEST_SEAMS)
namespace detail {
// Added to the GPU watchdog's clock, so a test can expire the no-progress
// window after a known event instead of racing a real child's startup.
inline std::atomic<std::int64_t> captionWatchdogClockSkewMs{0};
std::chrono::nanoseconds captionWatchdogNow();
} // namespace detail
#endif

} // namespace wam
