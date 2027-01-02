#include "jobs.hpp"

#include "job_records.hpp"
#include "keep_awake.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <sstream>
#include <string_view>
#include <system_error>
#include <thread>
#include <variant>
#include <vector>

#if !defined(_WIN32)
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#ifdef __APPLE__
#include <mach-o/dyld.h>
#elif defined(_WIN32)
#include <windows.h>
#endif

namespace wam {

namespace detail {

std::string pathArgument(const std::filesystem::path& path) {
#ifdef _WIN32
  const auto utf8 = path.u8string();
  return std::string(reinterpret_cast<const char*>(utf8.data()), utf8.size());
#else
  return path.string();
#endif
}

#ifdef _WIN32

std::wstring widenUtf8(const std::string& value, bool reject_invalid) {
  if (value.empty()) return {};
  const DWORD flags = reject_invalid ? MB_ERR_INVALID_CHARS : 0;
  const int size = MultiByteToWideChar(CP_UTF8, flags, value.data(),
                                       static_cast<int>(value.size()), nullptr, 0);
  if (size <= 0) return std::wstring(value.begin(), value.end());
  std::wstring result(static_cast<size_t>(size), L'\0');
  MultiByteToWideChar(CP_UTF8, flags, value.data(), static_cast<int>(value.size()),
                      result.data(), size);
  return result;
}

std::wstring quoteWindowsArgument(const std::wstring& value) {
  std::wstring result = L"\"";
  std::size_t slashes = 0;
  for (const wchar_t c : value) {
    if (c == L'\\') {
      ++slashes;
    } else if (c == L'\"') {
      result.append(slashes * 2 + 1, L'\\');
      result.push_back(L'\"');
      slashes = 0;
    } else {
      result.append(slashes, L'\\');
      slashes = 0;
      result.push_back(c);
    }
  }
  result.append(slashes * 2, L'\\');
  result.push_back(L'\"');
  return result;
}

#else

int normalizedExitCode(int status) {
  if (WIFEXITED(status)) return WEXITSTATUS(status);
  if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
  return 1;
}

bool establishProcessGroup(pid_t child, int* error) {
  if (setpgid(child, child) == 0) return true;

  int setup_error = errno ? errno : 1;
  // The child can win the setpgid/exec race. EACCES alone is not proof that
  // the numeric group belongs to it, so verify the group before any negative
  // PID signal is allowed.
  if (setup_error == EACCES) {
    const pid_t group = getpgid(child);
    if (group == child) return true;
    if (group < 0 && errno == ESRCH) setup_error = ESRCH;
  }
  if (error) *error = setup_error;
  return false;
}

void signalVerifiedProcessGroup(pid_t group, int signal) {
  int result = 0;
  do {
    result = kill(-group, signal);
  } while (result != 0 && errno == EINTR);
}

bool reapPosixChild(pid_t child, int* status, int* error) {
  pid_t waited = -1;
  do {
    waited = waitpid(child, status, 0);
  } while (waited < 0 && errno == EINTR);
  if (waited == child) return true;
  if (error) *error = errno ? errno : 1;
  return false;
}

ChildObservation observePosixChild(pid_t child, int* error) {
  siginfo_t information{};
  int observed = -1;
  do {
    observed = waitid(P_PID, static_cast<id_t>(child), &information,
                      WEXITED | WNOHANG | WNOWAIT);
  } while (observed != 0 && errno == EINTR);
  if (observed != 0) {
    if (error) *error = errno ? errno : 1;
    return ChildObservation::Error;
  }
  return information.si_pid == child ? ChildObservation::Exited
                                     : ChildObservation::Running;
}

int terminateUnisolatedChild(pid_t child, int error) {
  int killed = 0;
  do {
    killed = kill(child, SIGKILL);
  } while (killed != 0 && errno == EINTR);
  int ignored_status = 0;
  int ignored_error = 0;
  reapPosixChild(child, &ignored_status, &ignored_error);
  return error ? error : 1;
}

namespace {
constexpr auto kSupervisePollInterval = std::chrono::milliseconds(20);
}

bool reapKilledChild(pid_t child, int* status,
                     std::chrono::milliseconds bound) {
  int error = 0;
  const auto deadline = std::chrono::steady_clock::now() + bound;
  while (observePosixChild(child, &error) == ChildObservation::Running &&
         std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(kSupervisePollInterval);
  if (observePosixChild(child, &error) == ChildObservation::Exited)
    return reapPosixChild(child, status, &error);
  if (error != ECHILD)
    std::thread([child] {
      int ignored_status = 0;
      int ignored_error = 0;
      reapPosixChild(child, &ignored_status, &ignored_error);
    }).detach();
  return false;
}

ChildOutcome superviseChildGroup(pid_t child,
                                 const CancellationFlag& cancellation,
                                 std::chrono::milliseconds grace,
                                 const std::function<bool()>& stopRequested) {
  static constexpr auto kKilledReapBound = std::chrono::milliseconds(500);
  const auto reapKilled = [child]() -> std::optional<int> {
    int status = 0;
    if (reapKilledChild(child, &status, kKilledReapBound)) return status;
    return std::nullopt;
  };

  int setup_error = 0;
  if (!establishProcessGroup(child, &setup_error)) {
    // macOS can report ESRCH when a very short-lived, already-isolated child
    // has become waitable before the parent wins the setpgid race. Preserve
    // its real status without ever signalling an unverified numeric PGID.
    int observation_error = 0;
    auto observation = observePosixChild(child, &observation_error);
    // ESRCH for our own child means that it is exiting, which waitid does not
    // show at once, on a busy Mac not for a while. A kill would not end it any
    // sooner and would lose its exit code, so only a cancel stops the wait.
    while (setup_error == ESRCH && observation == ChildObservation::Running) {
      if (cancellation.requested())
        return ChildUnisolated{setup_error, reapKilled()};
      std::this_thread::sleep_for(kSupervisePollInterval);
      observation = observePosixChild(child, &observation_error);
    }
    if (observation == ChildObservation::Exited) {
      int status = 0;
      int reap_error = 0;
      if (reapPosixChild(child, &status, &reap_error))
        return ChildUnisolated{0, status};
      return ChildUnisolated{reap_error ? reap_error : setup_error,
                             std::nullopt};
    }
    if (observation == ChildObservation::Running ||
        observation_error != ECHILD)
      terminateUnisolatedChild(child, 0);
    return ChildUnisolated{setup_error, std::nullopt};
  }
  const JobRecord record(child);

  enum class Phase { Supervising, Terminating };
  Phase phase = Phase::Supervising;
  ChildTerminated::Reason reason = ChildTerminated::Reason::Cancelled;
  auto force_kill_at = std::chrono::steady_clock::time_point::max();
  const auto requestTerminate = [&](ChildTerminated::Reason why) {
    phase = Phase::Terminating;
    reason = why;
    signalVerifiedProcessGroup(child, SIGTERM);
    force_kill_at = std::chrono::steady_clock::now() + grace;
  };
  // The leader remains waitable (possibly a zombie) through this final group
  // signal. That reserves its PID/PGID and makes -child safe.
  const auto forceKill = [&]() -> ChildOutcome {
    signalVerifiedProcessGroup(child, SIGKILL);
    return ChildTerminated{reason, reapKilled()};
  };

  for (;;) {
    const bool stop = stopRequested && stopRequested();
    switch (phase) {
      case Phase::Supervising: {
        if (cancellation.requested() || stop) {
          requestTerminate(cancellation.requested()
                               ? ChildTerminated::Reason::Cancelled
                               : ChildTerminated::Reason::Stopped);
          break;
        }
        int observation_error = 0;
        const auto observation = observePosixChild(child, &observation_error);
        switch (observation) {
          case ChildObservation::Running:
            break;
          case ChildObservation::Error: {
            const int error = observation_error ? observation_error : 1;
            // ECHILD means somebody else already reaped the leader, so its
            // PID can no longer protect the group identity. Never
            // group-signal it.
            if (observation_error == ECHILD) return ChildLost{error, std::nullopt};
            signalVerifiedProcessGroup(child, SIGKILL);
            return ChildLost{error, reapKilled()};
          }
          case ChildObservation::Exited: {
            // The exit is only observed, not reaped. Re-check cancellation
            // while the PID still reserves the process-group identity.
            if (cancellation.requested()) {
              requestTerminate(ChildTerminated::Reason::Cancelled);
              break;
            }
            int status = 0;
            int reap_error = 0;
            if (reapPosixChild(child, &status, &reap_error))
              return ChildExited{status};
            return ChildLost{reap_error ? reap_error : 1, std::nullopt};
          }
        }
        break;
      }
      case Phase::Terminating: {
        // Once the leader has exited there is nothing left to be graceful
        // for; the group kill also ends any descendant that ignored SIGTERM.
        int observation_error = 0;
        if (std::chrono::steady_clock::now() >= force_kill_at ||
            observePosixChild(child, &observation_error) ==
                ChildObservation::Exited)
          return forceKill();
        break;
      }
    }
    std::this_thread::sleep_for(kSupervisePollInterval);
  }
}

#endif

}  // namespace detail

using namespace detail;

namespace {

using namespace std::chrono_literals;

#ifdef _WIN32
constexpr auto kProcessPollInterval = 20ms;
#endif
constexpr auto kGracefulShutdownTimeout = 750ms;

#ifdef _WIN32

std::filesystem::path resolveWindowsExecutable(
    const std::filesystem::path& executable) {
  if (executable.is_absolute() || executable.has_parent_path())
    return executable;
  std::array<wchar_t, 32768> resolved{};
  const wchar_t* extension = executable.has_extension() ? nullptr : L".exe";
  const DWORD length = SearchPathW(nullptr, executable.c_str(), extension,
                                   static_cast<DWORD>(resolved.size()),
                                   resolved.data(), nullptr);
  if (length > 0 && length < resolved.size())
    return std::filesystem::path(std::wstring(resolved.data(), length));
  return executable;
}

int runWindowsChild(const detail::CancellationFlag& cancellation,
                    const wchar_t* application, std::wstring command_line) {
  if (cancellation.requested()) return 130;

  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (!job) return static_cast<int>(GetLastError());

  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits,
                               sizeof(limits))) {
    const int error = static_cast<int>(GetLastError());
    CloseHandle(job);
    return error;
  }

  std::vector<wchar_t> mutable_command(command_line.begin(), command_line.end());
  mutable_command.push_back(L'\0');

  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  const DWORD flags = CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP | CREATE_SUSPENDED;
  if (!CreateProcessW(application, mutable_command.data(), nullptr, nullptr, FALSE,
                      flags, nullptr, nullptr, &startup, &process)) {
    const int error = static_cast<int>(GetLastError());
    CloseHandle(job);
    return error;
  }

