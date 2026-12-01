#pragma once

#include "media/native_media_source.hpp"
#include "media/native_qualified_color.hpp"

#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>

#include <array>
#include <cstddef>
#include <optional>

namespace wam::macos {

inline std::uint64_t ambientViewingEnvironmentPayload(CFTypeRef value) noexcept {
  if (!value || CFGetTypeID(value) != CFDataGetTypeID()) return 0;
  const auto data = static_cast<CFDataRef>(value);
  if (CFDataGetLength(data) != 8) return 0;
  std::uint64_t payload = 0;
  const auto* bytes = CFDataGetBytePtr(data);
  for (unsigned i = 0; i < 8; ++i) payload = (payload << 8) | bytes[i];
  return payload;
}

inline OSType losslessCounterpartFormat(OSType pixelFormat) noexcept {
  switch (pixelFormat) {
  case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange:
    return kCVPixelFormatType_Lossless_420YpCbCr8BiPlanarVideoRange;
  case kCVPixelFormatType_420YpCbCr8BiPlanarFullRange:
    return kCVPixelFormatType_Lossless_420YpCbCr8BiPlanarFullRange;
  // The 10-bit lossless forms are compressed-*packed*: they carry no padding
  // bits between pixels, so they are not layout-compatible with the padded
  // 'x420'/'xf20' surfaces an in-process sampler expects. That costs nothing
  // here, because a display layer never inspects the layout.
  //
  // The FullRange enumerator is spelled as its four-character code '&xf0'
  // (0x26786630) because SDKs older than the one on the development machine
  // (e.g. the Xcode 15.4 SDK on CI runners) declare only the VideoRange
  // form; the values are ABI, not SDK policy, so the literal is stable.
  case kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange:
    return kCVPixelFormatType_Lossless_420YpCbCr10PackedBiPlanarVideoRange;
  case kCVPixelFormatType_420YpCbCr10BiPlanarFullRange:
    return 0x26786630;  // kCVPixelFormatType_Lossless_420YpCbCr10PackedBiPlanarFullRange
  case kCVPixelFormatType_422YpCbCr10BiPlanarVideoRange:
    return kCVPixelFormatType_Lossless_422YpCbCr10PackedBiPlanarVideoRange;
  default:
    return 0;
  }
}


inline OSType fullRangeCounterpartFormat(OSType pixelFormat) noexcept {
  switch (pixelFormat) {
  case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange:
    return kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
  case kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange:
    return kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;
  case kCVPixelFormatType_422YpCbCr8BiPlanarVideoRange:
    return kCVPixelFormatType_422YpCbCr8BiPlanarFullRange;
  case kCVPixelFormatType_422YpCbCr10BiPlanarVideoRange:
    return kCVPixelFormatType_422YpCbCr10BiPlanarFullRange;
  default:
    return 0;
  }
}


// The coefficients are the exact inverse-matrix top rows for each standard's
// non-constant-luminance YCbCr:
//   R = Y                 + 2(1-Kr)      * Cr
//   G = Y - 2Kb(1-Kb)/Kg  * Cb - 2Kr(1-Kr)/Kg * Cr
//   B = Y + 2(1-Kb)       * Cb
// with (Kr, Kb) = (0.299, 0.114) for BT.601, (0.2126, 0.0722) for BT.709 and
// (0.2627, 0.0593) for BT.2020 non-constant luminance.
//
enum class YCbCrMatrixKind : std::uint8_t {
  Bt601,
  Bt709,
  Bt2020Ncl,
};

struct YCbCrMatrixRows {
  std::array<float, 3> red{};
  std::array<float, 3> green{};
  std::array<float, 3> blue{};
};

[[nodiscard]] inline constexpr YCbCrMatrixRows ycbcrMatrixRows(
    YCbCrMatrixKind kind) noexcept {
  switch (kind) {
  case YCbCrMatrixKind::Bt601:
    return {{1.0F, 0.0F, 1.4020F},
            {1.0F, -0.344136F, -0.714136F},
            {1.0F, 1.7720F, 0.0F}};
  case YCbCrMatrixKind::Bt709:
    return {{1.0F, 0.0F, 1.5748F},
            {1.0F, -0.187324F, -0.468124F},
            {1.0F, 1.8556F, 0.0F}};
  case YCbCrMatrixKind::Bt2020Ncl:
    return {{1.0F, 0.0F, 1.4746F},
            {1.0F, -0.164553F, -0.571353F},
            {1.0F, 1.8814F, 0.0F}};
  }
  return {{1.0F, 0.0F, 1.5748F},
          {1.0F, -0.187324F, -0.468124F},
          {1.0F, 1.8556F, 0.0F}};
}

// ITU-T H.273 gives matrix_coefficients 5 (BT.470BG, PAL) and 6 (SMPTE 170M,
// NTSC) the SAME non-constant-luminance coefficients -- Kr=0.299, Kb=0.114.
// CoreMedia maps 6 onto kCMFormatDescriptionYCbCrMatrix_ITU_R_601_4 but has no
// constant for 5, so it passes that value through in its unmapped spelling,
// "<key>#<value>". Reading it as BT.601 is therefore a RENAMING, not an
// approximation: the two enumerants denote one matrix.
//
// Matching a spelling rather than a published constant is deliberate, and the
// failure mode is why it is acceptable: if the platform ever stops producing
// this string the tag simply stops matching, the stream is refused, and it
// falls back -- it is never presented through the wrong matrix. Real files
// carry it, so refusing to read it costs native playback on content
// VideoToolbox decodes without complaint.
[[nodiscard]] inline CFStringRef bt470bgYCbCrMatrixSpelling() noexcept {
  return CFSTR("YCbCrMatrix#5");
}

// The one default for an untagged surface, used by every decoder that tags one
// and every presenter that samples one: SD-sized material conventionally uses
// BT.601 (SMPTE C primaries) and HD-sized material BT.709.
[[nodiscard]] constexpr bool untaggedSurfaceIsStandardDefinition(
    std::size_t width, std::size_t height) noexcept {
  return width <= 1024 && height <= 576;
}

// The tags that default: BT.601 matrix and SMPTE C primaries for SD, BT.709
// for HD, and a BT.709 transfer either way.
struct UntaggedSurfaceTags {
  CFStringRef matrix;
  CFStringRef primaries;
  CFStringRef transfer;
};
[[nodiscard]] inline UntaggedSurfaceTags untaggedSurfaceTags(
    std::size_t width, std::size_t height) noexcept {
  const bool sd = untaggedSurfaceIsStandardDefinition(width, height);
  return {sd ? kCVImageBufferYCbCrMatrix_ITU_R_601_4
             : kCVImageBufferYCbCrMatrix_ITU_R_709_2,
          sd ? kCVImageBufferColorPrimaries_SMPTE_C
             : kCVImageBufferColorPrimaries_ITU_R_709_2,
          kCVImageBufferTransferFunction_ITU_R_709_2};
}

// The untagged default as a +1 pixel-buffer attachment dictionary, shared by
// the software decoders whose bitstreams state no colour description.
[[nodiscard]] inline CFDictionaryRef createUntaggedColorAttachments(
    std::int32_t width, std::int32_t height) {
  const UntaggedSurfaceTags tags = untaggedSurfaceTags(
      static_cast<std::size_t>(width), static_cast<std::size_t>(height));
  const void *keys[] = {kCVImageBufferYCbCrMatrixKey,
                        kCVImageBufferColorPrimariesKey,
                        kCVImageBufferTransferFunctionKey};
  const void *values[] = {tags.matrix, tags.primaries, tags.transfer};
  return CFDictionaryCreate(kCFAllocatorDefault, keys, values, 3,
                            &kCFTypeDictionaryKeyCallBacks,
                            &kCFTypeDictionaryValueCallBacks);
}

// CoreMedia's nonlinear RGB encoding for SDR Rec.709 picture values.
[[nodiscard]] inline CGColorSpaceRef createVideo709ColorSpace() noexcept {
  const void* keys[] = {kCVImageBufferColorPrimariesKey, kCVImageBufferTransferFunctionKey};
  const void* values[] = {kCVImageBufferColorPrimaries_ITU_R_709_2, kCVImageBufferTransferFunction_ITU_R_709_2};
  CFDictionaryRef tags = CFDictionaryCreate(nullptr, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
                                            &kCFTypeDictionaryValueCallBacks);
  CGColorSpaceRef space = CVImageBufferCreateColorSpaceFromAttachments(tags);
  CFRelease(tags);
  return space;
}

// The video-range biplanar YCbCr format for a 4:2:0 or 4:2:2 surface.
[[nodiscard]] constexpr OSType biplanarVideoRangeFormat(bool chroma422,
                                                        bool tenBit) noexcept {
  return chroma422 ? (tenBit ? kCVPixelFormatType_422YpCbCr10BiPlanarVideoRange
                             : kCVPixelFormatType_422YpCbCr8BiPlanarVideoRange)
                   : (tenBit ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                             : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
}

// Absent matrix metadata is inferred, never refused (see
// untaggedSurfaceIsStandardDefinition). Explicit metadata
// always wins over the inference. An explicit value outside the three known
// standards yields no kind, and the caller names its own refusal -- this
// function never invents a matrix for metadata it does not recognize.
[[nodiscard]] inline bool ycbcrMatrixForPixelBuffer(
    CVPixelBufferRef pixelBuffer, YCbCrMatrixKind* kind) noexcept {
  if (pixelBuffer == nullptr || kind == nullptr) {
    return false;
  }
  CFTypeRef matrix =
      CVBufferCopyAttachment(pixelBuffer, kCVImageBufferYCbCrMatrixKey,
                             nullptr);
  if (matrix == nullptr) {
    *kind = untaggedSurfaceIsStandardDefinition(
                CVPixelBufferGetWidth(pixelBuffer),
                CVPixelBufferGetHeight(pixelBuffer))
                ? YCbCrMatrixKind::Bt601
                : YCbCrMatrixKind::Bt709;
    return true;
  }
  bool recognized = true;
  if (CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_601_4)) {
    *kind = YCbCrMatrixKind::Bt601;
  } else if (CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2)) {
    *kind = YCbCrMatrixKind::Bt709;
  } else if (CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_2020)) {
    *kind = YCbCrMatrixKind::Bt2020Ncl;
  } else if (CFEqual(matrix, bt470bgYCbCrMatrixSpelling())) {
    // The decoder normalizes this spelling onto the surface before any frame
    // is leased; a presenter reaching it here means that path was bypassed.
    // Same matrix either way -- see bt470bgYCbCrMatrixSpelling().
    *kind = YCbCrMatrixKind::Bt601;
  } else {
    recognized = false;
  }
  CFRelease(matrix);
  return recognized;
}

