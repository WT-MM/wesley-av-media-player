// Sound that is damaged or missing in a file is a silence of the same length:
// what is heard before and after it is what an undamaged file gives, at the same
// time. Takes any number of files, and reads each with the source that the app
// reads it with. The damage is in the middle; WAM_TEST_FULL=1 also puts it
// at two other places, for a full run on a Mac of our own.
#include "media/damage.hpp"
#include "media/native_pcm_ring.hpp"
#include "platform/macos/native_audio_converter.hpp"
#include "platform/macos/routed_media_source.hpp"
#include "support/expect.hpp"

#import <CoreMedia/CoreMedia.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace wam::macos;
using namespace wam::media;

constexpr std::size_t kChannels = NativePcmRing::kChannels;

struct Sound {
  std::vector<float> pcm;  // stereo
  // The first frame of each sample.
  std::vector<std::int64_t> starts;
  std::uint64_t damagedFrames{0};
  std::uint32_t rate{0};
  bool opened{false};
  bool piecewise{false};  // its gaps are in the timeline itself
  std::string error;
  std::size_t silentBlock{0};  // the longest block of silence
};

// What becomes of a sample: false leaves it out.
using Harm = std::function<bool(std::size_t index, MediaSample&)>;

Sound play(const char* path, const Harm& harm) {
  Sound sound;
  const auto source = createRoutedMediaSource();
  MediaSourceOpenOptions options;
  options.selection.requireAudio = true;
  REQUIRE(source->armOperation(1));
  const auto opened = source->openLocalFile(path, options, 1);
  sound.opened = opened.status == MediaSourceOpenStatus::Ready;
  if (!sound.opened) {
    sound.error = opened.error;
    return sound;
  }
  const auto& track = *findMediaTrack(*opened.descriptor, *opened.descriptor->selectedAudio);
  const auto& window = opened.audioWindow;
  NativePcmRing ring(1);
  NativeAudioConverter converter(ring);
  NativeAudioGenerationTimeline timeline;
  timeline.presentationFloor = window.presentationStart;
  timeline.trimBeforeFloor = compareMediaTime(window.decodeStart, window.presentationStart) == MediaTimeOrder::Less;
  timeline.startsAtStreamOrigin = window.startsAtStreamOrigin;
  REQUIRE_DETAIL(converter.configure(track, 1, timeline, &sound.error), sound.error);
  sound.rate = converter.stats().sampleRate;
  const auto frameOf = [&](MediaTime time) {
    return static_cast<std::int64_t>(std::llround(static_cast<double>(time.value) * sound.rate / time.timescale));
  };
  const std::int64_t floor = frameOf(window.presentationStart);

  const auto pump = [&](bool ending) {
    while (true) {
      const auto result = ending ? converter.endOfStream(1, &sound.error) : converter.pump(&sound.error);
      if (converter.writesSilence()) sound.silentBlock = std::max<std::size_t>(sound.silentBlock, ring.readableFrames(1).frames);
      while (const auto readable = ring.readableFrames(1).frames) {
        const std::size_t frames = std::min<std::size_t>(readable, NativePcmRing::kFramesPerSlab);
        const std::size_t at = sound.pcm.size();
        sound.pcm.resize(at + frames * kChannels);
        static_cast<void>(ring.consume(1, std::span(sound.pcm).subspan(at)));
      }
      if (result == NativeAudioPumpResult::Failed) return false;
      if (result == NativeAudioPumpResult::Backpressure) std::this_thread::sleep_for(std::chrono::microseconds(50));
      if (result == (ending ? NativeAudioPumpResult::Drained : NativeAudioPumpResult::NeedsInput)) return true;
    }
  };
  bool lost = false;
  for (std::size_t index = 0;;) {
    auto read = source->readNext(1);
    if (std::holds_alternative<MediaEndOfStream>(read)) break;
    auto* sample = std::get_if<MediaSample>(&read);
    if (sample == nullptr) {
      sound.error = "the source gave up";
      return sound;
    }
    if (sample->track != track.id) continue;
    sound.piecewise |= sample->aacPiecewiseTimeline;
    sound.starts.push_back(frameOf(sample->presentationTime) - floor);
    if (!harm(index++, *sample)) {
      lost = true;
      continue;
    }
    sample->discontinuity = std::exchange(lost, false) || sample->discontinuity;
    auto prepared = converter.prepare(*sample, &sound.error);
    if (prepared.result != NativeAudioSubmitResult::Accepted) return sound;
    REQUIRE(converter.commitPrepared(std::move(prepared.prepared), std::move(*sample)));
    if (!pump(false)) return sound;
  }
  if (!pump(true)) return sound;
  sound.damagedFrames = converter.stats().damagedFrames;
  sound.error.clear();
  return sound;
}

