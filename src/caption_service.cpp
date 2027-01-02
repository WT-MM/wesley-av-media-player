#include "caption_service.hpp"

#include "caption_languages.hpp"
#include "job_records.hpp"
#include "jobs.hpp"
#include "translation/cue_translation.hpp"
#include "apple_caption_backend.hpp"
#include <cstdio>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <optional>
#include <random>
#include <sstream>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <libproc.h>
#include <mach/mach_time.h>
#endif

namespace wam {
namespace {

using namespace std::chrono_literals;
using namespace detail;
namespace fs = std::filesystem;

struct ProcessResult {
  bool timed_out = false;
  bool launched = false;
  bool cancelled = false;
  int exit_code = -1;
  std::string output;
  std::string launch_error;
  // The last timestamped stdout line, whole.
  std::string last_cue;
};

struct ProcessMonitor {
  Patience patience{0ms};
  CaptionBackendEvents events;
  // Whether CPU time is a sign of work too. Whisper on the CPU can be at it for
  // minutes without a line; on a stuck GPU it may spend the time waiting.
  bool counts_cpu = false;
  std::chrono::nanoseconds cpu{};
  double watermark = -1;
  std::string pending;
  std::string last_cue;
  bool overflow = false;
  void consume(const char* bytes, std::size_t size) {
    for (std::size_t i=0; i<size; ++i) {
      const char c = bytes[i];
      if (c == '\n') {
        if (!overflow) line();
        pending.clear(); overflow = false;
      } else if (pending.size() < 8192) pending += c;
      else overflow = true;
    }
  }
  void line() {
    // whisper-cli stdout contract: a complete timestamped segment per line.
    // Anchor at column zero; stderr never enters this reader.
    int sh, sm, eh, em, consumed = 0; double ss, es;
    if (pending.empty() || pending.front() != '[' ||
        std::sscanf(pending.c_str(), "[%d:%d:%lf --> %d:%d:%lf]%n",
                    &sh,&sm,&ss,&eh,&em,&es,&consumed) != 6 || consumed <= 0 ||
        sh<0 || eh<0 || sm<0 || sm>=60 || em<0 || em>=60 ||
        !std::isfinite(ss) || !std::isfinite(es) || ss<0 || ss>=60 || es<0 || es>=60) return;
    last_cue = pending;
    const double start = sh*3600.0+sm*60+ss, end = eh*3600.0+em*60+es;
    if (end <= start || start < watermark) return;
    auto text = pending.substr(consumed);
    auto first = text.find_first_not_of(" \t\r");
    if (first == std::string::npos) return;
    text = text.substr(first, text.find_last_not_of(" \t\r")-first+1);
    watermark = end; patience.progress();
    if (events.segment) events.segment({start,end,std::move(text),true});
  }
  void finish() { if (!pending.empty() && !overflow) line(); pending.clear(); }
  bool stalled(std::chrono::nanoseconds used) {
    if (counts_cpu && used - cpu >= 1s) { cpu = used; patience.progress(); }
    return patience.over();
  }
};

void appendProcessOutput(std::string &destination, const char *bytes,
                         std::size_t count) {
  constexpr std::size_t kMaxDiagnosticBytes = 64 * 1024;
  destination.append(bytes, count);
  if (destination.size() > kMaxDiagnosticBytes) {
    destination.erase(0, destination.size() - kMaxDiagnosticBytes);
  }
}

std::string trimDiagnostic(std::string text) {
  while (!text.empty() &&
         std::isspace(static_cast<unsigned char>(text.front())))
    text.erase(text.begin());
  while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
    text.pop_back();
  constexpr std::size_t kUsefulTail = 1200;
  if (text.size() > kUsefulTail)
    text = "..." + text.substr(text.size() - kUsefulTail);
  return text;
}

std::string processFailure(const char *tool, const ProcessResult &result) {
  std::ostringstream message;
  if (!result.launched) {
    message << "Could not start " << tool;
    if (!result.launch_error.empty())
      message << ": " << result.launch_error;
    return message.str();
  }
  message << tool << " exited with code " << result.exit_code;
  const auto diagnostic = trimDiagnostic(result.output);
  if (!diagnostic.empty())
    message << ". " << diagnostic;
  return message.str();
}

unsigned effectiveThreadCount(const CaptionOptions &options) {
  if (options.threads != 0)
    return std::clamp(options.threads, 1u, 64u);
  const auto available = std::thread::hardware_concurrency();
  return std::clamp(available == 0 ? 4u : available, 1u, 16u);
}

} // namespace

std::vector<std::string> captionAudioArguments(const fs::path &input,
                                               const fs::path &wav,
                                               const std::string &audio_stream) {
  return {"-hide_banner",
          "-loglevel",
          "error",
          "-nostdin",
          "-y",
          "-i",
          pathArgument(input),
          "-map",
          "0:" + audio_stream,
          "-vn",
          // A WAV has no timestamps: fill a late start and any gap with
          // silence, or every later caption is early by the missing time.
          "-af",
          "aresample=async=1:first_pts=0",
          "-ar",
          "16000",
          "-ac",
          "1",
          "-c:a",
          "pcm_s16le",
          pathArgument(wav)};
}

std::vector<std::string> captionWhisperArguments(const fs::path &model,
                                                 const fs::path &wav,
                                                 const fs::path &output_base,
                                                 const CaptionOptions &options) {
  std::vector<std::string> args{"-m",
                                pathArgument(model),
                                "-f",
                                pathArgument(wav),
                                "-t",
                                std::to_string(effectiveThreadCount(options)),
                                "-osrt",
                                "-of",
                                pathArgument(output_base)};
  if (!options.use_gpu)
    args.emplace_back("-ng");
  if (!options.language.empty()) {
    args.emplace_back("-l");
    args.emplace_back(options.language);
  }
  if (options.translate)
    args.emplace_back("-tr");
  return args;
}

fs::path translatedCaptionPath(const fs::path &captions, const std::string &from,
                               const std::string &to) {
  auto name = captions.stem();
  if (name.extension() == "." + from)
    name.replace_extension();
  name += "." + to + ".srt";
  return captions.parent_path() / name;
}

std::vector<std::string>
captionDetectionArguments(const fs::path &model, const fs::path &wav,
                          const CaptionOptions &options) {
  std::vector<std::string> args{"-m",
                                pathArgument(model),
                                "-f",
                                pathArgument(wav),
                                "-t",
                                std::to_string(effectiveThreadCount(options)),
                                "-l",
                                "auto",
                                "-dl"};
  if (!options.use_gpu)
    args.emplace_back("-ng");
  return args;
}

bool captionLanguageSample(const fs::path &wav, const fs::path &sample) {
  constexpr std::uint64_t kSecond = 16000 * 2;  // 16 kHz mono PCM16
  constexpr std::uint64_t kStretch = 3 * kSecond, kStretches = 10;
  std::ifstream input(wav, std::ios::binary);
  char header[12];
  if (!input.read(header, sizeof header) || std::memcmp(header, "RIFF", 4) != 0)
    return false;
  const auto word = [](const char *bytes) {
    std::uint32_t value = 0;
    for (int i = 3; i >= 0; --i)
      value = value << 8 | static_cast<unsigned char>(bytes[i]);
    return value;
  };
  char chunk[8];
  std::uint64_t length = 0;
  while (input.read(chunk, sizeof chunk)) {
    length = word(chunk + 4);
    if (std::memcmp(chunk, "data", 4) == 0)
      break;
    input.seekg(static_cast<std::streamoff>(length + length % 2), std::ios::cur);
  }
  if (!input || length <= kStretch * kStretches)
    return false;
  const auto start = static_cast<std::uint64_t>(input.tellg());
  std::ofstream output(sample, std::ios::binary | std::ios::trunc);
  const auto number = [&](std::uint32_t value, int bytes) {
    for (; bytes > 0; --bytes, value >>= 8)
      output.put(static_cast<char>(value & 0xff));
  };
  output.write("RIFF", 4);
  number(static_cast<std::uint32_t>(36 + kStretch * kStretches), 4);
  output.write("WAVEfmt ", 8);
  number(16, 4);
  number(1, 2);
  number(1, 2);
  number(16000, 4);
  number(static_cast<std::uint32_t>(kSecond), 4);
  number(2, 2);
  number(16, 2);
  output.write("data", 4);
  number(static_cast<std::uint32_t>(kStretch * kStretches), 4);
  std::vector<char> stretch(kStretch);
  for (std::uint64_t i = 0; i < kStretches; ++i) {
    // The middle of each tenth, on a sample boundary.
    const auto at = (length * (2 * i + 1) / (2 * kStretches) - kStretch / 2) / 2 * 2;
    input.seekg(static_cast<std::streamoff>(start + at));
    if (!input.read(stretch.data(), static_cast<std::streamsize>(stretch.size())))
      return false;
    output.write(stretch.data(), static_cast<std::streamsize>(stretch.size()));
  }
  output.close();
  return bool(output);
}

bool captionModelIsEnglishOnly(const fs::path &model) {
  // ggml's magic, then the vocabulary size: 51864 in the English-only models,
  // one more in every other.
  std::ifstream input(model, std::ios::binary);
  unsigned char header[8];
  if (!input.read(reinterpret_cast<char *>(header), sizeof header))
    return false;
  const auto word = [&](int at) {
    return header[at] | header[at + 1] << 8 | header[at + 2] << 16 |
           static_cast<std::uint32_t>(header[at + 3]) << 24;
  };
  return word(0) == 0x67676d6c && word(4) == 51864;
}

namespace {

#ifdef _WIN32
std::wstring windowsCommandLine(const fs::path &executable,
                                const std::vector<std::string> &arguments) {
  std::wstring line = quoteWindowsArgument(executable.wstring());
  for (const auto &argument : arguments) {
    line.push_back(L' ');
    line += quoteWindowsArgument(widenUtf8(argument, true));
  }
  return line;
}

void drainWindowsPipe(HANDLE pipe, std::string &output, ProcessMonitor* monitor = nullptr) {
  std::array<char, 4096> buffer{};
  for (;;) {
    DWORD available = 0;
    if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr) ||
        available == 0)
      return;
    DWORD read = 0;
    const DWORD wanted =
        std::min<DWORD>(available, static_cast<DWORD>(buffer.size()));
    if (!ReadFile(pipe, buffer.data(), wanted, &read, nullptr) || read == 0)
      return;
    if (monitor) monitor->consume(buffer.data(), read);
    appendProcessOutput(output, buffer.data(), read);
  }
}