// THE modelled-colour -> CoreMedia-extension mapping, for the routes that
// SYNTHESIZE a CMVideoFormatDescription instead of receiving one.
//
// AVFoundation hands its own description over with the colour already on it;
// Matroska and MPEG-TS build theirs from a codec configuration record, and a
// description built from the atom alone carries no colour at all. Handing
// VideoToolbox such a description makes the decoded surface untagged, and an
// untagged PQ surface is presented as SDR -- the washed-out render this
// mapping prevents.
//
// The *ForExtension readers below are the inverse direction, derived from
// these maps so the two directions cannot drift apart.
//
// nullptr means "write no key". Absence is how an untagged stream is spelled
// to CoreMedia, so an untagged track keeps a byte-identical description. OtherExplicit and Srgb
// return nullptr rather than an approximation: they are refused upstream by
// media::mediaVideoColorAdmitted(), and if that rule is ever widened an
// untagged surface is a safe degradation where a WRONG tag is not.
[[nodiscard]] inline CFStringRef
colorPrimariesExtension(media::MediaColorPrimaries value) noexcept {
  switch (value) {
  case media::MediaColorPrimaries::Bt709:
    return kCMFormatDescriptionColorPrimaries_ITU_R_709_2;
  case media::MediaColorPrimaries::Bt2020:
    return kCMFormatDescriptionColorPrimaries_ITU_R_2020;
  // Bt601 is bound to SMPTE-C (525). The binding is load-bearing, not a
  // preference: copyColorPrimaries() in avfoundation_media_support.mm admits
  // ONLY SMPTE-C into this enumerator and leaves EBU 3213 (625) refused, so on
  // that route writing SMPTE-C back is the exact inverse rather than a guess
  // between two different chromaticity sets.
  //
  // Writing NOTHING here would be the wrong kind of safe. An absent primaries
  // key does not mean "untagged" to VideoToolbox: it re-infers by CODED SIZE
  // and hands back BT.709 for anything above SD. A 1080p SMPTE-C stream would
  // then be admitted and presented through BT.709 primaries -- worse than
  // falling back.
  //
  // The binding is enforced at every producer, not just this route:
  // mediaColorPrimariesFromIso() in matroska_demuxer.cpp and mpegts_demuxer.cpp
  // map ISO value 6 here and leave value 5 refused, exactly as the
  // AVFoundation reader does. Admitting BT.470BG anywhere requires splitting
  // the enumerator first.
  case media::MediaColorPrimaries::Bt601:
    return kCMFormatDescriptionColorPrimaries_SMPTE_C;
  default:
    return nullptr;
  }
}

