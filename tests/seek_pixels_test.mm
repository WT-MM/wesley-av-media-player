// Every picture of a file, reached by a seek, has the pixels it has when the
// file is decoded from its start without a break. One source and one decoder
// serve all seeks, in an order that jumps about the file, so nothing an
// earlier seek left behind may show. Takes any number of files, and reads each
// with the source that the app reads it with.
//
// The same after damage (--damaged): what is shown is right or is not shown, and
// that is only what comes before the next key frame.
#include "bounded_frame_queue.hpp"
#include "media/damage.hpp"
#include "platform/macos/core_media_carriage.hpp"
#include "platform/macos/core_media_time.hpp"
#include "platform/macos/routed_media_source.hpp"
#include "platform/macos/video_decode_lane.hpp"
#include "support/expect.hpp"

#import <CoreVideo/CoreVideo.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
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

class Player {
 public:
  explicit Player(const char* path) {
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
    const std::string error = tryToPlay(take, begins, [](const MediaSample&, CMSampleBufferRef) { return ScopedSampleBuffer(); });
    REQUIRE_DETAIL(error.empty(), error);
  }

  // `hurt` may give another buffer for a sample. Returns why the decoder gave
  // up, if it did.
  template <typename Take, typename Begins, typename Hurt>
  std::string tryToPlay(Take&& take, Begins&& begins, Hurt&& hurt) {
    std::optional<MediaTime> start;
    std::string error;
    bool failed = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    const auto drain = [&](bool ended) {
      for (;;) {
        const auto progress = ended ? decoder.drainEndOfStream(generation, &error)
                                    : decoder.drainPresentation(generation, &error);
        if (progress == VideoDecodeDrainProgress::Failed) {
          failed = true;
          return false;
        }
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
      auto buffer = static_cast<CMSampleBufferRef>(const_cast<void*>(native->opaqueAddress()));
      const ScopedSampleBuffer other = hurt(*sample, buffer);
      if (other.get() != nullptr) buffer = other.get();
      VideoDecodeSubmitResult result;
      while ((result = decoder.submitCMSampleBuffer(buffer, generation, &error, sample->neverShown, sample->discontinuity)) ==
             VideoDecodeSubmitResult::Backpressure) {
        if (!drain(false)) return failed ? error : std::string();
        std::this_thread::sleep_for(std::chrono::microseconds(100));
      }
      if (result != VideoDecodeSubmitResult::Accepted) return error;
      if (!drain(false)) return failed ? error : std::string();
    }
    static_cast<void>(decoder.beginEndOfStream(generation, &error));
    static_cast<void>(drain(true));
    return failed ? error : std::string();
  }

  std::unique_ptr<MediaSource> source{createRoutedMediaSource()};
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
  // Where a recording has no picture yet, the first one comes next.
  const auto first = truth.begin();
  for (const MediaTime target : {MediaTime{0, 1}, MediaTime{first->first.value / 2, first->first.timescale},
                                 MediaTime{first->first.value - 1, first->first.timescale}}) {
    if (first->first.value <= 0) break;
    ++sought;
    seeker.seek(target);
    std::optional<std::pair<MediaTime, std::uint64_t>> shown;
    seeker.play([&](MediaTime start, MediaTime, std::uint64_t hash) { shown = {start, hash}; return false; }, [](const MediaSample&) {});
    wrongPicture += !shown || compareMediaTime(shown->first, first->first) != MediaTimeOrder::Equal;
    wrongPixels += shown && shown->second != first->second;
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
enum class Harm { WrongBits, Halved, AlmostGone };

ScopedSampleBuffer broken(CMSampleBufferRef sample, Harm harm) {
  const CMBlockBufferRef data = CMSampleBufferGetDataBuffer(sample);
  const std::size_t size = harm == Harm::AlmostGone ? 2 : CMBlockBufferGetDataLength(data) / (harm == Harm::Halved ? 2 : 1);
  CMBlockBufferRef block = nullptr;
  std::span<std::byte> bytes;
  std::string error;
  REQUIRE(allocateSampleBlock(size, "test", &block, &bytes, &error));
  REQUIRE(CMBlockBufferCopyDataBytes(data, 0, size, bytes.data()) == noErr);
  for (std::size_t part = 3; part != 6 && harm == Harm::WrongBits; ++part) bytes[size * part / 6] ^= std::byte{0x10};
  CMSampleTimingInfo timing;
  REQUIRE(CMSampleBufferGetSampleTimingInfo(sample, 0, &timing) == noErr);
  CMSampleBufferRef made = nullptr;
  REQUIRE(CMSampleBufferCreateReady(nullptr, block, CMSampleBufferGetFormatDescription(sample), 1, 1, &timing, 1, &size, &made) == noErr);
  CFRelease(block);
  ScopedSampleBuffer result(made);
  const auto from = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(CMSampleBufferGetSampleAttachmentsArray(sample, true), 0));
  const auto to = static_cast<CFMutableDictionaryRef>(const_cast<void*>(CFArrayGetValueAtIndex(CMSampleBufferGetSampleAttachmentsArray(made, true), 0)));
  CFDictionaryApplyFunction(from, [](const void* key, const void* value, void* into) { CFDictionarySetValue(static_cast<CFMutableDictionaryRef>(into), key, value); }, to);
  return result;
}

// Packets of the picture that never came, in a transport stream. Its source must
// notice what a decoder cannot: H.264 shows the pictures after one that is
// missing altogether, with wrong pixels.
void checkLostPackets(const std::string& path, const std::string& name, const Pictures& truth) {
  constexpr std::size_t kPacket{188};
  std::ifstream file(path, std::ios::binary);
  const std::string bytes((std::istreambuf_iterator<char>(file)), {});
  const auto pid = [&](std::size_t at) { return (bytes[at + 1] & 0x1F) << 8 | static_cast<std::uint8_t>(bytes[at + 2]); };
  std::vector<std::size_t> picture, all;  // ffmpeg gives the first picture PID 256
  for (std::size_t at = 0; at + kPacket <= bytes.size(); at += kPacket) {
    if (pid(at) == 256) picture.push_back(at);
    all.push_back(at);
  }
  const std::string lossy = path + ".lossy.ts";
  unsigned wrongPixels = 0, missing = 0, single = 0, runs = 0, gaveUp = 0;
  // The last one is a stretch of everything, tables and other channels with it:
  // what comes after it must be the same channel.
  for (const auto& [lost, which] : {std::pair{std::size_t{1}, &picture}, {6, &picture}, {25, &picture}, {90, &all}}) {
    for (std::size_t from = which->size() / 5; from + lost < which->size() * 9 / 10; from += which->size() / 17) {
      std::string rest = bytes;
      for (std::size_t i = from + lost; i-- > from;) rest.erase((*which)[i], kPacket);
      std::ofstream(lossy, std::ios::binary) << rest;
      Player player(lossy.c_str());
      Pictures shown;
      const std::string error = player.tryToPlay([&](MediaTime start, MediaTime, std::uint64_t hash) { shown[start] = hash; return true; },
                                                 [](const MediaSample&) {}, [](const MediaSample&, CMSampleBufferRef) { return ScopedSampleBuffer(); });
      ++runs;
      gaveUp += !error.empty();
      for (const auto& [time, hash] : shown) {
        const auto found = truth.find(time);
        wrongPixels += found == truth.end() || found->second != hash;
      }
      missing += truth.size() - shown.size();
      single += truth.size() - shown.size() <= 1;
    }
  }
  std::remove(lossy.c_str());
  std::cout << name << ": lost packets, " << runs << " times: " << missing / runs << " pictures missing on average, " << single
            << " times one at most, " << wrongPixels << " with other pixels, " << gaveUp << " times given up\n";
  expect(runs > 20 && wrongPixels == 0 && gaveUp == 0 && missing / runs < 30 && single > 2, name + ": lost packets");
}

void checkDamage(const char* path) {
  const std::string name = std::string(path).substr(std::string(path).rfind('/') + 1);
  Pictures truth;
  std::vector<std::pair<MediaTime, bool>> samples;  // in the order of decoding; key frame?
  Player whole(path);
  whole.play([&](MediaTime start, MediaTime, std::uint64_t hash) { truth[start] = hash; return true; },
             [&](const MediaSample& sample) { samples.push_back({sample.presentationTime, sample.keyFrame}); });
  unsigned wrongPixels = 0, tooMuchMissing = 0, gaveUp = 0, missing = 0, runs = 0, unnoticed = 0;
  // One broken picture, at many places.
  for (std::size_t hurt = 5; hurt + 5 < samples.size(); hurt += 7) {
    ++runs;
    Player player(path);
    Pictures shown;
    std::size_t at = 0;
    const std::string error = player.tryToPlay(
        [&](MediaTime start, MediaTime, std::uint64_t hash) { shown[start] = hash; return true; }, [](const MediaSample&) {},
        [&](const MediaSample&, CMSampleBufferRef buffer) { return at++ == hurt ? broken(buffer, static_cast<Harm>(hurt % 3)) : ScopedSampleBuffer(); });
    gaveUp += !error.empty();
    if (!error.empty()) std::cout << name << ": " << error << '\n';
    // Some wrong bits decode to something; then there is nothing to be right.
    if (error.empty() && player.decoder.stats().damagedFrames == 0) {
      ++unnoticed;
      continue;
    }
    // Nothing is missing before the broken one, or from the next key frame on.
    std::size_t next = hurt + 1;
    while (next != samples.size() && !samples[next].second) ++next;
    for (const auto& [time, hash] : truth) {
      const auto found = shown.find(time);
      if (found != shown.end()) {
        wrongPixels += found->second != hash && compareMediaTime(time, samples[hurt].first) != MediaTimeOrder::Equal;
        continue;
      }
      ++missing;
      const bool before = std::any_of(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(hurt), [&](const auto& one) { return one.first == time; });
      const bool after = next != samples.size() && !Earlier{}(time, samples[next].first);
      tooMuchMissing += before || after;
    }
  }
  std::cout << name << ": one broken picture, " << runs << " times: " << unnoticed << " not noticed, " << missing / (runs - unnoticed) << " pictures missing on average, " << tooMuchMissing
            << " that should be there, " << wrongPixels << " with other pixels, " << gaveUp << " times given up\n";
  // FFmpeg gives pictures in the order in which they are shown, and says that one
  // was broken, not which. So the two before it that need it have been shown, or
  // some good ones are dropped with it.
  const unsigned tolerated = name == "mpeg4-asp.mp4" ? 2 * runs : 0;
  expect(runs - unnoticed > 4 && wrongPixels <= tolerated && tooMuchMissing <= tolerated && gaveUp == 0, name);

  if (name.ends_with(".ts")) checkLostPackets(path, name, truth);

  // Every key frame but the first is broken: a still that does not end.
  Player player(path);
  double until = 0;
  bool first = true;
  const std::string error = player.tryToPlay(
      [&](MediaTime start, MediaTime, std::uint64_t) { until = std::max(until, static_cast<double>(start.value) / start.timescale); return true; },
      [](const MediaSample&) {},
      [&](const MediaSample& sample, CMSampleBufferRef buffer) { return sample.keyFrame && !std::exchange(first, false) ? broken(buffer, Harm::AlmostGone) : ScopedSampleBuffer(); });
  const double length = static_cast<double>(samples.back().first.value) / samples.back().first.timescale;
  std::cout << name << ": no whole key frame after the first: shown until " << until << " of " << length << " s, then \"" << error << "\"\n";
  expect(length - until <= DamageCredit::kFull + 0.1 || !error.empty(), name + " is left when it is damaged throughout");
}
}  // namespace

int main(int argc, char** argv) {
  const bool damaged = argc > 1 && std::string(argv[1]) == "--damaged";
  REQUIRE(argc > (damaged ? 2 : 1));
  for (int i = damaged ? 2 : 1; i != argc; ++i) {
    @autoreleasepool {
      damaged ? checkDamage(argv[i]) : check(argv[i]);
    }
  }
  return failures ? 1 : 0;
}