std::chrono::nanoseconds cpuTime(HANDLE process) {
  FILETIME created, exited, kernel, user;
  if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return {};
  const auto ticks = [](const FILETIME &time) {
    return static_cast<std::int64_t>(time.dwHighDateTime) << 32 | time.dwLowDateTime;
  };
  return std::chrono::nanoseconds((ticks(kernel) + ticks(user)) * 100);
}

ProcessResult runProcess(const fs::path &executable,
                         const std::vector<std::string> &arguments,
                         const detail::CancellationFlag &cancellation,
                         ProcessMonitor monitor = {}) {
  ProcessResult result;
  if (cancellation.requested()) {
    result.cancelled = true;
    return result;
  }

  SECURITY_ATTRIBUTES security{};
  security.nLength = sizeof(security);
  security.bInheritHandle = TRUE;
  HANDLE output_read = nullptr;
  HANDLE output_write = nullptr;
  if (!CreatePipe(&output_read, &output_write, &security, 0)) {
    result.launch_error = "could not create output pipe";
    return result;
  }
  SetHandleInformation(output_read, HANDLE_FLAG_INHERIT, 0);

  HANDLE diagnostic_read = nullptr, diagnostic_write = nullptr;
  if (!CreatePipe(&diagnostic_read, &diagnostic_write, &security, 0)) {
    CloseHandle(output_read); CloseHandle(output_write); return result;
  }
  SetHandleInformation(diagnostic_read, HANDLE_FLAG_INHERIT, 0);
  struct DiagnosticGuard { HANDLE handle; ~DiagnosticGuard() { CloseHandle(handle); } } diagnostics{diagnostic_read};
  HANDLE null_input =
      CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                  &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdOutput = output_write;
  startup.hStdError = diagnostic_write;
  startup.hStdInput = null_input;
  PROCESS_INFORMATION process{};
  auto command = windowsCommandLine(executable, arguments);
  std::vector<wchar_t> mutable_command(command.begin(), command.end());
  mutable_command.push_back(L'\0');

  const DWORD flags = CREATE_NO_WINDOW | CREATE_SUSPENDED;
  const BOOL created = CreateProcessW(
      executable.wstring().c_str(), mutable_command.data(), nullptr, nullptr,
      TRUE, flags, nullptr, nullptr, &startup, &process);
  CloseHandle(output_write);
  CloseHandle(diagnostic_write);
  if (null_input != INVALID_HANDLE_VALUE)
    CloseHandle(null_input);
  if (!created) {
    result.launch_error = "Windows error " + std::to_string(GetLastError());
    CloseHandle(output_read);
    return result;
  }
  result.launched = true;

  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  bool process_in_job = false;
  if (job) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits,
                                sizeof(limits)) &&
        AssignProcessToJobObject(job, process.hProcess)) {
      process_in_job = true;
    }
  }
  ResumeThread(process.hThread);
  CloseHandle(process.hThread);

  bool termination_sent = false;
  for (;;) {
    drainWindowsPipe(output_read, result.output, &monitor);
    drainWindowsPipe(diagnostic_read, result.output);
    const DWORD wait = WaitForSingleObject(process.hProcess, 25);
    if (wait == WAIT_OBJECT_0)
      break;
    if (wait == WAIT_FAILED) {
      TerminateProcess(process.hProcess, GetLastError());
      WaitForSingleObject(process.hProcess, INFINITE);
      break;
    }
    const bool stalled = monitor.stalled(cpuTime(process.hProcess));
    if ((cancellation.requested() || stalled) && !termination_sent) {
      result.cancelled = cancellation.requested();
      result.timed_out = stalled && !result.cancelled;
      termination_sent = true;
      if (process_in_job)
        TerminateJobObject(job, ERROR_CANCELLED);
      else
        TerminateProcess(process.hProcess, ERROR_CANCELLED);
    }
  }
  drainWindowsPipe(output_read, result.output, &monitor);
    drainWindowsPipe(diagnostic_read, result.output);
  monitor.finish();
  result.last_cue = std::move(monitor.last_cue);
  DWORD exit_code = static_cast<DWORD>(-1);
  GetExitCodeProcess(process.hProcess, &exit_code);
  result.exit_code = static_cast<int>(exit_code);
  CloseHandle(process.hProcess);
  CloseHandle(output_read);
  if (job)
    CloseHandle(job);
  return result;
}

#else

constexpr auto kCaptionGracefulShutdownTimeout = 500ms;

void drainPosixPipe(int pipe, std::string &output, ProcessMonitor* monitor = nullptr) {
  std::array<char, 4096> buffer{};
  for (unsigned chunk=0;chunk<64;++chunk) {
    const ssize_t count = read(pipe, buffer.data(), buffer.size());
    if (count > 0) {
      if (monitor) monitor->consume(buffer.data(), static_cast<std::size_t>(count));
      appendProcessOutput(output, buffer.data(),
                          static_cast<std::size_t>(count));
      continue;
    }
    if (count < 0 && errno == EINTR)
      continue;
    return;
  }
}

std::chrono::nanoseconds cpuTime(pid_t pid) {
#ifdef __APPLE__
  rusage_info_v0 usage{};
  mach_timebase_info_data_t tick{};
  if (proc_pid_rusage(pid, RUSAGE_INFO_V0, reinterpret_cast<rusage_info_t *>(&usage)) != 0 ||
      mach_timebase_info(&tick) != KERN_SUCCESS)
    return {};
  return std::chrono::nanoseconds((usage.ri_user_time + usage.ri_system_time) * tick.numer / tick.denom);
#else
  clockid_t clock;
  timespec used{};
  if (clock_getcpuclockid(pid, &clock) != 0 || clock_gettime(clock, &used) != 0) return {};
  return std::chrono::seconds(used.tv_sec) + std::chrono::nanoseconds(used.tv_nsec);
#endif
}