  if (!AssignProcessToJobObject(job, process.hProcess)) {
    const int error = static_cast<int>(GetLastError());
    TerminateProcess(process.hProcess, static_cast<UINT>(error));
    ResumeThread(process.hThread);
    WaitForSingleObject(process.hProcess, INFINITE);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    CloseHandle(job);
    return error;
  }
  ResumeThread(process.hThread);
  CloseHandle(process.hThread);

  bool cancellation_started = false;
  std::chrono::steady_clock::time_point force_kill_at{};
  for (;;) {
    const DWORD wait = WaitForSingleObject(process.hProcess,
                                            static_cast<DWORD>(kProcessPollInterval.count()));
    if (wait == WAIT_OBJECT_0) {
      // Preserve cancellation as the public result even when a cooperative
      // child handles CTRL_BREAK and exits zero.
      if (cancellation.requested()) cancellation_started = true;
      break;
    }
    if (wait == WAIT_FAILED) {
      const int error = static_cast<int>(GetLastError());
      TerminateJobObject(job, static_cast<UINT>(error));
      CloseHandle(process.hProcess);
      CloseHandle(job);
      return error;
    }

    if (cancellation.requested() && !cancellation_started) {
      cancellation_started = true;
      force_kill_at = std::chrono::steady_clock::now() + kGracefulShutdownTimeout;
      // Best effort for console-aware tools such as FFmpeg. CREATE_NO_WINDOW
      // means this may not be deliverable, so the Job Object remains the
      // reliable bounded fallback below.
      GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, process.dwProcessId);
    }
    if (cancellation_started && std::chrono::steady_clock::now() >= force_kill_at) {
      TerminateJobObject(job, 137);
      WaitForSingleObject(process.hProcess, INFINITE);
      break;
    }
  }

  DWORD exit_code = 1;
  GetExitCodeProcess(process.hProcess, &exit_code);
  CloseHandle(process.hProcess);
  // Closing the configured Job Object also guarantees no descendant survives
  // a shell that happened to exit before its child.
  CloseHandle(job);
  return cancellation_started ? 130 : static_cast<int>(exit_code);
}

// Nothing is captured here yet: `output` stays empty.
int runProcessCommand(const detail::CancellationFlag& cancellation,
                      const ProcessCommand& command,
                      std::string* /*output*/ = nullptr,
                      const std::function<bool()>& /*stop*/ = {}) {
  if (command.executable.empty()) return ERROR_FILE_NOT_FOUND;
  const auto executable = resolveWindowsExecutable(command.executable);
  std::wstring command_line = quoteWindowsArgument(executable.wstring());
  for (const auto& argument : command.arguments) {
    command_line.push_back(L' ');
    command_line += quoteWindowsArgument(widenUtf8(argument));
  }
  const std::wstring application = executable.wstring();
  return runWindowsChild(cancellation, application.c_str(),
                         std::move(command_line));
}

#else

// Appends what is waiting in a nonblocking pipe, keeping the last megabyte.
void drainPipe(int pipe, std::string& output) {
  constexpr std::size_t kMaximumOutput = 1 << 20;
  std::array<char, 4096> buffer;
  for (;;) {
    const ssize_t count = read(pipe, buffer.data(), buffer.size());
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) return;
    output.append(buffer.data(), static_cast<std::size_t>(count));
    if (output.size() > 2 * kMaximumOutput)
      output.erase(0, output.size() - kMaximumOutput);
  }
}

// Runs one tool to its end. With `output`, everything it printed (both
// streams) is collected there; otherwise it inherits this process's streams.
// `stop`, polled throughout, ends the tool when it returns true.
int runProcessCommand(const detail::CancellationFlag& cancellation,
                      const ProcessCommand& command,
                      std::string* output = nullptr,
                      const std::function<bool()>& stop = {}) {
  if (cancellation.requested()) return 130;
  if (command.executable.empty()) return ENOENT;

  std::vector<std::string> storage;
  storage.reserve(command.arguments.size() + 1);
  storage.push_back(pathArgument(command.executable));
  storage.insert(storage.end(), command.arguments.begin(),
                 command.arguments.end());
  std::vector<char*> arguments;
  arguments.reserve(storage.size() + 1);
  for (auto& value : storage) arguments.push_back(value.data());
  arguments.push_back(nullptr);

  struct Pipe {
    int ends[2] = {-1, -1};
    ~Pipe() {
      for (const int end : ends)
        if (end >= 0) close(end);
    }
  } captured;
  if (output && (pipe(captured.ends) != 0 ||
                 fcntl(captured.ends[0], F_SETFL, O_NONBLOCK) != 0))
    return errno ? errno : 1;

  const pid_t child = fork();
  if (child < 0) return errno ? errno : 1;
  if (child == 0) {
    if (setpgid(0, 0) != 0) _exit(125);
    if (output) {
      dup2(captured.ends[1], STDOUT_FILENO);
      dup2(captured.ends[1], STDERR_FILENO);
      close(captured.ends[0]);
      close(captured.ends[1]);
    }
    execvp(arguments.front(), arguments.data());
    _exit(errno == ENOENT ? 127 : 126);
  }
  // Cancellation is the canonical public outcome even if a cooperative TERM
  // handler made the leader exit zero.
  struct ExportExitCode {
    const CancellationFlag& cancellation;
    int operator()(const ChildExited& exited) const {
      return normalizedExitCode(exited.status);
    }
    int operator()(const ChildTerminated&) const { return 130; }
    int operator()(const ChildUnisolated& unisolated) const {
      if (cancellation.requested()) return 130;
      return unisolated.status ? normalizedExitCode(*unisolated.status)
                               : unisolated.error;
    }
    int operator()(const ChildLost& lost) const { return lost.error; }
  };
  const auto outcome = superviseChildGroup(
      child, cancellation, kGracefulShutdownTimeout, [&] {
        if (output) drainPipe(captured.ends[0], *output);
        return stop && stop();
      });
  if (output) drainPipe(captured.ends[0], *output);
  return std::visit(ExportExitCode{cancellation}, outcome);
}

#endif

bool reserveFileExclusively(const std::filesystem::path& path,
                            std::string* error) {
#ifdef _WIN32
  HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    if (error)
      *error = std::error_code(static_cast<int>(GetLastError()),
                               std::system_category())
                   .message();
    return false;
  }
  CloseHandle(file);
  return true;
#else
  const int file =
      open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0666);
  if (file < 0) {
    if (error)
      *error = std::error_code(errno, std::generic_category()).message();
    return false;
  }
  close(file);
  return true;
#endif
}

std::string formatNumber(double value) {
  std::ostringstream stream;
  stream.precision(12);
  stream << value;
  return stream.str();
}

}  // namespace

std::string atempoFilter(double speed) {
  speed = std::clamp(speed, 0.0625, 16.0);
  std::vector<double> stages;
  while (speed < 0.5) {
    stages.push_back(0.5);
    speed /= 0.5;
  }
  while (speed > 2.0) {
    stages.push_back(2.0);
    speed /= 2.0;
  }
  stages.push_back(speed);
  std::ostringstream out;
  for (size_t i = 0; i < stages.size(); ++i) {
    if (i) out << ',';
    out << "atempo=" << stages[i];
  }
  return out.str();
}

// The varispeed ("tape speed") route: relabel the sample rate so the audio
// plays faster and higher together, then resample back to a normal rate.
//
// asetrate takes a plain integer -- it has no variable for the stream's own
// sample rate, so an expression such as `sample_rate*N` fails to open the
// output. Pinning the audio to a known rate first makes the arithmetic
// possible without probing the input: resample to 48 kHz, relabel that as
// 48000*speed, resample back.
std::string varispeedFilter(double speed) {
  constexpr long kBaseRate = 48000;
  speed = std::clamp(speed, 0.0625, 16.0);
  const long shifted = std::lround(static_cast<double>(kBaseRate) * speed);
  const std::string base = std::to_string(kBaseRate);
  return "aresample=" + base + ",asetrate=" + std::to_string(shifted) +
         ",aresample=" + base;
}

bool CropRect::active() const {
  // One part in a thousand of the frame. Below that the rectangle is a
  // rounding artefact of a pointer drag, not an edit, and running the crop
  // filter for it would only cost an even-rounding shift.
  constexpr double kTolerance = 0.001;
  return std::isfinite(x) && std::isfinite(y) && std::isfinite(width) &&
         std::isfinite(height) &&
         (x > kTolerance || y > kTolerance || width < 1.0 - kTolerance ||
          height < 1.0 - kTolerance);
}

const char* exportFormatExtension(ExportFormat format) {
  switch (format) {
    case ExportFormat::Mp4H264:
    case ExportFormat::Mp4Hevc:
      return ".mp4";
    case ExportFormat::WebmVp9:
      return ".webm";
    case ExportFormat::MkvCopy:
      return ".mkv";
    case ExportFormat::Gif:
      return ".gif";
  }
  return ".mp4";
}

bool exportUsesStreamCopy(const EditOptions& options) {
  if (options.format != ExportFormat::MkvCopy) return false;
  // Copying never decodes, so it can neither retime nor change the picture.
  // There is no partial version of this: either nothing is asked for and the
  // export is a pure remux, or the request needs pixels and a re-encode is the
  // honest answer.
  if (std::abs(options.speed - 1.0) > 1e-9) return false;
  return !options.crop.active() && options.rotation == 0 &&
         !options.flip_horizontal && !options.flip_vertical;
}

int exportMaximumSide(const EditOptions& options) {
#ifdef __APPLE__
  if (options.format == ExportFormat::Mp4H264 ||
      (options.format == ExportFormat::MkvCopy && !exportUsesStreamCopy(options)))
    return 4096;
#else
  (void)options;
#endif
  return 0;
}

std::string cropFilter(const CropRect& crop) {
  if (!crop.active()) return {};
  // The rectangle is clamped into the frame here rather than trusted from the
  // UI: a drag can leave a fraction a hair outside [0,1], and `crop` answers
  // an out-of-frame rectangle with a hard failure rather than a clamp.
  const double w = std::clamp(crop.width, 0.02, 1.0);
  const double h = std::clamp(crop.height, 0.02, 1.0);
  const double x = std::clamp(crop.x, 0.0, 1.0 - w);
  const double y = std::clamp(crop.y, 0.0, 1.0 - h);
  // `iw`/`ih` are the crop filter's own source-dimension variables, so the
  // normalized rectangle is multiplied out by FFmpeg against the real coded
  // size. Nothing on this side needs to know the source dimensions, which is
  // exactly why the rectangle is stored normalized.
  //
  // floor(.../2)*2 on all four terms is the even-dimension rule from the
  // header: 4:2:0 chroma is subsampled by two in both axes, so an odd size or
  // an odd offset is either refused by the encoder or silently shifts chroma.
  std::ostringstream filter;
  filter << "crop=w=floor(iw*" << formatNumber(w) << "/2)*2"
         << ":h=floor(ih*" << formatNumber(h) << "/2)*2"
         << ":x=floor(iw*" << formatNumber(x) << "/2)*2"
         << ":y=floor(ih*" << formatNumber(y) << "/2)*2";
  return filter.str();
}

