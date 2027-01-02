// What CaptionService makes of real FFmpeg's audio extraction: argv[1] is the
// FFmpeg to use. The transcriber is a copy of this executable that keeps the
// WAV it was given, so the checks can look at the extracted audio.
#include "caption_service.hpp"
#include "jobs.hpp"
#include "support/expect.hpp"
#ifdef __APPLE__
#include "support/idle_sleep.hpp"
#endif
#include "support/process_wait.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::string readFile(const fs::path &path) {
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input), {}};
}

void writeFile(const fs::path &path, const std::string &contents) {
  std::ofstream(path, std::ios::binary) << contents;
}

int fakeWhisper(int argc, char **argv) {
  for (int i = 1; i + 1 < argc; ++i) {
    if (std::string(argv[i]) == "-f")
      fs::copy_file(argv[i + 1], std::getenv("WAM_CAPTION_TEST_WAV_COPY"),
                    fs::copy_options::overwrite_existing);
    if (std::string(argv[i]) == "-of")
      writeFile(std::string(argv[i + 1]) + ".srt",
                "1\n00:00:00,000 --> 00:00:01,000\nNew captions\n\n");
  }
  if (const char *release = std::getenv("WAM_CAPTION_TEST_RELEASE")) {
    std::cout << "[00:00:00.000 --> 00:00:01.000]  New captions" << std::endl;
    waitForFile(release, std::chrono::seconds(20));
  }
  return 0;
}

struct Fixture {
  fs::path root;
  fs::path ffmpeg;

  void generate(std::vector<std::string> arguments, const char *name) const {
    arguments.insert(arguments.begin(), {"-v", "error", "-nostdin", "-y"});
    arguments.push_back((root / name).string());
    wam::BackgroundJob job;
    require(job.start(name, {ffmpeg, std::move(arguments)}), "fixture start");
    job.wait();
    require(job.succeeded(), std::string("could not generate ") + name);
  }

  wam::CaptionRequest request(const char *input, const char *output) const {
    wam::CaptionRequest request;
    request.input = root / input;
    request.output_srt = root / output;
    request.tools = {ffmpeg, root / "fake-whisper", root / "model.bin"};
    request.options.prefer_apple = false;
    request.options.language = "en";
    return request;
  }

  wam::CaptionStatus caption(wam::CaptionRequest request) const {
    wam::CaptionService service;
    require(service.start(std::move(request)), "caption request refused");
    service.wait();
    return service.status();
  }
};

// The first 40% of `whole`, as a partly downloaded file is.
void cutShort(const fs::path &whole, const fs::path &cut) {
  const auto bytes = readFile(whole);
  writeFile(cut, bytes.substr(0, bytes.size() * 2 / 5));
}

void sourceCutShort(const Fixture &fixture) {
  const std::vector<std::string> media{
      "-f", "lavfi", "-i", "testsrc2=size=320x180:rate=25:duration=12",
      "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000:duration=12",
      "-c:v", "mpeg4", "-c:a", "aac"};
  auto mp4 = media;
  mp4.insert(mp4.end(), {"-movflags", "+faststart"});
  fixture.generate(mp4, "whole.mp4");
  fixture.generate(media, "whole.mkv");

  const auto whole = fixture.caption(fixture.request("whole.mp4", "whole.srt"));
  expect(whole.succeeded() && whole.warning.empty(), "a whole file has no warning");
  // The saved file is an ordinary one that others may read, as an export is;
  // the speech in the temporary folder (fakeWhisper's copy keeps its mode) is
  // nobody else's business.
  const auto mode = [&](const char *name) { return fs::status(fixture.root / name).permissions(); };
  expect(mode("whole.srt") == mode("whole.mp4"), "captions get the usual file permissions");
  expect(mode("extracted.wav") == (fs::perms::owner_read | fs::perms::owner_write),
         "the extracted speech stays private");

  // One damaged audio frame is not a missing end.
  auto damaged = readFile(fixture.root / "whole.mp4");
  for (std::size_t i = 0; i < 3000; ++i)
    damaged[damaged.size() / 2 + i] = static_cast<char>(i * 31);
  writeFile(fixture.root / "damaged.mp4", damaged);
  const auto usable = fixture.caption(fixture.request("damaged.mp4", "damaged.srt"));
  expect(usable.succeeded() && usable.warning.empty(),
         "a slightly damaged file is still captioned: " + usable.error);

  for (const char *extension : {".mp4", ".mkv"}) {
    const std::string name = std::string("cut") + extension;
    cutShort(fixture.root / (std::string("whole") + extension), fixture.root / name);
    const std::string fresh = name + ".srt", old = name + ".old.srt";
    const auto partial = fixture.caption(fixture.request(name.c_str(), fresh.c_str()));
    expect(partial.succeeded() && partial.warning.find("cut short") != std::string::npos,
           name + ": partial captions must not be called complete");
    writeFile(fixture.root / old, "good old captions");
    const auto replacing = fixture.caption(fixture.request(name.c_str(), old.c_str()));
    expect(!replacing.succeeded() && readFile(fixture.root / old) == "good old captions",
           name + ": partial captions must not replace existing ones");
  }
}

