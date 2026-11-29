#pragma once

#include "expect.hpp"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>

// The shared generator for the bug-property tests (docs/bug-properties.md).
// Each property states the general rule a fixed bug violated and checks it
// over generated inputs. Runs are deterministic: case N of a property always
// draws from seed base+N, a failure prints that seed and the input, and
// WAM_PROPERTY_SEED=<seed> replays exactly that one case.
namespace wam::test {

// SplitMix64: tiny, seedable, the same sequence on every platform.
class Random {
 public:
  explicit Random(std::uint64_t seed) noexcept : state_(seed) {}

  std::uint64_t next() noexcept {
    std::uint64_t z = (state_ += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31U);
  }

  // Uniform in [low, high], both inclusive. The modulo bias is irrelevant at
  // these ranges; determinism is what matters.
  std::int64_t range(std::int64_t low, std::int64_t high) noexcept {
    const auto span = static_cast<std::uint64_t>(high) -
                      static_cast<std::uint64_t>(low) + 1U;
    return static_cast<std::int64_t>(
        static_cast<std::uint64_t>(low) + (span == 0 ? next() : next() % span));
  }

  bool chance(std::uint32_t numerator, std::uint32_t denominator) noexcept {
    return next() % denominator < numerator;
  }

  double unit() noexcept {
    return static_cast<double>(next() >> 11U) * 0x1.0p-53;
  }

  template <typename T, std::size_t N>
  const T& pick(const T (&values)[N]) noexcept {
    return values[next() % N];
  }

 private:
  std::uint64_t state_;
};

// Runs body(random, describe) for `cases` seeds. The body returns true when
// the property holds and writes the generated input to `describe`, which is
// printed with the seed for the first few failing cases.
template <typename Body>
void forAll(const char* property, std::uint64_t baseSeed, int cases,
            Body&& body) {
  std::uint64_t first = baseSeed;
  std::uint64_t last = baseSeed + static_cast<std::uint64_t>(cases);
  if (const char* replay = std::getenv("WAM_PROPERTY_SEED")) {
    first = std::strtoull(replay, nullptr, 0);
    last = first + 1;
  }
  int failed = 0;
  for (std::uint64_t seed = first; seed != last; ++seed) {
    Random random(seed);
    std::ostringstream describe;
    if (body(random, describe)) {
      continue;
    }
    if (++failed <= 3) {
      std::cerr << "FAIL: " << property << " [seed " << seed << "] "
                << describe.str() << '\n';
    }
  }
  if (failed != 0) {
    expect(false, std::string(property) + ": " + std::to_string(failed) +
                      " failing case(s)");
  }
}

}  // namespace wam::test
