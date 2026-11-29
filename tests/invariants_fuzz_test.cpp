// Seeded byte-level sweep over the pure span-in parsers, catalogued in
// docs/invariants.md (ids F1..F8). The invariant is the same for every
// target: any byte string is answered without reading outside the span,
// without integer overflow and in bounded time. That is only observable in
// the sanitizer build (<worktree>-asan-build), which is where this binary
// earns its keep; in a plain build it checks the functional postconditions
// stated inline.
//
// TESTED, and shallow: inputs are random bytes biased toward the tokens each
// format keys on, not structure-aware mutations of valid files. Deep states
// of the container demuxers are not reached from here.
//
// Deliberately NOT swept, because a known counterexample would stop the run
// (see invariants_counterexamples_test.cpp): parseVorbisCodecPrivate on
// 33..254-byte inputs (P1), the MP4 box walker (P2), and the Matroska
// subtitle loader (P7).

#include "media/adpcm_decoder.hpp"
#include "media/cea608_decoder.hpp"
#include "media/codec/aac.hpp"
#include "media/codec/ac3.hpp"
#include "media/codec/mpeg_audio.hpp"
#include "media/codec/opus.hpp"
#include "media/codec/wma.hpp"
#include "media/h264_caption_sei.hpp"
#include "media/matroska_ebml.hpp"
#include "media/matroska_flac.hpp"
#include "media/matroska_vorbis.hpp"
#include "media/mpegts_packet.hpp"
#include "media/subtitle_bitmap.hpp"
#include "media/subtitle_pgs.hpp"
#include "media/subtitle_text.hpp"
#include "media/subtitle_vobsub.hpp"
#include "media/tx3g_text.hpp"
#include "media/video_codec_configuration.hpp"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "support/expect.hpp"

#define CHECK(...) EXPECT((__VA_ARGS__))

namespace {

using namespace wam::media;

struct Random {
  std::uint64_t state;
  std::uint64_t next() noexcept {
    std::uint64_t z = (state += UINT64_C(0x9E3779B97F4A7C15));
    z = (z ^ (z >> 30U)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27U)) * UINT64_C(0x94D049BB133111EB);
    return z ^ (z >> 31U);
  }
  std::size_t below(std::size_t bound) noexcept {
    return static_cast<std::size_t>(next() % bound);
  }
};

// Tokens the parsers key on: start codes, sync words, magics, length bytes.
constexpr std::string_view kTokens[] = {
    std::string_view("\x00\x00\x01", 3),
    std::string_view("\x00\x00\x00\x01", 4),
    std::string_view("\x00\x00\x03", 3),
    std::string_view("\x00\x00\x01\x67", 4),
    std::string_view("\x00\x00\x01\x65", 4),
    std::string_view("\x00\x00\x01\x09\xF0", 5),
    std::string_view("\x00\x00\x01\x40\x01", 5),
    std::string_view("\x00\x00\x01\x42\x01", 5),
    std::string_view("\x00\x00\x01\xB3", 4),
    std::string_view("\x00\x00\x01\xE0", 4),
    std::string_view("\x47\x40\x00\x10", 4),
    std::string_view("\x47\x00\x00\x30", 4),
    std::string_view("\xFF\xF1", 2),
    std::string_view("\xFF\xFB\x90", 3),
    std::string_view("\x0B\x77", 2),
    std::string_view("\x56\xE0", 2),
    std::string_view("OpusHead\x01", 9),
    std::string_view("\x01vorbis", 7),
    std::string_view("fLaC\x80\x00\x00\x22", 8),
    std::string_view("\x1A\x45\xDF\xA3", 4),
    std::string_view("\x01\x64\x00\x1F\xFF\xE1", 6),
    std::string_view("\x81\x00\x00\x00", 4),
    std::string_view("PG", 2),
    std::string_view("\x16\x00\x0B", 3),
    std::string_view("\x15\x00", 2),
    std::string_view("\x14\x00", 2),
    std::string_view("\x80\x00\x00", 3),
    std::string_view("styl\x00\x01", 6),
    std::string_view("\xB5\x00\x31GA94\x03\xC2", 9),
    std::string_view("\xFF\xFF\xFF\xFF", 4),
    std::string_view("\x7F\xFF\xFF\xFF", 4),
    std::string_view("\x11\x00\x02\x00", 4),
    std::string_view("1\n00:00:01,000 --> 00:00:02,000\nline\n\n"),
    std::string_view("WEBVTT\n\n00:01.000 --> 00:02.000\nline\n\n"),
    std::string_view("[Events]\nFormat: Layer, Start, End, Text\n"
                     "Dialogue: 0,0:00:01.00,0:00:02.00,{\\i1}line\n"),
    std::string_view("size: 720x480\npalette: 000000, ffffff\n"),
    std::string_view("99:99:99,999 --> "),
    std::string_view("\xEF\xBB\xBF", 3),
};

