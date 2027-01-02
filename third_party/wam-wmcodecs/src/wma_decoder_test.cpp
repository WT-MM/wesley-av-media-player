// SPDX-License-Identifier: LGPL-2.1-or-later
// Stream parameters the WMA v2 decoder must refuse. Built with ASan/UBSan
// (see CMakeLists.txt): the bit-rate case is only visible to UBSan.
#include "wma_decoder.cpp"

#include <cstdio>
#include <string_view>

namespace {

wam_wma_decoder* create(int rate, std::int64_t bit_rate, std::uint8_t flags = 0) {
  const std::uint8_t extradata[6] = {0, 0, 0, 0, flags, 0};
  const wam_wma_config config{1, rate, bit_rate, 64, extradata, 6};
  return wam_wma_create(&config);
}

// Above 49047 Hz the 25 critical bands end short of the block (2028 of 2048
// samples at 49500 Hz). This packet codes 25 exponents, all delta 0, and then
// the five more that the next block size's first bands (4 samples each) would
// complete it with, so it only decodes by reading past the row.
bool readsPastBandRow() {
  constexpr std::string_view kBits =
      "000000"                                      // block lengths: 2048 throughout
      "1" "0000001"                                 // channel coded, total gain 1
      "0000000000000000000000000" "00000"           // 25 exponents, 5 past the row
      "011110";                                     // end of block
  std::uint8_t packet[64] = {};
  for (std::size_t i = 0; i < kBits.size(); i++)
    if (kBits[i] == '1') packet[i / 8] |= std::uint8_t(0x80 >> (i % 8));
  // Flags: VLC exponents, variable block lengths.
  wam_wma_decoder* decoder = create(49500, 64000, 1 | 4);
  if (!decoder) return false;
  std::vector<float> pcm(size_t(wam_wma_max_samples(decoder)));
  float* out[] = {pcm.data()};
  const bool decoded = wam_wma_decode(decoder, packet, sizeof(packet), out, int(pcm.size())) >= 0;
  wam_wma_destroy(decoder);
  return decoded;
}

}  // namespace

int main() {
  int failures = 0;
  const auto expect = [&](bool ok, const char* what) {
    if (!ok) std::fprintf(stderr, "FAIL: %s\n", what), failures++;
  };
  for (int rate : {8000, 11025, 16000, 22050, 32000, 44100, 48000}) {
    wam_wma_decoder* decoder = create(rate, 64000, 1 | 4);
    expect(decoder != nullptr, "a standard sample rate is accepted");
    wam_wma_destroy(decoder);
  }
  expect(!readsPastBandRow(), "exponents stay inside their band row");
  // nAvgBytesPerSec = 2^30 at 1 Hz: bytes per frame far past int.
  expect(create(1, std::int64_t{1} << 33) == nullptr, "an impossible bit rate is refused");
  return failures ? 1 : 0;
}
