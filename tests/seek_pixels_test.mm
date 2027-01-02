// Every picture of a file, reached by a seek, has the pixels it has when the
// file is decoded from its start without a break. One source and one decoder
// serve all seeks, in an order that jumps about the file, so nothing an
// earlier seek left behind may show. Takes any number of files; the extension
// says which source reads one.
#include "bounded_frame_queue.hpp"
#include "platform/macos/avfoundation_media_source.hpp"
#include "platform/macos/core_media_time.hpp"
#include "platform/macos/libavformat_media_source.hpp"
#include "platform/macos/matroska_media_source.hpp"
#include "platform/macos/mpegts_media_source.hpp"
#include "platform/macos/video_decode_lane.hpp"
#include "support/expect.hpp"

#import <CoreVideo/CoreVideo.h>

#include <algorithm>
#include <chrono>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace wam::macos;
using namespace wam::media;

struct Earlier {
  bool operator()(MediaTime a, MediaTime b) const {
    return compareMediaTime(a, b) == MediaTimeOrder::Less;
  }
};
using Pictures = std::map<MediaTime, std::uint64_t, Earlier>;

std::uint64_t pixelHash(CVPixelBufferRef pixels) {
  std::uint64_t hash = 1469598103934665603ULL;
  REQUIRE(CVPixelBufferLockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess);
  REQUIRE(CVPixelBufferGetPlaneCount(pixels) == 2);
  const OSType format = CVPixelBufferGetPixelFormatType(pixels);
  const bool deep = format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
                    format == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;
  for (std::size_t plane = 0; plane != 2; ++plane) {
    const auto* row = static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixels, plane));
    REQUIRE(row != nullptr);
    for (std::size_t y = 0; y != CVPixelBufferGetHeightOfPlane(pixels, plane);
         ++y, row += CVPixelBufferGetBytesPerRowOfPlane(pixels, plane)) {
      for (std::size_t x = 0; x != CVPixelBufferGetWidth(pixels) * (deep ? 2U : 1U); ++x) {
        hash = (hash ^ row[x]) * 1099511628211ULL;
      }
    }
  }
  CVPixelBufferUnlockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly);
  return hash;
}

std::unique_ptr<MediaSource> sourceFor(const std::string& path) {
  if (path.ends_with(".mkv")) return std::make_unique<MatroskaMediaSource>();
  if (path.ends_with(".ts")) return std::make_unique<MpegTsMediaSource>();
  if (path.ends_with(".flv")) return std::make_unique<LibavformatMediaSource>();
  return std::make_unique<AVFoundationMediaSource>();
}

class Player {
 public:
  explicit Player(const char* path) : source(sourceFor(path)) {
    MediaSourceOpenOptions options;
    options.selection.requireVideo = true;
    REQUIRE(source->armOperation(1));
    auto opened = source->openLocalFile(path, options, 1);
    REQUIRE_DETAIL(opened.status == MediaSourceOpenStatus::Ready, opened.error);
    descriptor = opened.descriptor;
    std::string error;
    REQUIRE_DETAIL(decoder.configure(
        videoStreamConfigurationFor(*findMediaTrack(*descriptor, *descriptor->selectedVideo), 1),
        queue, &error), error);
  }

  void seek(MediaTime target) {
    REQUIRE(source->armOperation(++generation));
    const auto sought = source->seek({generation, target, MediaSeekMode::Accurate});
    REQUIRE_DETAIL(sought.accepted, sought.error);
    decoder.flush(generation);
  }

