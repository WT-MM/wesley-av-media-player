// Implicit invariants of the exact-time arithmetic, catalogued in
// docs/invariants.md (ids T1..T14). Each block says which evidence class it
// provides: EXHAUSTIVE (a complete enumeration of a small finite domain,
// checked against an independent integer characterization) or TESTED (a
// deterministic seeded sweep -- evidence, not proof).

#include "media/aac_packet_timeline.hpp"
#include "media/audio_codec_timing.hpp"
#include "media/avcodec_time.hpp"
#include "media/media_time.hpp"
#include "media/native_exact_playback.hpp"
#include "media/native_playback_contract.hpp"
#include "media/native_seek_progress.hpp"

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <numeric>
#include <vector>

#include "support/expect.hpp"

// Brace-initialised operands carry commas, so the expression is variadic.
#define CHECK(...) EXPECT((__VA_ARGS__))

namespace {

using namespace wam::media;
using Wide = __int128_t;

constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
constexpr std::int32_t kMaxScale = std::numeric_limits<std::int32_t>::max();

// SplitMix64: the seeded generator for every TESTED block.
struct Random {
  std::uint64_t state;
  std::uint64_t next() noexcept {
    std::uint64_t z = (state += UINT64_C(0x9E3779B97F4A7C15));
    z = (z ^ (z >> 30U)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27U)) * UINT64_C(0x94D049BB133111EB);
    return z ^ (z >> 31U);
  }
  // Uniform in [low, high].
  std::int64_t in(std::int64_t low, std::int64_t high) noexcept {
    return low + static_cast<std::int64_t>(
                     next() % (static_cast<std::uint64_t>(high - low) + 1U));
  }
  // Magnitudes spread over every bit width, so boundaries are hit.
  std::int64_t wideSigned() noexcept {
    const auto raw = static_cast<std::int64_t>(next());
    return raw >> (next() % 64U);
  }
  std::int32_t scale() noexcept {
    const auto raw = static_cast<std::int32_t>(next() >> 33U);
    const auto value = raw >> (next() % 31U);
    return value <= 0 ? 1 : value;
  }
};

bool canonical(MediaTime time) {
  const auto magnitude = time.value < 0
                             ? std::uint64_t{0} - static_cast<std::uint64_t>(time.value)
                             : static_cast<std::uint64_t>(time.value);
  return time.valid() &&
         std::gcd(magnitude, static_cast<std::uint64_t>(time.timescale)) == 1;
}

// T1: mediaTimeFromTicks returns the unique reduced representative, or empty
// exactly when that representative does not fit.
void checkFromTicks(Wide ticks, __uint128_t timescale) {
  const auto result = mediaTimeFromTicks(ticks, timescale);
  if (result) {
    CHECK(canonical(*result));
    const auto reducedScale = static_cast<__uint128_t>(result->timescale);
    CHECK(timescale % reducedScale == 0);
    const auto divisor = static_cast<Wide>(timescale / reducedScale);
    Wide product = 0;
    CHECK(!__builtin_mul_overflow(static_cast<Wide>(result->value), divisor,
                                   &product) &&
           product == ticks);
    return;
  }
  // Empty must mean "does not fit": find the gcd independently by trial over
  // the definition (only called with small or power-of-two-ish inputs).
  __uint128_t a = ticks < 0 ? static_cast<__uint128_t>(-(ticks + 1)) + 1
                            : static_cast<__uint128_t>(ticks);
  __uint128_t b = timescale;
  while (b != 0) {
    const auto r = a % b;
    a = b;
    b = r;
  }
  const __uint128_t magnitude =
      (ticks < 0 ? static_cast<__uint128_t>(-(ticks + 1)) + 1
                 : static_cast<__uint128_t>(ticks)) / a;
  const bool fits =
      timescale / a <= static_cast<__uint128_t>(kMaxScale) &&
      magnitude <= static_cast<__uint128_t>(kMax) + (ticks < 0 ? 1U : 0U);
  CHECK(!fits);
}

