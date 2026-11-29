// Video codec configuration records as they arrive from a container: avcC,
// hvcC, av1C, vpcC, MPEG-4 Visual esds/VOL headers and the VP8/VP9 keyframe
// headers that stand in for a missing record. Input byte 0 picks the codec,
// byte 1 the record kind; the rest is the record.
#include "fuzz_support.hpp"

#include "media/video_codec_configuration.hpp"

#include <array>

WAM_FUZZ_TARGET(video_config) {
  using namespace wam::media;
  if (size < 2) return 0;
  constexpr MediaCodec kCodecs[] = {MediaCodec::H264,        MediaCodec::Hevc,
                                    MediaCodec::Av1,         MediaCodec::Vp9,
                                    MediaCodec::Vp8,         MediaCodec::Mpeg4Visual,
                                    MediaCodec::Mpeg2Video,  MediaCodec::Unknown};
  constexpr MediaCodecConfigurationKind kKinds[] = {
      MediaCodecConfigurationKind::None,  MediaCodecConfigurationKind::AvcC,
      MediaCodecConfigurationKind::HvcC,  MediaCodecConfigurationKind::Av1C,
      MediaCodecConfigurationKind::VpcC,  MediaCodecConfigurationKind::AudioMagicCookie,
      MediaCodecConfigurationKind::CodecPrivate};
  const MediaCodec codec = kCodecs[data[0] % std::size(kCodecs)];
  const MediaCodecConfigurationKind kind = kKinds[data[1] % std::size(kKinds)];
  const auto record = wam::fuzz::asBytes({data + 2, size - 2});

  const auto inspection = inspectVideoCodecConfiguration(codec, kind, record);
  if (inspection.admitted()) {
    const auto& facts = *inspection.facts;
    WAM_FUZZ_CHECK(facts.width <= 16384 && facts.height <= 16384);
    std::array<std::byte, kVideoCodecVpcCBytes> vpcc{};
    static_cast<void>(buildVp9CodecConfiguration(facts, vpcc));
    static_cast<void>(buildVp8CodecConfiguration(facts, vpcc));
  }
  static_cast<void>(inspectVp9BitstreamKeyframe(record));
  static_cast<void>(inspectVp8BitstreamKeyframe(record));
  static_cast<void>(inspectMpeg4VisualHeaders(record));
  if (const auto info = mpeg4VisualDecoderSpecificInfo(record)) {
    WAM_FUZZ_CHECK(info->data() >= record.data() &&
                   info->data() + info->size() <= record.data() + record.size());
  }
  std::vector<std::byte> esds(record.size() + kMpeg4VisualEsdsOverheadBytes + 1,
                              std::byte{0xCD});
  std::size_t written = 0;
  if (buildMpeg4VisualEsds(record, std::span(esds).first(esds.size() - 1), &written)) {
    WAM_FUZZ_CHECK(written <= esds.size() - 1);
  }
  WAM_FUZZ_CHECK(esds.back() == std::byte{0xCD});
  return 0;
}