ProcessResult runProcess(const fs::path &executable,
                         const std::vector<std::string> &arguments,
                         const detail::CancellationFlag &cancellation,
                         ProcessMonitor monitor = {}) {
  ProcessResult result;
  if (cancellation.requested()) {
    result.cancelled = true;
    return result;
  }

  int output_pipe[2];
  if (pipe(output_pipe) != 0) {
    result.launch_error = std::strerror(errno);
    return result;
  }
  const int existing_flags = fcntl(output_pipe[0], F_GETFL, 0);
  if (existing_flags < 0 ||
      fcntl(output_pipe[0], F_SETFL, existing_flags | O_NONBLOCK) != 0) {
    result.launch_error =
        std::string("could not make the caption output pipe nonblocking: ") +
        std::strerror(errno);
    close(output_pipe[0]);
    close(output_pipe[1]);
    return result;
  }

  int diagnostic_pipe[2];
  if (pipe(diagnostic_pipe) != 0) {
    close(output_pipe[0]); close(output_pipe[1]);
    result.launch_error = std::strerror(errno); return result;
  }
  if (fcntl(diagnostic_pipe[0], F_SETFL, O_NONBLOCK) < 0) {
    result.launch_error = std::strerror(errno);
    close(output_pipe[0]); close(output_pipe[1]);
    close(diagnostic_pipe[0]); close(diagnostic_pipe[1]);
    return result;
  }
  struct DiagnosticGuard {
    int read, write;
    ~DiagnosticGuard() { close(read); if (write >= 0) close(write); }
  } diagnostics{diagnostic_pipe[0], diagnostic_pipe[1]};
  std::vector<std::string> storage;
  storage.reserve(arguments.size() + 1);
  storage.push_back(executable.string());
  storage.insert(storage.end(), arguments.begin(), arguments.end());
  std::vector<char *> argv;
  argv.reserve(storage.size() + 1);
  for (auto &item : storage)
    argv.push_back(item.data());
  argv.push_back(nullptr);

  const pid_t pid = fork();
  if (pid < 0) {
    result.launch_error = std::strerror(errno);
    close(output_pipe[0]);
    close(output_pipe[1]);
    return result;
  }
  if (pid == 0) {
    if (setpgid(0, 0) != 0)
      _exit(125);
    dup2(output_pipe[1], STDOUT_FILENO);
    dup2(diagnostic_pipe[1], STDERR_FILENO);
    close(diagnostic_pipe[0]); close(diagnostic_pipe[1]);
    close(output_pipe[0]);
    close(output_pipe[1]);
    execv(executable.c_str(), argv.data());
    const int failure = errno;
    const char prefix[] = "Could not execute caption tool: ";
    write(STDERR_FILENO, prefix, sizeof(prefix) - 1);
    const char *detail = std::strerror(failure);
    write(STDERR_FILENO, detail, std::strlen(detail));
    write(STDERR_FILENO, "\n", 1);
    _exit(127);
  }

  result.launched = true;
  close(diagnostic_pipe[1]); diagnostics.write = -1;
  close(output_pipe[1]);
  const auto supervised = superviseChildGroup(
      pid, cancellation, kCaptionGracefulShutdownTimeout, [&] {
        drainPosixPipe(output_pipe[0], result.output, &monitor);
        drainPosixPipe(diagnostic_pipe[0], result.output);
        return monitor.stalled(cpuTime(pid));
      });
  drainPosixPipe(output_pipe[0], result.output, &monitor);
  drainPosixPipe(diagnostic_pipe[0], result.output);
  monitor.finish();
  result.last_cue = std::move(monitor.last_cue);
  close(output_pipe[0]);
  struct CaptionExit {
    ProcessResult& result;
    const detail::CancellationFlag& cancellation;
    void operator()(const ChildExited& exited) const {
      result.exit_code = normalizedExitCode(exited.status);
    }
    void operator()(const ChildTerminated& terminated) const {
      switch (terminated.reason) {
        case ChildTerminated::Reason::Cancelled: result.cancelled = true; break;
        case ChildTerminated::Reason::Stopped: result.timed_out = true; break;
      }
      result.exit_code =
          terminated.status ? normalizedExitCode(*terminated.status) : 130;
    }
    void operator()(const ChildUnisolated& unisolated) const {
      result.cancelled = cancellation.requested();
      if (unisolated.status) {
        result.exit_code = result.cancelled
                               ? 130
                               : normalizedExitCode(*unisolated.status);
        return;
      }
      result.launched = false;
      result.exit_code = result.cancelled ? 130 : unisolated.error;
      result.launch_error =
          std::string("could not establish an isolated process group: ") +
          std::strerror(unisolated.error);
    }
    void operator()(const ChildLost& lost) const {
      result.exit_code = lost.killedStatus
                             ? normalizedExitCode(*lost.killedStatus)
                             : lost.error;
    }
  };
  std::visit(CaptionExit{result, cancellation}, supervised);
  return result;
}

#endif

// whisper-cli exits zero even when writing its SRT failed (a full disk), so
// the file is only trusted once it ends with the last cue whisper printed:
// "[HH:MM:SS.mmm --> HH:MM:SS.mmm]  text" on stdout, the same times with
// commas, then the text, in the SRT.
bool srtEndsWithCue(const fs::path &srt, const std::string &cue) {
  const auto close = cue.find(']');
  std::string times = cue.substr(1, close - 1);
  std::replace(times.begin(), times.end(), '.', ',');
  std::string text = cue.substr(close + 1);
  while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
    text.pop_back();
  text.erase(0, text.find_first_not_of(" \t"));
  std::ifstream stream(srt, std::ios::binary);
  std::string contents{std::istreambuf_iterator<char>(stream), {}};
  std::erase(contents, '\r');
  auto found = contents.rfind(times + '\n');
  if (found == std::string::npos || contents.back() != '\n') return false;
  found = contents.find_first_not_of(" \t", found + times.size() + 1);
  return found != std::string::npos &&
         contents.compare(found, text.size(), text) == 0;
}

constexpr char kWhisperStuck[] = "Whisper stopped working. Please try again.";

// Whisper Metal can hang on some Macs: a run that makes no progress in time is
// stopped and made again on the CPU. There it has to use the CPU.
ProcessResult runWhisper(const fs::path &executable, const CaptionOptions &options,
                         const detail::CancellationFlag &cancellation,
                         const CaptionBackendEvents &events,
                         const std::function<std::vector<std::string>(const CaptionOptions &)> &arguments,
                         const std::function<void()> &again = {}) {
  if (options.use_gpu) {
    auto result = runProcess(executable, arguments(options), cancellation,
        {std::chrono::milliseconds(std::max(100u, options.gpu_watchdog_ms)), events});
    if (!result.timed_out || cancellation.requested()) return result;
    if (again) again();
  }
  auto cpu = options;
  cpu.use_gpu = false;
  return runProcess(executable, arguments(cpu), cancellation, {kCaptionPatience, events, true});
}

