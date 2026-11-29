// Property tests for fixed bugs in the codec header readers and text
// helpers. Ledger: docs/bug-properties.md.

#include "media/adpcm_decoder.hpp"
#include "media/codec/ac3.hpp"
#include "media/codec/mpeg_audio.hpp"
#include "media/codec/opus.hpp"
#include "media/matroska_apple_audio.hpp"
#include "media/native_video_admission.hpp"
#include "media/mjpeg_admission.hpp"
#include "media/subtitle_text.hpp"

#include "support/property.hpp"
#include "support/vorbis_builder.hpp"

#include <bit>
#include <string>
#include <vector>

namespace {

using namespace wam::media;
using namespace wam::media::codec;
using wam::test::Random;
using wam::test::forAll;
using Bytes = std::vector<std::byte>;

std::byte octet(std::int64_t value) {
  return static_cast<std::byte>(value & 0xFF);
}

constexpr std::uint32_t kAc3Rates[] = {48'000, 44'100, 32'000};
// A/52 Table 5.18 bit rates in kbit/s, indexed by frmsizecod / 2.
constexpr std::uint32_t kAc3BitRates[] = {32,  40,  48,  56,  64,  80,  96,
                                          112, 128, 160, 192, 224, 256, 320,
                                          384, 448, 512, 576, 640};
constexpr std::uint8_t kAc3Channels[] = {2, 1, 2, 3, 3, 4, 4, 5};

// C-01 (7cd954f #25, 4ebfd7a): the transport-stream AC-3 reader admitted
// bsid 9 and 10 at the fscod rate (they decode at a half and a quarter of it),
// admitted 1+1 dual mono as a stereo pair, and never gave 44.1 kHz odd
// frame-size codes their extra word. Rule: a legacy header is read iff
// bsid <= 8, the rate code is not reserved, the size code is in the table and
// the mode is not dual mono; and then its length is the A/52 table value.
void legacyAc3HeadersFollowTheTable() {
  forAll("C-01 legacy AC-3 headers: bsid, acmod and frame size", 0xC101, 6000,
         [](Random& random, std::ostream& describe) {
    const auto fscod = static_cast<unsigned>(random.range(0, 3));
    const auto frmsizecod = static_cast<unsigned>(
        random.chance(1, 8) ? random.range(38, 63) : random.range(0, 37));
    auto bsid = static_cast<unsigned>(random.range(0, 10));
    if (random.chance(1, 8)) {
      bsid = static_cast<unsigned>(random.range(17, 31));
    }
    const auto acmod = static_cast<unsigned>(random.range(0, 7));
    Bytes frame{octet(0x0B), octet(0x77), octet(random.range(0, 255)),
                octet(random.range(0, 255)), octet((fscod << 6) | frmsizecod),
                octet((bsid << 3) | random.range(0, 7)),
                octet((acmod << 5) | random.range(0, 31)),
                octet(random.range(0, 255))};
    describe << "fscod " << fscod << " frmsizecod " << frmsizecod << " bsid "
             << bsid << " acmod " << acmod;
    Ac3SyncFrame read{};
    const Ac3AdmissionError error = readAc3SyncframeHeader(frame, read);
    const bool admissible =
        bsid <= 8 && fscod < 3 && frmsizecod <= 37 && acmod != 0;
    describe << " -> error " << static_cast<int>(error);
    if (!admissible) {
      return error != Ac3AdmissionError::None;
    }
    const std::uint32_t rate = kAc3BitRates[frmsizecod / 2];
    const std::uint32_t words =
        fscod == 0 ? 2 * rate
                   : fscod == 2 ? 3 * rate : rate * 320 / 147 + (frmsizecod & 1);
    describe << ", " << read.frameBytes << " bytes for " << 2 * words;
    return error == Ac3AdmissionError::None && !read.enhanced &&
           read.sampleRate == kAc3Rates[fscod] &&
           read.frameBytes == 2 * words && read.samplesPerFrame == 1536 &&
           read.fullBandwidthChannels == kAc3Channels[acmod] &&
           read.channels == kAc3Channels[acmod] + (read.lfe ? 1 : 0);
  });
}

// C-02 (7cd954f #25, 92d35b7): E-AC-3 was read with the legacy syntax (so
// bsid 11..15 were refused, or a legal-looking frmsizecod gave a confident
// wrong length), and a fixed 1536 samples was assumed. Rule: any header with
// bsid 11..16 is read with the Annex E syntax -- length from frmsiz, samples
// from numblkscod, channels from acmod and lfeon -- and reserved rates and
// dual mono are refused.
void enhancedAc3HeadersUseTheirOwnSyntax() {
  forAll("C-02 E-AC-3 headers are read on their bitstream id", 0xC201, 6000,
         [](Random& random, std::ostream& describe) {
    const auto frmsiz = static_cast<unsigned>(random.range(3, 2047));
    const auto fscod = static_cast<unsigned>(random.range(0, 3));
    const auto numblkscod = static_cast<unsigned>(random.range(0, 3));
    const auto acmod = static_cast<unsigned>(random.range(0, 7));
    const auto lfeon = static_cast<unsigned>(random.range(0, 1));
    const auto bsid = static_cast<unsigned>(random.range(11, 16));
    Bytes frame{octet(0x0B), octet(0x77), octet(frmsiz >> 8), octet(frmsiz),
                octet((fscod << 6) | (numblkscod << 4) | (acmod << 1) | lfeon),
                octet((bsid << 3) | random.range(0, 7)),
                octet(random.range(0, 255)), octet(random.range(0, 255))};
    describe << "frmsiz " << frmsiz << " fscod " << fscod << " numblkscod "
             << numblkscod << " acmod " << acmod << " lfeon " << lfeon
             << " bsid " << bsid;
    Ac3SyncFrame read{};
    const Ac3AdmissionError error = readAc3SyncframeHeader(frame, read);
    describe << " -> error " << static_cast<int>(error);
    if (fscod == 3 || acmod == 0) {
      return error != Ac3AdmissionError::None;
    }
    constexpr std::uint32_t kSamples[] = {256, 512, 768, 1536};
    return error == Ac3AdmissionError::None && read.enhanced &&
           read.frameBytes == 2 * (frmsiz + 1) &&
           read.sampleRate == kAc3Rates[fscod] &&
           read.samplesPerFrame == kSamples[numblkscod] &&
           read.lfe == (lfeon != 0) &&
           read.channels == kAc3Channels[acmod] + lfeon;
  });
}

// C-03 (b7b6bbe): Motion JPEG with chroma other than 4:2:0 was admitted and
// failed at its first decode. Rule: a frame header is admitted iff its SOF0
// states three 8-bit components sampled 2x2, 1x1, 1x1; and no truncation of
// any header is admitted.
void motionJpegAdmitsOnlyYuv420() {
  forAll("C-03 Motion JPEG admission is exactly baseline 4:2:0", 0xC301, 6000,
         [](Random& random, std::ostream& describe) {
    Bytes jpeg{octet(0xFF), octet(0xD8)};
    const int segments = static_cast<int>(random.range(0, 3));
    for (int i = 0; i < segments; ++i) {  // APPn / DQT / COM ahead of the SOF
      const auto size = random.range(2, 40);
      jpeg.insert(jpeg.end(),
                  {octet(0xFF),
                   octet(random.pick((const int[]){0xE0, 0xE1, 0xDB, 0xFE})),
                   octet(size >> 8), octet(size)});
      for (std::int64_t k = 2; k < size; ++k) {
        jpeg.push_back(octet(random.range(0, 255)));
      }
    }
    const int marker = random.chance(1, 6)
                           ? random.pick((const int[]){0xC1, 0xC2, 0xC9})
                           : 0xC0;
    const int precision = random.chance(1, 8) ? 12 : 8;
    const int components = random.chance(1, 8) ? 1 : 3;
    constexpr int kFactors[] = {0x11, 0x21, 0x22, 0x12, 0x41, 0x22, 0x11};
    int factors[3] = {0x22, 0x11, 0x11};
    if (random.chance(1, 2)) {
      for (int& factor : factors) {
        factor = random.pick(kFactors);
      }
    }
    const int length = 8 + 3 * components;
    jpeg.insert(jpeg.end(),
                {octet(0xFF), octet(marker), octet(0), octet(length),
                 octet(precision), octet(random.range(0, 16)),
                 octet(random.range(1, 255)), octet(random.range(0, 16)),
                 octet(random.range(1, 255)), octet(components)});
    for (int c = 0; c < components; ++c) {
      jpeg.insert(jpeg.end(), {octet(c + 1), octet(factors[c]), octet(c ? 1 : 0)});
    }
    const std::size_t headerEnd = jpeg.size();
    jpeg.insert(jpeg.end(), {octet(0xFF), octet(0xDA), octet(0), octet(2)});
    const bool yuv420 = marker == 0xC0 && precision == 8 && components == 3 &&
                        factors[0] == 0x22 && factors[1] == 0x11 &&
                        factors[2] == 0x11;
    describe << "SOF marker " << std::hex << marker << std::dec << ", "
             << precision << "-bit, " << components << " components, factors "
             << std::hex << factors[0] << ' ' << factors[1] << ' ' << factors[2]
             << std::dec;
    if ((inspectMjpegHeader(jpeg) == MjpegAdmission::Yuv420) != yuv420) {
      return false;
    }
    const auto cut = static_cast<std::size_t>(
        random.range(0, static_cast<std::int64_t>(headerEnd) - 1));
    describe << ", cut at " << cut << " of " << headerEnd;
    return inspectMjpegHeader(std::span(jpeg).first(cut)) !=
           MjpegAdmission::Yuv420;
  });
}

// C-04 (4594f82): SubRip inline tags reached the plain-text overlay as
// literal markup. Rule: adding any of SubRip's tags anywhere in a cue changes
// nothing the viewer reads -- stripping returns exactly the untagged text,
// including a bare '<' in dialogue.
void subRipTagsAreInvisible() {
  forAll("C-04 SubRip inline tags strip back to the untagged text", 0xC401,
         4000, [](Random& random, std::ostream& describe) {
    constexpr const char* kWords[] = {"a",   "I",  "you", "1 < 2", "x <3",
                                      "\n",  " ",  "é",   "-",     "font",
                                      "b>",  "/i", "< ",  "?!",    "<3"};
    constexpr const char* kTags[] = {
        "<i>", "</i>", "<b>", "</b>", "<u>", "</u>", "<s>", "</s>",
        "<I>", "</B>", "<font color=\"#ffffff\">", "</font>",
        "<FONT size=12>", "<font face='Arial' color=red>"};
    std::string plain;
    std::string tagged;
    const int parts = static_cast<int>(random.range(0, 12));
    for (int i = 0; i < parts; ++i) {
      if (random.chance(1, 3)) {
        tagged += random.pick(kTags);
      }
      const char* word = random.pick(kWords);
      plain += word;
      tagged += word;
    }
    if (random.chance(1, 3)) {
      tagged += random.pick(kTags);
    }
    describe << '"' << tagged << '"';
    const std::string stripped = subtitles::stripSubRipInlineTags(tagged);
    describe << " -> \"" << stripped << '"';
    return stripped == plain;
  });
}

// C-05 (6100f18, b7b6bbe): the Opus head trim was taken to be the header's
// whole pre-skip, though the decoder itself swallows 120 frames; and streams
// declaring an input rate other than 48 kHz (8 or 24 kHz from libopus) were
// not treated as the 48 kHz the decoder produces. Rule: for any OpusHead, the
// trim owed is pre-skip minus 120, a pre-skip under 120 is refused, and the
// declared input rate never changes admission.
void opusTrimIsPreSkipLessTheDecoderDelay() {
  forAll("C-05 Opus head trim is pre-skip minus the decoder delay", 0xC501,
         4000, [](Random& random, std::ostream& describe) {
    const auto preSkip = static_cast<unsigned>(
        random.chance(1, 4) ? random.range(0, 130) : random.range(0, 4000));
    const auto channels = static_cast<unsigned>(random.range(1, 2));
    const auto header = [&](std::uint32_t rate) {
      Bytes bytes;
      for (const char c : std::string("OpusHead")) {
        bytes.push_back(static_cast<std::byte>(c));
      }
      for (const unsigned value :
           {1U, channels, preSkip & 0xFFU, preSkip >> 8, rate & 0xFFU,
            (rate >> 8) & 0xFFU, (rate >> 16) & 0xFFU, rate >> 24, 0U, 0U, 0U}) {
        bytes.push_back(octet(value));
      }
      return bytes;
    };
    constexpr std::uint32_t kInputRates[] = {0,      8'000,  12'000, 16'000,
                                             24'000, 44'100, 48'000, 96'000};
    const std::uint32_t rate = random.pick(kInputRates);
    describe << "pre-skip " << preSkip << ", input rate " << rate;
    const OpusAdmission stated = parseOpusIdentificationHeader(header(rate));
    const OpusAdmission plain = parseOpusIdentificationHeader(header(48'000));
    if (stated.admitted() != plain.admitted() ||
        (preSkip < 120 && stated.admitted())) {
      return false;
    }
    if (!stated.admitted()) {
      return preSkip < 120 || preSkip > 3840;  // only the stated bounds refuse
    }
    const auto trim = opusHeadTrimFrames(*stated.configuration);
    return trim && *trim == preSkip - 120 &&
           stated.configuration->inputSampleRate == rate;
  });
}

// C-06 (04d35bd, 9c5ccd2, 6f9eeb3): the coded-dimension ceiling depended on
// orientation (portrait 4K was refused), and one route admitted over-ceiling
// or zero-sized video that the consumer then refused mid-start. Rule: the
// ceiling is the same for w x h and h x w -- longer side <= 4096, shorter
// <= 2320, area <= 9,502,720 -- and a track outside it, or with a zero
// display size, is refused as Dimensions before anything else is looked at.
void videoDimensionsAreOrientationAgnostic() {
  forAll("C-06 the dimension ceiling ignores orientation", 0xC601, 6000,
         [](Random& random, std::ostream& describe) {
    const auto side = [&] {
      return static_cast<std::uint32_t>(
          random.chance(1, 3)
              ? random.pick((const int[]){0, 1, 2160, 2304, 2320, 2321, 3840,
                                          4096, 4097})
              : random.range(0, 5000));
    };
    const std::uint32_t width = side();
    const std::uint32_t height = side();
    describe << width << 'x' << height;
    const bool within = MediaSourceLimits::codedDimensionsWithinHardCeiling(
        width, height);
    const std::uint64_t longer = std::max(width, height);
    const std::uint64_t shorter = std::min(width, height);
    if (within != MediaSourceLimits::codedDimensionsWithinHardCeiling(
                      height, width) ||
        within != (shorter > 0 && longer <= 4096 && shorter <= 2320 &&
                   longer * shorter <= 9'502'720)) {
      return false;
    }
    MediaVideoFormat video;
    video.codedWidth = width;
    video.codedHeight = height;
    video.displayWidth = random.chance(1, 4) ? 0 : std::max(width, 1U);
    video.displayHeight = random.chance(1, 4) ? 0 : std::max(height, 1U);
    // Everything else about the track is also wrong, so the verdict shows
    // dimensions are judged first.
    video.progressive = false;
    video.rotationDegrees = 45;
    const bool bad =
        !within || video.displayWidth == 0 || video.displayHeight == 0;
    describe << ", display " << video.displayWidth << 'x'
             << video.displayHeight;
    return (nativeVideoTrackRefusal(video, mediaCodecFacts(MediaCodec::H264)) ==
            NativeVideoRefusal::Dimensions) == bad;
  });
}

// C-07 (180211d, e257e00): the system decoder returned a wrong right channel
// for stereo IMA ADPCM (first bad sample 13), so WAM decodes ADPCM itself.
// Rule: a stereo block is two independent mono streams. Interleaving any two
// mono blocks into a stereo block, IMA or Microsoft, decodes to exactly the
// two mono decodes side by side.
void stereoAdpcmIsTwoMonoStreams() {
  forAll("C-07 stereo ADPCM decodes as its two mono streams", 0xC701, 3000,
         [](Random& random, std::ostream& describe) {
    const bool ima = random.chance(1, 2);
    const std::size_t groups =
        static_cast<std::size_t>(random.range(1, ima ? 60 : 24));
    const std::size_t header = ima ? 4 : 7;
    const std::size_t dataBytes = ima ? 4 * groups : groups;
    describe << (ima ? "IMA" : "Microsoft") << ", " << dataBytes
             << " data bytes per channel";
    Bytes mono[2];
    for (Bytes& block : mono) {
      if (ima) {
        block = {octet(random.range(0, 255)), octet(random.range(0, 255)),
                 octet(random.range(0, 88)), octet(0)};
      } else {
        block = {octet(random.range(0, 6)), octet(random.range(16, 255)),
                 octet(random.range(0, 40)), octet(random.range(0, 255)),
                 octet(random.range(0, 255)), octet(random.range(0, 255)),
                 octet(random.range(0, 255))};
      }
      for (std::size_t i = 0; i < dataBytes; ++i) {
        block.push_back(octet(random.range(0, 255)));
      }
    }
    Bytes stereo;
    if (ima) {
      stereo.insert(stereo.end(), mono[0].begin(), mono[0].begin() + 4);
      stereo.insert(stereo.end(), mono[1].begin(), mono[1].begin() + 4);
      for (std::size_t group = 0; group < groups; ++group) {
        for (const Bytes& block : mono) {
          stereo.insert(stereo.end(), block.begin() + 4 + 4 * group,
                        block.begin() + 8 + 4 * group);
        }
      }
    } else {
      // Header fields are interleaved by field, data by nibble.
      for (const std::size_t field : {std::size_t{0}}) {
        stereo.push_back(mono[0][field]);
        stereo.push_back(mono[1][field]);
      }
      for (const std::size_t field : {std::size_t{1}, std::size_t{3},
                                      std::size_t{5}}) {
        for (const Bytes& block : mono) {
          stereo.push_back(block[field]);
          stereo.push_back(block[field + 1]);
        }
      }
      for (std::size_t nibble = 0; nibble < 2 * dataBytes; ++nibble) {
        const auto take = [&](const Bytes& block) {
          const unsigned value = std::to_integer<unsigned>(block[7 + nibble / 2]);
          return nibble % 2 == 0 ? value >> 4 : value & 15U;
        };
        stereo.push_back(octet((take(mono[0]) << 4) | take(mono[1])));
      }
    }
    AdpcmFormat monoFormat;
    monoFormat.tag = ima ? 17 : 2;
    monoFormat.channels = 1;
    monoFormat.blockBytes = static_cast<std::uint32_t>(header + dataBytes);
    monoFormat.blockFrames =
        static_cast<std::uint32_t>((ima ? 1 : 2) + dataBytes * 2);
    AdpcmFormat stereoFormat = monoFormat;
    stereoFormat.channels = 2;
    stereoFormat.blockBytes = static_cast<std::uint32_t>(stereo.size());
    std::vector<float> left(monoFormat.blockFrames);
    std::vector<float> right(monoFormat.blockFrames);
    std::vector<float> both(2 * monoFormat.blockFrames);
    // Random Microsoft nibbles can grow the step past what the decoder will
    // represent; it then refuses the block, and must refuse the stereo block
    // exactly when one of its channels is such a stream.
    const bool monoRefused =
        decodeAdpcmBlock(monoFormat, mono[0], left) != nullptr ||
        decodeAdpcmBlock(monoFormat, mono[1], right) != nullptr;
    const char* error = decodeAdpcmBlock(stereoFormat, stereo, both);
    if (monoRefused || error != nullptr) {
      describe << "; mono refused " << monoRefused << ", stereo "
               << (error ? error : "decoded");
      return monoRefused == (error != nullptr);
    }
    for (std::size_t frame = 0; frame < left.size(); ++frame) {
      if (both[2 * frame] != left[frame] || both[2 * frame + 1] != right[frame]) {
        describe << "; frame " << frame << " differs";
        return false;
      }
    }
    return true;
  });
}


// C-08 (26d8432, B005 in part): the Matroska demuxer refused every Vorbis
// track with unequal block sizes because it knew only a constant frames-per-
// packet grid. Rule: for any pair of block sizes and any setup-header mode
// table (1..64 modes, at any bit offset after any filler), the CodecPrivate is
// admitted with exactly that mode table, and every audio packet's block size
// is the size of the mode its first byte names; a header packet or an
// undeclared mode has none.
void vorbisPacketsFollowTheirMode() {
  using namespace wam::media::matroska;
  forAll("C-08 a Vorbis packet's block size is its mode's", 0xC801, 3000,
         [](Random& random, std::ostream& describe) {
    const auto shortLog = static_cast<unsigned>(random.range(6, 13));
    const auto longLog = random.chance(1, 5)
                             ? shortLog
                             : static_cast<unsigned>(random.range(shortLog, 13));
    const std::uint32_t blockSize0 = 1U << shortLog;
    const std::uint32_t blockSize1 = 1U << longLog;
    const auto modes = static_cast<unsigned>(random.range(1, 64));
    std::uint64_t longModes = 0;
    std::vector<bool> bits;
    const auto push = [&bits](std::uint64_t value, unsigned width) {
      for (unsigned index = 0; index < width; ++index) {
        bits.push_back(((value >> index) & 1U) != 0U);
      }
    };
    // Filler: whatever codebooks, floors and mappings precede the table.
    const auto fillerBits = random.range(0, 600);
    for (std::int64_t index = 0; index < fillerBits; ++index) {
      bits.push_back(random.chance(1, 2));
    }
    push(modes - 1U, 6U);
    for (unsigned mode = 0; mode < modes; ++mode) {
      const bool isLong = random.chance(1, 2);
      longModes |= static_cast<std::uint64_t>(isLong) << mode;
      push(isLong ? 1U : 0U, 1U);
      push(0U, 32U);  // windowtype, transformtype
      push(static_cast<std::uint64_t>(random.range(0, 63)), 8U);
    }
    push(1U, 1U);  // framing
    std::vector<std::byte> setup = namedHeader(5U, 7U);
    std::vector<std::byte> tail((bits.size() + 7U) / 8U, std::byte{0});
    for (std::size_t index = 0; index < bits.size(); ++index) {
      if (bits[index]) {
        tail[index / 8U] |= static_cast<std::byte>(1U << (index % 8U));
      }
    }
    setup.insert(setup.end(), tail.begin(), tail.end());
    const auto packed =
        static_cast<std::uint8_t>((longLog << 4U) | shortLog);
    const std::vector<std::byte> blob =
        codecPrivate(identificationHeader(2U, 48'000U, packed),
                     namedHeader(3U, 16U), setup);
    describe << "blocks " << blockSize0 << "/" << blockSize1 << ", " << modes
             << " modes (long mask " << longModes << ") after " << fillerBits
             << " filler bits";
    const VorbisAdmission admission = parseVorbisCodecPrivate(blob);
    if (!admission.admitted()) {
      describe << " -> refused " << static_cast<int>(admission.error);
      return false;
    }
    const VorbisConfiguration& configuration = *admission.configuration;
    const bool variable = blockSize0 != blockSize1;
    if (configuration.blockSize0 != blockSize0 ||
        configuration.blockSize1 != blockSize1 ||
        (variable && (configuration.modeCount != modes ||
                      configuration.longModes != longModes))) {
      describe << " -> read " << configuration.blockSize0 << "/"
               << configuration.blockSize1 << ", "
               << static_cast<int>(configuration.modeCount) << " modes, mask "
               << configuration.longModes;
      return false;
    }
    const unsigned modeBits =
        static_cast<unsigned>(std::bit_width(modes - 1U));
    for (int packet = 0; packet < 64; ++packet) {
      const auto mode = static_cast<unsigned>(random.range(0, (1 << modeBits) - 1));
      const auto high = static_cast<unsigned>(random.range(0, 255));
      const bool header = random.chance(1, 8);
      const auto first = static_cast<std::uint8_t>(
          ((high << (modeBits + 1U)) | (mode << 1U) | (header ? 1U : 0U)) & 0xFFU);
      const auto size = vorbisPacketBlockSize(configuration, std::byte{first});
      std::optional<std::uint32_t> want;
      if (!header && (!variable || mode < modes)) {
        want = !variable || ((longModes >> mode) & 1U) == 0U ? blockSize0
                                                             : blockSize1;
      }
      if (size != want) {
        describe << "; packet byte " << static_cast<int>(first) << " gives "
                 << size.value_or(0) << ", want " << want.value_or(0);
        return false;
      }
    }
    return true;
  });
}

// MPEG audio frame model, from ISO/IEC 11172-3 and 13818-3: bit rates in
// kbit/s by version (1, or 2 for both LSF versions) and layer.
std::uint32_t mpegKbps(unsigned version, unsigned layer, unsigned index) {
  static constexpr std::uint16_t kRates[2][3][15] = {
      {{0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448},
       {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384},
       {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320}},
      {{0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256},
       {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160},
       {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160}}};
  return kRates[version == 1 ? 0 : 1][layer - 1][index];
}

// C-10 (B124): MPEG audio header tables existed in three copies with
// differing rules. Rule: over every possible four-byte header after the sync,
// the one reader accepts exactly the headers with a defined version, layer,
// stated bit rate and sample rate, and reads the version, layer, rate,
// channels, samples per frame and frame length the standards give.
void everyMpegAudioHeaderReadsByTheStandard() {
  int failed = 0;
  for (unsigned byte1 = 0xE0; byte1 <= 0xFF; ++byte1) {
    for (unsigned byte2 = 0; byte2 <= 0xFF; ++byte2) {
      for (unsigned byte3 = 0; byte3 <= 0xFF; byte3 += 0x40) {
        const std::byte header[] = {std::byte{0xFF}, std::byte(byte1),
                                    std::byte(byte2), std::byte(byte3)};
        MpegAudioFrame frame;
        const MpegAudioAdmissionError error =
            readMpegAudioFrameHeader(header, frame);
        const unsigned versionBits = (byte1 >> 3U) & 3U;
        const unsigned layerBits = (byte1 >> 1U) & 3U;
        const unsigned rateIndex = (byte2 >> 4U) & 15U;
        const unsigned frequency = (byte2 >> 2U) & 3U;
        const unsigned padding = (byte2 >> 1U) & 1U;
        const bool valid = versionBits != 1U && layerBits != 0U &&
                           rateIndex != 0U && rateIndex != 15U &&
                           frequency != 3U;
        bool ok = (error == MpegAudioAdmissionError::None) == valid;
        if (ok && valid) {
          const unsigned version = versionBits == 3U ? 1U : versionBits == 2U ? 2U : 3U;
          const unsigned layer = 4U - layerBits;
          constexpr std::uint32_t kBase[] = {44'100, 48'000, 32'000};
          const std::uint32_t rate = kBase[frequency] / (version == 1U ? 1U : version == 2U ? 2U : 4U);
          const std::uint32_t samples =
              layer == 1U ? 384U : (layer == 2U || version == 1U ? 1152U : 576U);
          const std::uint64_t bitsPerSecond = mpegKbps(version, layer, rateIndex) * 1000ULL;
          const std::uint64_t length =
              layer == 1U ? (12U * bitsPerSecond / rate + padding) * 4U
                          : samples / 8U * bitsPerSecond / rate + padding;
          ok = frame.version == version && frame.layer == layer &&
               frame.sampleRate == rate && frame.samplesPerFrame == samples &&
               frame.channels == ((byte3 >> 6U) == 3U ? 1U : 2U) &&
               frame.frameBytes == length;
        }
        if (!ok && ++failed <= 3) {
          std::cerr << "FAIL: C-10 header FF " << std::hex << byte1 << " "
                    << byte2 << " " << byte3 << std::dec << " -> error "
                    << static_cast<int>(error) << " version "
                    << static_cast<int>(frame.version) << " layer "
                    << static_cast<int>(frame.layer) << " rate "
                    << frame.sampleRate << " samples " << frame.samplesPerFrame
                    << " bytes " << frame.frameBytes << '\n';
        }
      }
    }
  }
  expect(failed == 0, "C-10 every MPEG audio header reads by the standard: " +
                          std::to_string(failed) + " failing header(s)");
}

// C-09 (B200): MP3 MPEG-2/2.5 (LSF) LAME gapless accounting was inexact at
// 8/22.05/24 kHz. Rule: for any LSF Layer III frame carrying a Xing or Info
// tag with any optional fields and a LAME or Lavc tag, the gapless facts are
// the stated delay and frames x 576 - delay - padding at the frame's own rate
// -- or nothing when the tag does not fit the frame, states no frames or no
// delay, or trims everything; an MPEG-1 frame never yields LSF facts.
void lsfGaplessIsExact() {
  forAll("C-09 MP3 LSF gapless retains frames x 576 - delay - padding", 0xC901,
         4000, [](Random& random, std::ostream& describe) {
    const bool mpeg1 = random.chance(1, 8);
    const unsigned versionBits = mpeg1 ? 3U : (random.chance(1, 2) ? 2U : 0U);
    const auto rateIndex = static_cast<unsigned>(random.range(1, 14));
    const auto frequency = static_cast<unsigned>(random.range(0, 2));
    const bool crc = random.chance(1, 4);
    const auto padding = static_cast<unsigned>(random.range(0, 1));
    const auto mode = static_cast<unsigned>(random.range(0, 3));
    const unsigned version = versionBits == 3U ? 1U : versionBits == 2U ? 2U : 3U;
    constexpr std::uint32_t kBase[] = {44'100, 48'000, 32'000};
    const std::uint32_t rate = kBase[frequency] >> (version - 1U);
    const std::uint32_t samples = version == 1U ? 1152U : 576U;
    const std::size_t length = samples / 8U *
                                   (mpegKbps(version, 3, rateIndex) * 1000ULL) /
                                   rate + padding;
    Bytes frame(length, std::byte{0});
    frame[0] = std::byte{0xFF};
    frame[1] = std::byte(0xE0U | (versionBits << 3U) | (1U << 1U) | (crc ? 0U : 1U));
    frame[2] = std::byte((rateIndex << 4U) | (frequency << 2U) | (padding << 1U));
    frame[3] = std::byte(mode << 6U);
    const bool mono = mode == 3U;
    std::size_t at = 4U + (version == 1U ? (mono ? 17U : 32U) : (mono ? 9U : 17U)) +
                     (crc ? 2U : 0U);
    // The LSF reader locates the tag by the LSF side-information size.
    const std::size_t lsfAt = 4U + (mono ? 9U : 17U) + (crc ? 2U : 0U);
    if (version == 1U) at = lsfAt;
    const auto frames = static_cast<std::uint32_t>(
        random.chance(1, 10) ? 0 : random.range(1, 2'000'000));
    const auto flags = static_cast<std::uint32_t>(1U | (random.range(0, 7) << 1U));
    const auto delay = static_cast<std::uint32_t>(
        random.chance(1, 10) ? 0 : random.range(1, 4095));
    const auto pad = static_cast<std::uint32_t>(random.range(0, 4095));
    const bool lavc = random.chance(1, 3);
    std::size_t need = at + 12U + ((flags & 2U) ? 4U : 0U) +
                       ((flags & 4U) ? 100U : 0U) + ((flags & 8U) ? 4U : 0U) + 24U;
    const auto put32 = [&](std::size_t offset, std::uint32_t value) {
      for (std::size_t index = 0; index < 4U && offset + index < frame.size(); ++index) {
        frame[offset + index] = std::byte((value >> (24U - 8U * index)) & 0xFFU);
      }
    };
    put32(at, random.chance(1, 2) ? 0x58696e67U : 0x496e666fU);  // Xing / Info
    put32(at + 4U, flags);
    put32(at + 8U, frames);
    const std::size_t lame = need - 24U;
    put32(lame, lavc ? 0x4c617663U : 0x4c414d45U);  // Lavc / LAME
    if (lame + 23U < frame.size()) {
      frame[lame + 21U] = std::byte(delay >> 4U);
      frame[lame + 22U] = std::byte(((delay & 15U) << 4U) | (pad >> 8U));
      frame[lame + 23U] = std::byte(pad & 0xFFU);
    }
    describe << "MPEG-" << version << " " << rate << " Hz, " << length
             << "-byte frame, flags " << flags << ", frames " << frames
             << ", delay " << delay << ", padding " << pad;
    const auto got = inspectMp3LsfGapless(frame);
    const std::uint64_t total = static_cast<std::uint64_t>(frames) * 576U;
    const bool expected = version != 1U && need <= length && frames != 0 &&
                          delay != 0 && total > delay + pad;
    describe << " -> " << (got ? "facts" : "none");
    if (!expected) {
      return !got;
    }
    return got && got->sampleRate == rate && got->encoderDelay == delay &&
           got->retainedFrames == total - delay - pad;
  });
}

// C-11 (B060): Matroska A_MS/ACM re-derived ADPCM geometry, missed the stereo
// IMA eight-byte group rule, and admitted tracks the ADPCM backend then
// refused. Rule: for any WAVEFORMATEX record near the valid shape, the
// Matroska route admits it exactly when the shared parser does, which is
// exactly when its geometry is the standard one (block at least the channel
// headers, stereo IMA data in 8-byte groups, frames = 1 or 2 + data nibbles
// per channel, the standard MS coefficient table); and an admitted geometry
// decodes a well-formed block.
void adpcmAdmissionIsTheBackendsAdmission() {
  forAll("C-11 Matroska ADPCM admission is the backend's", 0xCB01, 6000,
         [](Random& random, std::ostream& describe) {
    const bool ima = random.chance(1, 2);
    const auto channels = static_cast<std::uint32_t>(random.range(1, 2));
    const auto rate = static_cast<std::uint32_t>(random.pick(
        {8'000, 11'025, 22'050, 44'100, 48'000}));
    const std::uint32_t header = (ima ? 4U : 7U) * channels;
    // Block sizes around the valid geometry, frame counts off by a little.
    const auto blockBytes = static_cast<std::uint32_t>(
        random.chance(1, 8) ? random.range(0, 2 * header)
                            : random.range(header, 4096));
    const std::uint32_t data = blockBytes >= header ? blockBytes - header : 0;
    const std::uint32_t standardFrames = (ima ? 1U : 2U) + data * 2U / channels;
    const auto blockFrames = static_cast<std::uint32_t>(
        random.chance(3, 4) ? standardFrames
                            : std::max<std::int64_t>(0, standardFrames + random.range(-3, 3)));
    const bool standardTable = random.chance(7, 8);
    Bytes record;
    const auto word = [&record](std::uint32_t value) {
      record.push_back(octet(value));
      record.push_back(octet(value >> 8U));
    };
    word(ima ? 0x11U : 0x02U);
    word(channels);
    word(rate & 0xFFFFU);
    word(rate >> 16U);
    word(0);  // average bytes per second: never read
    word(0);
    word(blockBytes);
    word(4);  // bits per sample
    word(ima ? 2U : 32U);  // cbSize
    word(blockFrames);
    if (!ima) {
      word(7);
      for (std::size_t index = 0; index < kAdpcmMsCoefficients.size(); ++index) {
        const std::int16_t value = standardTable || index != 3
                                       ? kAdpcmMsCoefficients[index]
                                       : static_cast<std::int16_t>(-255);
        word(static_cast<std::uint16_t>(value));
      }
    }
    describe << (ima ? "IMA" : "MS") << " " << channels << " ch, block "
             << blockBytes << " bytes / " << blockFrames << " frames"
             << (standardTable ? "" : ", odd table");
    const auto parsed = parseAdpcmWaveFormat(record, rate, channels);
    const auto matroska =
        matroska::appleAudioPacketFormat("A_MS/ACM", record, rate, channels, 0);
    const bool want = blockBytes > 7U * channels && blockBytes >= header &&
                      blockFrames != 0 && blockFrames == standardFrames &&
                      !(ima && channels == 2 && data % 8U != 0) &&
                      (ima || standardTable);
    const bool matroskaAdmits = matroska.codec != MediaCodec::Unknown;
    describe << " -> parsed " << parsed.has_value() << ", Matroska "
             << matroskaAdmits << ", model " << want;
    if (parsed.has_value() != want || matroskaAdmits != want) {
      return false;
    }
    if (!want) {
      return true;
    }
    Bytes block(blockBytes, std::byte{0});
    if (!ima) {
      for (std::uint32_t channel = 0; channel < channels; ++channel) {
        block[channels + 2U * channel] = std::byte{16};  // initial delta
      }
    }
    std::vector<float> pcm(static_cast<std::size_t>(blockFrames) * channels);
    const char* error = decodeAdpcmBlock(*parsed, block, pcm);
    describe << "; decode " << (error == nullptr ? "ok" : error);
    return error == nullptr && matroska.format.framesPerPacket == blockFrames &&
           matroska.format.bytesPerPacket == blockBytes;
  });
}

// C-12 (B187): 8-bit PCM in Matroska was published with the signed-integer
// flag, though Matroska 8-bit PCM is unsigned. Rule: for every depth, rate and
// channel count, A_PCM/INT/LIT is admitted exactly at 8, 16, 24 and 32 bits
// and A_PCM/FLOAT/IEEE exactly at 32; the format is packed, float only for
// FLOAT, signed exactly when integer and wider than 8 bits, and its frame is
// channels x depth / 8 bytes.
void matroskaPcmSignednessFollowsDepth() {
  int failed = 0;
  for (const bool floating : {false, true}) {
    for (std::uint32_t depth = 0; depth <= 64; ++depth) {
      for (std::uint32_t channels = 1; channels <= 2; ++channels) {
        for (const std::uint32_t rate : {8'000U, 44'100U, 48'000U, 96'000U}) {
          const auto format = matroska::appleAudioPacketFormat(
              floating ? "A_PCM/FLOAT/IEEE" : "A_PCM/INT/LIT", {}, rate,
              channels, depth);
          const bool want = floating ? depth == 32
                                     : depth == 8 || depth == 16 ||
                                           depth == 24 || depth == 32;
          constexpr std::uint32_t kFloat = 1U, kSigned = 4U, kPacked = 8U;
          bool ok = (format.codec == MediaCodec::Pcm) == want;
          if (ok && want) {
            ok = format.format.formatFlags ==
                     (kPacked | (floating ? kFloat : 0U) |
                      (!floating && depth > 8 ? kSigned : 0U)) &&
                 format.format.bitsPerChannel == depth &&
                 format.format.bytesPerFrame == channels * depth / 8U &&
                 format.format.sampleRate == rate &&
                 format.format.channels == channels;
          }
          if (!ok && ++failed <= 3) {
            std::cerr << "FAIL: C-12 " << (floating ? "float" : "int") << " "
                      << depth << "-bit " << channels << " ch " << rate
                      << " Hz -> codec " << static_cast<int>(format.codec)
                      << " flags " << format.format.formatFlags << '\n';
          }
        }
      }
    }
  }
  expect(failed == 0, "C-12 Matroska PCM signedness follows depth: " +
                          std::to_string(failed) + " failing case(s)");
}

// C-13 (B370): 10-bit admission required explicit BT.709 primaries and
// transfer while 8-bit accepted unspecified, so real HEVC Main10 fell back.
// Rule: for every colour triple, range and chroma siting, a 4:2:0 track's
// colour verdict at 10 bits is its verdict at 8 bits (outside the HLG
// ambient-environment rule, which is 10-bit by definition and not generated).
void colourVerdictIsDepthIndependent() {
  int failed = 0;
  for (int primaries = 0; primaries <= 4; ++primaries) {
    for (int transfer = 0; transfer <= 5; ++transfer) {
      for (int matrix = 0; matrix <= 4; ++matrix) {
        for (int full = 0; full <= 1; ++full) {
          for (int siting = 0; siting <= 3; ++siting) {
            MediaVideoFormat video;
            video.colorPrimaries = static_cast<MediaColorPrimaries>(primaries);
            video.transferFunction = static_cast<MediaTransferFunction>(transfer);
            video.matrixCoefficients = static_cast<MediaMatrixCoefficients>(matrix);
            video.fullRangeVideo = full != 0;
            video.topFieldChromaLocation = static_cast<MediaChromaLocation>(siting);
            video.bottomFieldChromaLocation = video.topFieldChromaLocation;
            MediaVideoFormat eight = video;
            eight.bitsPerComponent = 8;
            eight.sampleFormat = MediaVideoSampleFormat::Yuv420EightBit;
            MediaVideoFormat ten = video;
            ten.bitsPerComponent = 10;
            ten.sampleFormat = MediaVideoSampleFormat::Yuv420TenBit;
            if (mediaVideoColorAdmitted(eight) != mediaVideoColorAdmitted(ten) &&
                ++failed <= 3) {
              std::cerr << "FAIL: C-13 primaries " << primaries << " transfer "
                        << transfer << " matrix " << matrix << " full " << full
                        << " siting " << siting << ": 8-bit "
                        << mediaVideoColorAdmitted(eight) << ", 10-bit "
                        << mediaVideoColorAdmitted(ten) << '\n';
            }
          }
        }
      }
    }
  }
  expect(failed == 0, "C-13 colour verdict is depth independent: " +
                          std::to_string(failed) + " failing case(s)");
}
}  // namespace

int main() {
  opusTrimIsPreSkipLessTheDecoderDelay();
  videoDimensionsAreOrientationAgnostic();
  stereoAdpcmIsTwoMonoStreams();
  legacyAc3HeadersFollowTheTable();
  enhancedAc3HeadersUseTheirOwnSyntax();
  motionJpegAdmitsOnlyYuv420();
  subRipTagsAreInvisible();
  vorbisPacketsFollowTheirMode();
  everyMpegAudioHeaderReadsByTheStandard();
  lsfGaplessIsExact();
  adpcmAdmissionIsTheBackendsAdmission();
  matroskaPcmSignednessFollowsDepth();
  colourVerdictIsDepthIndependent();
  if (failures != 0) {
    std::cerr << failures << " codec bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "codec bug properties hold\n";
  return EXIT_SUCCESS;
}