// Files that were cut but do not say so, and whole ones whose sound ends early.
void sourceEndsEarly(const Fixture &fixture) {
  fixture.generate({"-i", (fixture.root / "whole.mp4").string(), "-f", "lavfi", "-i",
                    "sine=frequency=880:sample_rate=48000:duration=20", "-map", "0", "-map", "1",
                    "-c:v", "copy", "-c:a", "aac"}, "dubbed.mp4");
  const auto captioned = [&](const std::string &name, double duration) {
    const std::string old = name + ".early.srt";
    writeFile(fixture.root / old, "good old captions");
    auto request = fixture.request(name.c_str(), old.c_str());
    request.duration = duration;
    const auto status = fixture.caption(std::move(request));
    const bool kept = readFile(fixture.root / old) == "good old captions";
    expect(status.succeeded() != kept, name + ": kept exactly when refused: " + status.error);
    return status.succeeded() && status.warning.empty();
  };
  expect(captioned("whole.mp4", 12.0), "a whole file is captioned");
  expect(captioned("dubbed.mp4", 20.0), "and one that another track makes longer");
  fixture.generate({"-i", (fixture.root / "whole.mp4").string(), "-c", "copy", "-output_ts_offset", "5"},
                   "later.mp4");
  expect(captioned("later.mp4", 17.0), "and one that starts late");

  for (const char *name : {"early.flac", "early.avi", "early.wav"}) {
    fixture.generate({"-i", (fixture.root / "whole.mp4").string(), "-c:a",
                      name == std::string("early.flac") ? "flac" : "pcm_s16le",
                      name == std::string("early.avi") ? "-c:v" : "-vn",
                      name == std::string("early.avi") ? "copy" : "-dn"}, name);
    cutShort(fixture.root / name, fixture.root / (std::string("cut-") + name));
    expect(!captioned(std::string("cut-") + name, 12.0), std::string("a cut file is found out: ") + name);
  }
  auto zeroed = readFile(fixture.root / "whole.mp4");
  std::fill(zeroed.begin() + static_cast<std::ptrdiff_t>(zeroed.size() * 3 / 5), zeroed.end(), '\0');
  writeFile(fixture.root / "zeroed.mp4", zeroed);
  expect(!captioned("zeroed.mp4", 12.0), "and one with zeros for an end");
}

// Whether the extracted audio (16 kHz mono 16-bit WAV) sounds at `seconds`.
bool soundsAt(const Fixture &fixture, double seconds) {
  const auto wav = readFile(fixture.root / "extracted.wav");
  const auto samples = wav.find("data");
  require(samples != std::string::npos, "extracted.wav has no samples");
  const auto at = samples + 8 + static_cast<std::size_t>(seconds * 16000) * 2;
  int peak = 0;
  for (auto i = at; i + 1 < wav.size() && i < at + 1600; i += 2)
    peak = std::max(peak, std::abs(int(std::int16_t(
        std::uint8_t(wav[i]) | std::uint16_t(std::uint8_t(wav[i + 1])) << 8))));
  return peak > 1000;
}

// Cue times are WAV times, so silence that is missing from the WAV makes every
// later caption early.
void audioTimeline(const Fixture &fixture) {
  const std::vector<std::string> video{
      "-f", "lavfi", "-i", "testsrc2=size=320x180:rate=25:duration=8"};
  auto late = video;
  late.insert(late.end(), {"-itsoffset", "2", "-f", "lavfi", "-i",
                           "sine=sample_rate=48000:duration=4", "-c:v", "mpeg4", "-c:a", "aac"});
  fixture.generate(late, "late.mp4");
  require(fixture.caption(fixture.request("late.mp4", "late.srt")).succeeded(), "late audio");
  expect(!soundsAt(fixture, 1) && soundsAt(fixture, 3) && soundsAt(fixture, 5.5),
         "audio that starts late keeps its place");

  auto gap = video;
  gap.insert(gap.end(), {"-f", "lavfi", "-i", "sine=sample_rate=48000:duration=8",
                         "-af", "aselect=not(between(t\\,3\\,5))", "-c:v", "mpeg4", "-c:a", "aac"});
  fixture.generate(gap, "gap.mkv");
  require(fixture.caption(fixture.request("gap.mkv", "gap.srt")).succeeded(), "gapped audio");
  expect(soundsAt(fixture, 2) && !soundsAt(fixture, 4) && soundsAt(fixture, 7.5),
         "a gap in the audio stays a gap");
}

