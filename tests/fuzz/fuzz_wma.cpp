// The in-tree WMA v2 decoder (third_party/wam-wmcodecs), reached from an ASF
// open through WamWmaBackend. Piece 0 (split on "FUZZ") is the WAVEFORMATEX
// the ASF stream header carries, later pieces are payloads; configuration
// mirrors WamWmaBackend::configure.
#include "fuzz_support.hpp"

#include "media/codec/wma.hpp"

#include <wam_wmcodecs.h>

#include <array>
#include <vector>

WAM_FUZZ_TARGET(wma) {
  const auto pieces = wam::fuzz::splitInput({data, size}, 64);
  const auto format = wam::media::codec::parseWmaWaveFormat(wam::fuzz::asBytes(pieces[0]));
  if (!format || format->channels < 1 || format->channels > 2) return 0;
  const wam_wma_config config{
      format->channels, static_cast<int>(format->sampleRate),
      static_cast<std::int64_t>(format->averageBytesPerSecond) * 8, format->blockAlign,
      reinterpret_cast<const std::uint8_t*>(format->codecData.data()),
      static_cast<int>(format->codecData.size())};
  wam_wma_decoder* decoder = wam_wma_create(&config);
  if (decoder == nullptr) return 0;
  const int capacity = wam_wma_max_samples(decoder);
  WAM_FUZZ_CHECK(capacity > 0 && capacity <= (1 << 16));
  WAM_FUZZ_CHECK(wam_wma_frame_length(decoder) <= capacity);
  // A guard float past each plane catches a write beyond `capacity`.
  std::vector<float> planar(static_cast<std::size_t>(capacity + 1) * 2, 7.0F);
  std::array<float*, 2> planes{planar.data(), planar.data() + capacity + 1};
  for (std::size_t i = 1; i < pieces.size(); ++i) {
    const auto* packet = pieces[i].data();
    const int bytes = static_cast<int>(pieces[i].size());
    static_cast<void>(wam_wma_superframe_frames(decoder, packet, bytes));
    const int produced = wam_wma_decode(decoder, packet, bytes, planes.data(), capacity);
    WAM_FUZZ_CHECK(produced <= capacity);
    if (i % 7 == 0) wam_wma_flush(decoder);
  }
  WAM_FUZZ_CHECK(wam_wma_drain(decoder, planes.data(), capacity) <= capacity);
  WAM_FUZZ_CHECK(planar[capacity] == 7.0F && planar.back() == 7.0F);
  static_cast<void>(wam_wma_uses_noise_coding(decoder));
  wam_wma_destroy(decoder);
  return 0;
}