void testFromTicks() {
  CHECK(!mediaTimeFromTicks(1, 0));
  // EXHAUSTIVE: ticks in [-96, 96] x timescale in [1, 96].
  for (Wide ticks = -96; ticks <= 96; ++ticks) {
    for (__uint128_t scale = 1; scale <= 96; ++scale) {
      checkFromTicks(ticks, scale);
      const auto result = mediaTimeFromTicks(ticks, scale);
      REQUIRE(result);
      CHECK((result->value < 0) == (ticks < 0));
    }
  }
  // The domain edges, by hand.
  CHECK(mediaTimeFromTicks(kMin, 1) == MediaTime{kMin, 1});
  CHECK(!mediaTimeFromTicks(static_cast<Wide>(kMax) + 1, 1));
  CHECK(!mediaTimeFromTicks(static_cast<Wide>(kMin) - 1, 1));
  CHECK(mediaTimeFromTicks(static_cast<Wide>(kMin) * 2, 2) ==
         MediaTime{kMin, 1});
  CHECK(!mediaTimeFromTicks(1, static_cast<__uint128_t>(kMaxScale) + 1));
  const Wide wideMin = static_cast<Wide>(1) << 126U;
  CHECK(!mediaTimeFromTicks(-wideMin - wideMin, 1));  // INT128_MIN negates safely
  CHECK(mediaTimeFromTicks(-wideMin - wideMin,
                            static_cast<__uint128_t>(1) << 127U) ==
         MediaTime{-1, 1});
  // TESTED: 128-bit operands.
  Random random{1};
  for (int i = 0; i < 200'000; ++i) {
    const Wide ticks = (static_cast<Wide>(random.wideSigned()) << 64U) |
                       static_cast<Wide>(random.next());
    const __uint128_t scale =
        ((static_cast<__uint128_t>(random.next()) << 64U) | random.next()) >>
        (random.next() % 128U);
    if (scale != 0) checkFromTicks(ticks >> (random.next() % 128U), scale);
  }
}

// T2: mediaTimeToTicks(Floor) is the mathematical floor; Exact is defined
// exactly on the grid; it inverts mediaTimeFromTicks.
void checkToTicks(MediaTime time, std::int64_t rateNumerator,
                  std::int64_t rateDenominator) {
  const Wide numerator = static_cast<Wide>(time.value) * rateNumerator;
  const Wide denominator = static_cast<Wide>(time.timescale) * rateDenominator;
  const auto floor = mediaTimeToTicks(time, rateNumerator, rateDenominator,
                                      TickRounding::Floor);
  const auto exact = mediaTimeToTicks(time, rateNumerator, rateDenominator,
                                      TickRounding::Exact);
  if (floor) {
    // floor * d <= n < (floor + 1) * d, in a form that cannot overflow.
    const Wide remainder = numerator - static_cast<Wide>(*floor) * denominator;
    CHECK(remainder >= 0 && remainder < denominator);
    CHECK(exact.has_value() == (remainder == 0));
    if (exact) CHECK(*exact == *floor);
  } else {
    // Empty only when the true floor is outside int64.
    Wide quotient = numerator / denominator;
    if (numerator % denominator < 0) --quotient;
    CHECK(quotient < kMin || quotient > kMax);
    CHECK(!exact);
  }
}

void testToTicks() {
  // EXHAUSTIVE: value [-48,48] x timescale [1,12] x rate num/den [1,12]^2.
  for (std::int64_t value = -48; value <= 48; ++value) {
    for (std::int32_t scale = 1; scale <= 12; ++scale) {
      for (std::int64_t n = 1; n <= 12; ++n) {
        for (std::int64_t d = 1; d <= 12; ++d) {
          checkToTicks({value, scale}, n, d);
        }
      }
    }
  }
  // EXHAUSTIVE: round trip ticks -> MediaTime -> ticks on a rate n/d clock.
  for (std::int64_t ticks = -200; ticks <= 200; ++ticks) {
    for (std::int64_t n = 1; n <= 40; ++n) {
      for (std::int64_t d = 1; d <= 6; ++d) {
        const auto time = mediaTimeFromTicks(static_cast<Wide>(ticks) * d,
                                             static_cast<__uint128_t>(n));
        REQUIRE(time);
        CHECK(mediaTimeToTicks(*time, n, d, TickRounding::Exact) == ticks);
      }
    }
  }
  CHECK(!mediaTimeToTicks({1, 0}, 1, 1, TickRounding::Floor));
  CHECK(!mediaTimeToTicks({1, 1}, 0, 1, TickRounding::Floor));
  CHECK(!mediaTimeToTicks({1, 1}, 1, -1, TickRounding::Floor));
  // TESTED: full-width operands (the 2^126 products must not overflow; the
  // UBSan build is what checks that).
  Random random{2};
  for (int i = 0; i < 300'000; ++i) {
    const std::int64_t n = std::max<std::int64_t>(1, random.wideSigned() & kMax);
    const std::int64_t d = std::max<std::int64_t>(1, random.wideSigned() & kMax);
    checkToTicks({random.wideSigned(), random.scale()}, n, d);
  }
  checkToTicks({kMin, 1}, kMax, 1);
  checkToTicks({kMin, kMaxScale}, kMax, kMax);
  checkToTicks({kMax, 1}, kMax, 1);
}