void chosenAudioTrack(const Fixture &fixture) {
  fixture.generate({"-f", "lavfi", "-i", "anullsrc=sample_rate=48000:duration=4",
                    "-f", "lavfi", "-i", "sine=sample_rate=48000:duration=4",
                    "-map", "0:a", "-map", "1:a", "-c:a", "aac"}, "tracks.mp4");
  auto request = fixture.request("tracks.mp4", "tracks.srt");
  request.audio_stream = "i:2"; // As the file numbers it.
  require(fixture.caption(request).succeeded(), "second audio track");
  expect(soundsAt(fixture, 2), "the chosen audio track is the one captioned");
}

void noAudioTrack(const Fixture &fixture) {
  fixture.generate({"-f", "lavfi", "-i", "testsrc2=size=320x180:rate=25:duration=2",
                    "-c:v", "mpeg4"}, "silent.mp4");
  const auto status = fixture.caption(fixture.request("silent.mp4", "silent.srt"));
  expect(!status.succeeded() && status.error.find("no audio track") != std::string::npos &&
             status.error.find("FFmpeg") == std::string::npos,
         "a video without sound gets a plain message: " + status.error);
}

// A long job shows how far it is, and an idle Mac does not sleep through it.
void longJob(const Fixture &fixture) {
  fixture.generate({"-f", "lavfi", "-i", "sine=sample_rate=48000:duration=4", "-c:a", "aac"}, "long.mp4");
  const auto release = fixture.root / "release";
  setenv("WAM_CAPTION_TEST_RELEASE", release.c_str(), 1);
  wam::CaptionService service;
  require(service.start(fixture.request("long.mp4", "long.srt")), "caption request refused");
  std::string message;
  expect(waitUntil([&] {
           message = service.status().message;
           return message.find("(24%)") != std::string::npos ||  // AAC pads the end.
                  message.find("(25%)") != std::string::npos;
         }, std::chrono::seconds(10)),
         "one second of four is a quarter: " + message);
#ifdef __APPLE__
  expect(preventsIdleSleep(), "an idle Mac stays awake while captions are made");
#endif
  writeFile(release, "go");
  service.wait();
  unsetenv("WAM_CAPTION_TEST_RELEASE");
  expect(service.succeeded(), "the long job ends well: " + service.status().error);
#ifdef __APPLE__
  expect(!preventsIdleSleep(), "an idle Mac may sleep once they are saved");
#endif
}

} // namespace

// The text of a subtitle track only mpv plays, counted as mpv lists them.
void subtitleStreams(const Fixture &fixture) {
  writeFile(fixture.root / "one.srt", "1\n00:00:00,000 --> 00:00:01,000\nUno\n\n");
  writeFile(fixture.root / "two.srt", "1\n00:00:00,500 --> 00:00:01,000\nDos\n\n");
  fixture.generate({"-f", "lavfi", "-i", "anullsrc=d=1", "-i", (fixture.root / "one.srt").string(), "-i",
                    (fixture.root / "two.srt").string(), "-map", "0", "-map", "1", "-map", "2",
                    // No encoder delay: a default of libvorbis moves every time by 3 ms.
                    "-c:a", "pcm_s16le", "-c:s", "ass"}, "two.mkv");
  const wam::detail::CancellationFlag running;
  const auto text = wam::readSubtitleStream(fixture.root / "two.mkv", "s:1", running);
  expect(text.find("00:00:00,500 --> 00:00:01,000") != std::string::npos && text.find("Dos") != std::string::npos &&
             text.find("Uno") == std::string::npos, "the second track's text, with its times: " + text);
  std::string error;
  try {
    static_cast<void>(wam::readSubtitleStream(fixture.root / "two.mkv", "s:2", running));
  } catch (const std::exception &exception) {
    error = exception.what();
  }
  expect(!error.empty(), "a track that is not there is an error");
  wam::detail::CancellationFlag stopped;
  stopped.request();
  expect(wam::readSubtitleStream(fixture.root / "two.mkv", "s:1", stopped).empty(), "a cancel ends it");
}

int main(int argc, char **argv) {
  if (fs::path(argv[0]).filename() == "fake-whisper")
    return fakeWhisper(argc, argv);
  if (argc != 2)
    return 2;
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const Fixture fixture{fs::temp_directory_path() /
                            ("wam-caption-extraction-" + std::to_string(stamp)),
                        argv[1]};
  fs::create_directories(fixture.root);
  fs::copy_file(fs::absolute(argv[0]), fixture.root / "fake-whisper");
  writeFile(fixture.root / "model.bin", "model");
  setenv("WAM_CAPTION_TEST_WAV_COPY", (fixture.root / "extracted.wav").c_str(), 1);

  sourceCutShort(fixture);
  sourceEndsEarly(fixture);
  audioTimeline(fixture);
  chosenAudioTrack(fixture);
  noAudioTrack(fixture);
  subtitleStreams(fixture);
  longJob(fixture);

  fs::remove_all(fixture.root);
  if (failures == 0)
    std::cout << "caption extraction checks passed\n";
  return failures == 0 ? 0 : 1;
}
