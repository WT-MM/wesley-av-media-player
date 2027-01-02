#pragma once

#include "cancellation.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#if !defined(_WIN32)
#include <sys/types.h>
#endif

namespace wam {

// Export presets, not a codec zoo. Each one names a container AND the codec
// pair that container is actually good at, because the interesting choice a
// user makes here is "what do I need this file to do" -- play on a phone, go
// in a web page, stay lossless, become a reaction image -- and never "which
// entropy coder".
//
// The enumerator VALUES are persisted through the QML surface and the
// controller property, so they are append-only.
enum class ExportFormat : int {
  Mp4H264 = 0,  // Default. Hardware h264_videotoolbox.
  Mp4Hevc = 1,  // hevc_videotoolbox; half the size, narrower playback support.
  WebmVp9 = 2,  // libvpx-vp9 + Opus. SOFTWARE, and therefore slow.
  MkvCopy = 3,  // Stream copy when that is legal; see exportUsesStreamCopy.
  Gif = 4,      // Palette-optimized, capped in both fps and duration.
};

// A crop rectangle in NORMALIZED source coordinates: the fraction of the
// source frame, not pixels. Storing it this way is what lets the same
// rectangle be drawn over a video item of any on-screen size and still map to
// exact source pixels at export time -- the ffmpeg `crop` filter is given the
// fractions and multiplies by `iw`/`ih` itself, so no dimension probe, no
// display-scale arithmetic, and no rounding happens on this side at all.
struct CropRect {
  double x = 0.0;
  double y = 0.0;
  double width = 1.0;
  double height = 1.0;