class WhisperCaptionBackend final : public CaptionBackend {
public:
  WhisperCaptionBackend(CaptionTools tools, CaptionOptions options)
      : tools_(std::move(tools)), options_(std::move(options)) {}
  ~WhisperCaptionBackend() override { cancel(); finish(); }
  CaptionCapabilities capabilities(const std::string&) override { return {true,true,false,-1}; }
  std::future<CaptionBackendResult> prepare(bool, CaptionBackendEvents) override {
    cancellation_.reset();
    return std::async(std::launch::deferred, [] { return CaptionBackendResult{true,{}}; });
  }
  std::future<CaptionBackendResult> start(const fs::path& wav, const fs::path& staging,
                                        CaptionBackendEvents events) override {
    finish();
    std::packaged_task<CaptionBackendResult()> task([this,wav,staging,events] {
      fs::path base = staging; base.replace_extension();
      auto result = runWhisper(tools_.whisper, options_, cancellation_, events,
        [&](const CaptionOptions& options) { return captionWhisperArguments(tools_.model,wav,base,options); },
        [&] {
          if (events.progress) events.progress(0,"Whisper Metal stopped making progress; retrying on CPU…");
          std::ofstream(staging,std::ios::trunc).close();
        });
      const bool exited = result.launched && result.exit_code == 0 && !result.cancelled;
      if (exited && !result.last_cue.empty() && !srtEndsWithCue(staging,result.last_cue))
        return CaptionBackendResult{false,kCaptionsCutOff};
      return CaptionBackendResult{exited,result.timed_out ? kWhisperStuck : processFailure("whisper.cpp",result)};
    });
    auto future = task.get_future();
    worker_ = std::thread(std::move(task));
    return future;
  }
  void cancel() noexcept override { cancellation_.request(); }
  void finish() override { if (worker_.joinable()) worker_.join(); }
private:
  CaptionTools tools_; CaptionOptions options_; detail::CancellationFlag cancellation_;
  std::thread worker_;
};

struct ResolvedTool {
  fs::path path;
  // Set only when `path` is empty: what was looked for and where.
  std::string failure;
};

// A caller-supplied path (a test fixture, or a future explicit setting) is
// honoured verbatim. A bare tool name goes through the shared ordered search
// in jobs.cpp, because PATH alone cannot see a Homebrew/MacPorts install from
// a GUI launch.
ResolvedTool resolveCaptionTool(const char *label, const fs::path &requested) {
  if (requested.empty())
    return {{}, std::string(label) + " was not configured."};
  if (requested.has_parent_path() || requested.is_absolute()) {
    if (toolIsExecutable(requested)) {
      std::error_code error;
      auto canonical = fs::weakly_canonical(requested, error);
      return {error ? requested : canonical, {}};
    }
    return {{}, std::string(label) + " was not found or is not executable: " +
                    requested.string()};
  }

  const auto name = requested.string();
  const auto search = executableSearch(label, name.c_str(), nullptr);
  auto resolved = resolveTool(search, toolIsExecutable);
  if (resolved.empty())
    return {{}, toolSearchFailure(search)};
  return {std::move(resolved), {}};
}

std::optional<std::string> validateNonEmptyFile(const fs::path &file,
                                                const char *label) {
  std::error_code error;
  if (!fs::exists(file, error))
    return std::string(label) + " was not found: " + file.string();
  if (!fs::is_regular_file(file, error))
    return std::string(label) + " is not a file: " + file.string();
#ifdef __APPLE__
  struct stat information{};
  if (::stat(file.c_str(), &information) == 0 &&
      (information.st_flags & SF_DATALESS) != 0) {
    return std::string(label) +
           " is stored in the cloud but is not downloaded. Download it in "
           "Finder, then try captioning again: " +
           file.string();
  }
#endif
  const auto size = fs::file_size(file, error);
  if (error || size == 0)
    return std::string(label) + " is empty or unreadable: " + file.string();
  return std::nullopt;
}

fs::path absolutePath(const fs::path &path) {
  std::error_code error;
  const auto absolute = fs::absolute(path, error);
  return error ? path : absolute.lexically_normal();
}

std::string lowerExtension(fs::path path) {
  std::string extension = path.extension().string();
  std::transform(
      extension.begin(), extension.end(), extension.begin(),
      [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return extension;
}

bool pathsReferToSameFile(const fs::path &first, const fs::path &second) {
  std::error_code error;
  if (fs::exists(first, error) && fs::exists(second, error)) {
    const bool equivalent = fs::equivalent(first, second, error);
    if (!error && equivalent)
      return true;
  }
  return absolutePath(first) == absolutePath(second);
}

std::uint64_t processIdentifier() {
#ifdef _WIN32
  return GetCurrentProcessId();
#else
  return static_cast<std::uint64_t>(getpid());
#endif
}

bool reserveFileExclusively(const fs::path &path, [[maybe_unused]] int mode) {
#ifdef _WIN32
  const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                                  CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE)
    return false;
  CloseHandle(file);
  return true;
#else
  const int file = open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY, mode);
  if (file < 0)
    return false;
  close(file);
  return true;
#endif
}

std::optional<fs::path> reserveUniqueFile(const fs::path &directory,
                                          const char *suffix, int mode) {
  static std::atomic<std::uint64_t> sequence{0};
  std::random_device random;
  for (int attempt = 0; attempt < 100; ++attempt) {
    const auto count = sequence.fetch_add(1, std::memory_order_relaxed);
    const auto stamp = static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const auto entropy =
        (static_cast<std::uint64_t>(random()) << 32) ^ random();
    std::ostringstream name;
    name << ".wam-caption-" << processIdentifier() << '-' << std::hex
         << (stamp ^ entropy ^ count) << suffix;
    const fs::path candidate = directory / name.str();
    if (reserveFileExclusively(candidate, mode))
      return candidate;
  }
  return std::nullopt;
}

class RemoveFileOnExit {
public:
  explicit RemoveFileOnExit(fs::path path)
      : path_(std::move(path)), record_(path_) {}
  ~RemoveFileOnExit() {
    std::error_code ignored;
    if (!path_.empty())
      fs::remove(path_, ignored);
  }
  RemoveFileOnExit(const RemoveFileOnExit &) = delete;
  RemoveFileOnExit &operator=(const RemoveFileOnExit &) = delete;

private:
  fs::path path_;
  JobRecord record_;
};

bool fileHasVisibleContent(const fs::path &file) {
  std::error_code error;
  if (!fs::is_regular_file(file, error) || fs::file_size(file, error) == 0 ||
      error)
    return false;
  std::ifstream stream(file, std::ios::binary);
  std::array<char, 4096> buffer{};
  while (stream) {
    stream.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    const auto count = stream.gcount();
    for (std::streamsize i = 0; i < count; ++i) {
      if (!std::isspace(static_cast<unsigned char>(buffer[i])))
        return true;
    }
  }
  return false;
}

// The language Whisper hears in `wav`: empty when it cannot tell, and nothing
// when it got stuck.
std::optional<std::string> detectLanguage(const CaptionTools &tools, const CaptionOptions &options,
                           const fs::path &wav, const fs::path &temp_directory,
                           const detail::CancellationFlag &cancellation) {
  const auto reserved = reserveUniqueFile(temp_directory, ".wav", 0600);
  std::optional<RemoveFileOnExit> remove_sample;
  if (reserved) remove_sample.emplace(*reserved);
  const fs::path heard = reserved && captionLanguageSample(wav, *reserved) ? *reserved : wav;
  const auto result = runWhisper(tools.whisper, options, cancellation, {},
      [&](const CaptionOptions &chosen) { return captionDetectionArguments(tools.model, heard, chosen); });
  // whisper_full_with_state: auto-detected language: es (p = 0.979945)
  constexpr std::string_view kSaid = "auto-detected language: ";
  const auto at = result.output.find(kSaid);
  if (result.timed_out) return std::nullopt;
  if (at == std::string::npos) return "";
  const auto code = result.output.substr(at + kSaid.size());
  return code.substr(0, code.find_first_not_of("abcdefghijklmnopqrstuvwxyz"));
}

} // namespace

CaptionTools findCaptionTools(const char *argv0) {
  CaptionTools tools;
#ifdef _WIN32
  tools.ffmpeg = findBundledTool("ffmpeg.exe", argv0);
  tools.whisper = findBundledTool("whisper-cli.exe", argv0);
#else
  tools.ffmpeg = findBundledTool("ffmpeg", argv0);
  tools.whisper = findBundledTool("whisper-cli", argv0);
#endif
  tools.model = defaultWhisperModel(argv0);
  return tools;
}