// T3, T4: add/subtract are exact, compare is a total order consistent with
// them.
void testAddSubtractCompare() {
  std::vector<MediaTime> domain;
  for (std::int64_t value = -9; value <= 9; ++value) {
    for (std::int32_t scale = 1; scale <= 7; ++scale) {
      domain.push_back({value, scale});
    }
  }
  // EXHAUSTIVE over domain^2 (and domain^3 for transitivity).
  for (const auto a : domain) {
    for (const auto b : domain) {
      const auto order = compareMediaTime(a, b);
      const auto reverse = compareMediaTime(b, a);
      REQUIRE(order && reverse);
      CHECK(static_cast<int>(*order) == -static_cast<int>(*reverse));
      const Wide cross = static_cast<Wide>(a.value) * b.timescale -
                         static_cast<Wide>(b.value) * a.timescale;
      CHECK(static_cast<int>(*order) == (cross > 0) - (cross < 0));
      const auto sum = addMediaTime(a, b);
      const auto difference = subtractMediaTime(a, b);
      REQUIRE(sum && difference);
      CHECK(canonical(*sum) && canonical(*difference));
      CHECK(sum == addMediaTime(b, a));
      CHECK(subtractMediaTime(*sum, b) == mediaTimeFromTicks(a.value, a.timescale));
      CHECK(addMediaTime(*difference, b) == mediaTimeFromTicks(a.value, a.timescale));
      // sign(a - b) is the order of a against b.
      CHECK((difference->value > 0) - (difference->value < 0) ==
             static_cast<int>(*order));
      // isSlowVideoSeek is "a - b > threshold", on the same exact rationals.
      constexpr auto threshold = static_cast<std::int64_t>(
          MediaSourceLimits::kHardMaximumVideoSeekPrerollSeconds);
      for (const std::int64_t shift : {std::int64_t{0}, threshold - 1, threshold, threshold + 1}) {
        const MediaTime target{a.value + shift * a.timescale, a.timescale};
        CHECK(isSlowVideoSeek(target, b) ==
              (cross + (shift - threshold) * static_cast<Wide>(a.timescale) *
                           b.timescale > 0));
      }
    }
  }
  for (const auto a : domain) {
    for (const auto b : domain) {
      if (compareMediaTime(a, b) == MediaTimeOrder::Greater) continue;
      for (const auto c : domain) {
        if (compareMediaTime(b, c) == MediaTimeOrder::Greater) continue;
        CHECK(compareMediaTime(a, c) != MediaTimeOrder::Greater);
      }
    }
  }
  CHECK(!compareMediaTime({0, 0}, {0, 1}));
  CHECK(!addMediaTime({kMax, 1}, {1, 1}));
  CHECK(!subtractMediaTime({kMin, 1}, {1, 1}));
  CHECK(addMediaTime({kMin, 1}, {kMax, 1}) == MediaTime{-1, 1});
  CHECK(!addMediaTime({1, kMaxScale}, {1, kMaxScale - 1}));  // coprime scales
  CHECK(compareMediaTime({kMin, kMaxScale}, {kMax, kMaxScale}) ==
         MediaTimeOrder::Less);
  // TESTED: when a sum is representable it is the exact rational sum.
  Random random{3};
  for (int i = 0; i < 300'000; ++i) {
    const MediaTime a{random.wideSigned(), random.scale()};
    const MediaTime b{random.wideSigned(), random.scale()};
    if (const auto sum = addMediaTime(a, b)) {
      CHECK(canonical(*sum));
      // sum/1 == a + b  <=>  sum.value * (as * bs) == (a*bs + b*as) * sum.ts
      const Wide scales = static_cast<Wide>(a.timescale) * b.timescale;
      const Wide numerator = static_cast<Wide>(a.value) * b.timescale +
                             static_cast<Wide>(b.value) * a.timescale;
      CHECK(scales % sum->timescale == 0 &&
             static_cast<Wide>(sum->value) * (scales / sum->timescale) ==
                 numerator);
      CHECK(static_cast<int>(*compareMediaTime(*sum, a)) ==
             (b.value > 0) - (b.value < 0));
    }
  }
}

