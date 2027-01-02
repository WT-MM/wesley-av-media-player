#pragma once

#include <filesystem>
#include <string>

namespace wam {

// Notes a job's temporary file or child process in one directory while it
// lives. A killed WAM leaves its notes behind, and what they name is all the
// next launch will ever stop or remove. macOS only: elsewhere no start time is
// precise enough to tell a process from a later one with the same number.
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