std::string readSubtitleStream(const fs::path &input, int index,
                               const detail::CancellationFlag &cancellation) {
  const auto ffmpeg = resolveCaptionTool("FFmpeg", findCaptionTools(nullptr).ffmpeg);
  if (ffmpeg.path.empty()) throw std::runtime_error(ffmpeg.failure);
  const auto srt = reserveUniqueFile(fs::temp_directory_path(), ".srt", 0600);
  if (!srt) throw std::runtime_error("The system temporary folder is unavailable.");
  const RemoveFileOnExit remove(*srt);
  const auto read = runProcess(ffmpeg.path,
      {"-hide_banner", "-loglevel", "error", "-nostdin", "-y", "-i", pathArgument(input), "-map",
       "0:s:" + std::to_string(index), "-c:s", "subrip", "-f", "srt", pathArgument(*srt)}, cancellation);
  if (read.cancelled) return {};
  if (!read.launched || read.exit_code != 0)
    throw std::runtime_error("These subtitles could not be read as text.");
  std::ifstream stream(*srt, std::ios::binary);
  return {std::istreambuf_iterator<char>(stream), {}};
}

CaptionService::CaptionService() = default;

CaptionService::~CaptionService() {
  cancel();
  wait();
  apple_.reset();
}

bool CaptionService::start(CaptionRequest request) {
  std::lock_guard worker_lock(worker_mutex_);
  {
    std::lock_guard status_lock(status_mutex_);
    if (status_.running())
      return false;
  }
  if (worker_.joinable())
    worker_.join();
  cancellation_.reset();
  {
    std::lock_guard status_lock(status_mutex_);
    status_ = {};
    status_.stage = CaptionStage::Validating;
    status_.progress = 0.02f;
    status_.message = "Checking media, model, and local caption tools…";
    status_.output_srt = request.output_srt;
  }
  try {
    worker_ = std::thread([this, request = std::move(request)]() mutable {
      run(std::move(request), cancellation_);
      // A failed extraction/commit may never have reached Apple's idle arm.
      // Retire that prepared session here, still off the UI thread.
      if (!status().succeeded()) apple_.reset();
      // Publish the end only after run's staging/audio guards and backend
      // workers have finished. UI polling can then join without accidentally
      // waiting for disk or Speech cleanup.
      retire();
    });
  } catch (const std::exception &exception) {
    fail(std::string("Could not start caption worker: ") + exception.what());
    retire();
    return false;
  }
  return true;
}

void CaptionService::cancel() noexcept {
  // Cancellation must remain available even while another caller is joining
  // the worker. The atomic request is the functional operation; the status
  // message is best-effort and must never make this noexcept method throw.
  cancellation_.request();
  try {
    { std::lock_guard download_lock(download_mutex_); }
    download_changed_.notify_all();
    std::lock_guard status_lock(status_mutex_);
    if (!status_.running())
      return;
    status_.message = "Cancelling caption generation…";
  } catch (...) {
    // The cancellation flag is already published. A diagnostic status update
    // is optional and must not violate this method's no-throw contract.
  }
}

void CaptionService::respondToDownload(bool consent) noexcept {
  try {
    std::lock_guard download_lock(download_mutex_);
    download_reply_ = consent ? DownloadReply::Consent : DownloadReply::Refuse;
  } catch (...) {
    return;
  }
  download_changed_.notify_all();
}

void CaptionService::wait() {
  std::lock_guard worker_lock(worker_mutex_);
  if (worker_.joinable())
    worker_.join();
}

CaptionStatus CaptionService::status() const {
  std::lock_guard lock(status_mutex_);
  return status_;
}

std::optional<CaptionStatus> CaptionService::tryStatus() const {
  std::unique_lock lock(status_mutex_, std::try_to_lock);
  if (!lock.owns_lock()) return std::nullopt;
  return status_;
}

bool CaptionService::running() const { return status().running(); }
bool CaptionService::finished() const { return status().finished(); }
bool CaptionService::succeeded() const { return status().succeeded(); }

void CaptionService::update(CaptionStage stage, float progress,
                            std::string message) {
  std::lock_guard lock(status_mutex_);
  status_.stage = stage;
  status_.progress = std::clamp(progress, 0.0f, 1.0f);
  status_.message = std::move(message);
}

void CaptionService::warn(const std::string &warning) {
  std::lock_guard lock(status_mutex_);
  status_.warning += (status_.warning.empty() ? "" : " ") + warning;
}

std::optional<bool> CaptionService::ask(CaptionStage question, std::string message,
                                        const detail::CancellationFlag &cancellation) {
  {
    std::lock_guard download_lock(download_mutex_);
    download_reply_ = DownloadReply::Pending;
  }
  update(question, 0.05f, std::move(message));
  awake_.reset();  // An unanswered question is not work.
  std::unique_lock download_lock(download_mutex_);
  download_changed_.wait(download_lock, [&] {
    return download_reply_ != DownloadReply::Pending || cancellation.requested();
  });
  awake_.emplace();
  if (download_reply_ == DownloadReply::Pending) return std::nullopt;
  return download_reply_ == DownloadReply::Consent;
}

std::string CaptionService::prepareTranslator(const CaptionRequest &request, const std::string &from,
                                              const detail::CancellationFlag &cancellation) {
  const auto source = captionLanguageName(from), target = captionLanguageName(request.translate_to);
  // Speech can always go into English, through Whisper; text cannot.
  // Nor does Apple turn one script into another.
  const auto never = from == baseLanguage(request.translate_to)
                         ? "Apple Translation does not turn " + source + " into " + target + "."
                         : source + " cannot be translated into " + target +
                               (request.subtitles || baseLanguage(request.translate_to) == "en" ? "." : ", only into English.");
  if (!request.translator || !appleTranslates(from)) return never;
  auto readiness = request.translator->readiness(from, request.translate_to, cancellation);
  if (readiness == Translator::Readiness::NeedsDownload && !cancellation.requested()) {
    // Whisper can translate into English instead, so that is asked only once.
    const bool optional = !request.subtitles && baseLanguage(request.translate_to) == "en";
    if (!optional || !pack_asked_) {
      {
        std::lock_guard lock(status_mutex_);
        status_.pack_from = from;
        status_.pack_to = request.translate_to;
      }
      if (ask(CaptionStage::AwaitingLanguagePack,
              "Translating " + source + " into " + target + " needs a one-time download from Apple.",
              cancellation)) {
        pack_asked_ |= optional;
        readiness = request.translator->readiness(from, request.translate_to, cancellation);
      }
    }
  }
  switch (readiness) {
    case Translator::Readiness::Ready: return {};
    case Translator::Readiness::NeedsDownload:
      return "Translating " + source + " into " + target + " needs both languages on this Mac. Add them in "
             "System Settings > General > Language & Region > Translation Languages.";
    case Translator::Readiness::NoAnswer:
      return "Apple Translation is not answering. Please try again in a moment.";
    case Translator::Readiness::Unsupported: break;
  }
  return never;
}

namespace {
// Now and then Apple Translation does not answer, and does when it is asked
// again. Asked in vain twice, it is given up.
class PatientTranslator final : public Translator {
public:
  explicit PatientTranslator(Translator &translator) : translator_(translator) {}
  Readiness readiness(const std::string &from, const std::string &to,
                      const detail::CancellationFlag &cancellation) override {
    return translator_.readiness(from, to, cancellation);
  }
  std::string identify(const std::string &text) override { return translator_.identify(text); }
  Result translate(const std::vector<std::string> &texts, const std::string &from, const std::string &to,
                   const detail::CancellationFlag &cancellation) override {
    for (int attempt = 0; attempt < 2 && !cancellation.requested(); ++attempt) {
      detail::CancellationFlag stop;
      auto answer = std::async(std::launch::async, [&] { return translator_.translate(texts, from, to, stop); });
      Patience patience(kCaptionPatience);
      while (answer.wait_for(20ms) == std::future_status::timeout)
        if (cancellation.requested() || patience.over()) stop.request();
      if (auto made = answer.get(); !stop.requested()) return made;
    }
    return {{}, "Apple Translation stopped answering. Please try again in a moment."};
  }

private:
  Translator &translator_;
};
} // namespace