namespace {
// FFmpeg's name for "the source's streams of this kind", which follows it.
std::string sourceStreams(const EditOptions& o) {
  return o.program > 0 ? "0:p:" + std::to_string(o.program) + ":" : "0:";
}
}  // namespace

ProcessCommand inspectExportProcess(const std::filesystem::path& ffmpeg,
                                    const EditOptions& o) {
  // Lists the video packets from the keyframe before In up to In, without
  // decoding any.
  ProcessCommand command;
  command.executable = ffmpeg;
  command.arguments = {"-hide_banner", "-nostats", "-nostdin"};
  if (o.in_seconds > 0.001)
    command.arguments.insert(command.arguments.end(),
                             {"-ss", formatNumber(o.in_seconds)});
  // With nothing to map, FFmpeg would list a song's cover, which has one time.
  command.arguments.insert(command.arguments.end(),
                           {"-t", "0.001", "-i", pathArgument(o.input), "-map",
                            sourceStreams(o) + "V:0?", "-map",
                            sourceStreams(o) + "a:0?", "-c", "copy", "-f",
                            "framecrc", "-"});
  return command;
}

ExportSource parseExportSource(const std::string& printed, int program) {
  ExportSource source;
  // "#tb 0: 1/600", then one "stream, dts, pts, duration, size, crc" line per
  // packet. In is time zero.
  long tb_num = 0, tb_den = 0;
  std::optional<long long> first, shown;
  // Before that, "  Stream #0:3[0x4](eng): Subtitle: mov_text (tx3g / ...)"
  // for each track, up to the description of the output. In a transport stream
  // "  Program 2 " comes before those of that program.
  bool input = true;
  std::string video;
  const auto keep = [](std::vector<ExportSource::Track>& tracks, int index,
                       const std::string& line, std::size_t codec) {
    // A transport stream prints a track once for each program it is in.
    for (const auto& track : tracks)
      if (track.index == index) return;
    tracks.push_back(
        {index, line.substr(codec, line.find_first_of(" ,", codec) - codec)});
  };
  std::istringstream lines(printed);
  for (std::string line; std::getline(lines, line);) {
    if (line.starts_with("Input #0, mov,")) source.indexed = true;
    int index = 0;
    if (program > 0 && std::sscanf(line.c_str(), " Program %d", &index) == 1)
      input = index == program;
    if (line.starts_with("Output #") || (program > 0 && line.starts_with("  No Program"))) input = false;
    if (input && std::sscanf(line.c_str(), " Stream #0:%d", &index) == 1) {
      if (const auto at = line.find(": Audio: "); at != std::string::npos)
        keep(source.audio, index, line, at + 9);
      else if (const auto at = line.find(": Subtitle: "); at != std::string::npos)
        keep(source.subtitles, index, line, at + 12);
      else if (const auto at = line.find(": Video: ");
               at != std::string::npos && video.empty() &&
               line.find("(attached pic)") == std::string::npos)
        video = line.substr(at + 9);
    }
    if (input && line.find(": rotation of ") != std::string::npos)
      source.turned = true;
    // "DOVI configuration record: version: 1.0, profile: 5, ..., compatibility
    // id: 0, ...". The number is 0 in old files of other profiles too, which
    // always have an ordinary picture.
    if (input && line.find("DOVI configuration record: ") != std::string::npos)
      source.dolby_only = line.find("profile: 5,") != std::string::npos ||
                          (line.find("profile: 10,") != std::string::npos &&
                           line.find("compatibility id: 0") != std::string::npos);
    // FFmpeg marks the crop on a GPU picture, but something has to take it.
    int left = 0, right = 0, top = 0, bottom = 0;
    if (input && std::sscanf(line.c_str(), " Frame Cropping: %d/%d/%d/%d", &left,
                             &right, &top, &bottom) == 4)
      source.stored_crop = "scale_vt=w=floor((iw-" + std::to_string(left + right) +
                            ")/2)*2:h=floor((ih-" + std::to_string(top + bottom) +
                            ")/2)*2,";
    std::sscanf(line.c_str(), "#tb 0: %ld/%ld", &tb_num, &tb_den);
    long long dts = 0, pts = 0;
    if (std::sscanf(line.c_str(), "0, %lld, %lld,", &dts, &pts) != 2) continue;
    if (!first) first = dts;
    if (pts <= 0 && (!shown || pts > *shown)) shown = pts;
  }
  if (shown && tb_num > 0 && tb_den > 0) {
    source.picture_lead = -static_cast<double>(*shown) * tb_num / tb_den;
    source.copy_lead =
        std::max(0.0, -static_cast<double>(*first) * tb_num / tb_den);
  }
  // "h264 (High) (avc1 / 0x31637661), yuv420p(tv, bt709, progressive),
  // 720x576 [SAR 64:45 DAR 16:9], ..."
  const auto says = [&video](const char* text) {
    return video.find(text) != std::string::npos;
  };
  const std::string codec = video.substr(0, video.find_first_of(" ,"));
  for (const char* curve : {"/smpte2084", "/arib-std-b67"})
    if (const auto at = video.find(curve); at != std::string::npos) {
      const auto start = video.find_last_of(" (", at) + 1;
      source.colours = video.substr(start, video.find_first_of(",)", at) - start);
      source.hdr = true;
    }
  source.deep = says("p10le") || says("p12le");
  source.gpu = (codec == "h264" || codec == "hevc" || codec == "vp9" ||
                codec == "av1") &&
               (says(", yuv420p(") || says(", yuv420p,") ||
                (source.hdr && says(", yuv420p10le("))) &&
               !says("(pc") && !says("top first") &&
               !says("bottom first") && !says("coded first");
  source.gpu_only = codec == "av1" && !says("av1 (lib");
  if (const auto at = video.rfind("SAR "); at != std::string::npos)
    std::sscanf(video.c_str() + at, "SAR %d:%d", &source.pixel_width,
                &source.pixel_height);
  return source;
}

std::optional<PictureTurn> parseStoredTurn(const std::string& header) {
  const auto track = header.find("tkhd");
  if (track == std::string::npos || track + 76 > header.size()) return {};
  const std::size_t matrix = track + (header[track + 4] == 1 ? 56 : 44);
  const auto entry = [&](int index) {
    std::uint32_t value = 0;
    for (int i = 0; i < 4; ++i)
      value = value << 8 | static_cast<unsigned char>(header[matrix + 4 * index + i]);
    return static_cast<std::int32_t>(value);
  };
  constexpr int kOne = 1 << 16;
  const int a = entry(0), b = entry(1), c = entry(3), d = entry(4);
  const bool upright = b == 0 && c == 0 && std::abs(a) == kOne && std::abs(d) == kOne;
  const bool on_side = a == 0 && d == 0 && std::abs(b) == kOne && std::abs(c) == kOne;
  if (!upright && !on_side) return {};
  return PictureTurn{a / kOne, b / kOne, c / kOne, d / kOne};
}