  // Decodes as the consumer does, handing each output picture to `take` in
  // presentation order until it returns false. `begins` sees every sample.
  template <typename Take, typename Begins>
  void play(Take&& take, Begins&& begins) {
    std::optional<MediaTime> start;
    std::string error;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    const auto drain = [&](bool ended) {
      for (;;) {
        const auto progress = ended ? decoder.drainEndOfStream(generation, &error)
                                    : decoder.drainPresentation(generation, &error);
        REQUIRE_DETAIL(progress != VideoDecodeDrainProgress::Failed, error);
        while (auto frame = queue.tryTake()) {
          if (!take(*exactMediaTime(frame->timing().presentationTime),
                    *exactMediaTime(frame->timing().duration), pixelHash(frame->pixelBuffer()))) {
            return false;
          }
        }
        if (progress == VideoDecodeDrainProgress::Done) return false;
        if (progress == VideoDecodeDrainProgress::Quiescing) {
          if (!ended) return true;
          std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        REQUIRE(std::chrono::steady_clock::now() < deadline);
      }
    };
    for (;;) {
      auto read = source->readNext(generation);
      if (const auto* failed = std::get_if<MediaSourceFailure>(&read)) REQUIRE_DETAIL(false, failed->error);
      if (std::holds_alternative<MediaSourceExhausted>(read)) break;
      const auto* sample = std::get_if<MediaSample>(&read);
      if (sample == nullptr || sample->kind != MediaSampleKind::EncodedVideo) continue;
      if (!start) start = sample->presentationTime;
      if (leadingPictureBeforeGenerationStart(sample->presentationTime, sample->keyFrame, start)) continue;
      begins(*sample);
      const auto native = sample->payload.borrowNative<NativePayloadKind::CoreMediaSampleBuffer>();
      const auto buffer = static_cast<CMSampleBufferRef>(const_cast<void*>(native->opaqueAddress()));
      VideoDecodeSubmitResult result;
      while ((result = decoder.submitCMSampleBuffer(buffer, generation, &error, sample->neverShown)) ==
             VideoDecodeSubmitResult::Backpressure) {
        if (!drain(false)) return;
        std::this_thread::sleep_for(std::chrono::microseconds(100));
      }
      REQUIRE_DETAIL(result == VideoDecodeSubmitResult::Accepted, error);
      if (!drain(false)) return;
    }
    static_cast<void>(decoder.beginEndOfStream(generation, &error));
    static_cast<void>(drain(true));
  }

  std::unique_ptr<MediaSource> source;
  std::shared_ptr<const MediaSourceDescriptor> descriptor;
  wam::test::BoundedFrameQueue queue{2, 1};
  VideoDecodeLane decoder;
  MediaGeneration generation{1};
};

void check(const char* path) {
  const std::string name = std::string(path).substr(std::string(path).rfind('/') + 1);
  Pictures truth;
  std::vector<MediaTime> starts;
  Player whole(path);
  whole.play([&](MediaTime start, MediaTime, std::uint64_t hash) { truth[start] = hash; return true; },
             [&](const MediaSample& sample) { starts.push_back(sample.presentationTime); });
  const bool reordered = !std::is_sorted(starts.begin(), starts.end(), Earlier{});
  std::sort(starts.begin(), starts.end(), Earlier{});
  std::set<std::uint64_t> distinct;
  for (const auto& picture : truth) distinct.insert(picture.second);
  REQUIRE(starts.size() > 60 && distinct.size() > truth.size() * 9 / 10);

  Player seeker(path);
  unsigned wrongPicture = 0, wrongPixels = 0, sought = 0, undecodable = 0;
  for (std::size_t i = 0; i != starts.size(); ++i) {
    const MediaTime begins = starts[i * 37 % starts.size()];
    // Inside the picture, and on a grid that is not the track's.
    const auto target = addMediaTime(begins, {1, 997});
    if (!target || target->value < 0 ||
        compareMediaTime(*target, seeker.descriptor->duration) != MediaTimeOrder::Less) continue;
    ++sought;
    seeker.seek(*target);
    std::optional<MediaTime> shown;
    std::uint64_t pixels = 0;
    seeker.play([&](MediaTime start, MediaTime duration, std::uint64_t hash) {
      const auto end = addMediaTime(start, duration);
      if (!end || !Earlier{}(*target, *end)) return true;  // ended before the target
      shown = start;
      pixels = hash;
      return false;
    }, [](const MediaSample&) {});
    // Pictures a splice cut off from their references are in no decode.
    const bool decodable = truth.contains(begins);
    undecodable += !decodable;
    wrongPicture += decodable && (!shown || compareMediaTime(*shown, begins) != MediaTimeOrder::Equal);
    wrongPixels += shown && truth.contains(*shown) && truth[*shown] != pixels;
    if (std::getenv("SEEK_PIXELS_VERBOSE") != nullptr && (!shown || !truth.contains(*shown) || truth[*shown] != pixels)) {
      std::cout << name << ": target " << target->value << '/' << target->timescale << " shows "
                << (shown ? std::to_string(shown->value) + "/" + std::to_string(shown->timescale) : "nothing") << '\n';
    }
  }
  std::cout << name << ": " << sought << " seeks, " << wrongPicture << " to another picture, " << wrongPixels
            << " with other pixels, " << undecodable << " to undecodable pictures, "
            << seeker.decoder.stats().sessionsCreated << " sessions, "
            << seeker.decoder.stats().neverShownFrames << " pictures decoded without output\n";
  expect(sought > 50 && wrongPicture == 0 && wrongPixels == 0, name);
  // Where a picture is shown before one that is decoded earlier, the source
  // knows of some on the way to a target that nobody will see.
  expect(!reordered || seeker.decoder.stats().neverShownFrames != 0, name + ": unseen pictures are marked");
}
}  // namespace

int main(int argc, char** argv) {
  REQUIRE(argc > 1);
  for (int i = 1; i != argc; ++i) {
    @autoreleasepool {
      check(argv[i]);
    }
  }
  return failures ? 1 : 0;
}