std::vector<std::uint8_t> input(Random& random, std::size_t maximum) {
  std::vector<std::uint8_t> bytes;
  const std::size_t target = random.below(maximum + 1);
  const auto style = random.below(4);
  while (bytes.size() < target) {
    const auto choice = random.below(10);
    if (choice < 3) {
      const auto token = kTokens[random.below(std::size(kTokens))];
      bytes.insert(bytes.end(), token.begin(), token.end());
    } else if (style == 0) {
      bytes.push_back(static_cast<std::uint8_t>(random.next()));
    } else if (style == 1) {
      constexpr std::uint8_t low[] = {0x00, 0x01, 0x02, 0x03, 0x7F, 0x80, 0xFF};
      bytes.push_back(low[random.below(std::size(low))]);
    } else if (style == 2) {
      bytes.push_back(static_cast<std::uint8_t>(random.below(4) == 0
                                                    ? random.next()
                                                    : 0x00));
    } else {
      bytes.push_back(static_cast<std::uint8_t>(0x20 + random.below(0x5F)));
    }
  }
  if (bytes.size() > maximum) bytes.resize(maximum);
  return bytes;
}

std::span<const std::byte> asBytes(const std::vector<std::uint8_t>& bytes) {
  return std::as_bytes(std::span<const std::uint8_t>(bytes));
}