std::string CaptionService::translateText(const CaptionRequest &request, const std::string &from,
                                          std::vector<media::subtitles::Cue> &cues,
                                          const detail::CancellationFlag &cancellation) {
  const auto message = "Translating into " + captionLanguageName(request.translate_to) + "…";
  update(CaptionStage::Translating, 0.93f, message);
  PatientTranslator translator(*request.translator);
  const auto [error, left] = translateCues(cues, from, request.translate_to, translator, cancellation,
                                           request.playhead, [&](const std::vector<media::subtitles::Cue> &translated, double done) {
    update(CaptionStage::Translating, 0.93f + 0.06f * static_cast<float>(done),
           message + " (" + std::to_string(static_cast<int>(done * 100)) + "%)");
    if (request.translated) request.translated(translated, {from, request.translate_to, false, {}});
  });
  if (error.empty() && left > 0 && !cancellation.requested())
    warn(std::to_string(left) + (left == 1 ? " line could not be translated and is" : " lines could not be translated and are") +
         " still in " + captionLanguageName(from) + ".");
  return error;
}

void CaptionService::translateSubtitles(const CaptionRequest &request,
                                        const detail::CancellationFlag &cancellation) {
  update(CaptionStage::Validating, 0.02f, "Reading the subtitles…");
  auto cues = request.subtitles(cancellation);
  if (cancellation.requested()) return cancelled();
  std::string from = request.options.language;
  if ((from.empty() || from == "auto") && request.translator) {
    // A few thousand characters from the middle are plenty.
    std::string text;
    for (std::size_t i = cues.size() / 4; i < cues.size() && text.size() < 4000; ++i)
      text += cues[i].text + "\n";
    from = request.translator->identify(text);
  }
  if (from.empty() || from == "auto")
    return fail("The language of these subtitles could not be recognised.");
  {
    std::lock_guard lock(status_mutex_);
    status_.language = from;
  }
  if (from == request.translate_to)
    return fail("These subtitles are already in " + captionLanguageName(from) + ".");
  if (const auto problem = prepareTranslator(request, from, cancellation); !problem.empty())
    return cancellation.requested() ? cancelled() : fail(problem);
  const auto problem = translateText(request, from, cues, cancellation);
  if (cancellation.requested()) return cancelled();
  if (!problem.empty()) return fail("The subtitles could not be translated: " + problem);
  if (request.translated) request.translated(std::move(cues), {from, request.translate_to, true, {}});
  complete({});
}

void CaptionService::complete(const fs::path &output) {
  std::lock_guard lock(status_mutex_);
  status_.stage = CaptionStage::Completed;
  status_.progress = 1.0f;
  status_.message = status_.engine == CaptionEngine::Apple ? "Apple Speech captions are ready." : "Whisper captions are ready.";
  status_.error.clear();
  status_.output_srt = output;
}

void CaptionService::fail(std::string error) {
  std::lock_guard lock(status_mutex_);
  status_.stage = CaptionStage::Failed;
  status_.message = "Caption generation failed.";
  status_.error = std::move(error);
}

void CaptionService::cancelled() {
  std::lock_guard lock(status_mutex_);
  status_.stage = CaptionStage::Cancelled;
  status_.message = "Caption generation was cancelled.";
  status_.error.clear();
}

void CaptionService::retire() {
  std::lock_guard lock(status_mutex_);
  // Every run path ends in a terminal stage; anything else is a failure.
  if (!captionStageIsTerminal(status_.stage)) {
    status_.stage = CaptionStage::Failed;
    status_.message = "Caption generation failed.";
  }
  status_.retired = true;
}