  // A rectangle that selects the whole frame is not a crop. Compared with a
  // tolerance because the value arrives from a pointer drag through a double.
  [[nodiscard]] bool active() const;
};

struct EditOptions {
  std::filesystem::path input;
  std::filesystem::path output;
  double in_seconds = 0.0;
  double out_seconds = 0.0;
  double speed = 1.0;
  bool preserve_pitch = true;
  bool prefer_hardware_encoder = true;
  ExportFormat format = ExportFormat::Mp4H264;
  CropRect crop{};
  // Whether an HDR source stays HDR, in 10 bits. HEVC alone can hold it: every
  // other re-encode of one becomes SDR. A copy keeps what there is.
  bool keep_hdr = true;
  // Which of the source's audio streams a re-encode uses, by FFmpeg's name for
  // it behind "0:" (AudioTrackInfo::stream). A stream copy keeps them all.
  std::string audio_stream = "a:0";
  // The number of the transport stream's program that plays: picture, sound and
  // a copy's tracks are all of that one. 0 where there are no programs.
  int program = 0;
  // How the picture is turned on screen: clockwise by a multiple of 90, then
  // mirrored. The crop rectangle is a part of the picture after both.
  int rotation = 0;
  bool flip_horizontal = false;
  bool flip_vertical = false;
  // An encoder that produces nothing for this long is taken to be stuck. Slow
  // software encoders need minutes for a first 8K picture on a busy Mac.
  std::chrono::seconds stall_limit{600};
};

// The filename extension the muxer for `format` is selected by. FFmpeg picks
// its muxer from the OUTPUT PATH, and the path it is actually handed is the
// staging file, so this governs the staging suffix too.
[[nodiscard]] const char* exportFormatExtension(ExportFormat format);

// True when the request can be satisfied without re-encoding a single frame.
// Stream copy cannot retime, crop, turn or mirror, because it never decodes;
// those conditions are the whole rule.
//
// CAVEAT that must reach the user, not just this header: a copied trim starts
// at the nearest keyframe at or before the in point, because the first packet
// of a copied stream has to be a keyframe. The out point is exact.
[[nodiscard]] bool exportUsesStreamCopy(const EditOptions& options);

// The largest side, in pixels, the encoder for this request takes, or 0 for
// no limit worth stating. VideoToolbox's hardware H.264 encoder refuses either
// side over 4096 (measured on an M3 Max), and its software one, which would
// take the picture, refuses the constant quality (-q:v) these presets ask for.
// Its HEVC encoder takes 8K.
[[nodiscard]] int exportMaximumSide(const EditOptions& options);

// The `crop` filter expression for a normalized rectangle, or an empty string
// when the rectangle selects everything.
//
// EVEN-DIMENSION RULE: every one of width, height, x and y is rounded DOWN to
// an even number of source pixels (`floor(iw*f/2)*2`). H.264, HEVC and VP9 in
// 4:2:0 all subsample chroma by two, so an odd width or an odd offset either
// fails outright or silently shifts the chroma planes by half a pixel. Down,
// not nearest, so the result can never exceed the rectangle the user drew or
// run past the frame edge.
[[nodiscard]] std::string cropFilter(const CropRect& crop);

// GIF is capped on both axes, and the caps are stated here so the UI can name
// the same numbers it will actually get.
inline constexpr double kGifMaximumOutputSeconds = 15.0;
inline constexpr int kGifFramesPerSecond = 15;
inline constexpr int kGifMaximumWidth = 640;

// A shell-free child process description. Arguments are UTF-8 on every
// platform; the executable remains a filesystem path so Windows can launch it
// through its native wide-character API without lossy conversion.
struct ProcessCommand {
  std::filesystem::path executable;
  std::vector<std::string> arguments;
};

// Child-process primitives shared by the export and caption runners.
namespace detail {

// UTF-8 on every platform, so the result can be passed as an argument.
std::string pathArgument(const std::filesystem::path& path);

#ifdef _WIN32
// Invalid UTF-8 falls back to byte widening when `reject_invalid` is set and
// to U+FFFD replacement otherwise.
std::wstring widenUtf8(const std::string& value, bool reject_invalid = false);
// CommandLineToArgvW quoting for one argument.
std::wstring quoteWindowsArgument(const std::wstring& value);
#else
// The shell convention: the exit status, or 128 + the terminating signal.
int normalizedExitCode(int status);
// Makes `child` its own process-group leader. True only once the group is
// verified to be the child's, which is what makes kill(-child) safe.
bool establishProcessGroup(pid_t child, int* error);
void signalVerifiedProcessGroup(pid_t group, int signal);
bool reapPosixChild(pid_t child, int* status, int* error);

enum class ChildObservation { Running, Exited, Error };
// Observes without reaping (WNOWAIT), so the PID keeps reserving the group.
ChildObservation observePosixChild(pid_t child, int* error);
// SIGKILLs and reaps a child that never got its own group; returns `error`,
// or 1 when it is zero.
int terminateUnisolatedChild(pid_t child, int error);
// Reaps a child that was just sent SIGKILL, waiting at most `bound`. A driver
// can defer SIGKILL indefinitely, so an unfinished reap continues on a
// detached thread and the caller is never blocked past the bound.
bool reapKilledChild(pid_t child, int* status,
                     std::chrono::milliseconds bound);

// How a supervised child ended. Wait statuses are raw; callers normalize.
struct ChildExited {
  int status;
};
// The group was signalled because of cancellation or `stopRequested`.
struct ChildTerminated {
  enum class Reason { Cancelled, Stopped } reason;
  // Absent when the killed leader could not be reaped within the bound.
  std::optional<int> status;
};
// No verified process group could be established, so the child was never
// group-signalled. `status` is present when it exited by itself and was
// reaped; otherwise it was killed, or still exiting when a cancel came, and
// `error` says why isolation failed.
struct ChildUnisolated {
  int error;
  std::optional<int> status;
};
// The isolated child could not be observed or reaped. `killedStatus` is the
// leader's status when an observation failure was followed by a group kill.
struct ChildLost {
  int error;
  std::optional<int> killedStatus;
};
using ChildOutcome =
    std::variant<ChildExited, ChildTerminated, ChildUnisolated, ChildLost>;

// The one wait loop for a forked child that called setpgid(0, 0): isolates
// its group, polls every 20 ms, and on cancellation (or when `stopRequested`,
// called once per poll, returns true) sends the group SIGTERM, then SIGKILL
// once the leader exits or `grace` passes, then reaps with a bound.
// `stopRequested` may be empty.
ChildOutcome superviseChildGroup(pid_t child,
                                 const CancellationFlag& cancellation,
                                 std::chrono::milliseconds grace,
                                 const std::function<bool()>& stopRequested);

// What a list of a source's packets, made without decoding any, says about it
// from `from` to `seconds`.
struct SourceLook {
  bool unreadable = false;  // it cannot be opened, or read, any more
  // Some track goes on to `seconds`. The length a file states is that of its
  // longest track, or of a jump in its clock, so picture and sound can end
  // well before it in a file that has nothing missing.
  bool reaches = false;
  bool empty = false;  // there is sound or picture that is only zeros
  bool gap = false;    // for half a second or more there is neither
};
// `keyframes` lists only the picture's, which in an MP4 skips all the rest.
SourceLook lookAtSource(const CancellationFlag& cancellation,
                        const std::filesystem::path& ffmpeg,
                        const std::filesystem::path& source, double from,
                        double seconds, bool keyframes = false);
#endif

}  // namespace detail

std::string atempoFilter(double speed);
std::string varispeedFilter(double speed);

// Where the right of a picture (right_x, right_y) and its bottom point to on
// screen: one of eight ways, which is every turn by right angles and mirroring.
struct PictureTurn {
  int right_x = 1, right_y = 0;
  int down_x = 0, down_y = 1;
  friend bool operator==(const PictureTurn&, const PictureTurn&) = default;
};

// What an export has to know about its source before the command is built.
struct ExportSource {
  // How long before In the picture showing at In first appeared, in source
  // seconds. A still screen recording has no new frame at In.
  double picture_lead = 0.0;
  // How long before In a copy starts: at the keyframe it needs.
  double copy_lead = 0.0;
  // An MP4 or MOV, whose index is trusted for where every packet lies.
  bool indexed = false;
  // A picture VideoToolbox can hand from the decoder through the edits to the
  // encoder and that comes out as it does from FFmpeg's own decoder and
  // filters: 4:2:0, limited range, not interlaced, and 8 bits or HDR.
  bool gpu = false;
  // PQ or HLG brightness, and whether the picture has more than 8 bits.
  bool hdr = false;
  // Its colours as FFmpeg lists them, "bt2020nc/bt2020/smpte2084", and whether a
  // decoded picture says otherwise, as when only the container names them.
  std::string colours;
  bool colours_lost = false;
  bool deep = false;
  // Dolby Vision without an ordinary picture underneath (profile 5). Shown as
  // one, its colours are wrong.
  bool dolby_only = false;
  // No other decoder in this FFmpeg: the release has none for AV1.
  bool gpu_only = false;
  // Whether the file says to turn or mirror the picture, as phones do, and how.
  // FFmpeg does that in memory but not on the GPU.
  bool turned = false;
  PictureTurn turn;
  // The filter that takes a crop stored in the file there, ending in ','.
  std::string stored_crop;
  // The shape of its pixels, 64 and 45, or 0 when the source states none.
  int pixel_width = 0;
  int pixel_height = 0;
  // The chapters of the part that is exported, in FFmpeg's metadata format;
  // empty when it has none. Unset when nobody looked.
  std::optional<std::string> chapters;
  struct Track {
    int index = 0;  // FFmpeg's stream index
    std::string codec;
  };
  std::vector<Track> audio;
  std::vector<Track> subtitles;
};
// Reads the text of the command inspectExportProcess builds.
ExportSource parseExportSource(const std::string& printed, int program = 0);
// The turn in `header`, the start of an MP4 with the track. Empty for one that
// is not by right angles.
std::optional<PictureTurn> parseStoredTurn(const std::string& header);
ProcessCommand inspectExportProcess(const std::filesystem::path& ffmpeg,
                                    const EditOptions& options);

ProcessCommand buildExportProcess(const std::filesystem::path& ffmpeg,
                                  const EditOptions& options,
                                  const ExportSource& source = {});

// Export transactions encode into a reserved same-directory file, then use a
// single filesystem replacement only after a non-empty result is verified.
std::filesystem::path reserveExportStagingFile(
    const std::filesystem::path& destination, std::string* error = nullptr);
bool commitExportStagingFile(const std::filesystem::path& staging,
                             const std::filesystem::path& destination,
                             std::string* error = nullptr);
void removeExportStagingFile(
    const std::filesystem::path& staging) noexcept;

// When `path` was last written; empty when there is no such file.
std::optional<std::filesystem::file_time_type> lastWritten(
    const std::filesystem::path& path);
// commitExportStagingFile for a destination a person chose before a long job.
// `replaces` is lastWritten(destination) from then: the only file they agreed
// to replace. Anything else there by now is kept and a numbered name is used.
// Returns the path saved to, empty on failure.
std::filesystem::path saveStagedFile(
    const std::filesystem::path& staging,
    const std::filesystem::path& destination,
    std::optional<std::filesystem::file_time_type> replaces,
    std::string* error = nullptr);

class BackgroundJob {
 public:
  BackgroundJob() = default;
  ~BackgroundJob();
  BackgroundJob(const BackgroundJob&) = delete;
  BackgroundJob& operator=(const BackgroundJob&) = delete;

