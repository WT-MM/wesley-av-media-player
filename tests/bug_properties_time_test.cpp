// Property tests for fixed bugs in exact media time, audio timing and display
// geometry. Ledger: docs/bug-properties.md.

#include "media/aac_packet_timeline.hpp"
#include "media/audio_codec_timing.hpp"
#include "media/media_time.hpp"
#include "media/native_display_geometry.hpp"
#include "media/native_exact_playback.hpp"
#include "platform/macos/native_video_limits.hpp"

#include "support/property.hpp"

#include <cmath>
#include <vector>

namespace {

using namespace wam::media;
using wam::test::Random;
using wam::test::forAll;
using Wide = __int128;

constexpr std::uint32_t kRates[] = {8'000,  11'025, 12'000, 16'000, 22'050,
                                    24'000, 32'000, 44'100, 48'000, 88'200,
                                    96'000, 192'000};
constexpr std::int32_t kTimescales[] = {1,      24,     25,        30,
                                        600,    1'000,  1'001,     12'800,
                                        30'000, 44'100, 48'000,    90'000,
                                        600'000, 1'000'000, 1'000'000'000};

// A quarter access unit: the stamp jitter measured in real files (through 152
// frames) that every AAC route must absorb. Stated here, not read from the
// product constant, so shrinking that constant fails T-05.
constexpr std::int64_t kAdmittedAacJitterFrames = 256;

std::ostream& operator<<(std::ostream& out, MediaTime time) {
  return out << time.value << '/' << time.timescale;
}

// A value whose magnitude is spread over every bit width up to `bits`.
std::int64_t spread(Random& random, int bits, bool allowNegative) {
  const int width = static_cast<int>(random.range(0, bits));
  const std::int64_t magnitude =
      width == 0 ? 0 : random.range(0, (INT64_C(1) << width) - 1);
  return allowNegative && random.chance(1, 3) ? -magnitude : magnitude;
}

Wide floorDivide(Wide numerator, Wide denominator) {
  Wide quotient = numerator / denominator;
  if (numerator % denominator != 0 && (numerator < 0) != (denominator < 0)) {
    --quotient;
  }
  return quotient;
}

// T-01 (4ca0360, #38): four hand-rolled MediaTime-to-ticks conversions rounded
// and overflowed differently. Rule: Floor is the mathematical floor for either
// sign, Exact succeeds only on the tick grid, and a result outside int64 is
// reported, never wrapped.
void ticksAreTheMathematicalFloor() {
  forAll("T-01 mediaTimeToTicks is the exact floor", 0x0101, 4000,
         [](Random& random, std::ostream& describe) {
    const MediaTime time{spread(random, 62, true),
                         static_cast<std::int32_t>(random.range(1, INT32_MAX))};
    const std::int64_t numerator = 1 + spread(random, 40, false);
    const std::int64_t denominator = 1 + spread(random, 40, false);
    describe << time << " at " << numerator << '/' << denominator;
    const Wide scaled = Wide(time.value) * numerator;
    const Wide divisor = Wide(time.timescale) * denominator;
    const Wide floor = floorDivide(scaled, divisor);
    const bool fits = floor >= INT64_MIN && floor <= INT64_MAX;
    const bool onGrid = scaled % divisor == 0;
    const auto floored =
        mediaTimeToTicks(time, numerator, denominator, TickRounding::Floor);
    const auto exact =
        mediaTimeToTicks(time, numerator, denominator, TickRounding::Exact);
    return floored.has_value() == fits && (!fits || *floored == floor) &&
           exact.has_value() == (fits && onGrid) &&
           (!exact || *exact == floor);
  });
}

// T-02 (fa1659c): an audio edit whose movie timescale does not divide the
// sample rate left stamps a fraction of a sample off the grid and the timeline
// window empty. Rule: for any rational time and rate the restated start is the
// first whole frame at or after it -- on the grid, not before the time, and
// less than one frame after it.
void audioFrameAtOrAfterIsTheCeiling() {
  forAll("T-02 audioFrameAtOrAfter is the first frame at or after", 0x0201,
         4000, [](Random& random, std::ostream& describe) {
    const MediaTime time{spread(random, 44, true), random.pick(kTimescales)};
    const std::uint32_t rate = random.pick(kRates);
    describe << time << " at " << rate << " Hz";
    const auto frame = audioFrameAtOrAfter(time, rate);
    if (!frame || !frame->valid()) {
      return false;
    }
    const auto index = exactAudioFrameIndex(*frame, rate);
    if (!index) {
      describe << " -> off-grid " << *frame;
      return false;
    }
    // index/rate >= time  and  (index-1)/rate < time
    const Wide left = Wide(*index) * time.timescale;
    const Wide right = Wide(time.value) * rate;
    describe << " -> frame " << *index;
    return left >= right && left - time.timescale < right;
  });
}

// T-03 (7cd954f, #25): three sample-rate checks bounded the rate at UINT32_MAX
// and then cast it to MediaTime's int32 timescale. Rule: a rate is accepted
// only if it is a whole number that is a valid MediaTime timescale.
void sampleRatesAreExactTimescales() {
  forAll("T-03 exactAudioSampleRate admits only int32 integers", 0x0301, 4000,
         [](Random& random, std::ostream& describe) {
    double rate = 0;
    switch (random.range(0, 5)) {
      case 0: rate = static_cast<double>(random.range(-10, 400'000)); break;
      case 1: rate = static_cast<double>(random.range(1, 400'000)) +
                     random.unit(); break;
      case 2: rate = static_cast<double>(
                  random.range(INT64_C(2'147'483'000), INT64_C(4'294'967'400)));
              break;
      case 3: rate = random.unit() * 1e19; break;
      case 4: rate = random.chance(1, 2) ? HUGE_VAL : std::nan(""); break;
      default: rate = -random.unit() * 1e6; break;
    }
    describe << "rate " << rate;
    const auto exact = exactAudioSampleRate(rate);
    const bool whole = std::isfinite(rate) && rate >= 1.0 &&
                       rate <= 2'147'483'647.0 && std::floor(rate) == rate;
    return exact.has_value() == whole &&
           (!exact || (static_cast<double>(*exact) == rate &&
                       MediaTime{0, static_cast<std::int32_t>(*exact)}.valid()));
  });
}

// T-04 (6100f18): Matroska states CodecDelay and DiscardPadding in
// nanoseconds, which express only some frame counts exactly; demanding an
// exact multiple refused about two thirds of real files. Rule: the nanosecond
// value a muxer writes for any whole frame count -- rounded or truncated --
// recovers exactly that count.
void nanosecondsRecoverTheFrameCount() {
  forAll("T-04 nanosecond durations recover their frame count", 0x0401, 4000,
         [](Random& random, std::ostream& describe) {
    const std::uint32_t rate = random.pick(kRates);
    const auto frames = static_cast<std::uint32_t>(random.range(0, 96'000));
    const Wide exact = Wide(frames) * 1'000'000'000;
    const bool truncated = random.chance(1, 2);
    const auto nanoseconds = static_cast<std::int64_t>(
        truncated ? exact / rate : (exact + rate / 2) / rate);
    describe << frames << " frames at " << rate << " Hz written as "
             << nanoseconds << " ns";
    const auto recovered =
        matroskaFramesFromNanoseconds(nanoseconds, rate, 96'000);
    return recovered && *recovered == frames;
  });
}

// T-05 (a99a47a #14, 638f91b, c20d26d #21): containers round AAC packet
// timestamps, and the exact-grid proof refused or re-anchored on that jitter.
// Rule: packet stamps that each stay within the stated bound of the true
// 1024-frame grid -- in any timescale, with any jitter pattern -- describe one
// contiguous timeline: packet i starts at origin + 1024 i and lasts 1024.
void boundedAacJitterIsOneContiguousTimeline() {
  forAll("T-05 bounded AAC stamp jitter never moves a packet", 0x0501, 1500,
         [](Random& random, std::ostream& describe) {
    const std::uint32_t rate = random.pick(kRates);
    const std::int32_t timescale =
        random.chance(1, 2) ? static_cast<std::int32_t>(rate)
                            : random.pick(kTimescales);
    const std::int64_t nominal = 1024 * random.range(-2, 50);
    const std::int64_t bound = random.pick(
        (const std::int64_t[]){0, 1, 22, 152, kAdmittedAacJitterFrames});
    const int count = static_cast<int>(random.range(2, 400));
    describe << count << " packets at " << rate << " Hz in 1/" << timescale
             << ", jitter <= " << bound;
    AacPacketTimeline timeline(rate);
    MediaTime previous{};
    std::int64_t origin = 0;
    for (int i = 0; i < count; ++i) {
      const std::int64_t frame =
          nominal + 1024 * i + (i == 0 ? 0 : random.range(-bound, bound));
      // The container's stamp: the frame time rounded to its own timescale.
      const MediaTime stamp{
          static_cast<std::int64_t>(
              floorDivide(Wide(frame) * timescale + rate / 2, rate)),
          timescale};
      if (i == 0) {
        // The first stamp is the origin and must be a whole frame by contract.
        const auto exact = exactAudioFrameIndex(stamp, rate);
        if (!exact) {
          return true;
        }
        origin = *exact;
        describe << ", origin " << origin;
      }
      // Coarse timescales can round a stamp past the bound, or onto its
      // predecessor; those streams are outside the rule and are skipped.
      const Wide residual =
          Wide(stamp.value) * rate - Wide(origin + 1024 * i) * timescale;
      if (residual > Wide(kAdmittedAacJitterFrames) * timescale ||
          residual < -Wide(kAdmittedAacJitterFrames) * timescale ||
          (i > 0 &&
           compareMediaTime(stamp, previous) != MediaTimeOrder::Greater)) {
        return true;
      }
      const MediaTime duration{1024, static_cast<std::int32_t>(rate)};
      if (!timeline.append(stamp, duration)) {
        describe << "; packet " << i << " refused";
        return false;
      }
      previous = stamp;
    }
    if (!timeline.finish()) {
      describe << "; finish refused";
      return false;
    }
    for (int i = 0; i < count; ++i) {
      const auto packet = timeline.packet(static_cast<std::size_t>(i));
      if (packet.start != origin + 1024 * i || packet.duration != 1024) {
        describe << "; packet " << i << " at " << packet.start << "+"
                 << packet.duration;
        return false;
      }
    }
    return true;
  });
}

// T-06 (c20d26d #21, e3fff2a #19): timelines with real edits between packets
// (a trimmed overlap, a declared gap) were not carried exactly. Rule: whatever
// sequence of jitter and whole-frame edits a timeline accepts, its packets
// tile -- each has a positive extent and ends where the next begins -- and a
// packet that opens a segment starts on its own stated frame.
void acceptedAacTimelinesTile() {
  forAll("T-06 an accepted AAC timeline tiles with positive extents", 0x0601,
         1500, [](Random& random, std::ostream& describe) {
    const std::uint32_t rate = random.chance(1, 2) ? 48'000U : 44'100U;
    AacPacketTimeline timeline(rate);
    const int count = static_cast<int>(random.range(2, 200));
    std::int64_t grid = 1024 * random.range(0, 8);
    std::int64_t last = INT64_MIN;
    describe << rate << " Hz stamps";
    for (int i = 0; i < count; ++i) {
      std::int64_t stamp = grid;
      if (random.chance(1, 12)) {  // an edit: the grid itself moves
        const std::int64_t shift = random.chance(1, 2)
                                       ? random.range(300, 4000)
                                       : -random.range(300, 1000);
        grid += shift;
        stamp = grid;
      } else if (random.chance(1, 2)) {
        stamp += random.range(-40, 40);
      }
      stamp = std::max(stamp, last + 1);
      describe << ' ' << stamp;
      const std::int64_t duration = random.range(1, 2048);
      if (!timeline.append({stamp, static_cast<std::int32_t>(rate)},
                           {duration, static_cast<std::int32_t>(rate)})) {
        return true;  // refusing is always allowed; mis-stating is not
      }
      last = stamp;
      grid += 1024;
    }
    if (!timeline.finish(false)) {
      return true;
    }
    std::vector<AacPacketTimeline::Packet> packets;
    for (std::size_t i = 0; i < timeline.size(); ++i) packets.push_back(timeline.packet(i));
    for (std::size_t i = 0; i < packets.size(); ++i) {
      if (packets[i].duration <= 0 ||
          (i + 1 < packets.size() &&
           packets[i].start + packets[i].duration != packets[i + 1].start)) {
        describe << "; packet " << i << " is " << packets[i].start << "+"
                 << packets[i].duration << " before "
                 << (i + 1 < packets.size() ? packets[i + 1].start : 0);
        return false;
      }
    }
    return true;
  });
}

// T-07 (24a86db #34, 69546f7 #32, 638f91b): seeks either decoded audio from
// the stream origin (cost grew with the target) or had no priming at all.
// Rule: for every codec and packet size, the decode start sits a bounded
// distance before the target -- at least two access units and the codec's own
// seek preroll, and no further than that, wherever the target is.
void audioPrimingIsBoundedAndSufficient() {
  forAll("T-07 audio seek priming is bounded and independent of the target",
         0x0701, 4000, [](Random& random, std::ostream& describe) {
    const auto& facts = kMediaCodecFacts[static_cast<std::size_t>(
        random.range(0, static_cast<std::int64_t>(kMediaCodecFacts.size()) - 1))];
    const std::int64_t framesPerPacket =
        random.pick((const std::int64_t[]){120, 576, 960, 1024, 1152, 1536,
                                            2048, 4096});
    const std::int64_t target = spread(random, 40, false);
    describe << "codec " << static_cast<int>(facts.codec) << ", "
             << framesPerPacket << " frames/packet, target " << target;
    const std::int64_t start =
        audioPrimingCeilingFrame(target, facts.codec, framesPerPacket);
    const std::int64_t need =
        std::max<std::int64_t>(2 * framesPerPacket, facts.seekPrerollFrames);
    return start >= 0 && start <= target &&
           (start == 0 ? target <= need : target - start == need);
  });
}

// T-08 (2c2854c, #45): AC-3 units were anchored 256 frames BEFORE their
// timestamp, so audio played 5.33 ms early. Rule: no codec's first decodable
// frame precedes its first access unit, and where the decoder's lead-in is
// presented media the first decodable frame is exactly that lead-in later.
void firstDecodableAudioNeverPrecedesItsUnit() {
  forAll("T-08 first decodable audio is at or after the first access unit",
         0x0801, 4000, [](Random& random, std::ostream& describe) {
    const auto& facts = kMediaCodecFacts[static_cast<std::size_t>(
        random.range(0, static_cast<std::int64_t>(kMediaCodecFacts.size()) - 1))];
    const std::uint32_t rate = random.pick(kRates);
    const std::uint32_t framesPerPacket = 1536;
    const MediaTime unit{spread(random, 40, true), random.pick(kTimescales)};
    describe << "codec " << static_cast<int>(facts.codec) << " unit " << unit
             << " at " << rate << " Hz";
    const auto first =
        firstDecodableAudioTime(unit, facts.codec, framesPerPacket, rate);
    if (!first) {
      // Fails closed only when the sum has no int32 timescale.
      return facts.decoderLeadInIsPresentedMedia &&
             std::lcm<std::int64_t>(unit.timescale, rate) > INT32_MAX;
    }
    const auto lead = subtractMediaTime(*first, unit);
    const std::int64_t want = facts.decoderLeadInIsPresentedMedia
                                  ? decoderLeadInFrames(facts.codec,
                                                        framesPerPacket)
                                  : 0;
    describe << " -> " << *first;
    return lead && lead->value >= 0 &&
           Wide(lead->value) * rate == Wide(want) * lead->timescale &&
           (!facts.decoderLeadInIsPresentedMedia || want > 0);
  });
}

// T-09 (c62c4ba, #10): display geometry was integral, so a non-integer sample
// aspect lost the exact size (SAR 5127:4912 at 1920x1080 is 615240/307 wide).
// Rule: coded size times SAR, and its fit into any box, are exact rationals:
// the product equals the cross-multiplied reference, the fit has exactly the
// source aspect, lies inside the box and touches it on one axis.
void displayGeometryIsExact() {
  forAll("T-09 display size and fit are exact rationals", 0x0901, 4000,
         [](Random& random, std::ostream& describe) {
    const std::int64_t width = random.range(16, 8192);
    const std::int64_t height = random.range(16, 8192);
    const std::int64_t sarN = random.range(1, 6000);
    const auto sarD = static_cast<std::uint64_t>(random.range(1, 6000));
    const auto boxW = static_cast<std::uint32_t>(random.range(1, 7680));
    const auto boxH = static_cast<std::uint32_t>(random.range(1, 4320));
    describe << width << 'x' << height << " SAR " << sarN << ':' << sarD
             << " into " << boxW << 'x' << boxH;
    const MediaRational displayWidth = displayProduct({width, 1}, {sarN, sarD});
    if (Wide(displayWidth.numerator) * sarD !=
        Wide(width) * sarN * displayWidth.denominator) {
      describe << "; width " << displayWidth.numerator << '/'
               << displayWidth.denominator;
      return false;
    }
    const MediaDisplaySize source{displayWidth, {height, 1}};
    const MediaDisplaySize fit = displayFit(source, boxW, boxH);
    if (fit.empty()) {
      return false;
    }
    // fit.w / fit.h == source.w / source.h, exactly.
    const Wide aspectLeft = Wide(fit.width.numerator) * fit.height.denominator *
                            height * displayWidth.denominator;
    const Wide aspectRight = Wide(fit.height.numerator) * fit.width.denominator *
                             displayWidth.numerator;
    const Wide w = Wide(fit.width.numerator), wd = fit.width.denominator;
    const Wide h = Wide(fit.height.numerator), hd = fit.height.denominator;
    const bool inside = w <= boxW * wd && h <= boxH * hd;
    const bool touches = w == boxW * wd || h == boxH * hd;
    describe << "; fit " << fit.width.numerator << '/' << fit.width.denominator
             << " x " << fit.height.numerator << '/' << fit.height.denominator;
    return aspectLeft == aspectRight && inside && touches;
  });
}

// T-10 (f1d9f0b #27, 9ab23ed #24): seek commits were matched against inexact
// targets. Rule: over any run of frames that tile a timeline, every target in
// any timescale -- including one exactly on a frame boundary and values past
// 2^53 -- is covered by exactly one frame.
void tilingFramesCoverEachTargetOnce() {
  forAll("T-10 exactly one tiling frame covers any target", 0x1001, 3000,
         [](Random& random, std::ostream& describe) {
    const std::int32_t timescale = random.pick(kTimescales);
    std::int64_t at = spread(random, 58, false);
    std::vector<std::pair<MediaTime, MediaTime>> frames;
    const int count = static_cast<int>(random.range(1, 12));
    for (int i = 0; i < count; ++i) {
      const std::int64_t duration = random.range(1, 5000);
      frames.push_back({{at, timescale}, {duration, timescale}});
      at += duration;
    }
    const std::int64_t first = frames.front().first.value;
    MediaTime target{};
    if (random.chance(1, 2)) {  // exactly on a boundary, in lowest terms
      const auto& frame =
          frames[static_cast<std::size_t>(random.range(0, count - 1))];
      target = *mediaTimeFromTicks(frame.first.value,
                                   static_cast<std::uint32_t>(timescale));
    } else {  // anywhere inside, on a finer foreign grid
      const std::int64_t scale = random.range(1, 7);
      target = {first * scale + random.range(0, (at - first) * scale - 1),
                static_cast<std::int32_t>(timescale * scale)};
      if (timescale > INT32_MAX / scale) {
        return true;
      }
    }
    describe << count << " frames from " << first << '/' << timescale
             << ", target " << target;
    int covering = 0;
    for (const auto& [start, duration] : frames) {
      covering += exactFrameCovers(start, duration, target) ? 1 : 0;
    }
    describe << "; covered by " << covering;
    return covering == 1;
  });
}

// T-11 (9afa2fb): a file whose audio ends slightly before its video -- every
// MP4 with an AAC priming edit -- was refused. Rule: audio that falls short of
// video by no more than the stated five seconds is accepted, anything shorter
// is not, the boundary is exact, and the verdict does not depend on the
// timescales the two durations happen to be written in.
void audioMayEndSlightlyBeforeVideo() {
  forAll("T-11 a bounded audio shortfall is admitted exactly", 0x1101, 4000,
         [](Random& random, std::ostream& describe) {
    // Durations in whole nanoseconds, restated in arbitrary equivalent forms.
    const std::int64_t video = random.range(0, INT64_C(4) * 3600 * 1'000'000'000);
    const std::int64_t limit = INT64_C(5'000'000'000);
    std::int64_t shortfall = 0;
    switch (random.range(0, 4)) {
      case 0: shortfall = random.range(0, 70'000'000); break;  // priming edits
      case 1: shortfall = limit + random.range(-2, 2); break;  // the boundary
      case 2: shortfall = random.range(0, 2 * limit); break;
      case 3: shortfall = -random.range(0, limit); break;      // audio longer
      default: shortfall = random.range(limit + 1, 100 * limit); break;
    }
    const std::int64_t audio = video - shortfall;
    if (audio < 0) {
      return true;
    }
    const auto restate = [&](std::int64_t nanoseconds) {
      const MediaTime exact =
          *mediaTimeFromTicks(nanoseconds, 1'000'000'000U);
      const std::int64_t scale = random.range(1, INT32_MAX / exact.timescale);
      return MediaTime{exact.value * scale,
                       static_cast<std::int32_t>(exact.timescale * scale)};
    };
    const MediaTime a = restate(audio);
    const MediaTime v = restate(video);
    describe << "audio " << a << ", video " << v << " (short by " << shortfall
             << " ns)";
    return wam::macos::native_video_limits::acceptsSelectedTrackDurations(a, v) ==
           (shortfall <= limit);
  });
}

}  // namespace

int main() {
  audioMayEndSlightlyBeforeVideo();
  ticksAreTheMathematicalFloor();
  audioFrameAtOrAfterIsTheCeiling();
  sampleRatesAreExactTimescales();
  nanosecondsRecoverTheFrameCount();
  boundedAacJitterIsOneContiguousTimeline();
  acceptedAacTimelinesTile();
  audioPrimingIsBoundedAndSufficient();
  firstDecodableAudioNeverPrecedesItsUnit();
  displayGeometryIsExact();
  tilingFramesCoverEachTargetOnce();
  if (failures != 0) {
    std::cerr << failures << " media time bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "media time bug properties hold\n";
  return EXIT_SUCCESS;
}