namespace {

// Whether VideoToolbox encodes this export, and so takes pictures that are on
// the GPU already.
bool encodesOnGpu(const EditOptions& o) {
#ifdef __APPLE__
  return !exportUsesStreamCopy(o) && o.format != ExportFormat::WebmVp9 &&
         o.format != ExportFormat::Gif;
#else
  (void)o;
  return false;
#endif
}

// Whether this export turns an HDR picture into an ordinary one.
bool convertsToSdr(const EditOptions& o, const ExportSource& source) {
#ifdef __APPLE__
  return source.hdr && !exportUsesStreamCopy(o) &&
         !(o.format == ExportFormat::Mp4Hevc && o.keep_hdr);
#else
  (void)o;
  (void)source;
  return false;  // needs Apple's converter
#endif
}

// An HDR picture as macOS shows it, by Apple's converter, which works on the GPU
// only. First with the curve of a screen: asked for BT.709 at once, it takes the
// curve of a camera, and everything comes out too bright. A GIF is that already;
// the second step is for video, whose players expect BT.709. Mastering data that
// stayed behind would have them show it wrong. Brightness an ordinary screen does
// not have is white, from the same point as macOS shows it on one.
std::string toSdr(bool on_gpu, bool gif) {
  const std::string to = "scale_vt=color_matrix=bt709:color_primaries=bt709:"
                         "color_transfer=";
  std::string chain =
      on_gpu ? "" : "scale=out_range=tv,format=p010le,hwupload,";
  chain += to + "iec61966-2-1,";
  if (!gif) chain += to + "bt709,";
  chain += "setparams=range=tv:color_primaries=bt709:colorspace=bt709:color_trc=";
  chain += gif ? "iec61966-2-1," : "bt709,";
  for (const char* data : {"MASTERING_DISPLAY_METADATA", "CONTENT_LIGHT_LEVEL",
                           "AMBIENT_VIEWING_ENVIRONMENT", "DYNAMIC_HDR_PLUS"})
    chain += std::string("sidedata=mode=delete:type=") + data + ",";
  return chain;
}

// The picture as it is on screen: turned, mirrored, then cropped. FFmpeg has
// already applied the rotation stored in the file. Each filter ends in ','.
std::string pictureShape(const EditOptions& o) {
  std::string chain;
  switch (o.rotation) {
    case 90: chain = "transpose=clock,"; break;
    case 180: chain = "hflip,vflip,"; break;
    case 270: chain = "transpose=cclock,"; break;
    default: break;
  }
  if (o.flip_horizontal) chain += "hflip,";
  if (o.flip_vertical) chain += "vflip,";
  const std::string crop = cropFilter(o.crop);
  return chain + (crop.empty() ? "" : crop + ",");
}

// The same for a picture that stays on the GPU, what its file says included.
std::string pictureShapeOnGpu(const EditOptions& o, const ExportSource& source) {
  // One turn for all of them: each quarter turn resamples the colours a little.
  PictureTurn t = source.turn;
  for (int angle = 0; angle < o.rotation; angle += 90)
    t = {-t.right_y, t.right_x, -t.down_y, t.down_x};
  if (o.flip_horizontal) t = {-t.right_x, t.right_y, -t.down_x, t.down_y};
  if (o.flip_vertical) t = {t.right_x, -t.right_y, t.down_x, -t.down_y};
  const bool quarter = t.right_y != 0;
  std::string chain = source.stored_crop;
  if (t.right_y > 0)
    chain += t.down_x > 0 ? "transpose_vt=cclock_flip," : "transpose_vt=clock,";
  else if (t.right_y < 0)
    chain += t.down_x > 0 ? "transpose_vt=cclock," : "transpose_vt=clock_flip,";
  else if (t.right_x < 0)
    chain += t.down_y > 0 ? "transpose_vt=hflip," : "transpose_vt=reversal,";
  else if (t.down_y < 0)
    chain += "transpose_vt=vflip,";
  // There crop only marks the part to keep, and scale_vt takes it: its size is
  // the "w=...:h=..." of the crop.
  const std::string crop = cropFilter(o.crop);
  if (!crop.empty())
    chain += crop + ",scale_vt=" + crop.substr(5, crop.find(":x=") - 5) + ",";
  // transpose_vt forgets that a quarter turn turns the pixels too, and scale_vt
  // takes a crop for a squeeze.
  if (!chain.empty() && source.pixel_width > 0 && source.pixel_height > 0) {
    int width = source.pixel_width, height = source.pixel_height;
    if (quarter) std::swap(width, height);
    chain += "setsar=" + std::to_string(width) + "/" + std::to_string(height) +
             ":max=100000,";
  }
  return chain;
}

// How a subtitle track goes into Matroska: as it is, converted to plain text
// with its times, or (empty) not at all.
const char* matroskaSubtitleCodec(const std::string& codec) {
  for (const char* held : {"ass", "ssa", "subrip", "text", "webvtt",
                           "dvd_subtitle", "dvb_subtitle", "hdmv_pgs_subtitle",
                           "hdmv_text_subtitle"})
    if (codec == held) return "copy";
  for (const char* text : {"mov_text", "eia_608", "ttml"})
    if (codec == text) return "srt";
  return "";
}

// Recent iPhones record spatial audio (apple_apac) beside the ordinary track,
// and Matroska has no name for it. "none" is a track FFmpeg does not know.
bool matroskaHoldsAudio(const std::string& codec) {
  return codec != "apple_apac" && codec != "none";
}

// Other formats it has no place for (old QuickTime sound, Blu-ray PCM) FFmpeg
// names itself, before it writes anything. Marks those tracks as not held;
// false when `log` names none.
bool dropRefusedAudio(const std::string& log, ExportSource& source) {
  constexpr std::string_view kRefused = "No wav codec tag found for codec ";
  const auto at = log.find(kRefused);
  if (at == std::string::npos) return false;
  const auto from = at + kRefused.size();
  const auto codec = log.substr(from, log.find_first_of("\r\n", from) - from);
  bool dropped = false;
  for (auto& track : source.audio)
    if (track.codec == codec) {
      track.codec = "none";
      dropped = true;
    }
  return dropped;
}

// "1 audio track and 2 subtitle tracks", or empty when a copy keeps them all.
std::string tracksACopyLeavesOut(const ExportSource& source) {
  const auto counted = [](std::ptrdiff_t count, const char* kind) {
    return count == 0 ? std::string()
                      : std::to_string(count) + " " + kind +
                            (count == 1 ? " track" : " tracks");
  };
  const std::string audio = counted(
      std::count_if(source.audio.begin(), source.audio.end(),
                    [](const auto& t) { return !matroskaHoldsAudio(t.codec); }),
      "audio");
  const std::string subtitles = counted(
      std::count_if(
          source.subtitles.begin(), source.subtitles.end(),
          [](const auto& t) { return !*matroskaSubtitleCodec(t.codec); }),
      "subtitle");
  return audio + (audio.empty() || subtitles.empty() ? "" : " and ") + subtitles;
}

// What the picture needs before it is cropped or scaled: source time zero is
// `lead` seconds before In. The trims are absolute, because FFmpeg's own -t
// counts from the first frame and runs past Out when that one comes late.
std::string pictureTiming(double window, double lead, double speed) {
  std::ostringstream chain;
  if (window > 0.0) {
    // Hold the last picture to Out, or a still stretch there is lost from a
    // file with no audio. tpad's clone, stamped with the frame that was cut
    // off, says whether the source went on; it goes one frame before Out, or
    // the second trim drops it when a real frame is already there.
    const std::string end = formatNumber(window + lead);
    const std::string last =
        "(" + end + "-if(isnan(FR)\\,0.04\\,1/FR)*" + formatNumber(speed) + ")";
    chain << "trim=end=" << end << ",setpts=if(gte(T\\," << end
          << "-0.0005)*gt(" << last << "-PREV_INT\\,0.002)\\," << last
          << "/TB\\,PTS),tpad=stop=1:stop_mode=clone,trim=end=" << end << ',';
  }
  return chain.str();
}

// Retimes the picture. Time zero stays In rather than the first frame, so a
// picture that starts later than the sound still does.
std::string pictureRetime(double lead, double speed) {
  if (lead <= 0.0) return "setpts=PTS/" + formatNumber(speed);
  return "setpts=max(PTS-" + formatNumber(lead) + "/TB\\,0)/" +
         formatNumber(speed);
}

// FFmpeg 9.1's AAC encoder can spin for ever on a mono track that falls to
// digital silence, and the export then never ends. An offset 100 dB below
// full scale, which nobody can hear, keeps it off that path.
constexpr char kNeverQuiteSilent[] = ",dcshift=shift=0.00001";

// VideoToolbox takes -realtime 1 as leave to run at a third of its speed. Without
// it files are 4 to 17% larger. FFmpeg asks for a keyframe every 12 pictures; one a
// second wins that back and more. A copy to MKV can only start at a keyframe, so
// they stay that close, but no closer than 12 pictures in a slow slide show.
constexpr char kKeyframes[] =
    "expr:if(isnan(prev_forced_t),1,gte(t,prev_forced_t+1)*gte(n,prev_forced_n+12))";

// The Opus encoder takes these layouts and refuses others with as many
// channels, such as the 5.1(side) every AC-3 film has.
constexpr char kOpusLayouts[] = ",aformat=channel_layouts=7.1|5.1|stereo|mono";

// Everything the sound needs before it is retimed: the part from In to Out,
// with silence where it starts late or has a gap. The speed filters join what
// is on either side of a gap and leave a late start unscaled.
std::string soundTiming(double window, double lead) {
  std::string chain;
  if (lead > 0.0) chain += "asetpts=PTS-" + formatNumber(lead) + "/TB,";
  chain += "aresample=async=1:first_pts=0,";
  if (window > 0.0) chain += "atrim=end=" + formatNumber(window) + ",";
  return chain;
}

// Where reading starts. A copy starts at a keyframe whatever is asked. Otherwise
// it is just before the picture showing at In, which is then held from In on.
double readingStart(const EditOptions& o, const ExportSource& source) {
  return exportUsesStreamCopy(o) || source.picture_lead <= 0.0
             ? o.in_seconds
             : std::max(0.0, o.in_seconds - source.picture_lead - 0.0005);
}

// FFmpeg counts chapters from where reading starts and never retimes them: when
// that is not In at 1x, they are dropped.
bool chaptersFit(const EditOptions& o, const ExportSource& source) {
  return std::abs(o.speed - 1.0) <= 1e-9 &&
         o.in_seconds - readingStart(o, source) < 0.1;
}

// Prints the chapters between In and Out, cut and counted from In.
ProcessCommand chaptersProcess(const std::filesystem::path& ffmpeg,
                               const EditOptions& o, const ExportSource& source) {
  return {ffmpeg,
          {"-hide_banner", "-loglevel", "quiet", "-nostdin", "-ss",
           formatNumber(readingStart(o, source)), "-i", pathArgument(o.input),
           "-map_metadata:g", "-1", "-t",
           formatNumber(o.out_seconds - o.in_seconds), "-f", "ffmetadata", "-"}};
}

// Prints what a decoded picture says of itself. What an MP4 says of it, FFmpeg
// lists but does not hand on.
ProcessCommand firstPictureProcess(const std::filesystem::path& ffmpeg,
                                   const EditOptions& o) {
  return {ffmpeg,
          {"-hide_banner", "-nostats", "-nostdin", "-i", pathArgument(o.input),
           "-map", sourceStreams(o) + "V:0", "-frames:v", "1", "-vf",
           "showinfo", "-f", "null", "-"}};
}

// The source's three colours, each behind its name in `names`.
std::string namedColours(const ExportSource& source,
                         const std::array<const char*, 3>& names) {
  std::istringstream values(source.colours);
  std::string text;
  for (const char* name : names) {
    std::string value;
    std::getline(values, value, '/');
    text += name + value;
  }
  return text;
}

// Gives a decoded picture back the colours that only the container names.
std::string restoredColours(const ExportSource& source) {
  if (!source.colours_lost) return {};
  return namedColours(source, {"setparams=colorspace=", ":color_primaries=",
                               ":color_trc="}) + ",";
}

// Prints the start of an MP4 with the picture's track and nothing in it: FFmpeg's
// own log names the angle of a turn but not whether the picture is mirrored.
ProcessCommand storedTurnProcess(const std::filesystem::path& ffmpeg,
                                 const EditOptions& o) {
  return {ffmpeg,
          {"-hide_banner", "-loglevel", "quiet", "-nostdin", "-t", "0.001", "-i",
           pathArgument(o.input), "-map", sourceStreams(o) + "V:0", "-c", "copy", "-bsf:v",
           "noise=drop=1", "-movflags", "empty_moov", "-f", "mp4", "pipe:1"}};
}

}  // namespace