  bool start(std::string label, ProcessCommand command);
  // Runs buildExportProcess(ffmpeg, options) and succeeds only when
  // options.output is complete: it opens again and is as long as the
  // selection, or the source is known to have no more (incomplete). A source
  // that cannot be read to Out fails here.
  bool startExport(std::string label, std::filesystem::path ffmpeg,
                   EditOptions options);
  bool running() const { return state_.load() == State::Running; }
  bool succeeded() const { return finished() && exit_code_.load() == 0; }
  bool finished() const { return state_.load() == State::Finished; }
  // -1 until finished, and when the worker could not be started.
  int exitCode() const { return exit_code_.load(); }
  std::string label() const;
  // Why the last startExport failed, or what to know about what it saved, in
  // words for the user. Empty when there is nothing more to say.
  std::string message() const;
  // Whether that export stops before Out or has gaps because the source does.
  // It must not replace an earlier one, which may be whole.
  bool incomplete() const { return incomplete_.load(); }
  // How much of its output a running startExport has written, from 0 to 1.
  // Negative while that, or the length to come, is unknown.
  double progress() const { return progress_.load(); }
  void cancel() noexcept;
  void wait();
  void reset();

 private:
  bool startWorker(std::string label,
                   std::function<int(const detail::CancellationFlag&)>
                       operation);

