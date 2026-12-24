// Clean-up after a WAM that was killed: only its own processes and files go.
// "crash <directory>" runs this executable as that WAM.
#include "job_records.hpp"
#include "jobs.hpp"
#include "support/expect.hpp"
#include "support/idle_sleep.hpp"
#include "support/process_wait.hpp"

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

void writeFile(const fs::path& path, const std::string& contents) {
  std::ofstream(path, std::ios::binary) << contents;
}

pid_t readPid(const fs::path& path) {
  std::ifstream input(path);
  int pid = 0;
  input >> pid;
  return pid;
}

bool alive(pid_t pid) { return pid > 1 && kill(pid, 0) == 0; }

wam::ProcessCommand sleeper(const fs::path& pid_file) {
  return {"/bin/sh", {"-c", "echo $$ > '" + pid_file.string() + "'; exec sleep 60"}};
}

[[noreturn]] void crash(const fs::path& directory) {
  wam::setJobRecordDirectory(directory / "jobs");
  const auto staging = directory / ".wam-export-crashed.mp4";
  const auto unplugged = directory / "drive/.wam-export-crashed.mp4";
  const auto foreign = directory / "film.mp4";
  fs::create_directories(unplugged.parent_path());
  for (const auto& file : {staging, unplugged, foreign}) writeFile(file, "partial");
  const wam::JobRecord records[] = {wam::JobRecord(staging), wam::JobRecord(unplugged),
                                    wam::JobRecord(foreign)};
  wam::BackgroundJob job;
  job.start("export", sleeper(directory / "child.pid"));
  // The files' three records and the child's.
  waitUntil([&] {
    return readPid(directory / "child.pid") > 0 &&
           std::distance(fs::directory_iterator(directory / "jobs"), {}) == 4;
  }, 10s);
  raise(SIGKILL);
  std::abort();
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 3) crash(argv[2]);
  const auto root = fs::temp_directory_path() / ("wam-job-records-" + std::to_string(getpid()));
  const auto jobs = root / "jobs";
  fs::create_directories(root);

  const pid_t crashing = fork();
  if (crashing == 0) {
    execl(argv[0], argv[0], "crash", root.c_str(), nullptr);
    _exit(127);
  }
  int status = 0;
  waitpid(crashing, &status, 0);
  const pid_t orphan = readPid(root / "child.pid");
  require(WIFSIGNALED(status) && alive(orphan), "the killed WAM left its child running");

  // This process is another live WAM with a job of its own.
  wam::setJobRecordDirectory(jobs);
  const auto own = root / ".wam-export-own.mp4";
  writeFile(own, "partial");
  wam::BackgroundJob job;
  {
    const wam::JobRecord record(own);
    require(job.start("export", sleeper(root / "own.pid")), "own job");
    require(waitUntil([&] { return readPid(root / "own.pid") > 0; }, 10s), "own job");
    const pid_t running = readPid(root / "own.pid");
    expect(preventsIdleSleep(), "an idle Mac stays awake while a job runs");
    // A dead WAM's record of a process number that has since been reused.
    writeFile(jobs / "2147483000-1-1", "child " + std::to_string(running) + "-1");

    fs::rename(root / "drive", root / "unplugged");
    wam::cleanUpAfterCrash(jobs);
    expect(waitUntil([&] { return !alive(orphan); }, 5s), "the leftover process is stopped");
    expect(!fs::exists(root / ".wam-export-crashed.mp4"), "the leftover file is removed");
    expect(fs::exists(root / "film.mp4"), "a file WAM would never create is not touched");
    // Give a wrong kill time to show: the job ends as soon as its child does.
    expect(!waitUntil([&] { return job.finished(); }, 500ms) && fs::exists(own),
           "a live WAM's job is not touched");

    fs::rename(root / "unplugged", root / "drive");
    wam::cleanUpAfterCrash(jobs);
    expect(!fs::exists(root / "drive/.wam-export-crashed.mp4"),
           "a file on a drive that was away is removed once it is back");
    job.cancel();
    job.wait();
  }
  expect(fs::is_empty(jobs), "no record outlives its job");
  expect(!preventsIdleSleep(), "an idle Mac may sleep once the job has ended");

  fs::remove_all(root);
  if (failures == 0) std::cout << "job record checks passed\n";
  return failures == 0 ? 0 : 1;
}
