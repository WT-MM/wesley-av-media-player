// Go to Time parsing, the A-B loop state machine and wrap rule, and the
// subtitle delay clamp (src/qt/transport_math.hpp).
#include "qt/transport_math.hpp"

#include <cmath>
#include <cstdio>
#include <random>
#include <string>

#include "support/expect.hpp"

namespace {

using namespace wam::qt::transport;

bool near(std::optional<double> value, double expected) {
  return value && std::abs(*value - expected) < 1e-9;
}

void testParseTimecode() {
  expect(near(parseTimecode("1:02:03.5"), 3723.5), "h:m:s.f");
  expect(near(parseTimecode("2:03"), 123), "m:s");
  expect(near(parseTimecode("93"), 93), "seconds over 59 alone are fine");
  expect(near(parseTimecode("93.25"), 93.25), "fractional seconds");
  expect(near(parseTimecode("  0:05,5 "), 5.5), "whitespace and a decimal comma");
  expect(near(parseTimecode("0"), 0), "zero");
  expect(near(parseTimecode("120:00"), 7200), "the first field may exceed 59");
  for (const char *bad : {"", " ", "abc", "-5", "1:60", "1:2:60", "1::2", ":5", "5:", "1:2:3:4",
                          "1.5:00", "5.", ".5", "1e3", "+5", "12345678", "1:0a"})
    expect(!parseTimecode(bad), std::string("rejects '") + bad + "'");
  // Property: formatting any whole-millisecond time as h:mm:ss.mmm round-trips.
  std::mt19937 random(7);
  std::uniform_int_distribution<long long> ms(0, 99LL * 3600 * 1000);
  for (int i = 0; i < 2000; ++i) {
    const long long t = ms(random);
    char text[64];
    std::snprintf(text, sizeof text, "%lld:%02lld:%02lld.%03lld", t / 3600000, t / 60000 % 60,
                  t / 1000 % 60, t % 1000);
    expect(near(parseTimecode(text), static_cast<double>(t) / 1000.0), std::string("round-trips ") + text);
  }
}

void testAbLoopCycle() {
  AbLoop loop;
  loop = cycleAbLoop(loop, 3);
  expect(loop.hasStart() && !loop.active() && loop.a == 3, "first press sets A");
  const AbLoop tooShort = cycleAbLoop(loop, 3.05);
  expect(tooShort.a == 3 && !tooShort.active(), "a B within 0.1 s of A is refused");
  loop = cycleAbLoop(loop, 1);
  expect(loop.active() && loop.a == 1 && loop.b == 3, "a B before A swaps");
  loop = cycleAbLoop(loop, 8);
  expect(!loop.hasStart() && !loop.active(), "third press clears");
  expect(!cycleAbLoop(AbLoop{}, std::nan("")).hasStart(), "a non-finite position sets nothing");
}

bool is(const std::optional<AbLoop>& loop, double a, double b) {
  return loop && loop->a == a && loop->b == b;
}

void testLoopPoints() {
  expect(is(setLoopPoint(AbLoop{}, false, 4), 4, -1), "a start alone waits for its end");
  expect(is(setLoopPoint(AbLoop{}, true, 4), 0, 4), "an end alone loops from the beginning");
  expect(is(setLoopPoint(AbLoop{4, -1}, true, 9), 4, 9), "an end after a start completes the loop");
  expect(is(setLoopPoint(AbLoop{4, -1}, true, 1), 1, 4), "an end before a lone start swaps, as L does");
  expect(is(setLoopPoint(AbLoop{2, 8}, false, 5), 5, 8), "a new start keeps the end");
  expect(is(setLoopPoint(AbLoop{2, 8}, true, 5), 2, 5), "a new end keeps the start");
  expect(is(setLoopPoint(AbLoop{2, 8}, false, 9), 9, -1), "a start past the end unsets the end");
  expect(is(setLoopPoint(AbLoop{2, 8}, true, 1), 0, 1), "an end before the start loops from the beginning");
  expect(!setLoopPoint(AbLoop{}, true, 0.05), "an end at the very start of the file is too short a loop");
  expect(!setLoopPoint(AbLoop{4, -1}, true, 4.05), "an end on its start is too short a loop");
  expect(!setLoopPoint(AbLoop{2, 8}, true, 2.05) && !setLoopPoint(AbLoop{2, 8}, false, 7.95),
         "an end moved onto the other one is too short a loop");
  expect(!setLoopPoint(AbLoop{2, 8}, true, std::nan("")), "a non-finite time sets nothing");
}

void testFitLoop() {
  expect(is(fitLoop(2, 8, 0), 2, 8), "a length not known yet cuts nothing");
  expect(is(fitLoop(2, 30, 20), 2, 20), "a loop past the end of the file ends with it");
  expect(!fitLoop(21, 30, 20), "a loop outside the file is none");
  expect(!fitLoop(5, 5.05, 20) && !fitLoop(6, 5, 20), "a loop shorter than the minimum is none");
  expect(fitLoop(7.7, 7.7 + kMinimumLoopSeconds, 20).has_value(), "exactly the minimum is a loop");
}

void testAbLoopWrap() {
  const AbLoop loop{2, 5};
  expect(abLoopShouldWrap(loop, 4.97, 5.0, 1.0), "exactly at B wraps");
  expect(abLoopShouldWrap(loop, 4.9, 5.2, 1.0), "an update that overshoots B wraps");
  expect(!abLoopShouldWrap(loop, 4.9, 4.99, 1.0), "short of B does not");
  expect(!abLoopShouldWrap(loop, 3.0, 12.0, 1.0), "a manual seek past B from inside does not wrap");
  expect(!abLoopShouldWrap(loop, 7.0, 7.03, 1.0), "playing outside the loop does not wrap");
  expect(!abLoopShouldWrap(loop, 1.0, 5.5, 10.0), "starting before A does not wrap");
  expect(!abLoopShouldWrap(AbLoop{2, -1}, 4.9, 5.1, 1.0), "A alone never wraps");
  expect(!abLoopShouldWrap(loop, 5.0, 5.1, 1.0), "already at B is not inside the loop");
}

void testSubtitleDelay() {
  double delay = 0;
  for (int i = 0; i < 3; ++i) delay = clampSubtitleDelay(delay + kSubtitleDelayStepSeconds);
  expect(delay == 0.3, "three steps are exactly 0.3");
  expect(clampSubtitleDelay(99) == kMaximumSubtitleDelaySeconds, "clamped high");
  expect(clampSubtitleDelay(-99) == -kMaximumSubtitleDelaySeconds, "clamped low");
  expect(clampSubtitleDelay(std::nan("")) == 0, "NaN resets");
}

}  // namespace

int main() {
  testParseTimecode();
  testAbLoopCycle();
  testLoopPoints();
  testFitLoop();
  testAbLoopWrap();
  testSubtitleDelay();
  if (failures != 0) {
    std::cerr << failures << " failure(s)\n";
    return 1;
  }
  std::cout << "transport_math: ok\n";
  return 0;
}
