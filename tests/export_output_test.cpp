// What an export leaves on disk, judged on the finished file. Each case makes
// its own small clip, exports it through the path the app uses (the
// controller, or BackgroundJob::startExport), and asks ffprobe and a decode
// what came out.
//
//   wam_export_output_test FFMPEG FFPROBE CASE

#include "support/expect.hpp"
#include "support/player_controller_access.hpp"
#include "support/process_wait.hpp"
#include "support/shown_picture.hpp"

#include "jobs.hpp"

#include <QCoreApplication>
#include <QTemporaryDir>
#include <QUrl>

#include <algorithm>
#include <array>
#include <clocale>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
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
  for (const char* name : {"clip.mp4", "clip.mkv"}) {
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
    expect(controller.lastError().contains(QStringLiteral("picture or sound could not be read past 0:0")),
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

  // A bare stream has no length to fall short of: the player guessed 30 s.
  const fs::path bare = make("bare.aac", {"-f", "lavfi", "-i", "sine=440:d=20", "-c:a", "aac"});
  PlayerController guessed;
  hold(guessed, bare, 30.0);
  const fs::path sound = directory / "sound.mp4";
  expect(exportFrom(guessed, sound) && near(duration(sound), 20.0, 0.2),
         "a stream shorter than its guessed length exports whole: " +
             guessed.lastError().toStdString());
}

// The first `part` of a file, as a stopped download leaves it.
fs::path cutTo(const fs::path& whole, double part) {
  const fs::path cut = directory / ("cut-" + whole.filename().string());
  fs::copy_file(whole, cut, fs::copy_options::overwrite_existing);
  fs::resize_file(cut, static_cast<std::uintmax_t>(static_cast<double>(fs::file_size(whole)) * part));
  return cut;
}

// Saves over "earlier" and says what became of it.
struct Replaced {
  bool saved = false, kept = false;  // `kept`: the earlier file is untouched
  std::string status, notice, error;
  double length = 0.0;               // of the new export, wherever it went
};

Replaced replaceWith(const fs::path& source, double length, ExportFormat format, double out = 0.0) {
  const char* const ending = wam::exportFormatExtension(format);
  const fs::path earlier = directory / (std::string("earlier") + ending);
  const fs::path numbered = directory / (std::string("earlier 2") + ending);
  fs::remove(numbered);
  std::ofstream(earlier) << "earlier export";
  PlayerController controller;
  hold(controller, source, length);
  controller.setExportFormat(static_cast<int>(format));
  if (out > 0.0) controller.setTrimOut(out);
  Replaced result;
  result.saved = exportFrom(controller, earlier);
  result.kept = contents(earlier) == "earlier export";
  result.status = controller.exportStatus().toStdString();
  result.notice = controller.lastNotice().toStdString();
  result.error = controller.lastError().toStdString();
  if (result.saved) result.length = duration(result.kept ? numbered : earlier);
  return result;
}

// Picture and sound may end before the length a file states, in one that has
// nothing missing and in one that was cut and does not say so.
void endsEarly() {
  const fs::path clip = make("clip.mp4", {"-f", "lavfi", "-i", "testsrc2=s=160x90:r=25:d=10",
      "-f", "lavfi", "-i", "sine=f=440:r=48000:d=10", "-c:v", "mpeg4", "-g", "50", "-c:a", "aac"});
  const fs::path late = directory / "late.srt";
  std::ofstream(late) << "1\n00:00:15,000 --> 00:00:20,000\nlate\n";
  const fs::path captioned = make("captioned.mkv", {"-i", clip.string(), "-i", late.string(),
      "-map", "0", "-map", "1", "-c", "copy", "-c:s", "srt"});
  const fs::path dubbed = make("dubbed.mp4", {"-i", clip.string(), "-f", "lavfi", "-i",
      "sine=f=880:r=48000:d=20", "-map", "0", "-map", "1", "-c", "copy", "-c:a:1", "aac"});
  // Two recordings joined: the clock jumps from 10 s to 80 s.
  const fs::path joined = directory / "joined.ts";
  {
    std::ofstream both(joined, std::ios::binary);
    for (const char* offset : {"0", "80"})
      both << contents(make("part.ts", {"-i", clip.string(), "-map", "0:v", "-map", "0:a", "-c:v",
          "mpeg2video", "-c:a", "ac3", "-output_ts_offset", offset, "-f", "mpegts"}));
  }
  const fs::path outlasted = make("outlasted.mp4", {"-i", clip.string(), "-f", "lavfi", "-i",
      "sine=f=440:r=48000:d=14", "-map", "0:v", "-map", "1", "-c:v", "copy", "-c:a", "aac"});
  const fs::path later = make("later.mp4", {"-i", clip.string(), "-c", "copy", "-output_ts_offset", "5"});
  using Whole = std::tuple<fs::path, double, ExportFormat, double>;
  for (const auto& [source, stated, format, wanted] :
       {Whole{captioned, 20.0, ExportFormat::Mp4H264, 10.0},
        Whole{captioned, 20.0, ExportFormat::MkvCopy, 20.0},
        Whole{dubbed, 20.0, ExportFormat::Mp4H264, 10.0},
        Whole{later, 15.0, ExportFormat::Mp4H264, 10.0},
        Whole{joined, 90.0, ExportFormat::Mp4H264, 20.0},
        Whole{joined, 90.0, ExportFormat::MkvCopy, 20.0},
        Whole{outlasted, 14.0, ExportFormat::Gif, 10.0}}) {
    const Replaced result = replaceWith(source, stated, format);
    const std::string what = source.filename().string() + " as " + wam::exportFormatExtension(format);
    expect(result.saved && !result.kept && near(result.length, wanted, 0.2),
           "a whole file replaces the earlier export: " + what + ": " + result.error);
    expect(result.status == std::string("Saved earlier") + wam::exportFormatExtension(format) &&
               result.notice.empty(),
           "and nothing is said against it: " + what + ": " + result.status);
  }

  // The headers of these say how long they are; FFmpeg says nothing of the rest.
  for (const auto& [name, codecs] :
       {std::pair{"cut.avi", std::vector<std::string>{"-c:v", "mpeg4", "-c:a", "ac3"}},
        std::pair{"cut.flv", std::vector<std::string>{"-c:v", "flv1", "-c:a", "aac"}},
        std::pair{"cut.flac", std::vector<std::string>{"-vn"}},
        std::pair{"cut.wav", std::vector<std::string>{"-vn"}}}) {
    std::vector<std::string> arguments = {"-i", clip.string()};
    arguments.insert(arguments.end(), codecs.begin(), codecs.end());
    const fs::path cut = cutTo(make(name, arguments), 0.6);
    const Replaced result = replaceWith(cut, 10.0, ExportFormat::Mp4H264);
    const std::string what = std::string(name) + ": " + result.status + result.error;
    expect(result.saved && result.kept && near(result.length, 6.0, 0.7),
           "what there is goes beside the earlier export: " + what);
    expect(result.status.starts_with("Saved earlier 2.mp4. The picture and sound in the source end at 0:0") &&
               result.status.find(", not 0:10,") != std::string::npos,
           "and the sheet says where it ends: " + what);
    expect(result.notice == result.status, "and so does a notice: " + result.notice);
    const Replaced part = replaceWith(cut, 10.0, ExportFormat::Mp4H264, 4.0);
    expect(part.saved && !part.kept && part.status == "Saved earlier.mp4" && near(part.length, 4.0, 0.15),
           "a selection before that end is an ordinary export: " + what);
  }

  // A download that reserved its full size first and stopped, or left out a
  // part: zeros, which the index of an MP4 still lists as picture and sound.
  const auto zeroed = [](const fs::path& whole, double from, double to) {
    std::string bytes = contents(whole);
    const auto index = bytes.rfind("moov");
    const bool last = index != std::string::npos && index > bytes.size() / 2;
    const double size = static_cast<double>(last ? index - 4 : bytes.size());
    const auto first = static_cast<std::size_t>(size * from);
    const auto count = static_cast<std::size_t>(size * to) - first;
    bytes.replace(first, count, count, '\0');
    const fs::path file = directory / ("zeroed-" + whole.filename().string());
    std::ofstream(file, std::ios::binary) << bytes;
    return file;
  };
  const fs::path front = make("front.mp4", {"-i", clip.string(), "-c", "copy", "-movflags", "+faststart"});
  const fs::path mkv = make("plain.mkv", {"-i", clip.string(), "-c", "copy"});
  for (const fs::path& whole : {clip, front, mkv})
    for (const auto& [from, to] : {std::pair{0.6, 1.0}, std::pair{0.4, 0.7}})
      for (const auto format : {ExportFormat::Mp4H264, ExportFormat::MkvCopy}) {
        const Replaced result = replaceWith(zeroed(whole, from, to), 10.0, format);
        const std::string what = whole.filename().string() + (to < 1.0 ? " with a hole" : " with an empty end") +
                                 " as " + wam::exportFormatExtension(format) + ": " + result.status + result.error;
        expect(result.saved && result.kept, "zeros do not replace the earlier export: " + what);
        expect(result.notice == result.status && result.status.find("The source may be") != std::string::npos,
               "and the sheet and a notice say so: " + what);
      }
  // What is selected may be there all the same.
  const fs::path ts = make("plain.ts", {"-i", clip.string(), "-c:v", "mpeg2video", "-c:a", "ac3"});
  const fs::path seldom = directory / "seldom.srt";
  std::ofstream(seldom) << "1\n00:00:01,000 --> 00:00:02,000\none\n\n2\n00:00:09,000 --> 00:00:10,000\ntwo\n";
  const fs::path subtitled = make("subtitled.mkv", {"-i", clip.string(), "-i", seldom.string(), "-map",
      "0", "-map", "1", "-c", "copy", "-c:s", "srt"});
  for (const fs::path& whole : {clip, front, mkv, ts, subtitled})
    for (const auto format : {ExportFormat::Mp4H264, ExportFormat::MkvCopy}) {
      const Replaced result = replaceWith(zeroed(whole, 0.6, 1.0), 10.0, format, 5.0);
      expect(result.saved && !result.kept && result.notice.empty() && near(result.length, 5.0, 0.2),
             "a selection before the zeros is an ordinary export: " + whole.filename().string() + ": " +
                 result.status + result.error);
    }
  const Replaced hole = replaceWith(zeroed(ts, 0.4, 0.7), 10.0, ExportFormat::MkvCopy);
  expect(hole.saved && hole.kept && !hole.notice.empty(), "zeros inside a transport stream are noticed");

  // One spoiled packet is a blemish. Silence stored as it is is only zeros.
  std::string bytes = contents(front);
  bytes.replace(bytes.size() / 2, 200, 200, '\x5a');
  const fs::path spoiled = directory / "spoiled.mp4";
  std::ofstream(spoiled, std::ios::binary) << bytes;
  const fs::path quiet = make("quiet.mov", {"-i", clip.string(), "-f", "lavfi", "-i", "anullsrc=r=48000:cl=mono",
      "-map", "0:v", "-map", "1", "-c:v", "copy", "-c:a", "pcm_s16le", "-t", "10"});
  const fs::path black = make("black.mov", {"-f", "lavfi", "-i", "color=black:s=64x48:r=5:d=10", "-c:v", "r210"});
  for (const fs::path& whole : {spoiled, quiet, black})
    for (const auto format : {ExportFormat::Mp4H264, ExportFormat::MkvCopy}) {
      const Replaced result = replaceWith(whole, 10.0, format);
      expect(result.saved && !result.kept && result.notice.empty() && near(result.length, 10.0, 0.2),
             "an ordinary export: " + whole.filename().string() + ": " + result.status + result.error);
    }
}

// A copy starts at the keyframe before In, up to 10 s early here. That extra
// must not make up for what is missing at the end.
void copyCutShort() {
  const std::vector<std::string> clip = {"-f", "lavfi", "-i", "testsrc2=s=160x90:r=25:d=40",
      "-f", "lavfi", "-i", "sine=f=440:r=48000:d=40", "-c:v", "mpeg4", "-g", "250",
      "-sc_threshold", "1000000000", "-c:a", "aac", "-movflags", "+faststart"};
  for (const char* name : {"long.mp4", "long.mkv"}) {
    auto arguments = clip;
    if (std::string(name) == "long.mkv") arguments.resize(arguments.size() - 2);
    const fs::path whole = make(name, arguments);
    const fs::path cut = cutTo(whole, 0.75);
    const auto copy = [&](const fs::path& source, double in, double out) {
      EditOptions options;
      options.input = source;
      options.output = directory / "copy.mkv";
      options.format = ExportFormat::MkvCopy;
      options.in_seconds = in;
      options.out_seconds = out;
      return exportClip(options);
    };
    const Result all = copy(whole, 28.0, 38.0);
    expect(all.succeeded && near(duration(directory / "copy.mkv"), 18.0, 0.2),
           std::string("a whole file copies from its keyframe: ") + name + ": " + all.message);
    const Result missing = copy(cut, 28.0, 38.0);
    expect(!missing.succeeded, std::string("a copy that stops 8 s early is not saved: ") + name);
    expect(missing.message.find("past 0:29") != std::string::npos ||
               missing.message.find("past 0:30") != std::string::npos,
           std::string("the error names the source's own time: ") + name + ": " + missing.message);
    expect(copy(cut, 28.0, 29.0).succeeded,
           std::string("the part it says can be read copies: ") + name);
    expect(!copy(cut, 34.0, 38.0).succeeded,
           std::string("a copy with nothing after In is not saved: ") + name);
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

// The pitch of a file's first audio track, in Hz.
double pitch(const fs::path& file) {
  const std::string raw = contents(make("pitch.raw", {"-i", file.string(), "-map", "0:a:0",
      "-af", "aformat=sample_fmts=s16:sample_rates=8000:channel_layouts=mono", "-f", "s16le"}));
  int rises = 0, last = 0;
  for (std::size_t i = 0; i + 1 < raw.size(); i += 2) {
    const int sample = static_cast<std::int16_t>(
        static_cast<unsigned char>(raw[i]) | static_cast<unsigned char>(raw[i + 1]) << 8);
    if (last < 0 && sample >= 0) ++rises;
    if (sample != 0) last = sample;
  }
  return raw.empty() ? 0.0 : rises * 8000.0 / (static_cast<double>(raw.size()) / 2);
}

// The queue goes on to the next file while the save dialog is open.
void nextFile() {
  const auto tone = [](const char* name, const char* sine, const char* length) {
    return make(name, {"-f", "lavfi", "-i", std::string("testsrc2=s=160x90:r=25:d=") + length, "-f",
        "lavfi", "-i", std::string("sine=") + sine + ":d=" + length, "-c:v", "mpeg4", "-c:a", "aac"});
  };
  const fs::path first = tone("first.mp4", "440", "6"), second = tone("second.mp4", "880", "9");
  PlayerController controller;
  hold(controller, first, 6.0);
  controller.setTrimIn(1.0);
  controller.setTrimOut(4.0);
  controller.exportSelection();
  Access::resetTimeline(controller);
  hold(controller, second, 9.0);
  const fs::path out = directory / "first-wam.mp4";
  expect(exportFrom(controller, out) && near(duration(out), 3.0, 0.15) &&
             near(pitch(out), 440.0, 15.0),
         "the file and edits the dialog asked about are exported: " +
             controller.lastError().toStdString());
  // That answer is used up.
  controller.setExportFormat(static_cast<int>(ExportFormat::Gif));
  const fs::path next = directory / "second-wam.gif";
  expect(exportFrom(controller, next) && near(duration(next), 9.0, 0.2),
         "the next export is of the playing file: " + controller.lastError().toStdString());
}

// Every video packet's time, in order.
std::vector<double> pictureTimes(const fs::path& file) {
  std::istringstream lines(probe(file, "packet=pts_time", "v:0"));
  std::vector<double> times;
  for (double time; lines >> time;) times.push_back(time);
  std::sort(times.begin(), times.end());
  return times;
}

// When the picture turns from dark to bright.
std::vector<double> flashes(const fs::path& file) {
  const auto times = pictureTimes(file);
  const auto levels = brightness(file);
  expect(times.size() == levels.size(), "every packet decodes: " + file.string());
  std::vector<double> found;
  for (std::size_t i = 0; i < std::min(times.size(), levels.size()); ++i)
    if (levels[i] > 170 && (i == 0 || levels[i - 1] <= 170)) found.push_back(times[i]);
  return found;
}

// When a tone starts after at least a fifth of a second of silence, on the
// file's own clock.
std::vector<double> beeps(const fs::path& file) {
  constexpr int kRate = 8000;
  const std::string raw = contents(make("sound.raw",
      {"-copyts", "-i", file.string(), "-map", "0:a:0", "-af",
       "aresample=async=1:first_pts=0,aformat=sample_fmts=s16:sample_rates=8000:"
       "channel_layouts=mono", "-f", "s16le"}));
  std::vector<double> found;
  int quiet = kRate;
  for (std::size_t i = 0; i + 1 < raw.size(); i += 2) {
    const int sample = static_cast<std::int16_t>(
        static_cast<unsigned char>(raw[i]) | static_cast<unsigned char>(raw[i + 1]) << 8);
    if (std::abs(sample) < 2000) {
      ++quiet;
      continue;
    }
    if (quiet > kRate / 5) found.push_back(static_cast<double>(i / 2) / kRate);
    quiet = 0;
  }
  return found;
}

std::string text(const std::vector<double>& times) {
  std::ostringstream out;
  for (const double time : times) out << ' ' << time;
  return out.str();
}

void expectTimes(const std::vector<double>& found, const std::vector<double>& wanted,
                 double slack, const std::string& what) {
  bool same = found.size() == wanted.size();
  for (std::size_t i = 0; same && i < found.size(); ++i)
    same = near(found[i], wanted[i], slack);
  expect(same, what + ": wanted" + text(wanted) + ", found" + text(found));
}

// The hum under the beeps keeps this off FFmpeg 9.1's AAC encoder, which can
// spin for ever on digital silence.
constexpr char kBeepsAt4And8[] =
    "aevalsrc='0.004*sin(2*PI*220*t)+0.5*sin(2*PI*880*t)*(between(t,4,4.1)+"
    "between(t,8,8.1))':s=48000:d=12";

// 2. A recording that has new frames only when the screen changes: at 1 s it
// turns dim, at 4 and 8 s it flashes with a beep, and it is still otherwise.
void variableRate() {
  const fs::path silent = make("screen.mp4", {"-f", "lavfi", "-i",
      "color=black:s=160x90:r=10:d=12,"
      "drawbox=c=gray:t=fill:enable='between(t,0.95,3.95)',"
      "drawbox=c=white:t=fill:enable='between(t,3.95,4.45)+between(t,7.95,8.05)',"
      "select='eq(n,0)+eq(n,10)+eq(n,40)+eq(n,45)+eq(n,80)+eq(n,81)+eq(n,119)'",
      "-fps_mode", "vfr", "-c:v", "mpeg4", "-q:v", "2"});
  const fs::path screen = make("screen-sound.mp4", {"-i", silent.string(), "-f", "lavfi",
      "-i", kBeepsAt4And8, "-map", "0:v", "-map", "1:a", "-c:v", "copy", "-c:a", "aac"});
  EditOptions options;
  options.output = directory / "out.mp4";
  for (const fs::path& source : {silent, screen}) {
    const bool sound = source == screen;
    for (const double speed : {1.0, 2.0, 0.5}) {
      const std::string what = source.filename().string() + " at " + std::to_string(speed) + "x";
      options.input = source;
      options.speed = speed;
      options.in_seconds = 2.0;
      options.out_seconds = 6.0;
      auto result = exportClip(options);
      expect(result.succeeded, what + " exports: " + result.message);
      expect(near(duration(options.output), 4.0 / speed, 0.05), what + ": length is the selection's");
      expectTimes(flashes(options.output), {2.0 / speed}, 0.02, what + ": flash");
      if (sound) expectTimes(beeps(options.output), {2.0 / speed}, 0.03, what + ": beep");
      const auto times = pictureTimes(options.output);
      const auto levels = brightness(options.output);
      expect(!times.empty() && times.front() == 0.0 && levels.front() > 90 && levels.front() < 170,
             what + ": opens on the picture that was showing at In");

      // Nothing changes on screen in this selection at all.
      options.in_seconds = 5.0;
      options.out_seconds = 7.0;
      result = exportClip(options);
      expect(result.succeeded && near(duration(options.output), 2.0 / speed, 0.05),
             what + ": a still selection keeps its length");
      const auto still = brightness(options.output);
      expect(!still.empty() && *std::max_element(still.begin(), still.end()) < 60,
             what + ": a still selection shows nothing from after Out");
    }
    // The whole recording, to the end of its last held picture.
    options.speed = 1.0;
    options.in_seconds = 0.0;
    options.out_seconds = 12.0;
    expect(exportClip(options).succeeded && near(duration(options.output), 12.0, 0.05),
           source.filename().string() + ": exports whole");
    expectTimes(flashes(options.output), {4.0, 8.0}, 0.02, "whole recording: flashes");
  }

  EditOptions gif;
  gif.input = screen;
  gif.output = directory / "out.gif";
  gif.format = ExportFormat::Gif;
  gif.in_seconds = 2.0;
  gif.out_seconds = 6.0;
  expect(exportClip(gif).succeeded && near(duration(gif.output), 4.0, 0.15), "GIF length");
  expectTimes(flashes(gif.output), {2.0}, 0.07, "GIF flash");

  // Video that starts 1.5 s after the sound, untrimmed.
  const fs::path late = make("late.mp4", {"-f", "lavfi", "-i", kBeepsAt4And8, "-itsoffset", "1.5",
      "-f", "lavfi", "-i", "color=black:s=160x90:r=20:d=10,"
      "drawbox=c=white:t=fill:enable='between(t,2.49,2.6)+between(t,6.49,6.6)'",
      "-map", "1:v", "-map", "0:a", "-c:v", "mpeg4", "-c:a", "aac"});
  expectTimes(flashes(late), {4.0, 8.0}, 0.03, "the late fixture flashes on the beep");
  options.input = late;
  expect(exportClip(options).succeeded, "late video exports");
  expectTimes(flashes(options.output), {4.0, 8.0}, 0.06, "late video: flashes");
  expectTimes(beeps(options.output), {4.0, 8.0}, 0.03, "late video: beeps");

  // An ordinary clip keeps exactly its own frames.
  options.input = make("steady.mp4", {"-f", "lavfi", "-i", "testsrc2=s=160x90:r=60:d=5",
      "-c:v", "mpeg4"});
  options.in_seconds = 1.0;
  options.out_seconds = 3.0;
  expect(exportClip(options).succeeded && pictureTimes(options.output).size() == 120,
         "two seconds at 60 fps are 120 frames, not " +
             std::to_string(pictureTimes(options.output).size()));
}

// 3. Sound that drops out for a second, and sound that starts late.
void audioGap() {
  // 60 fps, because a faster export keeps the source's frame rate and FFmpeg
  // then shows a picture up to two frames late.
  const std::string picture =
      "color=black:s=160x90:r=60:d=12,"
      "drawbox=c=white:t=fill:enable='between(t,3.99,4.1)+between(t,7.99,8.1)'";
  const fs::path gap = make("gap.mkv", {"-f", "lavfi", "-i", picture, "-f", "lavfi", "-i",
      kBeepsAt4And8, "-af", "aselect='not(between(t,5,6))'", "-c:v", "mpeg4", "-c:a", "pcm_s16le"});
  const fs::path late = make("late-sound.mkv", {"-f", "lavfi", "-i", picture, "-ss", "2",
      "-f", "lavfi", "-i", kBeepsAt4And8, "-af", "asetpts=PTS+2/TB", "-c:v", "mpeg4",
      "-c:a", "pcm_s16le"});
  for (const fs::path& source : {gap, late}) {
    expectTimes(beeps(source), {4.0, 8.0}, 0.03, "the fixture beeps with its flashes");
    for (const double speed : {1.0, 2.0}) {
      for (const bool pitch : {true, false}) {
        for (const double in : {0.0, 1.0}) {
          EditOptions options;
          options.input = source;
          options.output = directory / "out.mp4";
          options.in_seconds = in;
          options.out_seconds = 12.0;
          options.speed = speed;
          options.preserve_pitch = pitch;
          const std::string what = source.filename().string() + " from " + std::to_string(in) +
              " at " + std::to_string(speed) + (pitch ? "x, pitch kept" : "x, pitch shifted");
          const auto result = exportClip(options);
          expect(result.succeeded, what + " exports: " + result.message);
          const std::vector<double> wanted = {(4.0 - in) / speed, (8.0 - in) / speed};
          expectTimes(flashes(options.output), wanted, 0.06, what + ": flashes");
          expectTimes(beeps(options.output), wanted, 0.06, what + ": beeps");
        }
      }
    }
  }
}

// 20. Beeps with nothing at all between them, which FFmpeg 9.1's AAC encoder
// never finished.
void silence() {
  const fs::path clip = make("silence.mkv", {"-f", "lavfi", "-i", "color=black:s=160x90:r=10:d=12",
      "-f", "lavfi", "-i",
      "aevalsrc='0.5*sin(2*PI*880*t)*(between(t,4,4.1)+between(t,8,8.1))':s=48000:d=12",
      "-c:v", "mpeg4", "-c:a", "pcm_s16le"});
  for (const double in : {0.5, 1.0, 1.3, 2.1}) {
    EditOptions options;
    options.input = clip;
    options.output = directory / "out.mp4";
    options.in_seconds = in;
    options.out_seconds = 12.0;
    wam::BackgroundJob job;
    require(job.startExport("export", ffmpeg, options), "export did not start");
    const bool ended = waitUntil([&] { return job.finished(); }, std::chrono::seconds(45));
    expect(ended, "an export of silence ends, from " + std::to_string(in));
    if (!ended) job.cancel();
    job.wait();
    if (ended) {
      expect(job.succeeded(), job.message());
      expectTimes(beeps(options.output), {4.0 - in, 8.0 - in}, 0.03, "beeps in silence");
    }
  }
}

// 4. Two audio tracks (440 and 880 Hz), subtitles and a font.
void tracks() {
  const fs::path captions = directory / "captions.srt";
  std::ofstream(captions) << "1\n00:00:01,000 --> 00:00:03,000\none\n\n"
                             "2\n00:00:08,000 --> 00:00:18,000\nlong\n\n"
                             "3\n00:00:14,000 --> 00:00:15,000\nthree\n";
  const std::vector<std::string> inputs = {"-f", "lavfi", "-i", "testsrc2=s=160x90:r=25:d=20",
      "-f", "lavfi", "-i", "sine=440:d=20", "-f", "lavfi", "-i", "sine=880:d=20", "-i",
      captions.string(), "-map", "0", "-map", "1", "-map", "2", "-map", "3", "-map", "3",
      "-c:v", "mpeg4", "-g", "25", "-c:a", "aac"};
  auto arguments = inputs;
  arguments.insert(arguments.end(), {"-c:s", "mov_text"});
  const fs::path mp4 = make("tracks.mp4", arguments);
  arguments = inputs;
  arguments.insert(arguments.end(), {"-c:s:0", "srt", "-c:s:1", "ass", "-attach",
      captions.string(), "-metadata:s:t", "mimetype=application/x-truetype-font"});
  const fs::path mkv = make("tracks.mkv", arguments);
  const fs::path out = directory / "out.mkv";

  const auto copies = [&](const fs::path& source, const std::string& codecs, const char* status) {
    const std::string what = "MKV copy of " + source.filename().string();
    PlayerController controller;
    hold(controller, source, 20.0);
    controller.setExportFormat(static_cast<int>(ExportFormat::MkvCopy));
    controller.setTrimIn(5.0);
    controller.setTrimOut(10.0);
    expect(exportFrom(controller, out), what + " saves: " + controller.lastError().toStdString());
    expect(controller.exportStatus() == QString::fromUtf8(status),
           what + ": status " + controller.exportStatus().toStdString());
    const std::string found = probe(out, "stream=codec_name");
    expect(found == codecs, what + ": tracks " + found);
    expect(near(duration(out), 5.0, 0.1), what + ": length " + std::to_string(duration(out)));
    std::istringstream times(probe(out, "packet=pts_time,duration_time", "s:0"));
    double start = 0.0, length = 0.0, extra = 0.0;
    expect(times >> start >> length && near(start, 3.0, 0.02) && near(length, 2.0, 0.02) &&
               !(times >> extra),
           what + ": the caption up at Out ends there, and later ones are gone");
  };
  copies(mp4, "mpeg4\naac\naac\nsubrip\nsubrip\n", "Saved out.mkv");
  copies(mkv, "mpeg4\naac\naac\nsubrip\nass\nttf\n", "Saved out.mkv");

  // An iPhone's spatial audio track, which Matroska cannot hold, must not cost
  // the rest of the copy.
  std::string bytes = contents(mp4);
  const auto details = bytes.rfind("esds");
  const auto entry = bytes.rfind("mp4a", details);
  require(entry != std::string::npos, "the second audio track's format is found");
  bytes.replace(details, 4, "dapa");
  bytes.replace(entry, 4, "apac");
  const fs::path spatial = directory / "spatial.mp4";
  std::ofstream(spatial, std::ios::binary) << bytes;
  copies(spatial, "mpeg4\naac\nsubrip\nsubrip\n",
         "Saved out.mkv. 1 audio track could not be kept in an MKV file.");
  // Nor may the formats only FFmpeg knows Matroska cannot hold.
  copies(make("old.mov", {"-i", mp4.string(), "-map", "0:v", "-map", "0:a", "-map", "0:a", "-map",
             "0:s", "-c", "copy", "-c:a:1", "pcm_f32be", "-c:a:2", "adpcm_ima_qt", "-c:a:3", "pcm_f32be"}),
         "mpeg4\naac\nsubrip\nsubrip\n",
         "Saved out.mkv. 3 audio tracks could not be kept in an MKV file.");
  // A copy with no sound left is not worth an earlier export.
  const fs::path deaf = make("deaf.mov", {"-i", mp4.string(), "-map", "0:v", "-map", "0:a", "-c", "copy",
      "-c:a:0", "pcm_f32be", "-c:a:1", "adpcm_ima_qt"});
  const Replaced silent = replaceWith(deaf, 20.0, ExportFormat::MkvCopy);
  expect(!silent.saved && silent.kept && silent.error.find("Choose MP4") != std::string::npos,
         "an MKV copy that would lose all sound is refused: " + silent.status + silent.error);
  const Replaced sounding = replaceWith(deaf, 20.0, ExportFormat::Mp4H264);
  expect(sounding.saved && !sounding.kept, "and MP4 takes it: " + sounding.error);

  for (const auto format : {ExportFormat::Mp4H264, ExportFormat::Mp4Hevc, ExportFormat::WebmVp9,
                            ExportFormat::MkvCopy}) {
    for (const int track : {0, 1}) {
      PlayerController controller;
      hold(controller, mkv, 20.0);
      Access::setActiveAudioTrack(controller, track);
      controller.setExportFormat(static_cast<int>(format));
      controller.setTrimIn(5.0);
      controller.setTrimOut(7.0);
      controller.setExportSpeed(format == ExportFormat::MkvCopy ? 2.0 : 1.0);
      const fs::path file = directory / (std::string("out") + wam::exportFormatExtension(format));
      const std::string what = "format " + std::to_string(static_cast<int>(format)) +
                               " playing track " + std::to_string(track);
      expect(exportFrom(controller, file), what + " saves: " + controller.lastError().toStdString());
      expect((pitch(file) > 660.0) == (track == 1),
             what + " exports the track that is playing: " + std::to_string(pitch(file)) + " Hz");
    }
  }
}

// 6. Chapters at 0, 8 and 14 s of a 20 s film. A clip must not report the
// film's length, and a chapter it has must be where the picture changes.
void chapters() {
  const fs::path marks = directory / "chapters.txt";
  std::ofstream(marks) << ";FFMETADATA1\n"
      "[CHAPTER]\nTIMEBASE=1/1\nSTART=0\nEND=8\ntitle=A\n"
      "[CHAPTER]\nTIMEBASE=1/1\nSTART=8\nEND=14\ntitle=B\n"
      "[CHAPTER]\nTIMEBASE=1/1\nSTART=14\nEND=20\ntitle=C\n";
  const fs::path film = make("film.mkv", {"-f", "lavfi", "-i", "testsrc2=s=160x90:r=25:d=20",
      "-f", "lavfi", "-i", "sine=440:d=20", "-i", marks.string(), "-map", "0", "-map", "1",
      "-map_chapters", "2", "-c:v", "mpeg4", "-g", "50", "-c:a", "aac"});
  struct Clip {
    double in, out, speed;
    std::vector<double> starts, copy_starts;
  };
  const Clip clips[] = {{0.0, 20.0, 1.0, {0.0, 8.0, 14.0}, {0.0, 8.0, 14.0}},
                        {0.0, 10.0, 1.0, {0.0, 8.0}, {0.0, 8.0}},
                        {5.0, 10.0, 1.0, {0.0, 3.0}, {}},
                        {5.0, 10.0, 2.0, {}, {}}};
  for (const auto format : {ExportFormat::Mp4H264, ExportFormat::Mp4Hevc, ExportFormat::WebmVp9,
                            ExportFormat::MkvCopy}) {
    for (const Clip& clip : clips) {
      EditOptions options;
      options.input = film;
      options.format = format;
      options.output = directory / (std::string("clip") + wam::exportFormatExtension(format));
      options.in_seconds = clip.in;
      options.out_seconds = clip.out;
      options.speed = clip.speed;
      const std::string what = "format " + std::to_string(static_cast<int>(format)) + ", " +
                               std::to_string(clip.in) + " to " + std::to_string(clip.out) +
                               " at " + std::to_string(clip.speed);
      const bool copy = wam::exportUsesStreamCopy(options);
      const auto result = exportClip(options);
      expect(result.succeeded, what + " exports: " + result.message);
      // A copy starts at the keyframe before In.
      const double length = (clip.out - clip.in) / clip.speed + (copy && clip.in > 0.0 ? 1.0 : 0.0);
      expect(near(duration(options.output), length, 0.1),
             what + ": length " + std::to_string(duration(options.output)));
      // An MP4's chapters are a track, whose length is what macOS reports.
      std::istringstream streams(probe(options.output, "stream=duration"));
      for (std::string value; std::getline(streams, value);)
        if (value != "N/A" && !value.empty())
          expect(near(std::stod(value), length, 0.1), what + ": a track lasts " + value);
      std::istringstream lines(probe(options.output, "chapter=start_time"));
      std::vector<double> starts;
      for (double start; lines >> start;) starts.push_back(start);
      expectTimes(starts, copy ? clip.copy_starts : clip.starts, 0.05, what + ": chapters");
    }
  }
}

// The brightness of a file's first picture in four corners, row by row.
std::vector<int> corners(const fs::path& file) {
  const std::string raw = contents(make("corners.raw", {"-i", file.string(), "-map", "0:v:0",
      "-vf", "scale=2:2:flags=area,format=gray", "-frames:v", "1", "-f", "rawvideo"}));
  std::vector<int> values;
  for (const char value : raw) values.push_back(static_cast<unsigned char>(value));
  return values;
}

// 7. View > Rotate and Flip, with and without a crop drawn on the result.
void turned() {
  // Corners from dark to bright: 1 2 / 3 4.
  const fs::path upright = make("corners.mp4", {"-f", "lavfi", "-i",
      "color=0x202020:s=160x96:r=10:d=1,drawbox=80:0:80:48:0x606060:fill,"
      "drawbox=0:48:80:48:0xa0a0a0:fill,drawbox=80:48:80:48:0xe0e0e0:fill",
      "-c:v", "mpeg4", "-q:v", "2"});
  const fs::path phone = make("phone.mp4", {"-display_rotation", "90", "-i", upright.string(),
      "-c", "copy"});
  const auto rank = [](int level) { return level < 64 ? 1 : level < 128 ? 2 : level < 192 ? 3 : 4; };
  using Picture = std::array<int, 4>;
  const auto check = [&](PlayerController& controller, const Picture& wanted, bool sideways,
                         const std::string& what) {
    const fs::path out = directory / ("turned" + controller.exportFileSuffix().toStdString());
    expect(exportFrom(controller, out), what + " saves: " + controller.lastError().toStdString());
    const std::string size = probe(out, "stream=width,height", "v:0");
    expect(size == (sideways ? "96\n160\n" : "160\n96\n"), what + ": size " + size);
    const auto levels = corners(out);
    expect(levels.size() == 4 && rank(levels[0]) == wanted[0] && rank(levels[1]) == wanted[1] &&
               rank(levels[2]) == wanted[2] && rank(levels[3]) == wanted[3],
           what + ": the exported corners are the ones on screen");
    // The corner chosen on screen is the corner exported.
    controller.setCrop(0.5, 0.0, 0.5, 0.5);
    expect(exportFrom(controller, out), what + " cropped saves");
    const auto cropped = corners(out);
    expect(cropped.size() == 4 && rank(cropped[0]) == wanted[1] && rank(cropped[3]) == wanted[1],
           what + ": a crop exports the part it was drawn on");
  };
  for (const fs::path& source : {upright, phone}) {
    for (int turns = 0; turns < 4; ++turns) {
      // A turn stored in the file only adds to the turn: no need for every flip.
      for (int flips = 0; flips < (source == phone ? 1 : 4); ++flips) {
        PlayerController controller;
        hold(controller, source, 1.0);
        controller.rotateVideo(turns);
        if (flips & 1) controller.flipVideo(true);
        if (flips & 2) controller.flipVideo(false);
        // The formats share the filters: each gets some of the sixteen.
        controller.setExportFormat(source == phone ? 0 : (turns + flips) % 5);
        Picture shown = {1, 2, 3, 4};
        // The phone's clip already plays turned to the left.
        for (int turn = 0; turn < turns + (source == phone ? 3 : 0); ++turn)
          shown = {shown[2], shown[0], shown[3], shown[1]};
        if (flips & 1) shown = {shown[1], shown[0], shown[3], shown[2]};
        if (flips & 2) shown = {shown[2], shown[3], shown[0], shown[1]};
        check(controller, shown, (turns + (source == phone ? 1 : 0)) % 2 == 1,
              source.filename().string() + " turned " + std::to_string(turns) + ", flips " +
                  std::to_string(flips) + ", format " + std::to_string(controller.exportFormat()));
      }
    }
  }
  PlayerController controller;
  controller.setExportFormat(static_cast<int>(ExportFormat::MkvCopy));
  int changes = 0;
  QObject::connect(&controller, &PlayerController::exportStreamCopiesChanged, [&] { ++changes; });
  const bool before = controller.exportStreamCopies();
  controller.flipVideo(true);
  expect(before && !controller.exportStreamCopies() && changes > 0,
         "the sheet hears that a flipped picture cannot be copied");
}

// 10. Pictures larger than the H.264 encoder takes.
void oversized() {
  const auto clip = [](int width, int height) {
    const std::string size = std::to_string(width) + "x" + std::to_string(height);
    return make("large-" + size + ".mp4", {"-f", "lavfi", "-i",
        "color=gray:s=" + size + ":r=5:d=1", "-c:v", "mpeg4"});
  };
  const auto open = [](PlayerController& controller, const fs::path& file, int width, int height) {
    hold(controller, file, 1.0);
    Access::setVideoFacts(controller, {{width, 1}, {height, 1}});
  };
  const auto saves = [](PlayerController& controller, const std::string& size, const char* what) {
    const fs::path out = directory / ("large" + controller.exportFileSuffix().toStdString());
    expect(controller.exportObstacle().isEmpty(), std::string(what) + ": nothing is in the way");
    expect(exportFrom(controller, out),
           std::string(what) + " saves: " + controller.lastError().toStdString());
    const std::string found = probe(out, "stream=width,height", "v:0");
    expect(found == size, std::string(what) + ": size " + found);
  };
  const auto refuses = [](PlayerController& controller, const QString& size, const char* what) {
    const fs::path out = directory / "refused.mp4";
    int asked = 0;
    const auto connection = QObject::connect(
        &controller, &PlayerController::exportSelectionRequested, [&] { ++asked; });
    controller.exportSelection();
    QObject::disconnect(connection);
    expect(asked == 0 && !exportFrom(controller, out) && !fs::exists(out),
           std::string(what) + " is refused before the save dialog");
    expect(controller.lastError().contains(size) &&
               controller.lastError().contains(QStringLiteral("HEVC")) &&
               controller.exportObstacle() == controller.lastError(),
           std::string(what) + ": the size and a preset that works are named: " +
               controller.lastError().toStdString());
  };
  const fs::path wide = clip(5120, 2880);
  PlayerController controller;
  open(controller, wide, 5120, 2880);
  refuses(controller, QStringLiteral("5120 × 2880"), "5K as H.264");
  int changes = 0;
  QObject::connect(&controller, &PlayerController::exportObstacleChanged, [&] { ++changes; });
  controller.setExportFormat(static_cast<int>(ExportFormat::Mp4Hevc));
  expect(changes > 0, "the sheet hears that HEVC takes it");
  saves(controller, "5120\n2880\n", "5K as HEVC");
  controller.setExportFormat(static_cast<int>(ExportFormat::MkvCopy));
  saves(controller, "5120\n2880\n", "5K copied");
  controller.setExportSpeed(2.0);
  refuses(controller, QStringLiteral("5120 × 2880"), "5K re-encoded into MKV");
  controller.setExportSpeed(1.0);
  controller.setExportFormat(static_cast<int>(ExportFormat::Mp4H264));
  controller.setCrop(0.0, 0.0, 0.8, 1.0);
  saves(controller, "4096\n2880\n", "5K cropped to 4096");
  // On its side, that crop takes from the short side.
  controller.rotateVideo(1);
  refuses(controller, QStringLiteral("2304 × 5120"), "5K turned on its side and cropped");

  PlayerController tall;
  open(tall, clip(2160, 4098), 2160, 4098);
  refuses(tall, QStringLiteral("2160 × 4098"), "a tall picture");
  PlayerController largest;
  open(largest, clip(4096, 2160), 4096, 2160);
  saves(largest, "4096\n2160\n", "4K as H.264");
}

// 11. Music whose only picture is its cover.
void coverArt() {
  const fs::path cover = make("cover.png", {"-f", "lavfi", "-i", "color=red:s=200x200:d=1",
      "-frames:v", "1"});
  const fs::path song = make("song.m4a", {"-f", "lavfi", "-i", "sine=440:d=6", "-i", cover.string(),
      "-map", "0", "-map", "1", "-c:a", "aac", "-c:v", "copy", "-disposition:v:0", "attached_pic"});
  for (const auto& [format, codec] : {std::pair{ExportFormat::Mp4H264, "aac\n"},
                                      std::pair{ExportFormat::Mp4Hevc, "aac\n"},
                                      std::pair{ExportFormat::WebmVp9, "opus\n"},
                                      std::pair{ExportFormat::MkvCopy, "aac\n"}}) {
    EditOptions options;
    options.input = song;
    options.format = format;
    options.output = directory / (std::string("song-out") + wam::exportFormatExtension(format));
    options.in_seconds = 1.0;
    options.out_seconds = 4.0;
    const std::string what = "music with a cover, format " + std::to_string(static_cast<int>(format));
    const auto result = exportClip(options);
    expect(result.succeeded, what + " exports: " + result.message);
    if (!result.succeeded) continue;
    expect(probe(options.output, "stream=codec_name") == codec, what + ": sound alone");
    expect(near(duration(options.output), 3.0, 0.1), what + ": length");
    expect(near(pitch(options.output), 440.0, 15.0), what + ": the song");
    // In further from the start than the selection is long.
    options.in_seconds = 4.0;
    options.out_seconds = 5.5;
    const auto late = exportClip(options);
    expect(late.succeeded && late.message.empty() && near(duration(options.output), 1.5, 0.1),
           what + ": a late part exports: " + late.message);
  }
}

// 12. Surround layouts, the first of them every AC-3 film's.
// A recording of three channels, the last one silent: an export has the picture
// and the sound of the one that plays, and a copy has no other channel's tracks.
void programs() {
  const auto picture = [](const char* size) {
    return std::vector<std::string>{"-f", "lavfi", "-i", std::string("testsrc2=r=25:d=6:s=") + size};
  };
  std::vector<std::string> arguments;
  for (const char* size : {"160x90", "320x180", "480x270"})
    for (const auto& argument : picture(size)) arguments.push_back(argument);
  arguments.insert(arguments.end(), {"-f", "lavfi", "-i", "sine=440:r=48000:d=6", "-map", "0", "-map", "3",
      "-map", "1", "-map", "3", "-map", "3", "-map", "2", "-c:v", "mpeg2video", "-g", "25", "-c:a:0", "mp2",
      "-c:a:1", "aac", "-c:a:2", "ac3", "-program", "st=0:st=1", "-program", "st=2:st=3:st=4", "-program", "st=5"});
  const fs::path input = make("channels.ts", arguments);
  const auto check = [&](int program, const std::string& sound, ExportFormat format, double in, const std::string& expected) {
    EditOptions options;
    options.input = input;
    options.program = program;
    options.audio_stream = sound;
    options.format = format;
    options.in_seconds = in;
    options.out_seconds = 4.0;
    options.output = directory / (std::string("channel") + wam::exportFormatExtension(format));
    const std::string what = "channel " + std::to_string(program) + " as " + options.output.filename().string();
    const auto result = exportClip(options);
    expect(result.succeeded, what + ": " + result.message);
    if (!result.succeeded) return;
    const std::string found = probe(options.output, "stream=codec_name,width");
    expect(found == expected, what + " has " + found);
  };
  for (const double in : {0.0, 1.5}) {
    check(2, "i:259", ExportFormat::Mp4H264, in, "h264\n320\naac\n");
    check(2, "i:259", ExportFormat::MkvCopy, in, "mpeg2video\n320\naac\nac3\n");
    check(2, "i:259", ExportFormat::Gif, in, "gif\n320\n");
    check(3, "p:3:a:0", ExportFormat::Mp4H264, in, "h264\n480\n");
    check(3, "p:3:a:0", ExportFormat::MkvCopy, in, "mpeg2video\n480\n");
  }
}

// A name that no stream has is an error, not a film without sound.
void wrongTrack() {
  EditOptions options;
  options.input = make("sound.mp4", {"-f", "lavfi", "-i", "testsrc2=s=160x90:r=10:d=1", "-f", "lavfi", "-i", "sine=440:d=1",
      "-c:v", "mpeg4", "-c:a", "aac"});
  options.out_seconds = 1.0;
  options.output = directory / "out.mp4";
  for (const char* stream : {"i:77", "a:5"}) {
    options.audio_stream = stream;
    const auto result = exportClip(options);
    expect(!result.succeeded && result.message.find("matches no streams") != std::string::npos,
           std::string("an export without the sound asked for fails: ") + stream + ": " + result.message);
  }
  options.audio_stream = "a:0";
  options.input = make("silent.mp4", {"-f", "lavfi", "-i", "testsrc2=s=160x90:r=10:d=1", "-c:v", "mpeg4"});
  expect(exportClip(options).succeeded, "a film that has none exports all the same");
}

void surround() {
  for (const auto& [layout, kept] : {std::pair{"5.1(side)", "6\n"}, std::pair{"5.1", "6\n"},
                                     std::pair{"7.1", "8\n"}, std::pair{"quad", "6\n"},
                                     std::pair{"4.0", "6\n"}, std::pair{"3.0", "2\n"},
                                     std::pair{"2.1", "2\n"}, std::pair{"stereo", "2\n"},
                                     std::pair{"mono", "1\n"}}) {
    EditOptions options;
    options.input = make("surround.mkv", {"-f", "lavfi", "-i", "testsrc2=s=160x90:r=10:d=2",
        "-f", "lavfi", "-i", "sine=440:r=48000:d=2", "-af",
        std::string("aformat=channel_layouts=") + layout, "-c:v", "mpeg4", "-c:a",
        // Matroska keeps only the number of channels; AC-3 itself says "side".
        std::string(layout) == "5.1(side)" ? "ac3" : "pcm_s16le"});
    options.format = ExportFormat::WebmVp9;
    options.output = directory / "surround.webm";
    options.out_seconds = 2.0;
    const auto result = exportClip(options);
    expect(result.succeeded, std::string(layout) + " exports as WebM: " + result.message);
    if (!result.succeeded) continue;
    const std::string channels = probe(options.output, "stream=channels", "a:0");
    expect(channels == kept, std::string(layout) + " keeps or mixes its channels: " + channels);
  }
}

// 20, for any other way an encoder can get stuck: stand-ins for FFmpeg that
// keep running, one getting nowhere and one slowly getting there.
void stalled() {
  const auto tool = [](const char* name, const std::string& encode) {
    const fs::path path = directory / name;
    std::ofstream(path) << "#!/bin/sh\ncase \"$*\" in\n*framecrc*) exit 0 ;;\n*-progress*)\n"
                        << encode << " ;;\n*) echo '  Duration: 00:00:02.00, start: 0' ;;\nesac\n";
    fs::permissions(path, fs::perms::owner_all);
    return path;
  };
  const auto finish = [](const fs::path& stand_in) {
    EditOptions options;
    options.input = directory / "clip.mp4";
    options.output = directory / "out.mp4";
    options.out_seconds = 2.0;
    options.stall_limit = std::chrono::seconds(5);
    wam::BackgroundJob job;
    require(job.startExport("export", stand_in, options), "export did not start");
    expect(waitUntil([&] { return job.finished(); }, std::chrono::seconds(60)),
           "the export ends: " + stand_in.filename().string());
    job.cancel();
    job.wait();
    return Result{job.succeeded(), job.message()};
  };
  const Result stuck = finish(tool("stuck", "while :; do printf 'frame=7\\ntotal_size=48\\n"
                                            "out_time_us=100\\nspeed=%s\\n' $((n+=1)); sleep 0.2; done"));
  expect(!stuck.succeeded && stuck.message.find("stopped making progress") != std::string::npos,
         "a stuck export says so: " + stuck.message);
  const Result slow = finish(tool("slow", "while [ $((n+=1)) -lt 40 ]; do printf 'frame=%s\\n' $n; "
                                          "sleep 0.2; done"));
  expect(slow.succeeded, "a slow export is left to finish: " + slow.message);

  // The drive hangs once the copy is made, when the source is looked at again.
  const fs::path hanging = directory / "hanging";
  std::ofstream(hanging) << "#!/bin/sh\ncase \"$*\" in *-copyts*) exec sleep 120 ;; esac\nexec '"
                         << ffmpeg.string() << "' \"$@\"\n";
  fs::permissions(hanging, fs::perms::owner_all);
  EditOptions options;
  options.input = make("clip.mp4", {"-f", "lavfi", "-i", "testsrc2=s=160x90:r=10:d=2", "-c:v", "mpeg4"});
  options.output = directory / "finished.mkv";
  options.format = ExportFormat::MkvCopy;
  options.out_seconds = 2.0;
  wam::BackgroundJob job;
  require(job.startExport("export", hanging, options), "export did not start");
  const bool ended = waitUntil([&] { return job.finished(); }, std::chrono::seconds(50));
  if (!ended) job.cancel();
  job.wait();
  expect(ended && job.succeeded() && !job.incomplete() && near(duration(options.output), 2.0, 0.1),
         "a finished copy is kept when the source cannot be looked at: " + job.message());
}

// 9. A name that belongs to another preset.
void fileType() {
  const fs::path clip = make("clip.mp4", {"-f", "lavfi", "-i", "testsrc2=s=160x90:r=10:d=1",
      "-c:v", "mpeg4"});
  PlayerController controller;
  hold(controller, clip, 1.0);
  controller.setExportFormat(static_cast<int>(ExportFormat::Gif));
  const fs::path wrong = directory / "wrong.mp4";
  expect(!exportFrom(controller, wrong) && !fs::exists(wrong) &&
             controller.lastError().contains(QStringLiteral("ending in .gif")),
         "a GIF is not saved as .mp4: " + controller.lastError().toStdString());
  for (const char* name : {"right.gif", "RIGHT.GIF", "plain"}) {
    const fs::path out = directory / name;
    expect(exportFrom(controller, out), std::string("a GIF saves as ") + name);
    const fs::path saved = out.has_extension() ? out : fs::path(out.string() + ".gif");
    expect(probe(saved, "stream=codec_name") == "gif\n", std::string("and is a GIF: ") + name);
  }
  controller.setExportFormat(static_cast<int>(ExportFormat::Mp4H264));
  expect(!exportFrom(controller, directory / "wrong.webm"), "an MP4 is not saved as .webm");
  expect(exportFrom(controller, directory / "movie.mov"), "an MP4 preset still saves a .mov");
}

// 21. Failures say what went wrong.
void failureReasons() {
  const auto fails = [](const EditOptions& options, const char* wanted, const char* what) {
    const auto result = exportClip(options);
    expect(!result.succeeded && result.message.find(wanted) != std::string::npos,
           std::string(what) + ": " + result.message);
  };
  EditOptions options;
  options.output = directory / "out.gif";
  options.format = ExportFormat::Gif;
  options.input = make("sound.m4a", {"-f", "lavfi", "-i", "sine=440:d=2", "-c:a", "aac"});
  fails(options, "no video to make a GIF from", "a GIF of music");
  options.format = ExportFormat::Mp4H264;
  options.output = directory / "out.mp4";
  options.input = directory / "notes.mp4";
  std::ofstream(options.input) << "not a video";
  fails(options, "source could not be opened", "a file that is not media");
  // Anything else is given in FFmpeg's words, without its addresses.
  options.input = make("small.mp4", {"-f", "lavfi", "-i", "color=s=160x90:r=5:d=1", "-c:v", "mpeg4"});
  options.crop = {0.0, 0.0, 0.02, 0.02};
  fails(options, "FFmpeg reported: ", "a crop too small to encode");

  // A real full disk: a small image, mounted where only this test looks.
  const fs::path image = directory / "small.dmg", disk = directory / "disk";
  require(run("/usr/bin/hdiutil", {"create", "-quiet", "-size", "2m", "-fs", "HFS+", image.string()}) &&
              run("/usr/bin/hdiutil", {"attach", "-quiet", "-nobrowse", "-noautoopen", "-mountpoint",
                                       disk.string(), image.string()}),
          "could not mount a small disk");
  std::ofstream(disk / "out.mp4") << "earlier export";
  PlayerController controller;
  hold(controller, make("busy.mp4", {"-f", "lavfi", "-i", "testsrc2=s=640x360:r=30:d=8,noise=alls=60:allf=t",
      "-c:v", "mpeg4", "-q:v", "4"}), 8.0);
  expect(!exportFrom(controller, disk / "out.mp4") &&
             controller.lastError().contains(QStringLiteral("disk is full")),
         "a full disk is named: " + controller.lastError().toStdString());
  expect(contents(disk / "out.mp4") == "earlier export", "the earlier export survives a full disk");
  expect(std::distance(fs::directory_iterator(disk), fs::directory_iterator()) <= 3,
         "nothing half-written is left on the full disk");
  expect(run("/usr/bin/hdiutil", {"detach", "-quiet", "-force", disk.string()}), "the disk detaches");
}

// 25. The MKV note after a retimed file is replaced by another.
void copyNote() {
  PlayerController controller;
  controller.setExportFormat(static_cast<int>(ExportFormat::MkvCopy));
  controller.setExportSpeed(2.0);
  bool told = controller.exportStreamCopies();
  QObject::connect(&controller, &PlayerController::exportStreamCopiesChanged,
                   [&] { told = controller.exportStreamCopies(); });
  Access::resetTimeline(controller);
  expect(controller.exportStreamCopies() && told, "the sheet hears that the next file can be copied");
}

// 29. GIFs from pictures whose pixels are not square, and from some that are.
void gifShape() {
  for (const auto& [size, shape, wanted] : {std::tuple{"720x576", "64/45", "640\n360\n1:1\n"},
                                            std::tuple{"720x480", "8/9", "640\n480\n1:1\n"},
                                            std::tuple{"352x288", "12/11", "384\n288\n1:1\n"},
                                            std::tuple{"1920x1080", "1", "640\n360\n1:1\n"},
                                            std::tuple{"320x180", "1", "320\n180\n1:1\n"},
                                            std::tuple{"1080x1920", "1", "640\n1138\n1:1\n"}}) {
    EditOptions options;
    options.input = make("shape.mp4", {"-f", "lavfi", "-i",
        std::string("testsrc2=r=5:d=1:s=") + size + ",setsar=" + shape, "-c:v", "mpeg4"});
    options.output = directory / "shape.gif";
    options.format = ExportFormat::Gif;
    expect(exportClip(options).succeeded, std::string(size) + " exports as a GIF");
    const std::string found = probe(options.output, "stream=width,height,sample_aspect_ratio", "v:0");
    expect(found == wanted, std::string(size) + " with pixels " + shape + " as a GIF: " + found);
  }
}

// Pictures that stay on the GPU come out as they do from FFmpeg's own decoder
// and filters, and when the GPU lets an export down, that is what makes it.
// `phone`: only the ways a phone can store a picture.
void onGpu(bool phone) {
  const fs::path calls = directory / "calls";
  // FFmpeg, except that `trouble` may come between on the GPU.
  const auto tool = [&](const std::string& trouble) {
    const fs::path path = directory / "tool";
    std::ofstream(path) << "#!/bin/sh\ncase \"$*\" in *-progress*) echo \"$*\" >> '" << calls.string()
                        << "' ;; esac\nfor last; do :; done\ncase \"$*\" in *-hwaccel*)\n" << trouble
                        << "\n;; esac\nexec '" << ffmpeg.string() << "' \"$@\"\n";
    fs::permissions(path, fs::perms::owner_all);
    return path;
  };
  const auto finish = [&](const fs::path& program, const EditOptions& options) {
    fs::remove(calls);
    wam::BackgroundJob job;
    require(job.startExport("export", program, options), "export did not start");
    job.wait();
    return Result{job.succeeded(), job.message()};
  };
  // "gpu", "memory", or both in that order, for the exports FFmpeg was asked for.
  const auto routes = [&] {
    std::string found;
    std::ifstream lines(calls);
    for (std::string line; std::getline(lines, line);)
      found += line.find("-hwaccel") != std::string::npos ? "gpu " : "memory ";
    return found;
  };
  const auto facts = [](const fs::path& file) {
    return probe(file, "stream=width,height,sample_aspect_ratio,color_range,color_space,nb_frames", "v:0") +
           probe(file, "packet=pts_time", "v:0");
  };
  EditOptions options;
  options.input = make("wide.mp4", {"-f", "lavfi", "-i", "testsrc2=s=720x576:r=25:d=3,setsar=64/45",
      "-f", "lavfi", "-i", "sine=f=440:r=48000:d=3", "-c:v", "h264_videotoolbox", "-allow_sw", "1", "-b:v", "6M",
      "-pix_fmt", "yuv420p", "-colorspace", "bt709", "-color_range", "tv", "-c:a", "aac"});
  const fs::path by_gpu = directory / "gpu.mp4", in_memory = directory / "memory.mp4";
  const auto sameBothWays = [&](const std::string& what) {
    options.output = by_gpu;
    expect(finish(tool(""), options).succeeded && routes() == "gpu ", "on the GPU:" + what + ": " + routes());
    options.output = in_memory;
    expect(finish(tool("echo '[h264 @ 0x1] [error] no' >&2; exit 1"), options).succeeded &&
               routes() == "gpu memory ",
           "a GPU that refuses is done without:" + what + ": " + routes());
    expect(facts(by_gpu) == facts(in_memory), "the same size, shape, tags and times:" + what + "\n" +
           facts(by_gpu) + "---\n" + facts(in_memory));
    const fs::path score = directory / "score.txt";
    require(run(ffmpeg, {"-v", "error", "-nostdin", "-y", "-i", by_gpu.string(), "-i", in_memory.string(),
                         "-lavfi", "[0:v][1:v]psnr=stats_file=" + score.string(), "-an", "-f", "null", "-"}),
            "could not compare the pictures");
    double worst = 100.0;
    std::ifstream lines(score);
    for (std::string line; std::getline(lines, line);)
      if (const auto at = line.find("psnr_y:"); at != std::string::npos)
        worst = std::min(worst, std::strtod(line.c_str() + at + 7, nullptr));
    expect(worst > 34.0, "the same pictures:" + what + ": " + std::to_string(worst));
  };
  const auto edit = [&](int rotation) {
    options.in_seconds = rotation ? 0.5 : 0.0;
    options.out_seconds = 2.5;
    options.speed = rotation ? 1.25 : 1.0;
    options.rotation = rotation;
    options.flip_horizontal = rotation == 90;
    options.flip_vertical = rotation == 270;
    options.crop = rotation ? wam::CropRect{0.1, 0.2, 0.5, 0.6} : wam::CropRect{};
  };
  for (const int rotation : {0, 90, 180, 270}) {
    if (phone) break;
    edit(rotation);
    sameBothWays(" turned " + std::to_string(rotation));
  }
  for (const char* turn : {"0", "90", "180", "270"}) {
    if (!phone) break;
    for (const bool mirrored : {false, true}) {
      const fs::path wide = directory / "wide.mp4";
      options.input = directory / "phone.mp4";
      std::vector<std::string> arguments = {"-v", "error", "-nostdin", "-y", "-display_rotation", turn};
      if (mirrored) arguments.push_back("-display_hflip");
      arguments.insert(arguments.end(), {"-i", wide.string(), "-c", "copy", options.input.string()});
      require(run(ffmpeg, arguments), "could not turn the clip");
      for (const int rotation : {0, 270}) {
        edit(rotation);
        options.out_seconds = options.in_seconds + 0.6;
        sameBothWays(std::string(" stored at ") + turn + (mirrored ? " mirrored" : "") +
                     ", turned " + std::to_string(rotation));
        expect(probe(by_gpu, "stream_side_data=rotation", "v:0").empty(), "and not turned twice");
      }
    }
  }
  if (phone) return;

  options = {};
  options.input = directory / "wide.mp4";
  options.output = directory / "out.mp4";
  options.out_seconds = 3.0;
  const std::string half = "'" + ffmpeg.string() + "' -v error -y -f lavfi -i testsrc2=d=1.5 \"$last\"; ";
  for (const auto& [trouble, what] : {
           std::pair{half + "exit 0", "a shorter file without a word"},
           std::pair{half + "echo '[h264 @ 0x1] [error] hardware accelerator failed to decode picture' >&2; "
                            "sleep 60; exit 0", "a picture that could not be decoded"},
           std::pair{half + "echo '[h264 @ 0x1] [warning] vt decoder cb: output image buffer is null: -12909' "
                            ">&2; exit 0", "a picture that went missing"},
           std::pair{half + "kill -9 $$", "a crash"}}) {
    const auto started = std::chrono::steady_clock::now();
    const Result result = finish(tool(trouble), options);
    expect(result.succeeded && result.message.empty() && routes() == "gpu memory " &&
               near(duration(options.output), 3.0, 0.1) &&
               std::chrono::steady_clock::now() - started < std::chrono::seconds(40),
           std::string("made again in memory after ") + what + ": " + routes() + result.message);
  }

  // FFmpeg could hang when its video encoder reached Out before the source had
  // been decoded to the end: nearly every time on the GPU, now and then off it.
  options.in_seconds = 0.21;
  options.out_seconds = 2.5;
  options.stall_limit = std::chrono::seconds(10);
  // Above twice the speed FFmpeg's own decoder is the faster one.
  for (const auto& [speed, route] : {std::pair{1.5, "gpu "}, std::pair{2.0, "gpu "}, std::pair{4.0, "memory "}})
    for (int i = 0; i < 4; ++i) {
      options.speed = speed;
      const Result result = finish(tool(""), options);
      expect(result.succeeded && routes() == route && near(duration(options.output), 2.29 / speed, 0.05),
             "a short part at speed ends: " + std::to_string(speed) + " " + routes() + result.message);
    }
  options.input = make("old.mpg", {"-f", "lavfi", "-i", "testsrc2=s=640x360:r=30:d=3", "-f", "lavfi", "-i",
      "sine=f=440:r=48000:d=3", "-c:v", "mpeg2video", "-q:v", "4", "-c:a", "mp2"});
  options.in_seconds = 0.0;
  options.out_seconds = 3.0;
  options.speed = 8.0;
  for (int i = 0; i < 4; ++i) {
    const Result result = finish(tool(""), options);
    expect(result.succeeded && routes() == "memory ", "and off it: " + routes() + result.message);
  }
  options = {};
  options.output = directory / "out.mp4";
  options.out_seconds = 3.0;

  // A keyframe a second, whatever the rate, so that a copy of the export starts
  // near In; in a slide show every twelve pictures, which is as close as it was.
  for (const auto& [rate, apart] : {std::pair{"60", 1.0}, std::pair{"25", 1.0}, std::pair{"4", 3.0}}) {
    options.input = make("rate.mp4", {"-f", "lavfi", "-i", std::string("testsrc2=s=320x180:d=7:r=") + rate,
        "-c:v", "h264_videotoolbox", "-allow_sw", "1", "-pix_fmt", "yuv420p"});
    options.out_seconds = 7.0;
    for (const auto format : {ExportFormat::Mp4H264, ExportFormat::Mp4Hevc}) {
      options.format = format;
      require(finish(ffmpeg, options).succeeded, "the clip exports");
      std::istringstream lines(probe(options.output, "packet=pts_time,flags", "v:0"));
      std::vector<double> keys;
      for (std::string time, flags; std::getline(lines, time) && std::getline(lines, flags);)
        if (flags.starts_with("K")) keys.push_back(std::stod(time));
      std::sort(keys.begin(), keys.end());
      double longest = 0.0;
      for (std::size_t i = 1; i < keys.size(); ++i) longest = std::max(longest, keys[i] - keys[i - 1]);
      expect(near(longest, apart, 0.06), std::string("keyframes at ") + rate + " a second: " +
             std::to_string(longest) + " s apart at most");
    }
  }
  options.format = ExportFormat::Mp4H264;
  options.out_seconds = 3.0;

  // A source cut short is judged by what FFmpeg's own decoder says of it.
  options.input = directory / "cut.mp4";
  require(run(ffmpeg, {"-v", "error", "-nostdin", "-y", "-i", (directory / "wide.mp4").string(), "-c", "copy",
                       "-movflags", "+faststart", options.input.string()}), "could not move the index");
  fs::resize_file(options.input, fs::file_size(options.input) / 2);
  const Result cut = finish(tool(""), options);
  expect(!cut.succeeded && cut.message.find("could not be read past") != std::string::npos &&
             routes() == "gpu memory ",
         "a source cut short is refused as ever: " + routes() + cut.message);
}

// An HDR source, in every preset and with both choices, decoded on the GPU and
// in memory. Judged by the file's tags and by how macOS shows it and the source.
void highDynamicRange() {
  constexpr int kWidth = 320, kHeight = 180;
  const auto difference = [](const std::vector<unsigned char>& a, const std::vector<unsigned char>& b) {
    if (a.empty() || a.size() != b.size()) return 255.0;
    double sum = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) sum += std::abs(a[i] - b[i]);
    return sum / static_cast<double>(a.size());
  };
  const fs::path calls = directory / "calls";
  const auto tool = [&](const std::string& trouble) {
    const fs::path path = directory / "tool";
    std::ofstream(path) << "#!/bin/sh\ncase \"$*\" in *-progress*) echo \"$*\" >> '" << calls.string()
                        << "' ;; esac\ncase \"$*\" in\n" << trouble << "\nesac\nexec '" << ffmpeg.string()
                        << "' \"$@\"\n";
    fs::permissions(path, fs::perms::owner_all);
    return path;
  };
  const auto finish = [&](const fs::path& program, const EditOptions& options) {
    wam::BackgroundJob job;
    require(job.startExport("export", program, options), "export did not start");
    job.wait();
    return Result{job.succeeded(), job.message()};
  };
  for (const std::string transfer : {"smpte2084", "arib-std-b67"}) {
    EditOptions options;
    // Colours above, and a ramp below that 8 bits cannot hold.
    options.input = make(transfer + ".mp4", {"-f", "lavfi", "-i",
        "testsrc2=s=640x360:r=24:d=1,format=yuv420p10le,geq=lum='if(lt(Y,260),64+(lum(X,Y)-64)*0.6,64+560*X/W)'"
        ":cb='if(lt(Y,260),512+(cb(X,Y)-512)*0.5,512)':cr='if(lt(Y,260),512+(cr(X,Y)-512)*0.5,512)',"
        "setparams=range=tv:color_primaries=bt2020:colorspace=bt2020nc:color_trc=" + transfer,
        "-c:v", "libx265", "-crf", "8", "-tag:v", "hvc1", "-x265-params",
        "log-level=none:hdr10=1:max-cll=1000,400:master-display=G(13250,34500)B(7500,3000)R(34000,16000)"
        "WP(15635,16450)L(10000000,1)"});
    options.out_seconds = 1.0;
    const auto source = shownPicture(options.input, kWidth, kHeight);
    require(!source.empty(), "macOS reads the HDR clip");
    // The same film with the whole range of values, and with its colours named
    // only by the MP4 and no longer by the picture's own data.
    const fs::path clip = options.input;
    const fs::path full = make(transfer + "-full.mp4", {"-i", clip.string(), "-vf", "scale=out_range=pc,format=yuv420p10le",
        "-c:v", "libx265", "-crf", "8", "-tag:v", "hvc1", "-x265-params",
        "log-level=none:hdr10=1:max-cll=1000,400:master-display=G(13250,34500)B(7500,3000)R(34000,16000)"
        "WP(15635,16450)L(10000000,1)"});
    const fs::path outside = make(transfer + "-outside.mp4", {"-i", clip.string(), "-c", "copy", "-bsf:v",
        "hevc_metadata=colour_primaries=2:transfer_characteristics=2:matrix_coefficients=2"});
    struct Preset { ExportFormat format; bool keep; const char* name; };
    for (const Preset preset : {Preset{ExportFormat::Mp4Hevc, true, "HEVC, kept"}, {ExportFormat::Mp4Hevc, false, "HEVC"},
                                {ExportFormat::Mp4H264, true, "H.264"}, {ExportFormat::MkvCopy, true, "MKV"},
                                {ExportFormat::WebmVp9, true, "WebM"}, {ExportFormat::Gif, true, "GIF"}}) {
      for (const auto& [input, gpu, kind] : {std::tuple{clip, true, ""}, std::tuple{clip, false, ", decoded in memory"},
                                             std::tuple{full, false, ", full range"},
                                             std::tuple{outside, false, ", named by the MP4"}}) {
        options.input = input;
        const std::string what = transfer + " as " + preset.name + kind;
        const bool kept = preset.keep && preset.format == ExportFormat::Mp4Hevc;
        const bool gif = preset.format == ExportFormat::Gif;
        options.format = preset.format;
        options.keep_hdr = preset.keep;
        options.flip_horizontal = preset.format == ExportFormat::MkvCopy;  // or it would be copied
        options.output = directory / (std::string("out") + wam::exportFormatExtension(preset.format));
        fs::remove(calls);
        const Result result = finish(tool(gpu ? "never) ;;" : "*-hwaccel*) exit 1 ;;"), options);
        expect(result.succeeded, what + " exports: " + result.message);
        const std::string log = contents(calls);
        const bool on_gpu = log.find("-hwaccel") != std::string::npos;
        expect(on_gpu == (preset.format != ExportFormat::WebmVp9 && !gif && input == clip) &&
                   std::count(log.begin(), log.end(), '\n') == (on_gpu && !gpu ? 2 : 1),
               what + " takes the route it should: " + log);
        if (!gif) {
          const std::string tags = probe(options.output, "stream=pix_fmt,color_space,color_transfer,color_primaries", "v:0");
          expect(tags == (kept ? "yuv420p10le\nbt2020nc\n" + transfer + "\nbt2020\n"
                               : std::string("yuv420p\nbt709\nbt709\nbt709\n")), what + " is tagged: " + tags);
          const std::string data = probe(options.output, "stream_side_data=side_data_type", "v:0") +
                                   probe(options.output, "frame_side_data=side_data_type", "v:0");
          expect((data.find("Mastering display metadata") != std::string::npos) == kept &&
                     (data.find("Content light level metadata") != std::string::npos) == kept,
                 what + (kept ? " keeps its HDR data: " : " has none left: ") + data);
        }
        // macOS reads neither WebM nor this MKV, so they are put into an MP4.
        fs::path seen = options.output;
        if (preset.format == ExportFormat::MkvCopy)
          seen = make("seen.mp4", {"-i", options.output.string(), "-vf", "hflip", "-c:v", "h264_videotoolbox",
                                   "-allow_sw", "1", "-q:v", "90"});
        else if (preset.format == ExportFormat::WebmVp9)
          seen = make("seen.mp4", {"-i", options.output.string(), "-c:v", "h264_videotoolbox", "-allow_sw", "1",
                                   "-q:v", "90"});
        std::vector<unsigned char> shown;
        if (gif) {
          const std::string raw = contents(make("seen.raw", {"-ss", "0.5", "-i", options.output.string(), "-frames:v", "1",
              "-vf", "scale=320:180:flags=area,format=rgb24", "-f", "rawvideo"}));
          shown.assign(raw.begin(), raw.end());
        } else {
          shown = shownPicture(seen, kWidth, kHeight);
        }
        // Of 255 levels. Handing over BT.709 in the camera's curve is 10 off,
        // and showing PQ as if it were BT.709 is 40.
        const double off = difference(source, shown);
        std::cout << what << ": " << off << " levels from the source on average\n";
        expect(off < (gif ? 9.0 : 4.0), what + " looks as the source does: " + std::to_string(off));
        if (kept) {
          const std::string raw = contents(make("ramp.raw", {"-i", options.output.string(), "-frames:v", "1", "-vf",
              "format=gray10le,crop=iw:1:0:320", "-f", "rawvideo"}));
          std::set<std::pair<char, char>> levels;
          for (std::size_t i = 0; i + 1 < raw.size(); i += 2) levels.insert({raw[i], raw[i + 1]});
          expect(levels.size() > 250, what + " has more levels than 8 bits: " + std::to_string(levels.size()));
        }
      }
    }
    options.input = clip;
    // A copy is a copy.
    options.format = ExportFormat::MkvCopy;
    options.flip_horizontal = false;
    options.output = directory / "copy.mkv";
    expect(finish(ffmpeg, options).succeeded &&
               probe(options.output, "stream=pix_fmt,color_transfer", "v:0") == "yuv420p10le\n" + transfer + "\n" &&
               probe(options.output, "frame_side_data=side_data_type", "v:0").find("Mastering") != std::string::npos,
           "a copy of " + transfer + " keeps it");
  }

  // All at once: a part of a phone's video at speed, turned, mirrored and cropped.
  // At this speed an ordinary picture is decoded in memory, but not this one.
  EditOptions phone;
  phone.input = directory / "phone.mp4";
  require(run(ffmpeg, {"-v", "error", "-nostdin", "-y", "-display_rotation", "90", "-i",
                       (directory / "arib-std-b67.mp4").string(), "-f", "lavfi", "-i", "sine=440:d=1", "-f", "lavfi",
                       "-i", "sine=880:d=1", "-map", "0:v", "-map", "1", "-map", "2", "-c:v", "copy", "-c:a", "aac",
                       phone.input.string()}),
          "could not turn the clip");
  phone.audio_stream = "a:1";
  phone.in_seconds = 0.1;
  phone.out_seconds = 0.9;
  phone.speed = 2.5;
  phone.rotation = 180;
  phone.flip_horizontal = true;
  phone.crop = {0.1, 0.2, 0.6, 0.5};
  for (const bool keep : {true, false}) {
    phone.format = ExportFormat::Mp4Hevc;
    phone.keep_hdr = keep;
    std::string facts[2];
    fs::path files[2];
    for (const bool gpu : {true, false}) {
      phone.output = files[gpu] = directory / (gpu ? "phone-gpu.mp4" : "phone-memory.mp4");
      fs::remove(calls);
      const Result result = finish(tool(gpu ? "never) ;;" : "*-hwaccel*) exit 1 ;;"), phone);
      expect(result.succeeded && contents(calls).find("-hwaccel") != std::string::npos,
             "HDR from a phone exports with every edit: " + result.message);
      // The second track, by how often it crosses zero.
      const std::string sound = contents(make("sound.raw", {"-i", phone.output.string(), "-vn", "-ac", "1", "-ar",
          "8000", "-af", "atrim=0.05:0.25", "-f", "s16le"}));
      int crossings = 0;
      for (std::size_t i = 3; i < sound.size(); i += 2) crossings += (sound[i] ^ sound[i - 2]) < 0;
      expect(near(crossings / 0.2 / 2.0, 880.0, 60.0), "with the sound asked for: " + std::to_string(crossings));
      facts[gpu] = probe(phone.output, "stream=width,height,pix_fmt,color_transfer,nb_frames", "v:0") +
                   probe(phone.output, "packet=pts_time", "v:0");
    }
    expect(facts[true] == facts[false] && facts[true].starts_with(keep ? "216\n320\nyuv420p10le\narib-std-b67\n"
                                                                        : "216\n320\nyuv420p\nbt709\n"),
           "the same on both routes: " + facts[true] + facts[false]);
    const double off = difference(shownPicture(files[true], kWidth, kHeight, 0.1),
                                  shownPicture(files[false], kWidth, kHeight, 0.1));
    expect(off < 2.0, "and the same picture: " + std::to_string(off));
  }

  // A recording of two channels, the first ordinary and the second in HDR: each
  // is exported by what it is, not by what the other one is.
  const fs::path channels = make("channels.ts", {"-f", "lavfi", "-i", "testsrc2=s=320x180:r=25:d=1", "-i",
      (directory / "smpte2084.mp4").string(), "-f", "lavfi", "-i", "sine=440:d=1", "-f", "lavfi", "-i", "sine=880:d=1",
      "-map", "0:v", "-map", "2", "-map", "1:v", "-map", "3", "-c:v:0", "h264_videotoolbox", "-allow_sw:v:0", "1",
      "-pix_fmt:v:0", "yuv420p", "-c:v:1", "copy", "-c:a", "aac", "-program", "st=0:st=1", "-program", "st=2:st=3"});
  const auto seen = shownPicture(directory / "smpte2084.mp4", kWidth, kHeight);
  EditOptions channel;
  channel.input = channels;
  channel.out_seconds = 1.0;
  channel.output = directory / "channel.mp4";
  for (const auto& [program, format, expected] : {
           std::tuple{1, ExportFormat::Mp4H264, "320\nyuv420p\nunknown\n"},
           std::tuple{1, ExportFormat::Mp4Hevc, "320\nyuv420p\nunknown\n"},
           std::tuple{2, ExportFormat::Mp4H264, "640\nyuv420p\nbt709\n"},
           std::tuple{2, ExportFormat::Mp4Hevc, "640\nyuv420p10le\nsmpte2084\n"}}) {
    channel.program = program;
    channel.audio_stream = "p:" + std::to_string(program) + ":a:0";
    channel.format = format;
    const std::string what = "channel " + std::to_string(program) + " as " + (format == ExportFormat::Mp4Hevc ? "HEVC" : "H.264");
    const Result result = finish(tool("never) ;;"), channel);
    const std::string found = result.succeeded ? probe(channel.output, "stream=width,pix_fmt,color_transfer", "v:0") : "";
    expect(found == expected, what + ": " + found + result.message);
    if (program == 2) {
      // The pattern moves, and a recording's clock is a picture off. Left as it
      // was, or converted twice, it would be 40.
      const double off = difference(seen, shownPicture(channel.output, kWidth, kHeight));
      expect(off < 12.0, what + " looks as it does on its own: " + std::to_string(off));
    }
  }

  // Dolby Vision profile 5, as FFmpeg describes it. Not exported, but copied.
  const fs::path dolby = tool(
      "*framecrc*) echo \"Input #0, mov, from 'a':\"; echo '  Stream #0:0[0x1](und): Video: hevc (Main 10) "
      "(dvh1 / 0x31687664), yuv420p10le(pc), 640x360, 24 fps (default)'; echo '    Side data:'; echo '      DOVI "
      "configuration record: version: 1.0, profile: 5, level: 6, rpu flag: 1, el flag: 0, bl flag: 1, compatibility "
      "id: 0, compression: 0'; exit 0 ;;");
  EditOptions options;
  options.input = directory / "smpte2084.mp4";
  options.out_seconds = 1.0;
  for (const auto format : {ExportFormat::Mp4H264, ExportFormat::Mp4Hevc, ExportFormat::Gif}) {
    options.format = format;
    options.output = directory / (std::string("dolby") + wam::exportFormatExtension(format));
    fs::remove(calls);
    const Result refused = finish(dolby, options);
    expect(!refused.succeeded && refused.message.find("Dolby Vision") != std::string::npos && !fs::exists(calls),
           "wrong colours are refused, not exported: " + refused.message);
  }
  options.format = ExportFormat::MkvCopy;
  options.output = directory / "dolby.mkv";
  expect(finish(dolby, options).succeeded, "and the film can still be copied");
}

const std::map<std::string, std::function<void()>> kCases = {
    {"hdr", highDynamicRange},
    {"wrong_track", wrongTrack},
    {"on_gpu", [] { onGpu(false); }},
    {"phone", [] { onGpu(true); }},
    {"cut_short", cutShort},
    {"copy_cut_short", copyCutShort},
    {"ends_early", endsEarly},
    {"trim_markers", trimMarkers},
    {"next_file", nextFile},
    {"variable_rate", variableRate},
    {"audio_gap", audioGap},
    {"silence", silence},
    {"tracks", tracks},
    {"chapters", chapters},
    {"turned", turned},
    {"oversized", oversized},
    {"cover_art", coverArt},
    {"surround", surround},
    {"programs", programs},
    {"stalled", stalled},
    {"file_type", fileType},
    {"failures", failureReasons},
    {"copy_note", copyNote},
    {"gif_shape", gifShape},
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
