// What an export leaves on disk, judged on the finished file. Each case makes
// its own small clip, exports it through the path the app uses (the
// controller, or BackgroundJob::startExport), and asks ffprobe and a decode
// what came out.
//
//   wam_export_output_test FFMPEG FFPROBE CASE

#include "support/expect.hpp"
#include "support/player_controller_access.hpp"
#include "support/process_wait.hpp"

#include "jobs.hpp"

#include <QCoreApplication>
#include <QTemporaryDir>
#include <QUrl>

#include <clocale>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using Access = wam::qt::PlayerControllerTestAccess;
using wam::EditOptions;
using wam::ExportFormat;
using wam::qt::PlayerController;

namespace {

fs::path ffmpeg, ffprobe, directory;

std::string contents(const fs::path& path) {
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

bool run(const fs::path& tool, std::vector<std::string> arguments) {
  wam::BackgroundJob job;
  if (!job.start("tool", {tool, std::move(arguments)})) return false;
  job.wait();
  return job.succeeded();
}

// Runs FFmpeg to make a clip (or raw samples); the clip must come out.
fs::path make(const std::string& name, std::vector<std::string> arguments) {
  const fs::path path = directory / name;
  arguments.insert(arguments.begin(),
                   {"-hide_banner", "-loglevel", "error", "-nostdin", "-y"});
  arguments.push_back(path.string());
  require(run(ffmpeg, std::move(arguments)), "could not make " + name);
  return path;
}

// One ffprobe answer as text, one value per line.
std::string probe(const fs::path& file, const std::string& entries,
                  const std::string& streams = {}) {
  const fs::path answer = directory / "probe.txt";
  std::vector<std::string> arguments = {"-v", "error"};
  if (!streams.empty())
    arguments.insert(arguments.end(), {"-select_streams", streams});
  arguments.insert(arguments.end(),
                   {"-show_entries", entries, "-of", "default=nw=1:nk=1", "-o",
                    answer.string(), file.string()});
  require(run(ffprobe, std::move(arguments)), "ffprobe " + file.string());
  return contents(answer);
}

double duration(const fs::path& file) {
  return std::strtod(probe(file, "format=duration").c_str(), nullptr);
}

bool near(double value, double wanted, double slack) {
  return std::abs(value - wanted) <= slack;
}

struct Result {
  bool succeeded = false;
  std::string message;
};

Result exportClip(const EditOptions& options) {
  wam::BackgroundJob job;
  require(job.startExport("export", ffmpeg, options), "export did not start");
  job.wait();
  return {job.succeeded(), job.message()};
}

// A controller holding `media` as if it had been opened and its length read.
void hold(PlayerController& controller, const fs::path& media, double seconds) {
  Access::setSource(controller, QUrl::fromLocalFile(QString::fromStdString(media.string())));
  Access::setPhaseLoaded(controller);
  Access::setDuration(controller, seconds);
}

// The sheet's own export, to the end. True when WAM says it was saved.
bool exportFrom(PlayerController& controller, const fs::path& destination) {
  controller.exportSelectionTo(QUrl::fromLocalFile(QString::fromStdString(destination.string())));
  if (!controller.exporting()) return false;
  require(waitUntil([&] { return !controller.exporting(); }, std::chrono::seconds(120),
                    [] { QCoreApplication::processEvents(QEventLoop::AllEvents, 20); }),
          "the export never ended");
  return controller.exportStatus().startsWith(QStringLiteral("Saved"));
}

// 1. A source that stops part-way: ffmpeg exits 0 with a shorter file, which
// used to replace the earlier export and be reported as saved.
void cutShort() {
  const std::vector<std::string> clip = {
      "-f", "lavfi", "-i", "testsrc2=s=160x90:r=25:d=20", "-f", "lavfi", "-i",
      "sine=f=440:r=48000:d=20", "-c:v", "mpeg4", "-g", "50"};
  for (const char* name : {"clip.mp4", "clip.mkv", "clip.avi"}) {
    auto arguments = clip;
    if (std::string(name) == "clip.mp4")
      arguments.insert(arguments.end(), {"-c:a", "aac", "-movflags", "+faststart"});
    else
      arguments.insert(arguments.end(), {"-c:a", "ac3"});
    const fs::path whole = make(name, arguments);
    const fs::path cut = directory / (std::string("cut-") + name);
    fs::copy_file(whole, cut);
    fs::resize_file(cut, fs::file_size(whole) * 2 / 5);
    const fs::path destination = directory / "earlier.mp4";
    std::ofstream(destination) << "earlier export";

    PlayerController controller;
    hold(controller, cut, 20.0);
    expect(!exportFrom(controller, destination),
           std::string("a cut-short source is not saved: ") + name);
    expect(contents(destination) == "earlier export",
           std::string("the earlier export survives: ") + name);
    expect(controller.lastError().contains(QStringLiteral("could not be read past 0:0")),
           std::string("the error says how far the source reads: ") + name + ": " +
               controller.lastError().toStdString());
    controller.setTrimOut(5.0);
    expect(exportFrom(controller, destination) &&
               near(duration(destination), 5.0, 0.15),
           std::string("the readable part still exports: ") + name);

    // One damaged packet costs a blemish, not the export.
    const fs::path damaged = directory / (std::string("damaged-") + name);
    fs::copy_file(whole, damaged);
    std::fstream patch(damaged, std::ios::in | std::ios::out | std::ios::binary);
    patch.seekp(static_cast<std::streamoff>(fs::file_size(whole) / 2));
    patch << std::string(200, '\x5a');
    patch.close();
    for (const fs::path& source : {whole, damaged}) {
      PlayerController healthy;
      hold(healthy, source, 20.0);
      expect(exportFrom(healthy, destination) && near(duration(destination), 20.0, 0.2),
             "a source that reads to its end exports whole: " + source.filename().string());
    }
  }
}

// The mean brightness (0-255) of each frame, in order.
std::vector<int> brightness(const fs::path& file) {
  const std::string raw = contents(
      make("luma.raw", {"-i", file.string(), "-map", "0:v:0", "-vf",
                        "scale=1:1:flags=area,format=gray", "-fps_mode",
                        "passthrough", "-f", "rawvideo"}));
  std::vector<int> values;
  for (const char value : raw) values.push_back(static_cast<unsigned char>(value));
  return values;
}

// 5. In past the old Out, and Out before the old In: the sheet's markers and
// the exported section must be the ones just set.
void trimMarkers() {
  // Brightness climbs from 0 to 255 over the minute, so a frame says when it
  // is from.
  const fs::path clip = make("ramp.mp4", {"-f", "lavfi", "-i",
      "color=white:s=160x90:r=10:d=60,fade=t=in:st=0:d=60", "-c:v", "mpeg4", "-q:v", "2"});
  const fs::path out = directory / "out.mp4";
  PlayerController controller;
  hold(controller, clip, 60.0);
  const auto exports = [&](const char* what, double in, double end) {
    expect(near(controller.trimIn(), in, 1e-6) && near(controller.trimOut(), end, 1e-6),
           std::string(what) + ": the sheet shows the markers that were set");
    expect(exportFrom(controller, out) && near(duration(out), end - in, 0.11),
           std::string(what) + ": the export is as long as the selection");
    const auto frames = brightness(out);
    expect(!frames.empty() && near(frames.front() / 255.0 * 60.0, in, 1.0) &&
               near(frames.back() / 255.0 * 60.0, end, 1.0),
           std::string(what) + ": the export is the selected section");
  };
  controller.setTrimIn(10.0);
  controller.setTrimOut(30.0);
  exports("first clip", 10.0, 30.0);
  controller.setTrimIn(50.0);
  exports("In past Out", 50.0, 60.0);
  controller.setTrimOut(58.0);
  exports("then Out", 50.0, 58.0);
  controller.setTrimOut(20.0);
  exports("Out before In", 0.0, 20.0);

  const auto refuses = [&](const char* what) {
    fs::remove(out);
    int asked = 0;
    const auto connection = QObject::connect(
        &controller, &PlayerController::exportSelectionRequested, [&] { ++asked; });
    controller.exportSelection();
    QObject::disconnect(connection);
    expect(asked == 0 && !exportFrom(controller, out) && !fs::exists(out) &&
               controller.lastError().contains(QStringLiteral("selection is empty")),
           std::string(what) + ": an empty selection is refused before the save dialog");
  };
  controller.setTrimIn(60.0);
  refuses("In at the end");
  controller.setTrimIn(0.0);
  controller.setTrimOut(0.0);
  refuses("Out at the start");
}

const std::map<std::string, std::function<void()>> kCases = {
    {"cut_short", cutShort},
    {"trim_markers", trimMarkers},
};

}  // namespace

int main(int argc, char** argv) {
  QCoreApplication app(argc, argv);
  std::setlocale(LC_NUMERIC, "C");
  if (argc != 4 || !kCases.contains(argv[3])) {
    std::cerr << "usage: wam_export_output_test FFMPEG FFPROBE CASE\n";
    return 2;
  }
  ffmpeg = argv[1];
  ffprobe = argv[2];
  // The controller finds its own FFmpeg; this is where it looks when no
  // runtime is staged beside the binary.
  qputenv("WAM_FFMPEG", argv[1]);
  QTemporaryDir scratch;
  directory = scratch.path().toStdString();
  kCases.at(argv[3])();
  if (failures) std::cerr << failures << " expectation(s) failed\n";
  return failures ? 1 : 0;
}