ProcessCommand buildExportProcess(const std::filesystem::path& ffmpeg,
                                  const EditOptions& o,
                                  const ExportSource& source) {
  const double speed = std::clamp(o.speed, 0.0625, 16.0);
  const bool copy = exportUsesStreamCopy(o);
  const bool gif = o.format == ExportFormat::Gif;
  const bool gpu = source.gpu && encodesOnGpu(o);
  const bool to_sdr = convertsToSdr(o, source);
  ProcessCommand command;
  command.executable = ffmpeg;
  auto& args = command.arguments;
  // StallWatch reads the progress; every 5 s keeps the log of a long export
  // small. failureReason reads the levels.
  args = {"-hide_banner", "-loglevel", "level+warning", "-nostdin", "-y",
          "-progress", "pipe:1", "-stats_period", "5"};
  if (to_sdr && !gpu)
    args.insert(args.end(), {"-init_hw_device", "videotoolbox=vt",
                             "-filter_hw_device", "vt"});
  const double start = readingStart(o, source);
  const double lead = o.in_seconds - start;
  if (start > 0.001) {
    args.emplace_back("-ss");
    args.push_back(formatNumber(start));
  }
  // `-t` is deliberately an input option. If it is placed after `-i`, FFmpeg
  // limits the already-retimed output and a 2x export reads twice as much of
  // the source as the selected trim range.
  double window = std::max(0.0, o.out_seconds - o.in_seconds);
  if (gif) {
    // The cap is on the GIF's own playing time, so the amount of SOURCE it
    // may consume scales with the retime: a 2x export fits twice as much
    // source into the same capped output.
    const double cap = kGifMaximumOutputSeconds * speed;
    window = window > 0.0 ? std::min(window, cap) : cap;
  }
  if (window > 0.0) {
    args.emplace_back("-t");
    args.push_back(formatNumber(window + lead));
  }
  // VideoToolbox decodes one picture at a time. Every further thread would only
  // hold on to another one.
  if (gpu || source.gpu_only)
    args.insert(args.end(), {"-threads", "1", "-hwaccel", "videotoolbox"});
  if (gpu)
    args.insert(args.end(), {"-hwaccel_output_format", "videotoolbox_vld"});
  // The turn is done by the filters below; the export must not ask for it again.
  if (gpu && source.turned) args.insert(args.end(), {"-display_rotation", "0"});
  args.emplace_back("-i");
  args.push_back(pathArgument(o.input));
  const bool keeps_chapters = !copy && !gif && window > 0.0 && source.chapters &&
                              !source.chapters->empty() && chaptersFit(o, source);
  if (keeps_chapters)
    args.insert(args.end(), {"-f", "ffmetadata", "-i", "data:," + *source.chapters});

  if (gif) {
    // GIF has no audio and a 256-colour palette per frame. A default export
    // quantizes to a fixed web palette and bands badly, so the palette is
    // generated from these exact frames and applied in one pass:
    // split the stream, build a palette from one branch, map the other
    // through it. `-filter_complex` and `-filter:v` are mutually exclusive,
    // which is why this branch builds the whole chain itself.
    std::ostringstream chain;
    chain << '[' << sourceStreams(o) << "V:0]" << restoredColours(source)
          << pictureTiming(window, lead, speed);
    chain << pictureShape(o);
    if (to_sdr) chain << toSdr(false, true) << "hwdownload,format=p010le,";
    chain << pictureRetime(lead, speed) << ','
          << "fps=" << kGifFramesPerSecond << ":start_time=0,"
          // Scale AFTER the crop, never before: cropping a scaled frame would
          // map the rectangle to the wrong source pixels. Few GIF viewers
          // honour a pixel shape, so the picture is given the shape it is
          // shown with (sar, dar), on an even height. The cap never upscales.
          << "scale=w=min(iw*sar\\," << kGifMaximumWidth
          << "):h=round(ow/dar/2)*2:flags=lanczos,setsar=1,"
          << "split[s0][s1];[s0]palettegen=stats_mode=diff[p];"
          << "[s1][p]paletteuse=dither=bayer:bayer_scale=5:diff_mode=rectangle";
    args.emplace_back("-filter_complex");
    args.push_back(chain.str());
    args.insert(args.end(), {"-an", "-loop", "0"});
    args.push_back(pathArgument(o.output));
    return command;
  }

  // V is video without cover art, which MP4 refuses as a picture track.
  args.insert(args.end(), {"-map", sourceStreams(o) + "V:0?"});

  // Chapters keep the source's length and spacing unless FFmpeg cuts them at
  // an output -t, and in MP4 they are a track, so a five second clip of a film
  // reported the film's length.
  const auto endOutput = [&](bool chapters_fit) {
    if (window > 0.0) args.insert(args.end(), {"-t", formatNumber(window / speed)});
    if (!chapters_fit) args.insert(args.end(), {"-map_chapters", "-1"});
  };

  if (copy) {
    const auto map = [&args](int index) {
      args.insert(args.end(), {"-map", "0:" + std::to_string(index)});
    };
    if (source.audio.empty()) args.insert(args.end(), {"-map", sourceStreams(o) + "a?"});
    for (const auto& track : source.audio)
      if (matroskaHoldsAudio(track.codec)) map(track.index);
    std::vector<std::string> subtitle_codecs;
    for (const auto& track : source.subtitles) {
      const std::string codec = matroskaSubtitleCodec(track.codec);
      if (codec.empty()) continue;
      map(track.index);
      subtitle_codecs.insert(
          subtitle_codecs.end(),
          {"-c:s:" + std::to_string(subtitle_codecs.size() / 2), codec});
    }
    // Attachments are the fonts styled subtitles are drawn with.
    args.insert(args.end(), {"-map", "0:t?"});
    // A pure remux: no filters (they would require decoding), no pixel format,
    // no encoder settings. The trim's IN point snaps back to the nearest
    // keyframe because a copied stream must begin on one -- surfaced in the
    // Quick Edit sheet, not swallowed here.
    args.insert(args.end(), {"-c", "copy"});
    args.insert(args.end(), subtitle_codecs.begin(), subtitle_codecs.end());
    // Input -t stops reading at Out, but a caption that is up at Out still
    // lasts as long as it did, and the file would report that length.
    if (window > 0.0 && !subtitle_codecs.empty())
      args.insert(args.end(), {"-bsf:s", "setts=duration=min(DURATION\\,max(0\\," +
                                             formatNumber(window) + "/TB-PTS))"});
    endOutput(start <= 0.001);
    args.push_back(pathArgument(o.output));
    return command;
  }
  // Only the first one there is may be none. Any other name that finds nothing
  // would leave a film without its sound, and without a word.
  args.insert(args.end(), {"-map", "0:" + o.audio_stream +
                                       (o.audio_stream.ends_with("a:0") ? "?" : "")});

  args.emplace_back("-filter:v");
  // Crop BEFORE anything that changes geometry. Nothing here scales, but the
  // ordering is the rule the GIF branch also follows and the one a future
  // scale step must not break.
  std::string shape = gpu ? pictureShapeOnGpu(o, source) : pictureShape(o);
  if (to_sdr) shape += toSdr(gpu, false);
  if (to_sdr && o.format == ExportFormat::WebmVp9)
    shape += "hwdownload,format=p010le,";
  args.push_back(restoredColours(source) + pictureTiming(window, lead, speed) + shape +
                 pictureRetime(lead, speed));
  // With an output -t FFmpeg may never end. Its video encoder stops when a
  // picture is rounded up to that time; if the source has been read by then,
  // nothing wakes the decoder again, and the sound waits for the picture. So the
  // filters end both, and what was rounded up is taken out once encoded.
  const bool by_filters = window > 0.0 && source.chapters;
  const std::string length = formatNumber(window / speed);
  args.emplace_back("-filter:a");
  args.push_back(soundTiming(window, lead) +
                 (o.preserve_pitch ? atempoFilter(speed)
                                   : varispeedFilter(speed)) +
                 (o.format == ExportFormat::WebmVp9 ? kOpusLayouts
                                                    : kNeverQuiteSilent) +
                 (by_filters ? ",atrim=end=" + length : ""));
  if (by_filters) {
    const std::string late = "noise=drop=gte(pts*tb+0.0000005\\," + length + ")";
    args.insert(args.end(), {"-bsf:v", late, "-bsf:a", late, "-map_chapters",
                             keeps_chapters ? "1" : "-1"});
  } else {
    endOutput(chaptersFit(o, source));
  }

  // Named on the GPU too, so that FFmpeg gives up rather than go on without it.
  const bool ten_bits = source.hdr && source.deep && !to_sdr && encodesOnGpu(o);
  const char* const pixels = gpu || to_sdr ? "videotoolbox_vld"
                             : ten_bits    ? "p010le"
                                           : "yuv420p";
  switch (o.format) {
    case ExportFormat::Mp4Hevc:
      // FFmpeg would take main10 for what the converter gives, which fewer
      // players know.
      if (ten_bits || to_sdr)
        args.insert(args.end(), {"-profile:v", ten_bits ? "main10" : "main"});
      // 54 in 10 bits looks as good as 65 in 8 or better, for about the size,
      // and a sky keeps its gradient: 8 bits are too few for PQ and HLG.
      args.insert(args.end(), {"-c:v", "hevc_videotoolbox", "-allow_sw", "1",
                               "-q:v", ten_bits ? "54" : "65", "-g", "100000",
                               "-force_key_frames", kKeyframes,
                               "-pix_fmt", pixels,
                               // Apple's players refuse the `hev1` sample
                               // entry FFmpeg writes by default; `hvc1` is the
                               // tag QuickTime, Safari and Photos accept.
                               "-tag:v", "hvc1"});
      args.insert(args.end(), {"-c:a", "aac", "-b:a", "192k", "-movflags",
                               "+faststart"});
      break;
    case ExportFormat::WebmVp9:
      // Software only -- there is no VP9 hardware encoder on this platform.
      // `-b:v 0` is what puts libvpx in constant-quality mode; without it the
      // CRF is ignored and the result is a very low default bitrate.
      args.insert(args.end(), {"-c:v", "libvpx-vp9", "-b:v", "0", "-crf", "32",
                               "-row-mt", "1", "-pix_fmt", "yuv420p"});
      args.insert(args.end(), {"-c:a", "libopus", "-b:a", "128k"});
      break;
    case ExportFormat::MkvCopy:
      // MkvCopy that reached here needs pixels (exportUsesStreamCopy), so it is
      // an MKV RE-ENCODE. Same video settings as the default preset; Matroska
      // takes AAC happily and has no faststart concept.
      args.insert(args.end(), {"-c:v", "h264_videotoolbox", "-allow_sw", "1",
                               "-q:v", "65", "-g", "100000",
                               "-force_key_frames", kKeyframes,
                               "-pix_fmt", pixels});
      args.insert(args.end(), {"-c:a", "aac", "-b:a", "192k"});
      break;
    case ExportFormat::Gif:
    case ExportFormat::Mp4H264:
    default:
#ifdef __APPLE__
      // VideoToolbox permits software encoding too, keeping both preferences
      // available with the LGPL macOS media closure.
      args.insert(args.end(), {"-c:v", "h264_videotoolbox", "-allow_sw", "1",
                               "-q:v", "65", "-g", "100000",
                               "-force_key_frames", kKeyframes,
                               "-pix_fmt", pixels});
#else
      args.insert(args.end(), {"-c:v", "libx264", "-preset", "veryfast",
                               "-crf", "18", "-pix_fmt", "yuv420p"});
#endif
      args.insert(args.end(), {"-c:a", "aac", "-b:a", "192k", "-movflags",
                               "+faststart"});
      break;
  }
  args.push_back(pathArgument(o.output));
  return command;
}