void spoil(MediaSample& sample, bool noise) {
  const auto native = sample.payload.borrowNative<NativePayloadKind::CoreMediaSampleBuffer>();
  REQUIRE(native);
  const auto buffer = static_cast<CMSampleBufferRef>(const_cast<void*>(native->opaqueAddress()));
  const CMBlockBufferRef data = CMSampleBufferGetDataBuffer(buffer);
  std::vector<std::uint8_t> bytes(CMBlockBufferGetDataLength(data));
  std::mt19937 random(7);
  if (noise) std::ranges::generate(bytes, [&] { return static_cast<std::uint8_t>(random()); });
  REQUIRE(CMBlockBufferReplaceDataBytes(bytes.data(), data, 0, bytes.size()) == noErr);
}

float largestStep(const std::vector<float>& pcm, std::size_t from, std::size_t to) {
  float step = 0;
  for (std::size_t i = std::max(from, kChannels); i < std::min(to, pcm.size()); ++i) step = std::max(step, std::abs(pcm[i] - pcm[i - kChannels]));
  return step;
}

// The file itself is damaged, far behind what its source reads to open it: a
// Matroska Cluster that cannot be read costs its rest.
void checkSpoiledFile(const std::string& path, const std::string& name, const Sound& truth) {
  std::ifstream file(path, std::ios::binary);
  std::string bytes((std::istreambuf_iterator<char>(file)), {});
  std::mt19937 random(7);
  const std::string spoiled = path + ".spoiled.mkv";
  std::generate_n(bytes.begin() + static_cast<std::ptrdiff_t>(bytes.size() * 7 / 10), 3000, [&] { return static_cast<char>(random()); });
  std::ofstream(spoiled, std::ios::binary) << bytes;
  const Sound sound = play(spoiled.c_str(), [](std::size_t, MediaSample&) { return true; });
  std::remove(spoiled.c_str());
  // Some codecs are looked at to the end when the file is opened.
  if (!sound.opened && name != "ac3.mkv") return;
  std::cout << name << ", spoiled in the file: " << sound.damagedFrames * 1000 / truth.rate << " ms of silence " << sound.error << '\n';
  expect(sound.error.empty() && sound.damagedFrames != 0, name + ": sound goes on behind a spoiled Cluster: " + sound.error);
  expect(sound.pcm.size() == truth.pcm.size(), name + ": as long as without damage");
  std::size_t different = 0;
  const std::size_t tail = truth.pcm.size() * 95 / 100;
  for (std::size_t i = tail; i < std::min(truth.pcm.size(), sound.pcm.size()); ++i) different += std::abs(sound.pcm[i] - truth.pcm[i]) > 0.02f;
  expect(different == 0, name + ": and at its own time");
}

