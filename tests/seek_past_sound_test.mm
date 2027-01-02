// Seeks to where the sound of a file has ended and its picture goes on. There
// is nothing to hear from there, so the sound has ended before it began, and
// silence goes on to the end of the picture. Takes any number of files with a
// shorter sound; the extension says which source reads one.
#include "media/native_media_dispatcher.hpp"
#include "platform/macos/avfoundation_media_source.hpp"
#include "platform/macos/libavformat_media_source.hpp"
#include "platform/macos/matroska_media_source.hpp"
#include "platform/macos/mpegts_media_source.hpp"
#include "support/expect.hpp"
#include "support/seeks_by_reader.hpp"

#include <memory>
#include <optional>
#include <string>

namespace {
using namespace wam::macos;
using namespace wam::media;

std::unique_ptr<MediaSource> sourceFor(const std::string& path) {
  if (path.ends_with(".mkv")) return std::make_unique<MatroskaMediaSource>();
  if (path.ends_with(".ts")) return std::make_unique<MpegTsMediaSource>();
  if (path.ends_with(".flv")) return std::make_unique<LibavformatMediaSource>();
  return std::make_unique<AVFoundationMediaSource>();
}

double seconds(MediaTime time) { return mediaTimeSeconds(time).value_or(-1); }

void check(const std::string& path, bool byReader = false) {
  const std::string name = path.substr(path.rfind('/') + 1) + (byReader ? " by reader: " : ": ");
  std::optional<SeeksByReader> reader;
  if (byReader) reader.emplace();
  auto source = sourceFor(path);
  MediaSourceOpenOptions options;
  options.selection.requireVideo = options.selection.requireAudio = true;
  REQUIRE(source->armOperation(1));
  const auto opened = source->openLocalFile(path, options, 1);
  REQUIRE_DETAIL(opened.status == MediaSourceOpenStatus::Ready, name + opened.error);
  const auto& file = *opened.descriptor;
  const double soundEnd = seconds(findMediaTrack(file, *file.selectedAudio)->duration);
  const double pictureEnd = seconds(findMediaTrack(file, *file.selectedVideo)->duration);
  expect(pictureEnd - soundEnd > 1.5, name + "its sound is shorter: " + std::to_string(soundEnd) + " of " +
                                          std::to_string(pictureEnd) + " s");
  const double ceiling = seconds(presentableSeekCeiling(file));
  expect(ceiling > pictureEnd - 0.05 && ceiling <= pictureEnd,
         name + "a seek reaches to the end of the picture: " + std::to_string(ceiling) + " s");

  MediaGeneration generation = 1;
  // Into the silence, back into the sound, to its very end, and once more.
  for (const double target : {soundEnd + 0.01, soundEnd + 0.8, 0.5, soundEnd - 0.3, soundEnd - 0.1, soundEnd - 0.03,
                              soundEnd - 0.004, pictureEnd - 0.1}) {
    const bool silent = target >= soundEnd;
    const std::string where = name + "to " + std::to_string(target) + " s: ";
    const MediaTime exact{static_cast<std::int64_t>(target * 4096), 4096};
    REQUIRE(source->armOperation(++generation));
    const auto sought = source->seek({generation, exact, MediaSeekMode::Accurate});
    expect(sought.accepted, where + sought.error);
    if (!sought.accepted) return;
    expect(seconds(sought.audioWindow.presentationStart) >= seconds(exact) &&
               seconds(sought.audioWindow.presentationStart) < seconds(exact) + 0.001,
           where + "the clock starts there");
    // A key picture every second: nothing before the last one is worth decoding.
    expect(!silent || seconds(exact) - seconds(sought.actualDecodeStart) <= 1.1,
           where + "it starts at " + std::to_string(seconds(sought.actualDecodeStart)) + " s");
    unsigned sounds = 0;
    bool soundOver = false, covered = false;
    for (;;) {
      const auto read = source->readNext(generation);
      if (const auto* failed = std::get_if<MediaSourceFailure>(&read)) {
        expect(false, where + failed->error);
        return;
      }
      if (std::holds_alternative<MediaSourceExhausted>(read)) break;
      if (const auto* end = std::get_if<MediaEndOfStream>(&read)) soundOver |= end->track == *file.selectedAudio;
      const auto* sample = std::get_if<MediaSample>(&read);
      if (sample == nullptr) continue;
      if (sample->kind == MediaSampleKind::EncodedAudio) {
        ++sounds;
      } else if (!sample->decodeOnly) {
        covered |= seconds(sample->presentationTime) <= seconds(exact) &&
                   seconds(sample->presentationTime) + seconds(sample->duration) > seconds(exact);
      }
    }
    expect(silent ? sounds == 0 : sounds > 0, where + std::to_string(sounds) + " sounds");
    expect(soundOver, where + "its sound ends");
    expect(covered, where + "the picture there comes");
  }
}
}  // namespace

int main(int argc, char** argv) {
  REQUIRE(argc > 1);
  for (int i = 1; i != argc; ++i) {
    @autoreleasepool {
      check(argv[i]);
      if (std::string(argv[i]).ends_with(".mp4")) check(argv[i], true);
    }
  }
  return failures ? 1 : 0;
}