void CaptionService::run(
    CaptionRequest request,
    const detail::CancellationFlag &cancellation) noexcept {
  try {
    auto stopIfRequested = [&]() {
      if (!cancellation.requested())
        return false;
      cancelled();
      return true;
    };

    awake_.emplace();
    const struct LetSleep {
      std::optional<KeepAwake> &awake;
      ~LetSleep() { awake.reset(); }
    } let_sleep{awake_};
    if (request.subtitles) {
      translateSubtitles(request, cancellation);
      return;
    }
    if (request.input.empty()) {
      fail("Choose an input media file first.");
      return;
    }
    request.input = absolutePath(request.input);
    if (const auto error = validateNonEmptyFile(request.input, "Input media")) {
      fail(*error);
      return;
    }
    if (stopIfRequested())
      return;

    if (request.output_srt.empty()) {
      fail("Choose where to save the captions.");
      return;
    }
    // Only the file that was asked about may be replaced.
    const bool chosen_name = lowerExtension(request.output_srt) == ".srt";
    if (!chosen_name)
      request.output_srt += ".srt";
    request.output_srt = absolutePath(request.output_srt);
    const auto replaces =
        chosen_name ? lastWritten(request.output_srt) : std::nullopt;
    {
      std::lock_guard lock(status_mutex_);
      status_.output_srt = request.output_srt;
    }
    const fs::path output_directory = request.output_srt.parent_path();
    std::error_code path_error;
    if (!fs::is_directory(output_directory, path_error)) {
      fail("Caption output folder does not exist: " +
           output_directory.string());
      return;
    }
    if (fs::is_directory(request.output_srt, path_error)) {
      fail("Caption output path is a folder: " + request.output_srt.string());
      return;
    }
    if (!request.options.overwrite &&
        fs::exists(request.output_srt, path_error)) {
      fail("Caption output already exists: " + request.output_srt.string());
      return;
    }
    if (pathsReferToSameFile(request.input, request.output_srt)) {
      fail("Caption output cannot overwrite the input media file.");
      return;
    }

    const auto ffmpeg = resolveCaptionTool("FFmpeg", request.tools.ffmpeg);
    if (ffmpeg.path.empty()) {
      fail(ffmpeg.failure);
      return;
    }
    // For Apple Speech, which like a download can stop answering. Whisper's own
    // process is watched where it runs.
    Patience patience(0ms);
    float reached = -1;
    CaptionBackendEvents events;
    events.progress = [this, &patience, &reached](float p, const std::string& message) {
      if (std::exchange(reached, p) != p) patience.progress();
      if (message.empty()) return;
      std::lock_guard lock(status_mutex_);
      if (message == "Apple Speech prepared") ++status_.engine_preparations;
      const bool preparing = status_.stage == CaptionStage::PreparingEngine;
      status_.progress = preparing ? 0.08f : 0.35f+0.55f*std::clamp(p,0.0f,1.0f);
      status_.message = message;
      if (message.find("Downloading") != std::string::npos)
        status_.message += " (" + std::to_string(int(std::clamp(p,0.0f,1.0f)*100)) + "%)";
    };
    events.segment = [this, &patience, deliver=request.live_segments, &language=request.options.language](CaptionSegment segment) {
      patience.progress();
      // Bound a pathological single utterance too; preserve UTF-8 boundaries.
      if (segment.text.size() > 4096) {
        std::size_t end = 4096;
        while (end && (static_cast<unsigned char>(segment.text[end]) & 0xc0) == 0x80) --end;
        segment.text.resize(end);
      }
      std::vector<CaptionSegment> snapshot;
      { std::lock_guard lock(status_mutex_);
      if (audio_seconds_ > 0) {
        const auto done = std::clamp(segment.end / audio_seconds_, 0.0, 1.0);
        status_.progress = 0.35f + 0.55f * static_cast<float>(done);
        status_.message.resize(std::min(status_.message.size(), status_.message.find(" (")));
        status_.message += " (" + std::to_string(static_cast<int>(done * 100)) + "%)";
      }
      reviseCaptionSegments(status_.segments,std::move(segment));
      // UI snapshot is bounded; the backend retains final SRT content.
      if (status_.segments.size()>512) status_.segments.erase(status_.segments.begin());
      if (deliver) snapshot = status_.segments;
      }
      if (deliver) deliver(std::move(snapshot), language);
    };
    bool stuck = false;
    auto awaitBackend = [&](auto& future, CaptionBackend& backend, std::chrono::milliseconds limit) {
      patience.begin(limit);
      std::optional<Patience> leaving;
      while (future.wait_for(20ms) == std::future_status::timeout) {
        if (!leaving && (cancellation.requested() || patience.over())) {
          stuck = !cancellation.requested();
          leaving.emplace(kCancelPatience);
        }
        if (!leaving) continue;
        backend.cancel();
        if (leaving->over()) backend.giveUp();
      }
      return future.get();
    };
    std::string language = request.options.language;
    bool useApple = false;
    const auto prepareApple = [&] {
      // Somebody fetched the better model to have it used.
      if (!request.options.prefer_apple || !request.tools.better_model.empty() ||
          AppleCaptionBackend::leftBehind() > 0) return;
      if (!apple_) apple_ = std::make_unique<AppleCaptionBackend>();
      auto query = std::async(std::launch::async,[&] {
        return apple_->capabilities(language == "en" ? "en-US" : language);
      });
      auto caps = awaitBackend(query,*apple_,kCaptionPatience);
      bool consent = false;
      if (caps.available && caps.needs_download && !download_asked_ && !cancellation.requested()) {
        {
          std::lock_guard lock(status_mutex_);
          status_.download_locale = caps.locale;
        }
        const auto answer = ask(CaptionStage::AwaitingDownloadConsent,
            "Apple Speech needs a one-time on-device language download (size unknown).", cancellation);
        consent = answer.value_or(false);
        // A job cancelled at the question has not had its answer.
        download_asked_ = answer.has_value();
        {
          // The answer ends the consent stage; the run is back to resolving
          // its engine and tools.
          std::lock_guard lock(status_mutex_);
          status_.stage = CaptionStage::Validating;
        }
      }
      if (!cancellation.requested() && (selectCaptionEngine(caps) == CaptionEngine::Apple || consent)) {
        update(CaptionStage::PreparingEngine,0.08f,consent ? "Apple Speech: downloading language asset…" : "Preparing Apple Speech on device…");
        auto preparation = apple_->prepare(consent, events);
        useApple = awaitBackend(preparation,*apple_,consent ? kDownloadPatience : kCaptionPatience).succeeded;
      }
      if (!useApple) apple_.reset();
    };
    // Why Whisper cannot run, or nothing: request.tools then names what runs.
    const auto resolveWhisper = [&]() -> std::string {
      const auto whisper = resolveCaptionTool("whisper.cpp", request.tools.whisper);
      if (whisper.path.empty()) return whisper.failure;
      if (request.tools.model.empty()) {
        std::fprintf(stderr, "%s\n", toolSearchFailure(captionModelSearch(nullptr)).c_str());
        return "The caption model is missing. Reinstall WAM to restore it.";
      }
      const auto model = absolutePath(request.tools.model);
      if (const auto error = validateNonEmptyFile(model, "Whisper model")) {
        // Keep the configured path and all search locations in diagnostics.
        std::fprintf(stderr, "%s\n%s\n", error->c_str(),
                     toolSearchFailure(captionModelSearch(nullptr)).c_str());
        return "The caption model is missing or damaged. Reinstall WAM to restore it.";
      }
      if (pathsReferToSameFile(model, request.output_srt))
        return "Caption output cannot overwrite the Whisper model.";
      request.tools.whisper = whisper.path;
      request.tools.model = model;
      return {};
    };
    // Without Whisper, or with its English model, English is all there is.
    bool detects = language.empty() || language == "auto";
    if (detects && (!resolveWhisper().empty() ||
                    captionModelIsEnglishOnly(request.tools.model))) {
      language = "en";
      detects = false;
    }
    const auto chooseEngine = [&] {
      prepareApple();
      if (stopIfRequested()) return false;
      std::lock_guard lock(status_mutex_);
      status_.engine = useApple ? CaptionEngine::Apple : CaptionEngine::Whisper;
      status_.language = language;
      status_.language_detected = detects;
      return true;
    };
    const auto requireWhisper = [&](const std::string& because = {}) {
      if (useApple) return true;
      auto error = resolveWhisper();
      if (error.empty() && request.tools.better_model.empty() && language != "en" &&
          captionModelIsEnglishOnly(request.tools.model))
        error = "The caption model in this copy of WAM knows only English. Reinstall "
                "WAM for captions in " + captionLanguageName(language) + ".";
      if (!error.empty()) fail(because + error);
      return error.empty();
    };
    // Decided as soon as the language is known: a question about a language
    // pack comes now, not after the captions are made.
    enum class Translation { None, Text, Speech };
    auto translation = Translation::None;
    std::string untranslated;
    const auto planTranslation = [&] {
      const auto &to = request.translate_to;
      // English is English, whichever spelling was asked for. Chinese in the
      // other script is not the same to read.
      if (to.empty() || language == to || (language == "en" && baseLanguage(to) == "en")) return;
      untranslated = prepareTranslator(request, language, cancellation);
      if (untranslated.empty()) {
        translation = Translation::Text;
      } else if (baseLanguage(to) == "en" && !cancellation.requested()) {
        // Whisper puts speech into English, and into nothing else.
        untranslated = resolveWhisper();
        if (untranslated.empty() && captionModelIsEnglishOnly(request.tools.model))
          untranslated = "The caption model in this copy of WAM knows only English.";
        if (untranslated.empty()) translation = Translation::Speech;
      }
    };
    if (!detects) {
      if (!chooseEngine() || !requireWhisper()) return;
      planTranslation();
      if (stopIfRequested()) return;
    }
    request.tools.ffmpeg = ffmpeg.path;

    std::error_code temp_error;
    const fs::path temp_directory = fs::temp_directory_path(temp_error);
    if (temp_error || !fs::is_directory(temp_directory, temp_error)) {
      fail("The system temporary folder is unavailable.");
      return;
    }
    const auto wav = reserveUniqueFile(temp_directory, ".wav", 0600);
    if (!wav) {
      fail("Could not reserve a temporary audio file.");
      return;
    }
    RemoveFileOnExit remove_wav(*wav);

    update(CaptionStage::ExtractingAudio, 0.12f,
           "Preparing clean speech audio with FFmpeg…");
    const auto extraction = runProcess(
        request.tools.ffmpeg, captionAudioArguments(request.input, *wav, request.audio_stream),
        cancellation);
    if (extraction.cancelled) {
      cancelled();
      return;
    }
    if (stopIfRequested())
      return;
    // tests/caption_extraction_test.cpp pins the wording of these messages.
    const auto logged = [&](const char *text) {
      return extraction.output.find(text) != std::string::npos;
    };
    if (request.audio_stream.ends_with(CaptionRequest{}.audio_stream) && logged("matches no streams")) {
      fail("This file has no audio track, so there is nothing to caption.");
      return;
    }
    if (!extraction.launched || extraction.exit_code != 0) {
      fail(processFailure("FFmpeg", extraction));
      return;
    }
    // FFmpeg exits zero when it could not read the source to its end, and only
    // its log says so. -xerror would also refuse a whole file for one damaged
    // audio frame.
    if (logged("Error during demuxing")) {
      fail("The media file could not be read to the end, so no captions were "
           "saved. Check that its drive is still connected.");
      return;
    }
    bool cut_short =
        logged(": partial file") || logged("File ended prematurely");
#ifndef _WIN32
    // Other files that were cut, or hold only zeros from some point on, leave
    // no such line. A track that ends early is no sign by itself: another one
    // may be what makes the file as long as it is.
    const double nearly =
        request.duration - std::clamp(request.duration * 0.01, 1.0, 5.0);
    if (!cut_short && static_cast<double>(fs::file_size(*wav)) / (16000 * 2) < nearly) {
      const SourceLook found =
          lookAtSource(cancellation, request.tools.ffmpeg, request.input,
                       std::max(0.0, nearly - 30.0), nearly);
      if (stopIfRequested())
        return;
      cut_short = found.empty || !found.reaches;
    }
#endif
    if (cut_short && replaces) {
      fail("The media file is cut short, so new captions would stop early. The "
           "existing captions were kept.");
      return;
    }
    if (!fileHasVisibleContent(*wav)) {
      fail(
          "FFmpeg finished but did not produce usable audio. The media may not "
          "contain an audio track.");
      return;
    }

    if (detects) {
      update(CaptionStage::Validating, 0.3f, "Listening for the spoken language…");
      const auto heard = detectLanguage(request.tools, request.options, *wav, temp_directory,
                                        cancellation);
      if (stopIfRequested()) return;
      if (!heard) return fail(kWhisperStuck);
      language = *heard;
      if (language.empty()) {
        fail("The spoken language could not be recognised. Choose it in Quick "
             "Edit and try again.");
        return;
      }
      if (!chooseEngine() || !requireWhisper()) return;
      planTranslation();
      if (stopIfRequested()) return;
    }
    request.options.language = language;

    // This becomes the saved file, so the usual permissions apply.
    const auto staged_srt = reserveUniqueFile(output_directory, ".srt", 0666);
    if (!staged_srt) {
      fail("Could not create a temporary caption file in: " +
           output_directory.string());
      return;
    }
    RemoveFileOnExit remove_staged_srt(*staged_srt);

    update(CaptionStage::Transcribing, 0.35f,
           useApple ? "Apple Speech: generating captions on device…" : (request.options.use_gpu ? "Whisper Metal: generating captions locally…" : "Whisper CPU: generating captions locally…"));
    {
      std::lock_guard lock(status_mutex_);
      audio_seconds_ = static_cast<double>(fs::file_size(*wav)) / (16000 * 2);
    }
    const auto transcribe = [&] {
      auto whisper_tools = request.tools;
      auto whisper_options = request.options;
      if (const auto &better = request.tools.better_model; !better.empty()) {
        whisper_tools.model = better;
        // It takes longer to load, and longer over each half minute of sound.
        whisper_options.gpu_watchdog_ms *= 4;
      } else if (language == "yue") {
        whisper_options.language = "zh"; // All the base model knows of Cantonese.
      }
      WhisperCaptionBackend whisperBackend(whisper_tools,whisper_options);
      CaptionBackend& backend = useApple ? *apple_ : static_cast<CaptionBackend&>(whisperBackend);
      if (!useApple) { auto ready = backend.prepare(false, {}); ready.get(); }
      auto operation = backend.start(*wav,*staged_srt,events);
      stuck = false;
      auto made = awaitBackend(operation,backend,useApple ? kCaptionPatience : 0s);
      if (cancellation.requested()) { backend.cancel(); backend.finish(); }
      return made;
    };
    auto transcription = transcribe();
    if (cancellation.requested()) {
      if (useApple) apple_.reset();
      cancelled(); return;
    }
    if (useApple && stuck && !transcription.succeeded) {
      // Whatever it had heard: the rest would be missing.
      useApple = false;
      apple_.reset();
      if (!requireWhisper("Apple Speech stopped answering, and Whisper cannot take over. ")) return;
      {
        std::lock_guard lock(status_mutex_);
        status_.engine = CaptionEngine::Whisper;
      }
      std::ofstream(*staged_srt, std::ios::trunc).close();
      update(CaptionStage::Transcribing, 0.35f, "Apple Speech stopped answering. Whisper starts from the beginning…");
      transcription = transcribe();
    }
    std::error_code gone;
    if (!transcription.succeeded && !request.tools.better_model.empty() &&
        !fs::exists(request.tools.better_model, gone)) {
      // Deleted in Preferences since the job began: the model that ships does it.
      request.tools.better_model.clear();
      if (!requireWhisper()) return;
      transcription = transcribe();
    }
    if (stopIfRequested())
      return;

    update(CaptionStage::VerifyingOutput, 0.92f,
           "Checking and saving the generated captions…");
    const bool usable_srt = fileHasVisibleContent(*staged_srt);
    if (!transcription.succeeded) {
      if (useApple) apple_.reset();
      fail(transcription.error);
      return;
    }
    if (!usable_srt) {
      fail("Caption engine reported success but did not create a non-empty SRT. "
           "No speech may have been detected, or this model may be "
           "incompatible.");
      return;
    }
    if (stopIfRequested())
      return;

    std::string commit_error;
    const auto saved = saveStagedFile(*staged_srt, request.output_srt, replaces,
                                      &commit_error);
    if (saved.empty()) {
      fail("Could not safely save captions to " + request.output_srt.string() +
           ": " + commit_error);
      return;
    }
    if (!fileHasVisibleContent(saved)) {
      fail("The caption file could not be verified after saving: " +
           saved.string());
      return;
    }
    const auto warnIfRenamed = [&](const char *what, const fs::path &file, const fs::path &wanted) {
      if (file != wanted)
        warn(what + (" saved as " + file.filename().string()) + ", because another " +
             wanted.filename().string() + " is there now.");
    };
    warnIfRenamed("Captions", saved, request.output_srt);
    if (cut_short)
      warn("Captions saved, but the media file is cut short, so they stop early.");
    std::vector<media::subtitles::Cue> cues;
    if (request.committed) cues = request.committed(saved, language);

    // The captions are safe by now; whatever goes wrong here leaves them.
    if (translation != Translation::None) try {
      const auto &to = request.translate_to;
      if (translation == Translation::Text) {
        untranslated = translateText(request, language, cues, cancellation);
      } else {
        cues.clear();
        const auto message = "Translating the speech into English…";
        update(CaptionStage::Translating, 0.93f, message);
        const auto ignored = reserveUniqueFile(temp_directory, ".srt", 0600);
        if (!ignored) throw std::runtime_error("The system temporary folder is unavailable.");
        RemoveFileOnExit remove_ignored(*ignored);
        auto options = request.options;
        options.translate = true;
        if (language == "yue") options.language = "zh";
        WhisperCaptionBackend whisper(request.tools, options);
        CaptionBackendEvents heard;
        heard.segment = [&](CaptionSegment segment) {
          const auto done = std::clamp(segment.end / std::max(audio_seconds_, 1.0), 0.0, 1.0);
          // A run made again on the CPU starts over.
          if (!cues.empty() && cueFrom(segment).startNanoseconds < cues.back().startNanoseconds) cues.clear();
          for (auto &cue : splitCue(cueFrom(segment))) cues.push_back(std::move(cue));
          update(CaptionStage::Translating, 0.93f + 0.06f * static_cast<float>(done),
                 message + (" (" + std::to_string(static_cast<int>(done * 100))) + "%)");
          if (request.translated) request.translated(cues, {language, to, false, {}});
        };
        whisper.prepare(false, {}).get();
        auto run = whisper.start(*wav, *ignored, heard);
        const auto result = awaitBackend(run, whisper, 0ms);
        untranslated = result.succeeded ? "" : result.error;
        if (result.succeeded && cues.empty()) untranslated = "No speech was understood.";
      }
      if (cancellation.requested()) {
        untranslated = "It was cancelled.";
      } else if (untranslated.empty()) {
        const auto staged = reserveUniqueFile(saved.parent_path(), ".srt", 0666);
        if (!staged) throw std::runtime_error("There is no room for it in " + saved.parent_path().string() + ".");
        RemoveFileOnExit remove_staged(*staged);
        if (!writeSubRip(*staged, cues)) throw std::runtime_error(kCaptionsCutOff);
        const auto wanted = translatedCaptionPath(saved, language, to);
        // Nobody was asked about this name, so an existing file always stays.
        const auto translated = saveStagedFile(*staged, wanted, std::nullopt, &untranslated);
        if (!translated.empty()) {
          untranslated.clear();
          warnIfRenamed("The translation was", translated, wanted);
          if (request.translated) request.translated(std::move(cues), {language, to, true, translated});
        }
      }
    } catch (const std::exception &exception) {
      untranslated = exception.what();
    }
    if (!untranslated.empty())
      warn("The captions were saved without a translation. " + untranslated);
    complete(saved);
  } catch (const fs::filesystem_error &exception) {
    fail(std::string("Caption file error: ") + exception.what());
  } catch (const std::exception &exception) {
    fail(std::string("Caption generation error: ") + exception.what());
  } catch (...) {
    fail("Caption generation failed unexpectedly.");
  }
}

} // namespace wam
