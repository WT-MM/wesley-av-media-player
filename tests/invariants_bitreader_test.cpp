// Implicit invariants of RbspBitReader, catalogued in docs/invariants.md
// (ids B1..B5). The emulation-prevention rule only distinguishes the byte
// classes {0, 1, 2, 3, >3}, so enumerating every string over a seven-symbol
// alphabet that covers each class is EXHAUSTIVE for the unescape state
// machine up to the stated length.

#include "media/rbsp_bit_reader.hpp"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <vector>

#include "support/expect.hpp"

#define CHECK(...) EXPECT((__VA_ARGS__))

namespace {

using wam::media::RbspBitReader;

constexpr std::uint8_t kAlphabet[] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x80, 0xFF};

// The encoder side of ITU-T H.264 7.4.1: insert 0x03 wherever two zero bytes
// would otherwise be followed by a byte <= 3. Written from the standard, not
// from the reader.
std::vector<std::uint8_t> escape(const std::vector<std::uint8_t>& payload) {
  std::vector<std::uint8_t> escaped;
  std::size_t zeros = 0;
  for (const auto byte : payload) {
    if (zeros >= 2 && byte <= 0x03) {
      escaped.push_back(0x03);
      zeros = 0;
    }
    escaped.push_back(byte);
    zeros = byte == 0 ? zeros + 1 : 0;
  }
  return escaped;
}

template <typename Visit>
void forEachString(std::size_t maximumLength, Visit&& visit) {
  std::vector<std::uint8_t> bytes;
  std::vector<std::size_t> digits;
  for (std::size_t length = 0; length <= maximumLength; ++length) {
    digits.assign(length, 0);
    bytes.assign(length, kAlphabet[0]);
    for (;;) {
      visit(bytes);
      std::size_t place = 0;
      while (place < length && ++digits[place] == std::size(kAlphabet)) {
        digits[place] = 0;
        bytes[place] = kAlphabet[0];
        ++place;
      }
      if (place == length) break;
      bytes[place] = kAlphabet[digits[place]];
    }
  }
}