// T5: the PCM grid conversions. audioFrameAtOrAfter is the mathematical
// ceiling for either sign and is idempotent; exactAudioFrameIndex is defined
// exactly on the grid.
void testAudioFrameGrid() {
  const auto check = [](MediaTime time, std::uint32_t rate) {
    const Wide scaled = static_cast<Wide>(time.value) * rate;
    const auto exact = exactAudioFrameIndex(time, rate);
    const auto ceiling = audioFrameAtOrAfter(time, rate);
    CHECK(exact.has_value() ==
           (scaled % time.timescale == 0 && scaled / time.timescale >= kMin &&
            scaled / time.timescale <= kMax));
    if (exact) CHECK(static_cast<Wide>(*exact) * time.timescale == scaled);
    if (!ceiling) return false;
    CHECK(canonical(*ceiling));
    const auto frame = exactAudioFrameIndex(*ceiling, rate);
    REQUIRE(frame);
    // (frame - 1) * ts < value * rate <= frame * ts
    const Wide above = static_cast<Wide>(*frame) * time.timescale - scaled;
    CHECK(above >= 0 && above < time.timescale);
    CHECK(audioFrameAtOrAfter(*ceiling, rate) == ceiling);
    if (exact) CHECK(*exact == *frame);
    return true;
  };
  CHECK(!audioFrameAtOrAfter({0, 1}, 0) && !exactAudioFrameIndex({0, 1}, 0));
  // EXHAUSTIVE: value [-60,60] x timescale [1,16] x rate [1,16].
  for (std::int64_t value = -60; value <= 60; ++value) {
    for (std::int32_t scale = 1; scale <= 16; ++scale) {
      for (std::uint32_t rate = 1; rate <= 16; ++rate) {
        CHECK(check({value, scale}, rate));
      }
    }
  }
  // TESTED: full-width values at real and extreme rates.
  Random random{4};
  constexpr std::uint32_t rates[] = {8000,  11025, 22050,  44100,     48000,
                                     96000, 192000, 1U,    0x7fffffffU,
                                     0xffffffffU};
  for (int i = 0; i < 300'000; ++i) {
    check({random.wideSigned(), random.scale()}, rates[random.next() % 10U]);
  }
  check({kMin, 1}, 0xffffffffU);
  check({kMax, 1}, 0xffffffffU);
  check({kMin, kMaxScale}, 1);
}