std::filesystem::path reserveExportStagingFile(
    const std::filesystem::path& destination, std::string* error) {
  if (error) error->clear();
  if (destination.empty()) {
    if (error) *error = "The export destination is empty.";
    return {};
  }

  std::error_code path_error;
  const auto absolute_destination =
      std::filesystem::absolute(destination, path_error);
  if (path_error) {
    if (error) *error = path_error.message();
    return {};
  }
  const auto directory = absolute_destination.parent_path();
  if (!std::filesystem::is_directory(directory, path_error)) {
    if (error)
      *error = path_error ? path_error.message()
                          : "The export destination folder does not exist.";
    return {};
  }

  static std::atomic<uint64_t> counter{0};
#ifdef _WIN32
  const uint64_t process_id = static_cast<uint64_t>(GetCurrentProcessId());
#else
  const uint64_t process_id = static_cast<uint64_t>(getpid());
#endif
  for (int attempt = 0; attempt < 128; ++attempt) {
    const uint64_t token =
        static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count()) ^
        (process_id << 32U) ^
        counter.fetch_add(1, std::memory_order_relaxed);
    // The staging file carries the DESTINATION's extension, not a fixed
    // ".mp4". FFmpeg selects its muxer from the output path it is handed, and
    // the path it is handed is this staging file -- so a WebM or GIF export
    // whose staging file ended in ".mp4" would be muxed as MP4 and then
    // renamed into place, producing a file that lies about itself. An
    // extensionless destination gets ".mp4".
    const auto destination_extension = absolute_destination.extension().string();
    std::ostringstream name;
    name << ".wam-export-" << std::hex << token << '-' << attempt
         << (destination_extension.empty() ? std::string(".mp4")
                                           : destination_extension);
    const auto candidate = directory / name.str();
    std::string reserve_error;
    if (reserveFileExclusively(candidate, &reserve_error)) return candidate;
    if (attempt == 127 && error) *error = std::move(reserve_error);
  }
  if (error && error->empty())
    *error = "Could not reserve a unique export staging file.";
  return {};
}

