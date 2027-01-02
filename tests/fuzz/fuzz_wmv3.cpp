// The in-tree WMV3 (VC-1 Simple/Main) decoder (third_party/wam-wmcodecs),
// reached from an ASF/WMV open through SoftwareWmv3Decoder. Bytes 0-1 pick
// the coded size; piece 0 of the rest (split on "FUZZ") is the STRUCT_C
// sequence header, later pieces are frames.
#include "fuzz_support.hpp"

#include <wmv3dec.h>

WAM_FUZZ_TARGET(wmv3) {
  if (size < 2) return 0;
  const int width = 1 + data[0] % 200;
  const int height = 1 + data[1] % 200;
  const auto pieces = wam::fuzz::splitInput({data + 2, size - 2}, 64);
  const auto header = pieces[0];
  if (header.empty() || wmv3_sequence_supported(header.data(), header.size()) != 1) return 0;
  Wmv3Decoder* decoder = wmv3_decoder_open(header.data(), header.size(), width, height);
  if (decoder == nullptr) return 0;
  volatile std::uint8_t sink = 0;
  for (std::size_t i = 1; i < pieces.size(); ++i) {
    Wmv3Frame frame{};
    if (wmv3_decode(decoder, pieces[i].data(), pieces[i].size(), &frame) != 1) continue;
    WAM_FUZZ_CHECK(frame.width == width && frame.height == height);
    // Touch the last pixel of every plane so ASan proves the stated geometry.
    for (int plane = 0; plane < 3; ++plane) {
      const int w = plane == 0 ? frame.width : (frame.width + 1) / 2;
      const int h = plane == 0 ? frame.height : (frame.height + 1) / 2;
      WAM_FUZZ_CHECK(frame.linesize[plane] >= w);
      sink = sink + frame.data[plane][0] +
             frame.data[plane][static_cast<std::size_t>(h - 1) * frame.linesize[plane] + w - 1];
    }
  }
  wmv3_decoder_close(decoder);
  return 0;
}