// T6: binary64 <-> MediaTime. exactNonnegativeMediaTime is exact and
// canonical; mediaTimeSeconds is correctly rounded (nearest, ties to even),
// so the pair round-trips every double it admits.
void testSecondsConversions() {
  CHECK(exactNonnegativeMediaTime(0.0) == MediaTime{0, 1});
  CHECK(exactNonnegativeMediaTime(-0.0) == MediaTime{0, 1});
  CHECK(!exactNonnegativeMediaTime(-1.0));
  CHECK(!exactNonnegativeMediaTime(std::numeric_limits<double>::infinity()));
  CHECK(!exactNonnegativeMediaTime(std::numeric_limits<double>::quiet_NaN()));
  CHECK(!exactNonnegativeMediaTime(std::numeric_limits<double>::denorm_min()));
  CHECK(!exactNonnegativeMediaTime(0x1p63));
  CHECK(exactNonnegativeMediaTime(0x1p62) == MediaTime{INT64_C(1) << 62U, 1});
  CHECK(exactNonnegativeMediaTime(0x1p-30) == MediaTime{1, 1 << 30});
  CHECK(!exactNonnegativeMediaTime(0x1p-31));
  Random random{5};
  int admitted = 0;
  for (int i = 0; i < 400'000; ++i) {
    // Uniform over sign-cleared bit patterns in a media-relevant exponent
    // window (2^-40 .. 2^70), with random trailing-zero runs so short
    // fractions occur.
    std::uint64_t bits = random.next() & ((UINT64_C(1) << 52U) - 1U);
    bits &= ~((UINT64_C(1) << (random.next() % 53U)) - 1U);
    bits |= static_cast<std::uint64_t>(1023 + random.in(-40, 70)) << 52U;
    const double seconds = std::bit_cast<double>(bits);
    const auto time = exactNonnegativeMediaTime(seconds);
    if (!time) continue;
    ++admitted;
    CHECK(canonical(*time) && time->value >= 0);
    CHECK(std::has_single_bit(static_cast<std::uint32_t>(time->timescale)));
    const auto back = mediaTimeSeconds(*time);
    CHECK(back && std::bit_cast<std::uint64_t>(*back) == bits);
  }
  CHECK(admitted > 100'000);
  // TESTED: correct rounding against an exact integer oracle. With
  // value in [1, 2^40] and timescale < 2^31 the quotient's ulp exponent e is
  // in [-83, -12], so value * 2^-e < 2^123 is exact in 128 bits.
  for (int i = 0; i < 400'000; ++i) {
    const MediaTime time{random.in(1, INT64_C(1) << random.in(1, 40)),
                         random.scale()};
    const bool negative = (random.next() & 1U) != 0U;
    const auto result =
        mediaTimeSeconds({negative ? -time.value : time.value, time.timescale});
    REQUIRE(result);
    CHECK(std::signbit(*result) == negative);
    int exponent = 0;
    const double fraction = std::frexp(std::fabs(*result), &exponent);
    const auto significand = static_cast<Wide>(std::ldexp(fraction, 53));
    const int ulp = exponent - 53;  // |result| == significand * 2^ulp
    REQUIRE(ulp <= -12 && ulp >= -84);
    // |value/ts - m * 2^ulp| <= 2^(ulp-1), scaled by ts * 2^(1-ulp).
    const Wide error = (static_cast<Wide>(time.value) << (1 - ulp)) -
                       2 * significand * time.timescale;
    const Wide magnitude = error < 0 ? -error : error;
    CHECK(magnitude <= time.timescale);
    if (magnitude == time.timescale) CHECK((significand & 1) == 0);
  }
  CHECK(mediaTimeSeconds({kMin, 1}) == -0x1p63);
  CHECK(!mediaTimeSeconds({1, 0}));
}

// T7: published clock positions are monotone in the frame / host-tick count
// and agree with the single-rational conversion.
void testPositionMonotonicity() {
  Random random{6};
  for (int i = 0; i < 60'000; ++i) {
    const std::uint32_t rate = (random.next() & 1U) != 0U ? 48000U : 44100U;
    const MediaTime origin{random.in(-5'000'000, INT64_C(1) << 40),
                           (random.next() & 1U) != 0U ? 90000
                                                      : static_cast<std::int32_t>(rate)};
    std::uint64_t frame = static_cast<std::uint64_t>(random.in(0, INT64_C(1) << 36));
    double previous = -1.0;
    for (int step = 0; step < 6; ++step) {
      const auto seconds = mediaTimeSecondsAtFrame(origin, frame, rate);
      const auto sum = addMediaTime(
          origin, {static_cast<std::int64_t>(frame), static_cast<std::int32_t>(rate)});
      REQUIRE(sum);
      CHECK(seconds.has_value() == (sum->value >= 0));
      if (seconds) {
        CHECK(seconds == mediaTimeSeconds(*sum));
        CHECK(*seconds >= previous);
        previous = *seconds;
      }
      frame += static_cast<std::uint64_t>(random.in(0, 3));
    }
  }
  // Host-tick projection at every admitted rate: 241 grid ticks, EXHAUSTIVE
  // in the rate, TESTED in origin and tick count.
  using wam::media::native_playback::PlaybackRateRatio;
  for (std::uint32_t ticks = 16; ticks <= 256; ++ticks) {
    const auto divisor = std::gcd(ticks, 64U);
    const PlaybackRateRatio rate{ticks / divisor, 64U / divisor};
    REQUIRE(rate.valid());
    for (int i = 0; i < 200; ++i) {
      const MediaTime origin{random.in(0, INT64_C(1) << 44), random.scale()};
      const std::uint64_t frequency =
          (random.next() & 1U) != 0U ? UINT64_C(1'000'000'000) : UINT64_C(24'000'000);
      std::uint64_t host = random.next() >> (random.next() % 64U);
      double previous = -1.0;
      for (int step = 0; step < 4; ++step) {
        const auto seconds =
            mediaTimeSecondsAtHostTicks(origin, host, frequency, rate);
        if (seconds) {
          CHECK(*seconds >= previous);
          previous = *seconds;
          if (host == 0) CHECK(seconds == mediaTimeSeconds(origin));
        }
        if (host > UINT64_MAX - 3) break;
        host += static_cast<std::uint64_t>(random.in(0, 3));
      }
    }
  }
  CHECK(!mediaTimeSecondsAtHostTicks({-1, 1}, 0, 1, {1, 1}));
  CHECK(!mediaTimeSecondsAtHostTicks({0, 1}, 0, 0, {1, 1}));
  CHECK(!mediaTimeSecondsAtHostTicks({0, 1}, 0, 1, {1, 0}));
  // The widest admitted operands still fit the unchecked 128-bit products.
  CHECK(mediaTimeSecondsAtHostTicks({0, kMaxScale}, UINT64_MAX, UINT64_MAX - 1,
                                     {4, 1}));
}

// T8: the rate admission grid. Every double snaps to a valid reduced ratio,
// snapping is idempotent and monotone.
void testRateGrid() {
  using namespace wam::media::native_playback;
  // EXHAUSTIVE over the 241 admitted grid ticks.
  for (std::uint32_t ticks = 16; ticks <= 256; ++ticks) {
    const double rate = static_cast<double>(ticks) / 64.0;
    const auto ratio = nativeRateRatio(rate);
    CHECK(ratio.valid() && ratio.gridNumerator() == ticks);
    CHECK(std::gcd(ratio.numerator, ratio.denominator) == 1U);
    CHECK(ratio.toDouble() == rate);
    CHECK(nativeRateRatio(ratio.toDouble()) == ratio);
    CHECK(routeForRate(rate) == RateRoute::NativeVersion1);
    // Half-way points round away from zero, and the neighbours of each
    // half-way point land on their own side.
    if (ticks < 256) {
      const double half = (static_cast<double>(ticks) + 0.5) / 64.0;
      CHECK(nativeRateRatio(half).gridNumerator() == ticks + 1);
      CHECK(nativeRateRatio(std::nextafter(half, 0.0)).gridNumerator() == ticks);
    }
  }
  for (const double hostile :
       {std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity(), -1.0, 0.0, 1e300, -1e300,
        std::numeric_limits<double>::denorm_min()}) {
    CHECK(nativeRateRatio(hostile).valid());
    CHECK(routeForRate(hostile) == RateRoute::Fallback);
  }
  CHECK(routeForRate(std::nextafter(0.25, 0.0)) == RateRoute::Fallback);
  CHECK(routeForRate(std::nextafter(4.0, 5.0)) == RateRoute::Fallback);
  // TESTED: monotone over a dense sweep of the window and beyond.
  std::uint64_t previous = 0;
  for (int step = 0; step <= 500'000; ++step) {
    const auto ratio = nativeRateRatio(static_cast<double>(step) * 1e-5);
    CHECK(ratio.valid() && ratio.gridNumerator() >= previous);
    previous = ratio.gridNumerator();
  }
}

// T9: Matroska nanoseconds -> frames recovers the muxer's integer for every
// rounding a muxer could have used, at every admitted rate.
void testNanosecondFrames() {
  constexpr std::uint32_t rates[] = {8000,  11025, 12000, 16000, 22050, 24000,
                                     32000, 44100, 48000, 88200, 96000, 192000};
  // EXHAUSTIVE: frames [0, 65536] x 12 rates x {floor, nearest, ceiling}.
  for (const auto rate : rates) {
    for (std::uint64_t frames = 0; frames <= 65'536; ++frames) {
      const std::uint64_t scaled = frames * UINT64_C(1'000'000'000);
      const std::uint64_t floor = scaled / rate;
      const std::uint64_t nearest = (scaled + rate / 2U) / rate;
      const std::uint64_t ceiling = (scaled + rate - 1U) / rate;
      for (const auto nanoseconds : {floor, nearest, ceiling}) {
        const auto recovered = matroskaFramesFromNanoseconds(
            static_cast<std::int64_t>(nanoseconds), rate, 65'536U);
        if (recovered != static_cast<std::uint32_t>(frames)) {
          CHECK(recovered == static_cast<std::uint32_t>(frames));
          return;
        }
      }
    }
  }
  // TESTED: hostile operands never wrap (UBSan build) and never exceed the
  // ceiling they were given.
  Random random{7};
  for (int i = 0; i < 400'000; ++i) {
    const auto rate = static_cast<std::uint32_t>(random.next() >> (32U + random.next() % 32U));
    const auto ceiling = static_cast<std::uint32_t>(random.next() >> (32U + random.next() % 32U));
    const auto nanoseconds = random.wideSigned();
    const auto frames = matroskaFramesFromNanoseconds(nanoseconds, rate, ceiling);
    if (frames) {
      CHECK(*frames <= ceiling && nanoseconds >= 0 && rate != 0);
      // Within one nanosecond of frames / rate.
      const Wide residual = static_cast<Wide>(nanoseconds) * rate -
                            static_cast<Wide>(*frames) * 1'000'000'000;
      CHECK(residual <= rate && residual >= -static_cast<Wide>(rate));
    }
  }
  CHECK(!matroskaFramesFromNanoseconds(kMax, 0xffffffffU, 0xffffffffU));
  CHECK(!matroskaFramesFromNanoseconds(-1, 48000, 10));
}

// T10: the seek inactivity deadline saturates instead of wrapping and fires
// after exactly inactivity / poll idle polls.
void testSeekDeadline() {
  SeekProgressDeadline deadline;
  const unsigned polls = SeekProgressDeadline::inactivityMilliseconds /
                         SeekProgressDeadline::pollMilliseconds;
  for (unsigned poll = 1; poll < polls; ++poll) CHECK(!deadline.expired(0));
  CHECK(deadline.expired(0));
  for (unsigned poll = 0; poll < 100'000; ++poll) {
    CHECK(deadline.expired(0));
    CHECK(deadline.idleMilliseconds ==
           SeekProgressDeadline::inactivityMilliseconds);
  }
  CHECK(!deadline.expired(1));  // progress always reopens it
  CHECK(deadline.idleMilliseconds == 0);
  // Any change counts, including a counter that moved backwards.
  for (unsigned poll = 1; poll < polls; ++poll) CHECK(!deadline.expired(1));
  CHECK(!deadline.expired(0));
}

// T11, T12: AacPacketTimeline. After any accepted sequence of appends the
// packet table is strictly ordered, positive and gap-free, and both lookups
// invert it. The generator covers in-bound jitter, forward gaps (declared
// silence), backward re-anchors (short access units) and off-grid stamps.
struct TimelineStats {
  std::uint64_t accepted{0}, refused{0}, reanchored{0}, shortened{0};
};

// `stamps` are the ones the accepted packets were appended with.
void checkTimeline(const AacPacketTimeline& timeline,
                   const std::vector<MediaTime>& stamps, bool finished) {
  const std::size_t count = timeline.size();
  REQUIRE(stamps.size() == count);
  for (std::size_t i = 0; i < count; ++i) {
    const auto packet = timeline.packet(i);
    if (packet.duration <= 0) {
      CHECK(packet.duration > 0);
      return;
    }
    if (i + 1 < count) {
      if (packet.start + packet.duration != timeline.packet(i + 1).start) {
        CHECK(packet.start + packet.duration == timeline.packet(i + 1).start);
        return;
      }
    } else if (finished) {
      CHECK(packet.duration <= 1024);
    }
    if (timeline.find(stamps[i]) != i ||
        timeline.indexAtFrame(packet.start) != i ||
        timeline.indexAtFrame(packet.start + packet.duration - 1) != i) {
      CHECK(timeline.find(stamps[i]) == i);
      CHECK(timeline.indexAtFrame(packet.start) == i);
      CHECK(timeline.indexAtFrame(packet.start + packet.duration - 1) == i);
      return;
    }
  }
  if (count != 0) {
    CHECK(timeline.indexAtFrame(timeline.packet(0).start - 1) == 0);
    CHECK(timeline.indexAtFrame(kMax) == count - 1);
    CHECK(timeline.lastStamp() == stamps.back());
  }
}

void testAacTimeline() {
  Random random{8};
  TimelineStats stats;
  for (int sequence = 0; sequence < 20'000; ++sequence) {
    const std::uint32_t rate = (random.next() & 1U) != 0U ? 48000U : 44100U;
    // Stamps in frames * multiplier / (rate * multiplier): multiplier > 1
    // makes sub-frame (off-grid) stamps expressible.
    const std::int32_t multiplier = (random.next() % 4U) == 0U ? 3 : 1;
    const std::int32_t scale = static_cast<std::int32_t>(rate) * multiplier;
    AacPacketTimeline timeline(rate);
    std::vector<MediaTime> stamps;
    std::int64_t expected = random.in(-4096, 1 << 20);  // next on-grid frame
    bool alive = true;
    const int length = static_cast<int>(random.in(1, 60));
    for (int packet = 0; packet < length && alive; ++packet) {
      std::int64_t stamp = expected * multiplier;
      switch (random.next() % 12U) {
      case 0:  // jitter inside the 256-frame bound
      case 1:
      case 2:
        stamp += random.in(-256, 256) * multiplier;
        break;
      case 3:  // jitter straddling the bound
        stamp += random.in(-300, 300) * multiplier;
        break;
      case 4:  // short access unit: the next stamp arrives early
        stamp -= random.in(257, 1100) * multiplier;
        break;
      case 5:  // declared silence: the next stamp arrives late
        stamp += random.in(257, 5000) * multiplier;
        break;
      case 6:  // off-grid stamp (only expressible when multiplier > 1)
        stamp += random.in(-2 * multiplier, 2 * multiplier);
        break;
      default:
        break;
      }
      const auto before = timeline.size();
      const std::int64_t origin = before == 0 ? 0 : timeline.back().start;
      const bool accepted = timeline.append(
          {stamp, scale}, {random.in(1, 1024), static_cast<std::int32_t>(rate)});
      if (!accepted) {
        ++stats.refused;
        alive = false;  // both callers abandon the timeline on refusal
        break;
      }
      ++stats.accepted;
      stamps.push_back({stamp, scale});
      REQUIRE(timeline.size() == before + 1);
      if (before != 0) {
        const auto previous = timeline.packet(before - 1);
        if (timeline.back().start - previous.start != 1024) {
          ++stats.reanchored;
        }
        if (previous.start != origin) ++stats.shortened;
      }
      expected = timeline.back().start + 1024;
      checkTimeline(timeline, stamps, false);
    }
    if (alive && timeline.finish()) checkTimeline(timeline, stamps, true);
  }
  // The generator must actually reach the interesting branches.
  CHECK(stats.accepted > 100'000 && stats.refused > 1'000);
  CHECK(stats.reanchored > 10'000 && stats.shortened > 500);

  // Grid projection is the identity on its own output and symmetric in the
  // bound: EXHAUSTIVE over residuals [-300, 300] at ordinals 0..3.
  for (std::int64_t residual = -300; residual <= 300; ++residual) {
    for (std::uint64_t ordinal = 0; ordinal < 4; ++ordinal) {
      const auto grid = static_cast<std::int64_t>(ordinal) * 1024 + 7;
      const auto projected =
          projectAacPacketGrid({grid + residual, 48000}, 7, ordinal, 48000);
      CHECK(projected.has_value() == (residual >= -256 && residual <= 256));
      if (projected) {
        CHECK(projected == MediaTime{grid, 48000});
        CHECK(projectAacPacketGrid(*projected, 7, ordinal, 48000) == projected);
      }
    }
  }
  CHECK(!projectAacPacketGrid({0, 48000}, kMax, 1, 48000));
  CHECK(!projectAacPacketGrid({0, 48000}, 0, UINT64_MAX, 48000));
  CHECK(!projectAacPacketGrid({0, 48000}, 0, 0, 0x80000000U));
  CHECK(projectAacPacketGrid({kMin, kMaxScale}, kMin, 0, 0x7fffffffU) ==
        MediaTime{kMin, kMaxScale});
  AacPacketTimeline empty(48000);
  CHECK(!empty.finish() && !empty.find({0, 48000}) &&
         empty.indexAtFrame(0) == 0);
  // appendExtent keeps the same shape or refuses.
  AacPacketTimeline extents(44100);
  CHECK(extents.appendExtent({0, 1000}, -2048, 4096));
  CHECK(!extents.appendExtent({1, 1000}, 2047, 1));    // gap
  CHECK(!extents.appendExtent({0, 1000}, 2048, 1));    // not later
  CHECK(!extents.appendExtent({1, 1000}, 2048, 0));    // empty extent
  CHECK(extents.appendExtent({1, 1000}, 2048, kMax - 2048));
  CHECK(!extents.appendExtent({2, 1000}, kMax, 1));    // end would wrap
  checkTimeline(extents, {{0, 1000}, {1, 1000}}, false);
}

// T13: FFmpeg stamps. AV_NOPTS_VALUE stays unknown and every other stamp is
// the exact rational pts * num / den.
void testAvcodecTime() {
  CHECK(!avcodecExactTime(kMin, 1, 1));
  CHECK(!avcodecExactTime(0, 0, 1) && !avcodecExactTime(0, 1, 0) &&
         !avcodecExactTime(0, -1, 1) && !avcodecExactTime(0, 1, -1));
  CHECK(avcodecExactTime(kMin + 1, 1, 1) == MediaTime{kMin + 1, 1});
  CHECK(avcodecExactTime(kMax, kMaxScale, kMaxScale) == MediaTime{kMax, 1});
  CHECK(!avcodecExactTime(kMax, 2, 1));
  for (std::int64_t pts = -50; pts <= 50; ++pts) {
    for (std::int32_t n = 1; n <= 12; ++n) {
      for (std::int32_t d = 1; d <= 12; ++d) {
        const auto time = avcodecExactTime(pts, n, d);
        REQUIRE(time);
        CHECK(canonical(*time));
        CHECK(static_cast<Wide>(time->value) * d ==
               static_cast<Wide>(pts) * n * time->timescale);
      }
    }
  }
}

// T14: audio priming never asks for a negative first frame and is monotone in
// the presentation frame, for every codec row.
void testAudioPriming() {
  for (std::size_t index = 0; index < kMediaCodecCount; ++index) {
    const auto codec = static_cast<MediaCodec>(index);
    for (const std::int64_t framesPerPacket : {1, 960, 1024, 1152, 2048, 65'536}) {
      const auto priming = audioPrimingFrames(codec, framesPerPacket);
      CHECK(priming >= kAudioPrimingAccessUnits * framesPerPacket);
      std::int64_t previous = 0;
      for (std::int64_t frame = -3; frame < 4 * priming + 3; frame += priming / 7 + 1) {
        const auto ceiling = audioPrimingCeilingFrame(frame, codec, framesPerPacket);
        CHECK(ceiling >= 0 && ceiling >= previous);
        CHECK(ceiling == 0 || ceiling == frame - priming);
        previous = ceiling;
      }
    }
  }
}

}  // namespace

int main() {
  testFromTicks();
  testToTicks();
  testAddSubtractCompare();
  testAudioFrameGrid();
  testSecondsConversions();
  testPositionMonotonicity();
  testRateGrid();
  testNanosecondFrames();
  testSeekDeadline();
  testAacTimeline();
  testAvcodecTime();
  testAudioPriming();
  if (failures != 0) {
    std::cerr << failures << " time invariant expectation(s) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "time invariants: all expectations passed\n";
  return EXIT_SUCCESS;
}
