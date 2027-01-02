#include "job_records.hpp"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#ifdef __APPLE__
#include <csignal>
#include <libproc.h>
#include <unistd.h>
#endif

namespace wam {
namespace fs = std::filesystem;
namespace {

fs::path& recordDirectory() {
  static fs::path directory;
  return directory;
}

#ifdef __APPLE__

struct Process {
  pid_t parent;
  pid_t group;
  std::uint64_t started;  // microseconds since 1970
};

// Empty for a process that is gone or belongs to someone else.
std::optional<Process> findProcess(pid_t pid) {
  proc_bsdinfo info{};
  if (pid <= 1 ||
      proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info)) != sizeof(info) ||
      info.pbi_uid != getuid())
    return std::nullopt;
  return Process{static_cast<pid_t>(info.pbi_ppid), static_cast<pid_t>(info.pbi_pgid),
                 info.pbi_start_tvsec * 1000000 + info.pbi_start_tvusec};
}

// "<pid>-<start time>": names one process for good, unlike its number.
std::string processName(pid_t pid) {
  const auto process = findProcess(pid);
  return process ? std::to_string(pid) + "-" + std::to_string(process->started)
                 : std::string();
}

bool isStagingName(const std::string& name) {
  return name.starts_with(".wam-export-") || name.starts_with(".wam-caption-");
}

#endif

}  // namespace

void setJobRecordDirectory(fs::path directory) {
  recordDirectory() = std::move(directory);
}

#ifdef __APPLE__

// A record is named for the process that owns it, so another WAM can tell a
// live one's without reading it.
void JobRecord::write(const std::string& contents) noexcept {
  if (recordDirectory().empty()) return;
  static std::atomic<unsigned> sequence{0};
  try {
    std::error_code ignored;
    fs::create_directories(recordDirectory(), ignored);
    record_ = recordDirectory() /
              (processName(getpid()) + "-" + std::to_string(++sequence));
    std::ofstream(record_, std::ios::binary) << contents;
  } catch (...) {
    // Best effort: a job must not fail because its record could not be kept.
  }
}

JobRecord::JobRecord(const fs::path& temporary) {
  write("file " + fs::absolute(temporary).string());
}

JobRecord::JobRecord(int child) {
  if (const auto name = processName(child); !name.empty()) write("child " + name);
}

void cleanUpAfterCrash(const fs::path& directory) noexcept {
  try {
    struct Leftover {
      fs::path record, file;
    };
    std::vector<Leftover> files;
    std::error_code error;
    for (const auto& entry : fs::directory_iterator(directory, error)) {
      const auto name = entry.path().filename().string();
      const auto owner = name.substr(0, name.rfind('-'));
      const auto pid = static_cast<pid_t>(std::atoi(owner.c_str()));
      if (pid <= 1 || processName(pid) == owner) continue;  // Not ours, or alive.
      std::ifstream input(entry.path(), std::ios::binary);
      const std::string contents(std::istreambuf_iterator<char>(input), {});
      if (contents.starts_with("file ")) {
        files.push_back({entry.path(), contents.substr(5)});
        continue;
      }
      if (contents.starts_with("child ")) {
        const auto identity = contents.substr(6);
        const auto child = static_cast<pid_t>(std::atoi(identity.c_str()));
        // Started when recorded, leading its own group, and orphaned.
        if (const auto process = findProcess(child);
            process && processName(child) == identity &&
            process->group == child && process->parent == 1)
          kill(-child, SIGKILL);
      }
      fs::remove(entry.path(), error);
    }
    // After every process that could still be writing to one is gone.
    for (const auto& [record, file] : files) {
      if (!fs::is_directory(file.parent_path(), error)) continue;
      if (isStagingName(file.filename().string()) &&
          fs::is_regular_file(fs::symlink_status(file, error)))
        fs::remove(file, error);
      fs::remove(record, error);
    }
  } catch (...) {
    // Runs at launch: WAM must open even if cleanup fails. Records not yet
    // removed are tried again at the next launch.
  }
}

#else

void JobRecord::write(const std::string&) noexcept {}
JobRecord::JobRecord(const fs::path&) {}
JobRecord::JobRecord(int) {}
void cleanUpAfterCrash(const fs::path&) noexcept {}

#endif

JobRecord::~JobRecord() {
  std::error_code ignored;
  if (!record_.empty()) fs::remove(record_, ignored);
}

JobRecord::JobRecord(JobRecord&& other) noexcept
    : record_(std::exchange(other.record_, {})) {}

JobRecord& JobRecord::operator=(JobRecord&& other) noexcept {
  std::swap(record_, other.record_);
  return *this;
}

}  // namespace wam