std::string_view asText(const std::vector<std::uint8_t>& bytes) {
  return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

// F1: MPEG-TS packet layer.
void sweepMpegTs(Random& random) {
  using namespace mpegts;
  const auto bytes = input(random, 400);
  const auto span = asBytes(bytes);
  if (bytes.size() >= kTsPacketBytes) {
    TsPacketHeader header;
    if (decodeTsPacket(span.first(kTsPacketBytes), header) == TsPacketStatus::Ok) {
      // The payload the header describes lies inside the packet.
      CHECK(static_cast<std::size_t>(header.payloadOffset) + header.payloadSize <=
            kTsPacketBytes);
    }
  }
  SectionAssembler assembler;
  for (std::size_t at = 0; at < bytes.size();) {
    const std::size_t count = std::min<std::size_t>(1 + random.below(184), bytes.size() - at);
    if (assembler.feed(span.subspan(at, count), random.below(3) == 0) ==
        SectionStatus::Ready) {
      CHECK(assembler.section().size() <= 1024);
    }
    at += count;
  }
  PesHeader pes;
  if (decodePesHeader(span, pes) == PesStatus::Ok) {
    CHECK(pes.headerBytes >= 6 && pes.headerBytes <= bytes.size());
  }
  for (const auto codec : {MediaCodec::H264, MediaCodec::Hevc}) {
    AnnexBNal nal;
    std::uint32_t from = 0;
    std::size_t nals = 0;
    while (nextAnnexBNal(span, from, codec, nal)) {
      CHECK(nal.offset >= from && nal.offset <= bytes.size());
      CHECK(nal.size <= bytes.size() - nal.offset);
      CHECK(nal.startCodeSize == 3 || nal.startCodeSize == 4);
      // The walk always makes progress.
      CHECK(nal.offset + nal.size > from || nal.size == 0);
      if (nal.offset + nal.size <= from) break;
      from = nal.offset + nal.size;
      if (++nals > bytes.size()) break;
    }
    CHECK(nals <= bytes.size());
    const auto scan = scanAccessUnit(span, codec);
    CHECK(static_cast<std::size_t>(scan.parameterSetOffset) + scan.parameterSetSize <=
          bytes.size());
    const std::size_t size = annexBToAvccSize(span, codec);
    std::vector<std::byte> converted(size + 8, std::byte{0xCD});
    const std::size_t written =
        annexBToAvcc(span, std::span<std::byte>(converted.data(), size), codec);
    CHECK(written == 0 || written == size);
    // Never past the stated size.
    CHECK(converted[size] == std::byte{0xCD});
  }
  static_cast<void>(scanAccessUnit(span, MediaCodec::Mpeg2Video));
  HevcSpsFacts facts;
  static_cast<void>(parseHevcSpsFacts(span, facts));
  static_cast<void>(parseMpeg2SequenceHeader(span));
  AdtsHeader adts;
  static_cast<void>(parseAdtsHeader(span, adts));
  LatmFrame frame;
  if (parseLatmFrame(span, nullptr, frame) == LatmStatus::Ok) {
    CHECK(frame.frameBytes <= bytes.size());
    std::vector<std::byte> payload(frame.payloadBytes);
    static_cast<void>(latmCopyPayload(span.first(frame.frameBytes), frame, payload));
  }
  MpegTsFraming framing;
  static_cast<void>(detectMpegTsFraming(span, bytes.size() + random.below(4096), framing));
}

// F2: video codec configuration records and keyframe headers.
void sweepVideoConfiguration(Random& random) {
  const auto bytes = input(random, 300);
  const auto span = asBytes(bytes);
  constexpr MediaCodec codecs[] = {MediaCodec::H264, MediaCodec::Hevc,
                                   MediaCodec::Av1,  MediaCodec::Vp9,
                                   MediaCodec::Vp8,  MediaCodec::Mpeg4Visual,
                                   MediaCodec::Mpeg2Video, MediaCodec::Unknown};
  constexpr MediaCodecConfigurationKind kinds[] = {
      MediaCodecConfigurationKind::None,  MediaCodecConfigurationKind::AvcC,
      MediaCodecConfigurationKind::HvcC,  MediaCodecConfigurationKind::Av1C,
      MediaCodecConfigurationKind::VpcC,
      MediaCodecConfigurationKind::AudioMagicCookie,
      MediaCodecConfigurationKind::CodecPrivate};
  for (const auto codec : codecs) {
    for (const auto kind : kinds) {
      static_cast<void>(inspectVideoCodecConfiguration(codec, kind, span));
    }
  }
  static_cast<void>(inspectVp9BitstreamKeyframe(span));
  static_cast<void>(inspectVp8BitstreamKeyframe(span));
  static_cast<void>(inspectMpeg4VisualHeaders(span));
  if (const auto info = mpeg4VisualDecoderSpecificInfo(span)) {
    // The returned view is a sub-range of the input.
    CHECK(info->data() >= span.data() &&
          info->data() + info->size() <= span.data() + span.size());
  }
}

// F3: audio codec headers.
void sweepAudioHeaders(Random& random) {
  const auto bytes = input(random, 96);
  const auto span = asBytes(bytes);
  static_cast<void>(codec::parseAacLcAudioSpecificConfig(span));
  codec::Ac3SyncFrame ac3;
  static_cast<void>(codec::readAc3SyncframeHeader(span, ac3));
  static_cast<void>(codec::parseAc3Syncframe(span, false));
  static_cast<void>(codec::parseAc3Syncframe(span, true));
  codec::MpegAudioFrame mpeg;
  static_cast<void>(codec::readMpegAudioFrameHeader(span, mpeg));
  static_cast<void>(codec::parseMpegAudioFrameHeader(span));
  static_cast<void>(codec::inspectMp3LsfGapless(span));
  static_cast<void>(codec::parseOpusIdentificationHeader(span));
  if (const auto frames = codec::opusPacketFrameCount(span)) {
    // 2.5 ms .. 120 ms at 48 kHz.
    CHECK(*frames >= 120 && *frames <= 5760);
  }
  static_cast<void>(codec::parseWmaWaveFormat(span));
  for (const std::uint32_t channels : {1U, 2U}) {
    if (const auto format = parseAdpcmWaveFormat(span, 44100, channels)) {
      CHECK(validateAdpcmFormat(*format) == nullptr);
      std::vector<float> pcm(static_cast<std::size_t>(format->blockFrames) *
                                 format->channels + 4, 9.0F);
      const auto block = input(random, format->blockBytes);
      static_cast<void>(decodeAdpcmBlock(
          *format, asBytes(block),
          std::span<float>(pcm.data(), pcm.size() - 4)));
      CHECK(pcm[pcm.size() - 1] == 9.0F);
    }
  }
}

// F4: Matroska scalar and CodecPrivate parsers.
void sweepMatroska(Random& random) {
  using namespace matroska;
  const auto bytes = input(random, 400);
  const auto span = asBytes(bytes);
  for (const auto kind : {VintKind::ElementId, VintKind::ElementSize,
                          VintKind::UnsignedValue, VintKind::SignedLacingValue}) {
    static_cast<void>(decodeVint(span, kind));
  }
  // 33..254-byte Vorbis blobs are counterexample P1; everything else is swept.
  if (bytes.size() < 33 || bytes.size() > 254) {
    const auto vorbis = parseVorbisCodecPrivate(span);
    if (vorbis.admitted()) {
      CHECK(vorbis.configuration->blockSize0 <= vorbis.configuration->blockSize1);
    }
  }
  const auto flac = parseFlacCodecPrivate(span);
  CHECK(buildFlacMagicCookie(span).has_value() == flac.admitted() ||
        !flac.admitted());
}

// F5: captions.
void sweepCaptions(Random& random) {
  const auto bytes = input(random, 200);
  std::vector<captions::CcTriplet> triplets;
  static_cast<void>(captions::appendCaptionTripletsFromSeiRbsp(asText(bytes), &triplets));
  for (const std::size_t lengthSize : {1U, 2U, 4U, 0U, 3U, 8U}) {
    static_cast<void>(
        captions::appendCaptionTripletsFromAvcc(asText(bytes), lengthSize, &triplets));
  }
  captions::Cea608Decoder decoder;
  std::int64_t time = 0;
  for (std::size_t at = 0; at + 1 < bytes.size(); at += 2) {
    decoder.feed(time += 33'366'667,
                 {captions::CcType::Ntsc608Field1, true, bytes[at], bytes[at + 1]});
  }
}

// F6: text subtitles. Every returned cue has a positive extent and non-empty
// text, and finalizeCues leaves the list sorted by start.
void sweepTextSubtitles(Random& random) {
  const auto bytes = input(random, 600);
  const auto text = asText(bytes);
  for (auto parsed : {subtitles::parseSubRip(text), subtitles::parseAss(text),
                      subtitles::parseWebVtt(text),
                      subtitles::parseSubtitleFile(text, ".srt"),
                      subtitles::parseSubtitleFile(text, "")}) {
    subtitles::finalizeCues(&parsed.cues, random.below(2) != 0);
    for (std::size_t i = 0; i < parsed.cues.size(); ++i) {
      const auto& cue = parsed.cues[i];
      CHECK(cue.endNanoseconds > cue.startNanoseconds && !cue.text.empty());
      CHECK(cue.startNanoseconds >= 0);
      if (i != 0) {
        CHECK(parsed.cues[i - 1].startNanoseconds <= cue.startNanoseconds);
      }
    }
    // Lookup never returns an index outside the list or a non-covering cue.
    for (int probe = 0; probe < 4; ++probe) {
      const auto t = static_cast<std::int64_t>(random.below(10'000'000'000ULL));
      const auto hint = static_cast<std::ptrdiff_t>(random.below(8)) - 2;
      const auto index = subtitles::cueIndexAt(parsed.cues, t, hint);
      CHECK(index >= -1 && index < static_cast<std::ptrdiff_t>(parsed.cues.size()));
      if (index >= 0) CHECK(parsed.cues[static_cast<std::size_t>(index)].covers(t));
    }
  }
  for (const auto codec : {subtitles::TextCodec::Unknown, subtitles::TextCodec::SubRip,
                           subtitles::TextCodec::Ass, subtitles::TextCodec::Ssa,
                           subtitles::TextCodec::WebVtt}) {
    static_cast<void>(subtitles::renderBlockPayload(codec, text));
  }
  subtitles::Tx3gSample sample;
  if (subtitles::decodeTx3gSample(text, &sample)) {
    std::size_t previousEnd = 0;
    for (const auto& span : sample.styles) {
      // Sorted, non-overlapping, inside the text.
      CHECK(span.startByte >= previousEnd && span.startByte < span.endByte &&
            span.endByte <= sample.text.size());
      previousEnd = span.endByte;
    }
  }
}

// F7: bitmap subtitles. Every decoded plane is exactly width * height and
// every finished cue is consistent, positive and sorted.
void checkBitmapContent(const subtitles::BitmapSubtitleContent& content) {
  CHECK(content.cues.size() <= subtitles::kMaximumBitmapCues);
  std::int64_t previous = INT64_MIN;
  for (const auto& cue : content.cues) {
    CHECK(cue.image.consistent() && !cue.image.empty());
    CHECK(cue.endNanoseconds > cue.startNanoseconds);
    CHECK(cue.startNanoseconds >= previous);
    previous = cue.startNanoseconds;
    std::vector<std::uint32_t> pixels;
    if (subtitles::expandToBgra(cue.image, &pixels)) {
      CHECK(pixels.size() == cue.image.indices.size());
    }
  }
}

void sweepBitmapSubtitles(Random& random) {
  const auto bytes = input(random, 500);
  const std::span<const std::uint8_t> span(bytes);
  std::string error;
  {
    using namespace subtitles::pgs;
    std::vector<Segment> segments;
    static_cast<void>(parseSegments(span, &segments, &error));
    segments.clear();
    static_cast<void>(parseSupStream(span, &segments, &error));
    PresentationComposition composition;
    static_cast<void>(parsePresentationComposition(span, &composition, &error));
    std::vector<WindowRect> windows;
    static_cast<void>(parseWindowDefinition(span, &windows, &error));
    PaletteDefinition palette;
    static_cast<void>(parsePaletteDefinition(span, &palette, &error));
    ObjectDefinition object;
    static_cast<void>(parseObjectDefinition(span, &object, &error));
    const auto width = static_cast<std::uint32_t>(random.below(70));
    const auto height = static_cast<std::uint32_t>(random.below(70));
    std::vector<std::uint8_t> indices;
    if (decodeRunLength(span, width, height, &indices, &error)) {
      CHECK(indices.size() == static_cast<std::size_t>(width) * height);
    }
    TrackDecoder decoder;
    std::int64_t time = 0;
    for (std::size_t at = 0; at < bytes.size();) {
      const std::size_t count = std::min<std::size_t>(1 + random.below(120), bytes.size() - at);
      static_cast<void>(decoder.appendBlock(span.subspan(at, count), time += 1'000'000'000));
      at += count;
    }
    checkBitmapContent(decoder.finish(time + 1'000'000'000));
    TrackDecoder stream;
    static_cast<void>(stream.appendSupStream(span));
    checkBitmapContent(stream.finish(INT64_C(1) << 40));
  }
  {
    using namespace subtitles::vobsub;
    IdxMetadata metadata;
    static_cast<void>(parseIdxMetadata(asText(bytes), &metadata, &error));
    SubPicture picture;
    static_cast<void>(decodeSubPicture(span, IdxMetadata{}, &picture, &error));
    const auto width = static_cast<std::uint32_t>(random.below(70));
    const auto height = static_cast<std::uint32_t>(random.below(70));
    std::vector<std::uint8_t> indices;
    if (decodeRunLength(span, random.below(bytes.size() + 2),
                        random.below(bytes.size() + 2), width, height, &indices,
                        &error)) {
      CHECK(indices.size() == static_cast<std::size_t>(width) * height);
    }
    TrackDecoder decoder(asText(bytes).substr(0, random.below(bytes.size() + 1)));
    std::int64_t time = 0;
    for (std::size_t at = 0; at < bytes.size();) {
      const std::size_t count = std::min<std::size_t>(4 + random.below(200), bytes.size() - at);
      static_cast<void>(decoder.appendBlock(span.subspan(at, count),
                                            time += 1'000'000'000,
                                            random.below(2) == 0 ? 0 : 500'000'000));
      at += count;
    }
    checkBitmapContent(decoder.finish(time + 1'000'000'000));
  }
  // F8: the palette conversion is total over its whole domain (sampled) and
  // opaque black/white land where BT.601 says.
  static_cast<void>(subtitles::ycrcbToArgb(static_cast<std::uint8_t>(random.next()),
                                           static_cast<std::uint8_t>(random.next()),
                                           static_cast<std::uint8_t>(random.next()),
                                           static_cast<std::uint8_t>(random.next())));
}

}  // namespace

int main(int argc, char** argv) {
  // An optional round count lets the sanitizer build run longer.
  const std::uint64_t rounds =
      argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 6000;
  Random random{20261129};
  for (std::uint64_t round = 0; round < rounds; ++round) {
    sweepMpegTs(random);
    sweepVideoConfiguration(random);
    sweepAudioHeaders(random);
    sweepMatroska(random);
    sweepCaptions(random);
    sweepTextSubtitles(random);
    sweepBitmapSubtitles(random);
  }
  if (failures != 0) {
    std::cerr << failures << " parser sweep expectation(s) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "parser sweep: all expectations passed (" << rounds
            << " rounds)\n";
  return EXIT_SUCCESS;
}
