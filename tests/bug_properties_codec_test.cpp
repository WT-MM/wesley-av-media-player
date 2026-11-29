// Property tests for fixed bugs in the codec header readers and text
// helpers. Ledger: docs/bug-properties.md.

#include "media/adpcm_decoder.hpp"
#include "media/codec/ac3.hpp"
#include "media/codec/opus.hpp"
#include "media/native_video_admission.hpp"
#include "media/mjpeg_admission.hpp"
#include "media/subtitle_text.hpp"

#include "support/property.hpp"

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

}  // namespace

int main() {
  opusTrimIsPreSkipLessTheDecoderDelay();
  videoDimensionsAreOrientationAgnostic();
  stereoAdpcmIsTwoMonoStreams();
  legacyAc3HeadersFollowTheTable();
  enhancedAc3HeadersUseTheirOwnSyntax();
  motionJpegAdmitsOnlyYuv420();
  subRipTagsAreInvisible();
  if (failures != 0) {
    std::cerr << failures << " codec bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "codec bug properties hold\n";
  return EXIT_SUCCESS;
}