void check(const char* path) {
  const std::string name = std::string(path).substr(std::string(path).rfind('/') + 1);
  const auto whole = [](std::size_t, MediaSample&) { return true; };
  const Sound truth = play(path, whole);
  REQUIRE_DETAIL(truth.error.empty() && truth.starts.size() > 10, name + ": " + truth.error);
  expect(truth.damagedFrames == 0, name + ": nothing is damaged in a good file");
  const float clean = largestStep(truth.pcm, 0, truth.pcm.size());
  const std::size_t rate = truth.rate;

  for (const char* kind : {"zeros", "noise", "missing", "missing for a second"}) {
    const std::string what = kind;
    if (truth.piecewise && what.starts_with("missing")) continue;
    std::uint64_t damaged = 0;
    std::size_t silentBlock = 0;
    const bool full = std::getenv("WAM_TEST_FULL") != nullptr;
    for (const double place : full ? std::vector{0.3, 0.5, 0.7} : std::vector{0.5}) {
      const auto hurt = static_cast<std::size_t>(static_cast<double>(truth.starts.size()) * place);
      std::size_t last = hurt;  // the sample after the last one that is hurt
      while (++last < truth.starts.size() && what == "missing for a second" && truth.starts[last] < truth.starts[hurt] + static_cast<std::int64_t>(rate)) {}
      const Sound sound = play(path, [&](std::size_t index, MediaSample& sample) {
        if (index < hurt || index >= last) return true;
        if (what.starts_with("missing")) return false;
        spoil(sample, what == "noise");
        return true;
      });
      REQUIRE_DETAIL(sound.error.empty(), name + ", " + what + ": " + sound.error);
      damaged += sound.damagedFrames;
      silentBlock = std::max(silentBlock, sound.silentBlock);
      expect(sound.pcm.size() == truth.pcm.size(), name + ", " + what + ": as long as without damage");
      // A decoder holds back a little of what came before, and needs a few
      // packets until it is right again, Opus for 0.15 s. AC-3 has noise that each decoder makes
      // up for itself; one frame too early or too late would be far more.
      const std::size_t packet = static_cast<std::size_t>(truth.starts[hurt + 1] - truth.starts[hurt]);
      const std::size_t margin = std::max<std::size_t>(4 * packet, rate / 4);
      const auto from = static_cast<std::size_t>(std::max<std::int64_t>(0, truth.starts[hurt] - static_cast<std::int64_t>(margin))) * kChannels;
      const std::size_t to = (static_cast<std::size_t>(truth.starts[last]) + margin) * kChannels;
      std::size_t different = 0, first = 0;
      for (std::size_t i = 0; i < truth.pcm.size(); ++i) {
        if ((i < from || i >= to) && std::abs(sound.pcm[i] - truth.pcm[i]) > 0.02f && different++ == 0) first = i / kChannels;
      }
      expect(different == 0, name + ", " + what + ": " + std::to_string(different) + " samples differ elsewhere, the first at " + std::to_string(first) +
                                 ", damage at " + std::to_string(truth.starts[hurt]));
      // Opus plays a part of a broken packet, whatever that sounds like.
      if (sound.damagedFrames != 0 && (what.starts_with("missing") || !name.starts_with("opus"))) {
        expect(largestStep(sound.pcm, from, to) <= clean * 1.5f, name + ", " + what + ": no click");
      }
    }
    // In blocks as short as those of sound: behind longer ones the next sound,
    // and the pictures after it, waited for room.
    expect(what != "missing for a second" || (silentBlock > 0 && silentBlock <= NativePcmRing::kMinimumFramesPerPublishedSlab),
           name + ": silence in blocks of " + std::to_string(silentBlock) + " frames");
    std::cout << name << ", " << what << ": " << damaged * 1000 / (full ? 3 : 1) / rate << " ms of silence\n";
    expect(!what.starts_with("missing") || damaged != 0, name + ", " + what + ": counted");
  }

  if (truth.piecewise) return;
  if (name.ends_with(".mkv")) checkSpoiledFile(path, name, truth);
  // Everything after the first third is damaged.
  const std::size_t third = truth.starts.size() / 3;
  const Sound bad = play(path, [&](std::size_t index, MediaSample&) { return index < third || index + 1 == truth.starts.size(); });
  const double gone = static_cast<double>(truth.starts.back() - truth.starts[third]) / static_cast<double>(rate);
  expect((gone < DamageCredit::kFull) == bad.error.empty(), name + ": left when more than the credit is missing: " + bad.error);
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