[[nodiscard]] inline CFStringRef
transferFunctionExtension(media::MediaTransferFunction value) noexcept {
  switch (value) {
  case media::MediaTransferFunction::Bt709:
    return kCMFormatDescriptionTransferFunction_ITU_R_709_2;
  case media::MediaTransferFunction::Pq:
    return kCMFormatDescriptionTransferFunction_SMPTE_ST_2084_PQ;
  case media::MediaTransferFunction::Hlg:
    return kCMFormatDescriptionTransferFunction_ITU_R_2100_HLG;
  default:
    return nullptr;
  }
}

[[nodiscard]] inline CFStringRef
ycbcrMatrixExtension(media::MediaMatrixCoefficients value) noexcept {
  switch (value) {
  case media::MediaMatrixCoefficients::Bt709:
    return kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2;
  case media::MediaMatrixCoefficients::Bt601:
    return kCMFormatDescriptionYCbCrMatrix_ITU_R_601_4;
  case media::MediaMatrixCoefficients::Bt2020Ncl:
    return kCMFormatDescriptionYCbCrMatrix_ITU_R_2020;
  default:
    return nullptr;
  }
}

// The inverse direction: the enumerator a CoreMedia colour extension value
// spells, or nullopt when the value is not one the maps above write.
template <typename Enum, std::size_t N>
[[nodiscard]] inline std::optional<Enum> colorEnumForExtension(
    CFTypeRef value, const std::array<Enum, N>& candidates,
    CFStringRef (*extension)(Enum)) noexcept {
  if (value == nullptr || CFGetTypeID(value) != CFStringGetTypeID()) {
    return std::nullopt;
  }
  for (const Enum candidate : candidates) {
    if (CFStringRef spelled = extension(candidate);
        spelled != nullptr && CFEqual(value, spelled)) {
      return candidate;
    }
  }
  return std::nullopt;
}