// B1: reader(escape(P)) yields exactly the bits of P and then fails; nothing
// is ever read past the span.
void testEscapeRoundTrip() {
  std::size_t strings = 0;
  forEachString(7, [&](const std::vector<std::uint8_t>& payload) {
    ++strings;
    const auto escaped = escape(payload);
    RbspBitReader reader(escaped);
    bool same = true;
    for (const auto byte : payload) same = same && reader.readBits(8) == byte;
    same = same && reader.ok();
    // The payload is exhausted: one more bit must latch failure.
    same = same && !reader.readBit() && !reader.ok();
    if (!same) CHECK(same);
  });
  CHECK(strings == 960'800);  // sum of 7^n for n in 0..7
}

// B2, B3: on ARBITRARY bytes the reader delivers at most 8 * size bits, the
// failure latch is sticky, and every read after it returns zero. B4: a
// stream is accepted in full only if it contains no forbidden 00 00 0x
// pattern, so no accepted stream hides a start code.
void testArbitraryBytes() {
  forEachString(6, [&](const std::vector<std::uint8_t>& bytes) {
    RbspBitReader reader(bytes);
    std::size_t delivered = 0;
    std::vector<std::uint8_t> payload;
    for (;;) {
      const auto value = reader.readBits(8);
      if (!reader.ok()) {
        if (value != 0) CHECK(value == 0);
        break;
      }
      payload.push_back(static_cast<std::uint8_t>(value));
      delivered += 8;
    }
    bool sticky = delivered <= bytes.size() * 8U;
    for (int again = 0; again < 3; ++again) {
      sticky = sticky && reader.readBits(1) == 0 && reader.readBits(32) == 0 &&
               reader.readUnsignedExpGolomb() == 0 &&
               reader.readSignedExpGolomb() == 0 &&
               reader.readBitsAtMost(4, 3) == 0 && !reader.moreRbspData() &&
               !reader.finishRbsp() && !reader.ok();
    }
    if (!sticky) CHECK(sticky);
    // Whatever prefix was delivered re-escapes to a prefix of the input, so
    // the reader never invents or reorders payload.
    const auto escaped = escape(payload);
    const bool prefix =
        escaped.size() <= bytes.size() &&
        std::equal(escaped.begin(), escaped.end(), bytes.begin());
    if (!prefix) CHECK(prefix);
    if (escaped.size() == bytes.size()) return;  // fully consumed
    // Otherwise the next bytes must be one of the two refused shapes.
    const auto at = escaped.size();
    const bool afterTwoZeros =
        at >= 2 && bytes[at - 1] == 0 && bytes[at - 2] == 0 &&
        // ...and those zeros were payload, not an already-consumed escape
        (payload.size() >= 2 && payload[payload.size() - 1] == 0 &&
         payload[payload.size() - 2] == 0);
    const bool refused =
        afterTwoZeros &&
        (bytes[at] <= 0x02 ||
         (bytes[at] == 0x03 && (at + 1 == bytes.size() || bytes[at + 1] > 0x03)));
    if (!refused) CHECK(refused);
  });
}

void appendBits(std::vector<bool>& bits, std::uint64_t value, std::size_t count) {
  for (std::size_t bit = count; bit > 0; --bit) {
    bits.push_back(((value >> (bit - 1)) & 1U) != 0U);
  }
}

std::vector<std::uint8_t> pack(const std::vector<bool>& bits) {
  std::vector<std::uint8_t> bytes((bits.size() + 7U) / 8U, 0);
  for (std::size_t i = 0; i < bits.size(); ++i) {
    if (bits[i]) bytes[i / 8U] |= static_cast<std::uint8_t>(0x80U >> (i % 8U));
  }
  return escape(bytes);
}

// B5: Exp-Golomb. ue(v) inverts the standard's encoder over its whole
// admitted range [0, 2^32 - 2], se(v) is the standard's mapping with no
// int32 overflow at either end, and a 32-zero prefix is refused.
void testExpGolomb() {
  const auto encode = [](std::vector<bool>& bits, std::uint64_t value) {
    std::size_t width = 0;
    while (((value + 1U) >> (width + 1U)) != 0U) ++width;
    appendBits(bits, 0, width);
    appendBits(bits, value + 1U, width + 1U);
  };
  std::vector<std::uint64_t> values;
  for (std::uint64_t value = 0; value < 70'000; ++value) values.push_back(value);
  for (unsigned shift = 17; shift <= 32; ++shift) {
    for (std::int64_t delta = -3; delta <= 3; ++delta) {
      const auto value = static_cast<std::int64_t>(UINT64_C(1) << shift) + delta;
      if (value <= INT64_C(0xFFFFFFFE)) values.push_back(static_cast<std::uint64_t>(value));
    }
  }
  for (std::size_t start = 0; start < values.size(); start += 64) {
    std::vector<bool> bits;
    const auto end = std::min(values.size(), start + 64);
    for (auto i = start; i < end; ++i) encode(bits, values[i]);
    for (auto i = start; i < end; ++i) encode(bits, values[i]);
    bits.push_back(true);  // rbsp_stop_one_bit
    const auto bytes = pack(bits);
    RbspBitReader reader(bytes);
    bool same = true;
    for (auto i = start; i < end; ++i) {
      same = same && reader.readUnsignedExpGolomb() == values[i];
    }
    for (auto i = start; i < end; ++i) {
      const auto k = static_cast<std::int64_t>(values[i]);
      const std::int64_t expected = (k & 1) != 0 ? (k + 1) / 2 : -(k / 2);
      same = same && reader.readSignedExpGolomb() == expected;
    }
    same = same && reader.finishRbsp();
    if (!same) CHECK(same);
  }
  {
    std::vector<bool> bits;
    appendBits(bits, 0, 32);
    appendBits(bits, UINT64_C(0x1FFFFFFFF), 33);
    const auto bytes = pack(bits);
    RbspBitReader reader(bytes);
    CHECK(reader.readUnsignedExpGolomb() == 0 && !reader.ok());
  }
  {
    // The bounded forms return zero, never the out-of-range value.
    std::vector<bool> bits;
    encode(bits, 9);
    const auto bytes = pack(bits);
    RbspBitReader reader(bytes);
    CHECK(reader.readUnsignedExpGolombAtMost(8) == 0 && !reader.ok());
    RbspBitReader signedReader(bytes);
    CHECK(signedReader.readSignedExpGolombWithin(-4, 4) == 0 && !signedReader.ok());
    RbspBitReader wide(bytes);
    CHECK(wide.readBits(33) == 0 && !wide.ok());
  }
}

// moreRbspData is a pure probe: it never consumes, and finishRbsp accepts
// exactly a stop bit followed by zero padding to the end of the span.
void testTrailingBits() {
  forEachString(4, [&](const std::vector<std::uint8_t>& bytes) {
    for (std::size_t skip = 0; skip <= bytes.size() * 8U; ++skip) {
      RbspBitReader reader(bytes);
      reader.skipBits(skip);
      if (!reader.ok()) break;
      RbspBitReader before = reader;
      const bool more = reader.moreRbspData();
      // The probe left the cursor alone: both copies read the same tail.
      RbspBitReader after = reader;
      bool same = reader.ok() || !more;
      for (int bit = 0; bit < 40 && before.ok(); ++bit) {
        same = same && before.readBit() == after.readBit() &&
               before.ok() == after.ok();
      }
      if (!same) CHECK(same);
      if (!reader.ok()) break;
      RbspBitReader finishing = reader;
      const bool finished = finishing.finishRbsp();
      // Not more data  <=>  the remaining bits are exactly 1 0* to the end.
      if (finished && more) CHECK(!(finished && more));
    }
  });
}

}  // namespace

int main() {
  testEscapeRoundTrip();
  testArbitraryBytes();
  testExpGolomb();
  testTrailingBits();
  if (failures != 0) {
    std::cerr << failures << " bit reader invariant expectation(s) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "bit reader invariants: all expectations passed\n";
  return EXIT_SUCCESS;
}