  std::thread worker_;
  detail::CancellationFlag cancellation_;
  mutable std::mutex worker_mutex_;
  // Idle -> Running (start) -> Finished (worker, after storing exit_code_)
  // -> Idle (reset). Only start() and reset() leave Idle/Finished, under
  // worker_mutex_.
  enum class State : std::uint8_t { Idle, Running, Finished };
  std::atomic<State> state_{State::Idle};
  std::atomic<int> exit_code_{-1};
  std::atomic<bool> incomplete_{false};
  std::atomic<double> progress_{-1.0};
  mutable std::mutex label_mutex_;
  std::string label_;
  std::string message_;
};

// Every external file WAM launches or loads is located through one ordered
// search, most trusted first:
//
//   1. the runtime packaged inside the app, so a shipping build never depends
//      on anything installed on the host;
//   2. the developer runtime beside the build tree (`build/runtime`), which is
//      what scripts/build_whisper.sh and scripts/fetch_whisper_model.sh fill;
//   3. an explicit environment override (WAM_FFMPEG, WAM_WHISPER_CLI,
//      WAM_WHISPER_MODEL);
//   4. the standard package-manager prefixes;
//   5. PATH.
//
// PATH is deliberately last and never the whole answer. A GUI launch goes
// through LaunchServices, which hands the process the stock
// /usr/bin:/bin:/usr/sbin:/sbin -- no /opt/homebrew/bin -- so a PATH-only
// lookup fails for every launch that did not come from a shell even when the
// tool is installed.
struct ToolSearch {
  std::string tool;                               // "FFmpeg"
  std::string file;                               // "ffmpeg"
  std::vector<std::filesystem::path> candidates;  // probe order
};

// Answers whether one candidate is usable. Injected so the ordering can be
// tested without touching the filesystem.
using ToolProbe = std::function<bool(const std::filesystem::path&)>;

ToolSearch executableSearch(const char* tool, const char* file,
                            const char* argv0);
ToolSearch captionModelSearch(const char* argv0);

// Pure over `probe`: the first accepted candidate, or an empty path.
std::filesystem::path resolveTool(const ToolSearch& search,
                                  const ToolProbe& probe);

// Real-filesystem probes: a regular file that is executable, and a regular
// non-empty file respectively.
bool toolIsExecutable(const std::filesystem::path& path);
bool toolFileExists(const std::filesystem::path& path);

// Names what was looked for and every place it was looked in, for the
// error/notice channel.
std::string toolSearchFailure(const ToolSearch& search);

// Best-effort convenience wrappers over the search above. They fall back to
// the bare name / the packaged location so callers that only need a path keep
// a non-empty result; callers that must report a failure should run the search
// themselves and use toolSearchFailure().
std::filesystem::path findBundledTool(const char* executable, const char* argv0);
std::filesystem::path defaultWhisperModel(const char* argv0);

}  // namespace wam
