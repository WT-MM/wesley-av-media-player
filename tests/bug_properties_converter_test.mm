// Property tests for fixed bugs in the macOS native audio converter's PCM
// staging, driven through the example test's fixture (a real converter on a
// scripted FakeBackend; no AudioToolbox decode). Ledger: docs/bug-properties.md.

#define main wamNativeAudioConverterExamplesMain
#include "native_audio_converter_test.mm"  // NOLINT(bugprone-suspicious-include)
#undef main

#include "support/property.hpp"

#include <vector>

namespace {

using wam::test::forAll;
using wam::test::Random;

// Drains everything readable from the ring into `heard`.
void consumeAll(NativePcmRing& ring, std::vector<float>& heard) {
  std::array<float, NativePcmRing::kSamplesPerSlab> buffer{};
  for (;;) {
    const std::size_t frames = std::min<std::size_t>(
        ring.readableFrames(1).frames, NativePcmRing::kFramesPerSlab);
    if (frames == 0) {
      return;
    }
    const auto result = ring.consume(
        1, std::span<float>(buffer).first(frames * NativePcmRing::kChannels));
    heard.insert(heard.end(), buffer.begin(),
                 buffer.begin() + static_cast<std::ptrdiff_t>(
                                      result.pcmFrames *
                                      NativePcmRing::kChannels));
    if (result.pcmFrames == 0) {
      return;
    }
  }
}

// S-07 (B126, 7cd954f): the ring's 4x headroom proof assumed every slab held
// at least 1024 frames, but the converter published one slab per packet
// (Opus 960 or as few as 120, Vorbis half-blocks, FLAC blocks, trims).
// Rule: for any sequence of decoded block sizes, every slab the converter
// publishes before the generation's end holds at least
// kMinimumFramesPerPublishedSlab frames; end of stream publishes what is
// staged before the converter reports Drained; and the ring hands back
// exactly the decoded frames, none lost, duplicated or reordered.
void publishedSlabsHoldTheFloor() {
  forAll("S-07 converter slabs hold the 1024-frame floor until the end",
         0xB4901, 400, [](Random& random, std::ostream& describe) {
    // A codec's packet duration is a stream constant (Opus 960 or 120, AAC
    // 1024, a FLAC block); a sample carries one to four packets.
    constexpr std::int64_t kBlocks[] = {120, 240, 480, 960, 1024, 576, 1152,
                                        2048, 64};
    const auto block = static_cast<std::uint32_t>(
        random.chance(1, 3) ? random.range(1, 2048) : random.pick(kBlocks));
    MediaTrackDescriptor track = makeTrack();
    track.audio->framesPerPacket = block;
    Fixture fixture(1, track);
    if (!fixture.ready) {
      describe << "fixture refused";
      return false;
    }
    constexpr std::array<std::uint32_t, 4> kSizes{4, 4, 4, 4};
    std::vector<float> want;
    std::vector<float> heard;
    std::uint64_t frame = 0;
    std::uint64_t publishedBefore = 0;
    std::uint64_t slabsBefore = 0;
    const auto samples = random.range(1, 40);
    describe << block << "-frame packets, per sample";
    for (std::int64_t index = 0; index < samples; ++index) {
      // One conversion fills at most one slab of output.
      const auto most = std::min<std::int64_t>(
          4, static_cast<std::int64_t>(NativePcmRing::kFramesPerSlab / block));
      const auto count = static_cast<std::size_t>(random.range(1, most));
      const std::size_t frames = count * block;
      describe << ' ' << count;
      fixture.backend->setScripts({{count, frames, true}});
      const int call = fixture.backend->convertCalls + 1;
      auto sample = makeSample(fixture.track, 1,
                               std::span<const std::uint32_t>(kSizes).first(
                                   count),
                               false, true, nullptr,
                               static_cast<std::int64_t>(frame));
      const auto submitted = submit(*fixture.converter, std::move(sample),
                                    nullptr);
      const auto pumped = fixture.converter->pump(nullptr);
      if (submitted != NativeAudioSubmitResult::Accepted ||
          pumped == NativeAudioPumpResult::Failed ||
          fixture.backend->convertCalls != call) {
        describe << " -> submit " << static_cast<int>(submitted) << ", pump "
                 << static_cast<int>(pumped) << ", convert calls "
                 << fixture.backend->convertCalls;
        return false;
      }
      for (std::size_t sampleIndex = 0; sampleIndex < frames * 2;
           ++sampleIndex) {
        want.push_back(static_cast<float>(100 * call + sampleIndex + 1));
      }
      frame += frames;
      const auto stats = fixture.converter->stats();
      const auto published = fixture.ring.stats().publishedFrames;
      if (stats.publishedSlabs > slabsBefore + 1 ||
          (stats.publishedSlabs != slabsBefore &&
           published - publishedBefore <
               NativePcmRing::kMinimumFramesPerPublishedSlab)) {
        describe << " -> mid-stream slab of " << (published - publishedBefore)
                 << " frames";
        return false;
      }
      publishedBefore = published;
      slabsBefore = stats.publishedSlabs;
      consumeAll(fixture.ring, heard);
    }
    fixture.backend->setScripts({{0, 0, false, false, true}});
    NativeAudioPumpResult result = fixture.converter->endOfStream(1, nullptr);
    for (int pump = 0; pump < 8 && result != NativeAudioPumpResult::Drained &&
                       result != NativeAudioPumpResult::Failed;
         ++pump) {
      consumeAll(fixture.ring, heard);
      result = fixture.converter->pump(nullptr);
    }
    consumeAll(fixture.ring, heard);
    const auto stats = fixture.converter->stats();
    describe << "; end " << static_cast<int>(result) << ", published "
             << stats.publishedPcmFrames << " of " << frame;
    return result == NativeAudioPumpResult::Drained && stats.drained &&
           stats.publishedPcmFrames == frame && heard == want;
  });
}

}  // namespace

int main() {
  publishedSlabsHoldTheFloor();
  if (failures != 0) {
    std::cerr << failures << " converter bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "converter bug properties hold\n";
  return EXIT_SUCCESS;
}
