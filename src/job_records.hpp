#pragma once

#include <filesystem>
#include <string>

namespace wam {

// Crash clean-up for background jobs. While a job has a temporary file or a
// child process, a small record of it lives in one directory. A WAM that is
// killed leaves its records behind, and the next launch reads them: that is
// the only thing it will ever stop or remove.
//
// macOS only, where a process has a start time precise enough to tell it from
// a later one with the same number. Elsewhere nothing is recorded.
class JobRecord {
 public:
  JobRecord() = default;
  // A temporary file this process just created.
  explicit JobRecord(const std::filesystem::path& temporary);
  // A child this process forked that leads its own process group.
  explicit JobRecord(int child);
  ~JobRecord();
  JobRecord(JobRecord&& other) noexcept;
  JobRecord& operator=(JobRecord&& other) noexcept;

 private:
  void write(const std::string& contents) noexcept;
  std::filesystem::path record_;
};

// Where this process keeps its records. The app sets it once, before any job;
// until then (every unit test) nothing is recorded.
void setJobRecordDirectory(std::filesystem::path directory);

// Stops the processes and removes the files recorded in `directory` by WAMs
// that are no longer running. A record whose folder is not there (a drive that
// is not connected) waits for a later launch.
void cleanUpAfterCrash(const std::filesystem::path& directory) noexcept;

}  // namespace wam