[[nodiscard]] inline std::optional<media::MediaColorPrimaries>
colorPrimariesForExtension(CFTypeRef value) noexcept {
  using P = media::MediaColorPrimaries;
  return colorEnumForExtension(value, std::array{P::Bt709, P::Bt2020, P::Bt601},
                               colorPrimariesExtension);
}

[[nodiscard]] inline std::optional<media::MediaTransferFunction>
transferFunctionForExtension(CFTypeRef value) noexcept {
  using T = media::MediaTransferFunction;
  return colorEnumForExtension(value, std::array{T::Bt709, T::Pq, T::Hlg},
                               transferFunctionExtension);
}

// matrix_coefficients 5 is the same matrix as 6, spelled the way CoreMedia
// spells a value it has no constant for (see bt470bgYCbCrMatrixSpelling()), so
// it reads as Bt601 although Bt601 is written back as the 601_4 constant.
[[nodiscard]] inline std::optional<media::MediaMatrixCoefficients>
ycbcrMatrixForExtension(CFTypeRef value) noexcept {
  using M = media::MediaMatrixCoefficients;
  if (const auto known = colorEnumForExtension(
          value, std::array{M::Bt709, M::Bt601, M::Bt2020Ncl},
          ycbcrMatrixExtension)) {
    return known;
  }
  if (value != nullptr && CFGetTypeID(value) == CFStringGetTypeID() &&
      CFEqual(value, bt470bgYCbCrMatrixSpelling())) {
    return M::Bt601;
  }
  return std::nullopt;
}

// Writes whichever of the three keys are modelled onto `extensions`.
inline void applyColorExtensions(CFMutableDictionaryRef extensions,
                                 media::MediaColorPrimaries primaries,
                                 media::MediaTransferFunction transfer,
                                 media::MediaMatrixCoefficients matrix) noexcept {
  if (extensions == nullptr) {
    return;
  }
  if (CFStringRef value = colorPrimariesExtension(primaries)) {
    CFDictionarySetValue(
        extensions, kCMFormatDescriptionExtension_ColorPrimaries, value);
  }
  if (CFStringRef value = transferFunctionExtension(transfer)) {
    CFDictionarySetValue(
        extensions, kCMFormatDescriptionExtension_TransferFunction, value);
  }
  if (CFStringRef value = ycbcrMatrixExtension(matrix)) {
    CFDictionarySetValue(extensions, kCMFormatDescriptionExtension_YCbCrMatrix,
                         value);
  }
}

} // namespace wam::macos