bool commitExportStagingFile(const std::filesystem::path& staging,
                             const std::filesystem::path& destination,
                             std::string* error) {
  if (error) error->clear();
  if (staging.empty() || destination.empty()) {
    if (error) *error = "The export staging or destination path is empty.";
    return false;
  }
  std::error_code path_error;
  if (!std::filesystem::is_regular_file(staging, path_error) || path_error) {
    if (error)
      *error = path_error ? path_error.message()
                          : "The encoded staging file is missing.";
    return false;
  }
  const auto size = std::filesystem::file_size(staging, path_error);
  if (path_error || size == 0) {
    if (error)
      *error = path_error ? path_error.message()
                          : "The encoded staging file is empty.";
    return false;
  }

  const auto staging_parent =
      std::filesystem::weakly_canonical(staging.parent_path(), path_error);
  if (path_error) {
    if (error) *error = path_error.message();
    return false;
  }
  path_error.clear();
  const auto absolute_destination =
      std::filesystem::absolute(destination, path_error);
  if (path_error) {
    if (error) *error = path_error.message();
    return false;
  }
  path_error.clear();
  const auto destination_parent =
      std::filesystem::weakly_canonical(absolute_destination.parent_path(),
                                        path_error);
  if (path_error || staging_parent != destination_parent) {
    if (error)
      *error = path_error
                   ? path_error.message()
                   : "Export staging and destination must share a folder.";
    return false;
  }

#ifdef _WIN32
  // Two replacements can briefly hold incompatible handles to the same
  // destination. Keep our private staging file intact while the winner closes.
  constexpr int kMaxRetries = 5;
  for (int retry = 0; ; ++retry) {
    if (MoveFileExW(staging.c_str(), absolute_destination.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
      break;
    const DWORD reason = GetLastError();
    if (retry == kMaxRetries ||
        (reason != ERROR_SHARING_VIOLATION && reason != ERROR_ACCESS_DENIED)) {
      if (error)
        *error = std::error_code(static_cast<int>(reason), std::system_category()).message();
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1 << retry));
  }
#else
  std::filesystem::rename(staging, absolute_destination, path_error);
  if (path_error) {
    if (error) *error = path_error.message();
    return false;
  }
#endif
  return true;
}

std::optional<std::filesystem::file_time_type> lastWritten(
    const std::filesystem::path& path) {
  std::error_code error;
  const auto time = std::filesystem::last_write_time(path, error);
  return error ? std::nullopt : std::optional(time);
}

std::filesystem::path saveStagedFile(
    const std::filesystem::path& staging,
    const std::filesystem::path& destination,
    std::optional<std::filesystem::file_time_type> replaces,
    std::string* error) {
  if (replaces && lastWritten(destination) == replaces)
    return commitExportStagingFile(staging, destination, error)
               ? destination
               : std::filesystem::path{};
  // Reserving the name first makes the replacement below safe on file systems
  // without an exclusive rename.
  auto target = destination;
  for (int number = 2; !reserveFileExclusively(target, error); ++number) {
    std::error_code ignored;
    if (number > 1000 ||
        !std::filesystem::exists(
            std::filesystem::symlink_status(target, ignored)))
      return {};
    target = destination;
    target.replace_filename(destination.stem());
    target += " " + std::to_string(number);
    target += destination.extension();
  }
  if (commitExportStagingFile(staging, target, error)) return target;
  removeExportStagingFile(target);
  return {};
}

void removeExportStagingFile(const std::filesystem::path& staging) noexcept {
  if (staging.empty()) return;
  std::error_code ignored;
  std::filesystem::remove(staging, ignored);
}

#ifndef _WIN32
// Reading every frame of a film of keyframes takes as long as the copy did,
// and a drive that hangs never answers: what is seen by then has to do.
constexpr std::chrono::seconds kLookLimit{30};

detail::SourceLook detail::lookAtSource(const CancellationFlag& cancellation,
                                        const std::filesystem::path& ffmpeg,
                                        const std::filesystem::path& source,
                                        double from, double seconds,
                                        bool keyframes) {
  ProcessCommand list{ffmpeg,
                      {"-hide_banner", "-nostats", "-nostdin", "-copyts",
                       "-start_at_zero", "-ss", formatNumber(from)}};
  auto& args = list.arguments;
  if (keyframes) args.insert(args.end(), {"-discard:v", "nokey"});
  args.insert(args.end(), {"-i", pathArgument(source), "-map",
                           keyframes ? "0:V:0?" : "0", "-ignore_unknown", "-c",
                           "copy", "-f", "framecrc", "-"});
  struct Track {
    double tick = 0.0;
    bool shown = false;       // sound or picture
    bool compressed = false;  // and never only zeros
  };
  std::map<int, Track> tracks;
  std::string printed;
  SourceLook found;
  bool guessed = false, corrupt = false, past = false, mp4 = false;
  double offset = 0.0;
  std::optional<double> covered;  // where the sound and picture so far end
  const auto read = [&](const std::string& line) {
    int stream = 0;
    long num = 0, den = 0;
    long long pts = 0, length = 0;
    unsigned long size = 0, sum = 0;
    char word[32] = {};
    // "#tb 0: 1/600", "#media_type 0: video", "#codec_id 0: h264", then
    // "stream, dts, pts, duration, size, checksum" for each packet.
    if (std::sscanf(line.c_str(), "#tb %d: %ld/%ld", &stream, &num, &den) == 3) {
      if (den > 0) tracks[stream].tick = static_cast<double>(num) / den;
    } else if (std::sscanf(line.c_str(), "#media_type %d: %31s", &stream, word) == 2) {
      const std::string_view kind = word;
      tracks[stream].shown = tracks[stream].compressed =
          kind == "video" || kind == "audio";
    } else if (std::sscanf(line.c_str(), "#codec_id %d: %31s", &stream, word) == 2) {
      // Silence and black are zeros where nothing is compressed.
      const std::string_view codec = word;
      for (const char* plain : {"pcm_", "adpcm_", "rawvideo", "r210", "r10k", "avrp"})
        if (codec.starts_with(plain)) tracks[stream].compressed = false;
    } else if (std::sscanf(line.c_str(), "%d, %*d, %lld, %lld, %lu, %lx", &stream,
                           &pts, &length, &size, &sum) == 5) {
      const Track& track = tracks[stream];
      const double start = static_cast<double>(pts) * track.tick + offset;
      const double end = start + static_cast<double>(length) * track.tick;
      // This checksum starts at zero, and only zeros keep it there.
      if (track.compressed && size > 0 && sum == 0)
        found.empty |= start < seconds;
      else if (end >= seconds)
        found.reaches = true;
      if (track.shown) {
        found.gap |= covered && start > *covered + 0.5 && start < seconds;
        covered = std::max(covered.value_or(end), end);
      }
      // Tracks are stored up to a second or so apart.
      past |= start >= seconds + 2.0;
    } else {
      const auto says = [&](const char* text) {
        return line.find(text) != std::string::npos;
      };
      found.unreadable |=
          says("Error opening input") || says("Error during demuxing");
      // The player counts an MP4 from zero, FFmpeg from its first track.
      mp4 |= line.starts_with("Input #0, mov,");
      if (mp4) std::sscanf(line.c_str(), " Duration: %*[^,], start: %lf", &offset);
      guessed |= says("Estimating duration from bitrate");
      corrupt |= says("Packet corrupt");
    }
  };
  const auto until = std::chrono::steady_clock::now() + kLookLimit;
  const auto look = [&] {
    const auto whole = printed.rfind('\n') + 1;
    std::istringstream lines(printed.substr(0, whole));
    printed.erase(0, whole);
    for (std::string line; std::getline(lines, line);) read(line);
    return past || std::chrono::steady_clock::now() > until;
  };
  runProcessCommand(cancellation, list, &printed, look);
  look();
  // A bare AAC, AC-3 or MP3 stream does not state its length, so `seconds` was
  // a guess too and falling short of it proves nothing.
  found.reaches |= guessed && !corrupt;
  return found;
}
#endif

namespace {

// "1:02:03" / "2:03", rounded down like the sheet's own times.
std::string clockTime(double seconds) {
  const long total = static_cast<long>(std::max(0.0, seconds));
  char text[32];
  if (total >= 3600)
    std::snprintf(text, sizeof(text), "%ld:%02ld:%02ld", total / 3600,
                  total / 60 % 60, total % 60);
  else
    std::snprintf(text, sizeof(text), "%ld:%02ld", total / 60, total % 60);
  return text;
}

// The container duration in the text `ffmpeg -i` prints, or -1.
double printedDuration(const std::string& text) {
  int hours = 0, minutes = 0;
  double seconds = 0.0;
  const auto at = text.find("Duration: ");
  if (at == std::string::npos ||
      std::sscanf(text.c_str() + at, "Duration: %d:%d:%lf", &hours, &minutes,
                  &seconds) != 3)
    return -1.0;
  return hours * 3600.0 + minutes * 60.0 + seconds;
}

// Notices an export that has stopped getting anywhere: none of FFmpeg's own
// counts move, and nothing is written (moving an MP4's index to the front at
// the end only does that).
class StallWatch {
 public:
  StallWatch(std::filesystem::path file, std::chrono::seconds limit)
      : file_(std::move(file)), limit_(limit) {}

  bool stalled(const std::string& log) {
    const auto now = std::chrono::steady_clock::now();
    // A gap between two polls is the Mac asleep, not the encoder idle.
    idle_ += std::min<std::chrono::steady_clock::duration>(
        now - last_poll_, std::chrono::seconds(1));
    last_poll_ = now;
    if (now < next_look_) return stalled_;
    next_look_ = now + std::chrono::milliseconds(500);
    std::string mark;
    for (const char* count : {"\nframe=", "\ntotal_size=", "\nout_time_us="}) {
      const auto at = log.rfind(count);
      if (at != std::string::npos)
        mark += log.substr(at, log.find('\n', at + 1) - at);
    }
    std::error_code error;
    const auto written = std::filesystem::last_write_time(file_, error);
    if (mark != mark_ || written != written_) {
      mark_ = std::move(mark);
      written_ = written;
      idle_ = {};
    }
    return stalled_ = idle_ >= limit_;
  }
  bool stalled() const { return stalled_; }

 private:
  const std::filesystem::path file_;
  const std::chrono::seconds limit_;
  std::chrono::steady_clock::time_point last_poll_ = std::chrono::steady_clock::now();
  std::chrono::steady_clock::time_point next_look_{};
  std::chrono::steady_clock::duration idle_{};
  std::filesystem::file_time_type written_{};
  std::string mark_;
  bool stalled_ = false;
};

// Why an export failed, for a person, from what FFmpeg printed. Empty when it
// printed no error.
std::string failureReason(const std::string& log, ExportFormat format) {
  if (log.find("No space left on device") != std::string::npos)
    return "The disk is full, so the export was not saved. Free some space, or "
           "choose another disk, then export again.";
  if (format == ExportFormat::Gif &&
      log.find("matches no streams") != std::string::npos)
    return "This file has no video to make a GIF from.";
  if (log.find("Error opening input") != std::string::npos)
    return "The source could not be opened for export. Check that its drive is "
           "connected and that the file is complete.";
  // The first error is the cause and the rest follow from it:
  // "[libopus @ 0x1] [error] Invalid channel layout ...".
  std::istringstream lines(log);
  for (std::string line; std::getline(lines, line);) {
    for (const std::string_view level : {"[error] ", "[fatal] "}) {
      const auto at = line.find(level);
      if (at != std::string::npos)
        return "The export failed, and nothing was saved. FFmpeg reported: " +
               line.substr(at + level.size(), 300);
    }
  }
  return {};
}

// Runs one export and judges it by the file it wrote: FFmpeg exits 0 when the
// source stops early (a pulled drive, a cut-short download). -xerror is no
// answer. It refuses a source with one damaged packet, which exports at full
// length today, and misses a cut-short Matroska, AVI or MP3.
//
// Empty when the picture was on the GPU and anything at all went wrong. The
// checks here are about FFmpeg's own decoder, so the export is then made again
// with that.
std::optional<int> tryExport(const detail::CancellationFlag& cancellation,
                             const std::filesystem::path& ffmpeg,
                             const EditOptions& options, ExportSource source,
                             std::string& message,
                             std::atomic<bool>& incomplete,
                             std::atomic<double>& progress) {
  const double speed = std::clamp(options.speed, 0.0625, 16.0);
  double expected = std::max(0.0, options.out_seconds - options.in_seconds) / speed;
  if (options.format == ExportFormat::Gif)
    expected = std::min(expected, kGifMaximumOutputSeconds);
  const bool copy = exportUsesStreamCopy(options);
  const bool gpu = source.gpu && encodesOnGpu(options);
  std::string log;
  const auto logged = [&log](const char* line) {
    return log.find(line) != std::string::npos;
  };
  // A full disk is no fault of the GPU's.
  const auto failedOnGpu = [&](int exit_code) {
    return gpu && !logged("No space left on device") &&
           (exit_code != 0 || logged("[error] ") || logged("[fatal] ") ||
            logged("vt decoder cb: "));
  };
  StallWatch watch(options.output, options.stall_limit);
  int code = 0;
  do {
    if (copy && !source.audio.empty() &&
        std::none_of(source.audio.begin(), source.audio.end(),
                     [](const auto& t) { return matroskaHoldsAudio(t.codec); })) {
      message =
          "None of this file's sound fits in an MKV file, so the export was "
          "not saved. Choose MP4 instead.";
      return 1;
    }
    log.clear();
    code = runProcessCommand(
        cancellation, buildExportProcess(ffmpeg, options, source), &log,
        [&] {
          // "N/A" until the first picture is written.
          constexpr std::string_view kWritten = "\nout_time_us=";
          long long written = 0;
          const auto at = log.rfind(kWritten);
          if (expected > 0.0 && at != std::string::npos &&
              std::sscanf(log.c_str() + at + kWritten.size(), "%lld", &written) == 1)
            progress = std::clamp(written / 1e6 / expected, 0.0, 1.0);
          return watch.stalled(log) || failedOnGpu(0);
        });
  } while (code != 0 && copy && dropRefusedAudio(log, source));
  if (!cancellation.requested() && failedOnGpu(code)) return std::nullopt;
  if (watch.stalled() && !cancellation.requested()) {
    message =
        "The export stopped making progress, so it was ended and nothing was "
        "saved. Try another format: WebM uses different encoders.";
    return 1;
  }
  if (code != 0) {
    message = failureReason(log, options.format);
    return code;
  }
#ifndef _WIN32  // No captured output there yet, so nothing to judge by.
  std::string reopened;
  // Exits 1 for want of an output file; what it prints is the answer.
  runProcessCommand(cancellation,
                    {ffmpeg, {"-hide_banner", "-nostdin", "-i",
                              pathArgument(options.output)}},
                    &reopened);
  if (cancellation.requested()) return 130;
  // From In on, without what a copy has before it.
  const double length =
      printedDuration(reopened) - (copy ? source.copy_lead : 0.0);
  if (gpu && length <= 0.0) return std::nullopt;
  if (length <= 0.0) {
    message =
        "Nothing between In and Out could be read, so the export was not "
        "saved.";
    return 1;
  }
  // A drive that went away, a cut Matroska file and a cut MP4. Other files
  // that were cut leave no such line.
  const bool read_failed = logged("Error during demuxing") ||
                           logged("File ended prematurely") ||
                           logged(": partial file");
  // Containers round their length and their tracks rarely end together, so a
  // small shortfall alone means nothing.
  const double tolerance =
      read_failed ? 0.25 : std::clamp(expected * 0.01, 1.0, 5.0);
  const bool shorter = length < expected - tolerance;
  if (gpu && shorter) return std::nullopt;
  const double out = options.in_seconds + expected * speed;
  const double nearly = out - tolerance * speed;
  detail::SourceLook found;
  const auto until = std::chrono::steady_clock::now() + kLookLimit;
  const auto look = [&](double from, bool keyframes) {
    if (std::chrono::steady_clock::now() > until) return;
    const auto more = detail::lookAtSource(cancellation, ffmpeg, options.input,
                                           from, nearly, keyframes);
    found.unreadable |= shorter && more.unreadable;
    found.reaches |= more.reaches;
    found.empty |= more.empty;
  };
  if (read_failed) {
    found.unreadable = shorter || expected <= 0.0;
  } else if (expected > 0.0) {
    // Zeros where data belongs, left by a download that reserved its full size
    // first. Matroska and transport streams stumble over them, selected or
    // not, and have a gap there.
    if (logged("] 0x00 at pos ") || logged("could not find sync byte"))
      found.empty = detail::lookAtSource(cancellation, ffmpeg, options.input,
                                         options.in_seconds, nearly).gap;
    // An MP4's index leads straight to them: decoding fails there, and a copy
    // takes them along without a word.
    const bool listed = (copy && source.indexed) ||
                        logged("Error submitting packet to decoder");
    if (shorter || listed)
      look(std::max(shorter ? 0.0 : options.in_seconds, nearly - 30.0), false);
    if (listed && !found.empty) look(options.in_seconds, true);
  }
  if (cancellation.requested()) return 130;
  const std::string reached = clockTime(options.in_seconds + length * speed);
  if (found.unreadable) {
    // One of them may go on: a file can hold all its picture before its sound.
    message = "The source's picture or sound could not be read past " + reached +
              ", so the export was not saved. Check that its drive is "
              "connected and that the file is complete, or set Out before " +
              reached + " to export the part that can be read.";
    return 1;
  }
  incomplete = found.empty || (shorter && !found.reaches);
  if (shorter && !found.reaches)
    message = "The picture and sound in the source end at " + reached +
              ", not " + clockTime(out) +
              ", so the export is shorter than asked. The source may be "
              "incomplete.";
  else if (found.empty)
    message =
        "Parts of the source are empty, so the export has gaps or stops "
        "early. The source may be an unfinished download.";
#endif
  if (const std::string lost = tracksACopyLeavesOut(source); copy && !lost.empty())
    message += (message.empty() ? "" : " ") + lost +
               " could not be kept in an MKV file.";
  return 0;
}

int runExport(const detail::CancellationFlag& cancellation,
              const std::filesystem::path& ffmpeg, const EditOptions& options,
              std::string& message, std::atomic<bool>& incomplete,
              std::atomic<double>& progress) {
  ExportSource source;
#ifdef __APPLE__
  const bool encodes = !exportUsesStreamCopy(options);
#else
  const bool encodes = false;  // the usual -t and no GPU there
#endif
  if (exportUsesStreamCopy(options) || encodes || options.in_seconds > 0.001) {
    std::string printed;
    runProcessCommand(cancellation, inspectExportProcess(ffmpeg, options),
                      &printed);
    source = parseExportSource(printed, options.program);
    if (source.dolby_only && !exportUsesStreamCopy(options)) {
      message =
          "This Dolby Vision video (profile 5) has no ordinary picture that "
          "can be exported, so nothing was saved. Choose MKV at 1× without a "
          "crop or a turn: that copies it as it is.";
      return 1;
    }
    // VideoToolbox decodes one picture at a time: on an M3 Max 190 a second at
    // 4K, 360 at 1080p. At speed most of them are dropped, and FFmpeg's decoder
    // on all cores gets through them sooner.
    // But not with HDR, whose pictures have to be converted before any is dropped.
    if (options.speed > 2.0 && !source.gpu_only && !source.hdr) source.gpu = false;
    if (encodes && source.hdr) {
      std::string first;
      runProcessCommand(cancellation, firstPictureProcess(ffmpeg, options), &first);
      // The GPU gets the picture as it is decoded, so not there.
      source.colours_lost =
          first.find(" color_space:") != std::string::npos &&
          first.find(namedColours(source, {" color_space:", " color_primaries:",
                                           " color_trc:"})) == std::string::npos;
      if (source.colours_lost) source.gpu = false;
    }
    if (source.gpu && source.turned && encodesOnGpu(options)) {
      std::string header;
      runProcessCommand(cancellation, storedTurnProcess(ffmpeg, options), &header);
      const auto turn = parseStoredTurn(header);
      if (turn) source.turn = *turn;
      else source.gpu = false;
    }
    if (encodes) source.chapters = "";
    if (encodes && options.format != ExportFormat::Gif &&
        options.out_seconds > options.in_seconds &&
        printed.find("\n  Chapters:") != std::string::npos &&
        chaptersFit(options, source)) {
      std::string listed;
      runProcessCommand(cancellation, chaptersProcess(ffmpeg, options, source),
                        &listed);
      if (listed.starts_with(";FFMETADATA")) {
        source.chapters = std::move(listed);
      } else {
        // The usual -t has to cut them, and that is no good on the GPU.
        source.chapters.reset();
        source.gpu = false;
      }
    }
  }
  const auto attempt = [&] {
    return tryExport(cancellation, ffmpeg, options, source, message, incomplete,
                     progress);
  };
  if (const auto code = attempt()) return *code;
  source.gpu = false;
  progress = -1.0;
  return attempt().value_or(1);
}

}  // namespace

BackgroundJob::~BackgroundJob() {
  cancel();
  wait();
}

bool BackgroundJob::startExport(std::string label, std::filesystem::path ffmpeg,
                                EditOptions options) {
  return startWorker(
      std::move(label),
      [this, ffmpeg = std::move(ffmpeg), options = std::move(options)](
          const detail::CancellationFlag& cancellation) {
        std::string message;
        const int code = runExport(cancellation, ffmpeg, options, message,
                                   incomplete_, progress_);
        std::lock_guard lock(label_mutex_);
        message_ = std::move(message);
        return code;
      });
}

std::string BackgroundJob::message() const {
  std::lock_guard lock(label_mutex_);
  return message_;
}

bool BackgroundJob::start(std::string label, ProcessCommand command) {
  return startWorker(
      std::move(label),
      [command = std::move(command)](
          const detail::CancellationFlag& cancellation) {
        return runProcessCommand(cancellation, command);
      });
}

bool BackgroundJob::startWorker(
    std::string label,
    std::function<int(const detail::CancellationFlag&)> operation) {
  std::lock_guard worker_lock(worker_mutex_);
  if (state_.load(std::memory_order_acquire) == State::Running) return false;
  if (worker_.joinable()) worker_.join();

  // Reset the reusable source before publishing the new job as running.
  // cancel() never takes worker_mutex_, so every request made after this
  // publication remains visible to the worker and cannot be overwritten.
  cancellation_.reset();
  exit_code_ = -1;
  {
    std::lock_guard lock(label_mutex_);
    label_ = std::move(label);
    message_.clear();
  }
  incomplete_ = false;
  progress_ = -1.0;
  state_.store(State::Running, std::memory_order_release);
  try {
    worker_ = std::thread(
        [this, operation = std::move(operation)] {
          int code = 1;
          try {
            const KeepAwake awake;
            code = operation(cancellation_);
          } catch (...) {
            code = 1;
          }
          exit_code_ = code;
          state_.store(State::Finished, std::memory_order_release);
        });
  } catch (...) {
    // Running is claimed before thread creation to serialize callers. Give
    // that claim back if the OS cannot create the worker, otherwise this job
    // object can never be used again.
    exit_code_ = -1;
    state_.store(State::Finished, std::memory_order_release);
    throw;
  }
  return true;
}

std::string BackgroundJob::label() const {
  std::lock_guard lock(label_mutex_);
  return label_;
}

void BackgroundJob::cancel() noexcept { cancellation_.request(); }

void BackgroundJob::wait() {
  std::lock_guard worker_lock(worker_mutex_);
  if (worker_.joinable()) worker_.join();
}

void BackgroundJob::reset() {
  std::lock_guard worker_lock(worker_mutex_);
  if (state_.load(std::memory_order_acquire) == State::Running) return;
  if (worker_.joinable()) worker_.join();
  state_.store(State::Idle, std::memory_order_release);
  exit_code_ = -1;
  std::lock_guard lock(label_mutex_);
  label_.clear();
  message_.clear();
}

static std::filesystem::path executablePath(const char* argv0) {
#ifdef __APPLE__
  uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  std::string buffer(size, '\0');
  if (_NSGetExecutablePath(buffer.data(), &size) == 0)
    return std::filesystem::weakly_canonical(buffer.c_str());
#elif defined(_WIN32)
  std::wstring buffer(32768, L'\0');
  const DWORD size = GetModuleFileNameW(nullptr, buffer.data(), buffer.size());
  if (size) return std::filesystem::path(buffer.substr(0, size));
#else
  std::vector<char> buffer(4096);
  const auto size = readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
  if (size > 0) return std::filesystem::path(std::string(buffer.data(), size));
#endif
  return std::filesystem::absolute(argv0 ? argv0 : "wam");
}

namespace {

// A packaged app puts its runtime under Contents/Resources; a development
// build leaves it in build/runtime, three levels above Contents/MacOS. Both
// are "ours" and both outrank anything installed on the host.
std::vector<std::filesystem::path> packagedToolDirectories(const char* argv0) {
  const auto dir = executablePath(argv0).parent_path();
#ifdef __APPLE__
  return {dir / "../Resources/tools", dir / "../../../runtime",
          dir / "runtime"};
#elif defined(_WIN32)
  return {dir / "tools", dir / "runtime"};
#else
  return {dir / "../lib/wam/tools", dir / "runtime"};
#endif
}

std::vector<std::filesystem::path> packagedModelDirectories(const char* argv0) {
  const auto dir = executablePath(argv0).parent_path();
#ifdef __APPLE__
  return {dir / "../Resources/models", dir / "../../../runtime/models",
          dir / "runtime/models"};
#elif defined(_WIN32)
  return {dir / "models", dir / "runtime/models"};
#else
  return {dir / "../share/wam/models", dir / "runtime/models"};
#endif
}

std::vector<std::filesystem::path> standardToolDirectories() {
#ifdef _WIN32
  return {};
#else
  // Homebrew (Apple silicon), Homebrew (Intel) / manual installs, MacPorts.
  return {"/opt/homebrew/bin", "/usr/local/bin", "/opt/local/bin"};
#endif
}

std::vector<std::filesystem::path> pathDirectories() {
  std::vector<std::filesystem::path> directories;
#ifdef _WIN32
  const char separator = ';';
#else
  const char separator = ':';
#endif
  const char* raw = std::getenv("PATH");
  if (!raw) return directories;
  const std::string paths(raw);
  std::size_t start = 0;
  for (;;) {
    const auto end = paths.find(separator, start);
    const auto part = paths.substr(
        start, end == std::string::npos ? std::string::npos : end - start);
    if (!part.empty()) directories.emplace_back(part);
    if (end == std::string::npos) break;
    start = end + 1;
  }
  return directories;
}

// "whisper-cli.exe" -> "WAM_WHISPER_CLI". A stable, documented name derived
// from the tool itself rather than a separate hand-maintained table.
std::string overrideVariableName(const std::string& file) {
  std::string name = "WAM_";
  for (const char c : file) {
    if (c == '.') break;
    if (std::isalnum(static_cast<unsigned char>(c)))
      name += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    else
      name += '_';
  }
  return name;
}

void appendOverride(std::vector<std::filesystem::path>& candidates,
                    const char* variable) {
  if (!variable) return;
  const char* value = std::getenv(variable);
  if (value && *value) candidates.emplace_back(value);
}

void appendNormalized(std::vector<std::filesystem::path>& candidates,
                      const std::filesystem::path& candidate) {
  std::error_code error;
  auto normalized = std::filesystem::weakly_canonical(candidate, error);
  candidates.push_back(error ? candidate.lexically_normal()
                             : std::move(normalized));
}

}  // namespace

ToolSearch executableSearch(const char* tool, const char* file,
                            const char* argv0) {
  ToolSearch search;
  search.tool = tool ? tool : "";
  search.file = file ? file : "";
  if (search.file.empty()) return search;

  for (const auto& directory : packagedToolDirectories(argv0))
    appendNormalized(search.candidates, directory / search.file);
  const auto variable = overrideVariableName(search.file);
  appendOverride(search.candidates, variable.c_str());
  for (const auto& directory : standardToolDirectories())
    search.candidates.push_back(directory / search.file);
  for (const auto& directory : pathDirectories())
    search.candidates.push_back(directory / search.file);
  return search;
}

ToolSearch captionModelSearch(const char* argv0) {
  ToolSearch search;
  search.tool = "The Whisper caption model";
  search.file = "ggml-base.bin";
  for (const auto& directory : packagedModelDirectories(argv0))
    appendNormalized(search.candidates, directory / search.file);
  // A model is data, not a program: there is no standard install prefix and
  // PATH is meaningless for it.
  appendOverride(search.candidates, "WAM_WHISPER_MODEL");
  // What WAM shipped before. It knows English only, so it comes last.
  for (const auto& directory : packagedModelDirectories(argv0))
    appendNormalized(search.candidates, directory / "ggml-base.en.bin");
  return search;
}

std::filesystem::path resolveTool(const ToolSearch& search,
                                  const ToolProbe& probe) {
  if (!probe) return {};
  for (const auto& candidate : search.candidates) {
    if (probe(candidate)) return candidate;
  }
  return {};
}

bool toolIsExecutable(const std::filesystem::path& path) {
  std::error_code error;
  if (!std::filesystem::is_regular_file(path, error) || error) return false;
#ifdef _WIN32
  return true;
#else
  return access(path.c_str(), X_OK) == 0;
#endif
}

bool toolFileExists(const std::filesystem::path& path) {
  std::error_code error;
  if (!std::filesystem::is_regular_file(path, error) || error) return false;
  const auto size = std::filesystem::file_size(path, error);
  return !error && size > 0;
}

std::string toolSearchFailure(const ToolSearch& search) {
  std::ostringstream message;
  message << (search.tool.empty() ? "The tool" : search.tool)
          << " was not found. WAM looked for \"" << search.file << "\" in:";
  if (search.candidates.empty()) {
    message << " no known location.";
    return message.str();
  }
  for (const auto& candidate : search.candidates)
    message << "\n  " << candidate.string();
  return message.str();
}

std::filesystem::path findBundledTool(const char* executable, const char* argv0) {
  const auto search = executableSearch(executable, executable, argv0);
  auto resolved = resolveTool(search, toolIsExecutable);
  // The bare name preserves this function's non-empty contract.
  // Callers that need to explain a miss run the search themselves.
  return resolved.empty() ? std::filesystem::path(executable ? executable : "")
                          : resolved;
}

std::filesystem::path defaultWhisperModel(const char* argv0) {
  const auto search = captionModelSearch(argv0);
  auto resolved = resolveTool(search, toolFileExists);
  if (!resolved.empty()) return resolved;
  return search.candidates.empty() ? std::filesystem::path()
                                   : search.candidates.front();
}

}  // namespace wam
