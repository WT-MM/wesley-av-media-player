// Audio codec configuration and per-packet header parsers: AAC
// AudioSpecificConfig, AC-3/E-AC-3 syncframes, MPEG audio frame headers and
// the LAME/Xing gapless tag, Opus ID header and TOC, Vorbis and FLAC
// CodecPrivate, WAVEFORMATEX for WMA, and ADPCM (MS/IMA) formats and blocks.
// Byte 0 selects the parser so each grows its own corpus.
#include "fuzz_support.hpp"

#include "media/adpcm_decoder.hpp"
#include "media/codec/aac.hpp"
#include "media/codec/ac3.hpp"
#include "media/codec/mpeg_audio.hpp"
#include "media/codec/opus.hpp"
#include "media/codec/wma.hpp"
#include "media/matroska_flac.hpp"
#include "media/matroska_vorbis.hpp"

WAM_FUZZ_TARGET(audio_codecs) {
  using namespace wam::media;
  if (size < 1) return 0;
  const auto bytes = wam::fuzz::asBytes({data + 1, size - 1});
  switch (data[0] % 9) {
    case 0: {
      const auto admission = codec::parseAacLcAudioSpecificConfig(bytes);
      static_cast<void>(codec::aacSbrSignaled(bytes));
      if (admission.configuration) {
        static_cast<void>(codec::buildAacLcEsDescriptorCookie(*admission.configuration));
      }
      break;
    }
    case 1: {
      codec::Ac3SyncFrame frame;
      static_cast<void>(codec::readAc3SyncframeHeader(bytes, frame));
      for (const bool enhanced : {false, true}) {
        const auto admission = codec::parseAc3Syncframe(bytes, enhanced);
        if (admission.configuration && bytes.size() >= 8) {
          // The next frame checked against the first one's configuration.
          static_cast<void>(codec::ac3SyncframeMatches(bytes.subspan(bytes.size() / 2),
                                                       bytes.size() - bytes.size() / 2,
                                                       *admission.configuration, enhanced));
        }
      }
      break;
    }
    case 2: {
      codec::MpegAudioFrame frame;
      static_cast<void>(codec::readMpegAudioFrameHeader(bytes, frame));
      const auto admission = codec::parseMpegAudioFrameHeader(bytes);
      static_cast<void>(codec::inspectMp3LsfGapless(bytes));
      if (admission.configuration && bytes.size() >= 8) {
        static_cast<void>(codec::mpegAudioFrameMatches(bytes.subspan(bytes.size() / 2),
                                                       bytes.size() - bytes.size() / 2,
                                                       *admission.configuration));
      }
      break;
    }
    case 3: {
      const auto admission = codec::parseOpusIdentificationHeader(bytes);
      if (admission.configuration) {
        static_cast<void>(codec::opusHeadTrimFrames(*admission.configuration));
      }
      if (const auto frames = codec::opusPacketFrameCount(bytes)) {
        WAM_FUZZ_CHECK(*frames >= 120 && *frames <= 5760);
      }
      break;
    }
    case 4: {
      const auto admission = matroska::parseVorbisCodecPrivate(bytes);
      if (admission.admitted()) {
        const auto& configuration = *admission.configuration;
        WAM_FUZZ_CHECK(configuration.blockSize0 <= configuration.blockSize1);
        for (unsigned first = 0; first < 256; first += 17) {
          static_cast<void>(
              matroska::vorbisPacketBlockSize(configuration, static_cast<std::byte>(first)));
        }
      }
      break;
    }
    case 5: {
      const auto admission = matroska::parseFlacCodecPrivate(bytes);
      const auto cookie = matroska::buildFlacMagicCookie(bytes);
      WAM_FUZZ_CHECK(!cookie || admission.admitted());
      break;
    }
    case 6: {
      if (const auto format = codec::parseWmaWaveFormat(bytes)) {
        static_cast<void>(codec::wmaUsesBitReservoir(format->codecData));
        const auto rebuilt = codec::buildWmaWaveFormat(*format);
        WAM_FUZZ_CHECK(codec::parseWmaWaveFormat(rebuilt).has_value());
      }
      break;
    }
    default: {
      // ADPCM: a WAVEFORMATEX, "FUZZ", then the blocks. The container's
      // rate and channel count are taken from the record itself: a mismatch
      // is refused up front and teaches the fuzzer nothing.
      const auto pieces = wam::fuzz::splitInput({data + 1, size - 1}, 2);
      const auto wfx = pieces[0];
      if (wfx.size() < 8) break;
      const std::uint32_t channels = wfx[2] | (wfx[3] << 8U);
      const std::uint32_t rate = wfx[4] | (wfx[5] << 8U) | (wfx[6] << 16U) |
                                 (static_cast<std::uint32_t>(wfx[7]) << 24U);
      const auto format = parseAdpcmWaveFormat(wam::fuzz::asBytes(wfx), rate, channels);
      if (!format) break;
      WAM_FUZZ_CHECK(validateAdpcmFormat(*format) == nullptr);
      const std::size_t frames = static_cast<std::size_t>(format->blockFrames) * format->channels;
      if (frames > (1U << 20)) break;
      std::vector<float> pcm(frames + 4, 9.0F);
      const auto blocks =
          pieces.size() > 1 ? wam::fuzz::asBytes(pieces[1]) : std::span<const std::byte>{};
      for (std::size_t at = 0; at + format->blockBytes <= blocks.size() && at < (1U << 16);
           at += format->blockBytes) {
        static_cast<void>(decodeAdpcmBlock(*format, blocks.subspan(at, format->blockBytes),
                                           std::span<float>(pcm.data(), frames)));
      }
      WAM_FUZZ_CHECK(pcm[frames] == 9.0F);
      break;
    }
  }
  return 0;
}
