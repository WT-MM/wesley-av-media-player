#include "media/subtitle_bitmap.hpp"
#include "media/subtitle_pgs.hpp"
#include "media/subtitle_vobsub.hpp"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

#include "support/expect.hpp"
#include "support/vobsub_builder.hpp"

namespace {

using namespace wam::media::subtitles;


template <typename T>
void expectEqual(T actual, T expected, const char* message) {
  if (actual != expected) {
    std::cerr << "FAIL: " << message << "\n  expected [" << +expected
              << "]\n  actual   [" << +actual << "]\n";
    ++failures;
  }
}

constexpr std::int64_t kSecond = 1'000'000'000;

// ---------------------------------------------------------------------------
// Fixture builders. Every fixture is assembled from the byte layout the format
// specifies, so a test failure names a real disagreement with the format rather
// than with another copy of our own parser.
// ---------------------------------------------------------------------------

void appendU16(std::vector<std::uint8_t>& out, std::uint16_t value) {
  out.push_back(static_cast<std::uint8_t>(value >> 8));
  out.push_back(static_cast<std::uint8_t>(value & 0xFF));
}

void appendSegment(std::vector<std::uint8_t>& out, std::uint8_t type,
                   const std::vector<std::uint8_t>& payload) {
  out.push_back(type);
  appendU16(out, static_cast<std::uint16_t>(payload.size()));
  out.insert(out.end(), payload.begin(), payload.end());
}

// A PGS presentation composition placing one object.
std::vector<std::uint8_t> pcsPayload(std::uint16_t width, std::uint16_t height,
                                     std::uint16_t compositionNumber,
                                     std::uint8_t state, std::uint8_t paletteId,
                                     bool withObject, std::uint16_t objectId,
                                     bool forced, std::uint16_t x,
                                     std::uint16_t y) {
  std::vector<std::uint8_t> p;
  appendU16(p, width);
  appendU16(p, height);
  p.push_back(0x10);  // frame-rate field
  appendU16(p, compositionNumber);
  p.push_back(state);
  p.push_back(0x00);  // no palette update
  p.push_back(paletteId);
  p.push_back(withObject ? 1 : 0);
  if (withObject) {
    appendU16(p, objectId);
    p.push_back(0);  // window id
    p.push_back(forced ? 0x40 : 0x00);
    appendU16(p, x);
    appendU16(p, y);
  }
  return p;
}

std::vector<std::uint8_t> wdsPayload(std::uint16_t x, std::uint16_t y,
                                     std::uint16_t width, std::uint16_t height) {
  std::vector<std::uint8_t> p{1, 0};
  appendU16(p, x);
  appendU16(p, y);
  appendU16(p, width);
  appendU16(p, height);
  return p;
}

// One opaque white entry at index 1, plus an opaque red entry at index 2.
std::vector<std::uint8_t> pdsPayload(std::uint8_t paletteId) {
  std::vector<std::uint8_t> p{paletteId, 0};
  const std::uint8_t entries[][5] = {
      {1, 235, 128, 128, 255},  // white, fully opaque
      {2, 82, 240, 90, 255},    // red-ish, fully opaque
  };
  for (const auto& e : entries) {
    for (std::uint8_t b : e) {
      p.push_back(b);
    }
  }
  return p;
}

std::vector<std::uint8_t> odsPayload(std::uint16_t objectId,
                                     std::uint16_t width, std::uint16_t height,
                                     const std::vector<std::uint8_t>& rle,
                                     std::uint8_t sequenceFlags = 0xC0) {
  std::vector<std::uint8_t> p;
  appendU16(p, objectId);
  p.push_back(0);  // version
  p.push_back(sequenceFlags);
  if ((sequenceFlags & 0x80) != 0) {
    const std::uint32_t length = static_cast<std::uint32_t>(rle.size()) + 4;
    p.push_back(static_cast<std::uint8_t>((length >> 16) & 0xFF));
    p.push_back(static_cast<std::uint8_t>((length >> 8) & 0xFF));
    p.push_back(static_cast<std::uint8_t>(length & 0xFF));
    appendU16(p, width);
    appendU16(p, height);
  }
  p.insert(p.end(), rle.begin(), rle.end());
  return p;
}

// A 2x2 object entirely of colour 1, encoded as single-pixel codes.
std::vector<std::uint8_t> rle2x2Colour1() {
  return {0x01, 0x01, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00};
}

// A whole "show" display set for a 2x2 white object at (5,7) on a 100x50 canvas.
std::vector<std::uint8_t> pgsShowBlock(bool forced = false,
                                       std::uint8_t state = 0x80) {
  std::vector<std::uint8_t> block;
  appendSegment(block, 0x16,
                pcsPayload(100, 50, 0, state, 0, true, 0, forced, 5, 7));
  appendSegment(block, 0x17, wdsPayload(5, 7, 2, 2));
  appendSegment(block, 0x14, pdsPayload(0));
  appendSegment(block, 0x15, odsPayload(0, 2, 2, rle2x2Colour1()));
  appendSegment(block, 0x80, {});
  return block;
}

std::vector<std::uint8_t> pgsClearBlock() {
  std::vector<std::uint8_t> block;
  appendSegment(block, 0x16, pcsPayload(100, 50, 1, 0x00, 0, false, 0, false, 0, 0));
  appendSegment(block, 0x80, {});
  return block;
}

// ---------------------------------------------------------------------------

void testCodecIdentification() {
  expect(bitmapCodecFromMatroskaCodecId("S_HDMV/PGS") == BitmapCodec::HdmvPgs,
         "S_HDMV/PGS is PGS");
  expect(bitmapCodecFromMatroskaCodecId("S_VOBSUB") == BitmapCodec::VobSub,
         "S_VOBSUB is VobSub");
  // The two tables must stay disjoint: a track is text or bitmap, never both.
  expect(bitmapCodecFromMatroskaCodecId("S_TEXT/UTF8") == BitmapCodec::Unknown,
         "SubRip is not a bitmap codec");
  expect(bitmapCodecFromMatroskaCodecId("S_TEXT/ASS") == BitmapCodec::Unknown,
         "ASS is not a bitmap codec");
  expect(bitmapCodecFromMatroskaCodecId("") == BitmapCodec::Unknown,
         "an empty CodecID is not a bitmap codec");
  expect(bitmapCodecFromMatroskaCodecId("s_hdmv/pgs") == BitmapCodec::Unknown,
         "Matroska CodecIDs are case-sensitive");
  // Real muxes NUL-pad string elements; the padding must not defeat the match.
  expect(bitmapCodecFromMatroskaCodecId(std::string_view("S_VOBSUB\0", 9)) ==
             BitmapCodec::VobSub,
         "a NUL-padded CodecID still matches");
  expect(isBitmapCodec(BitmapCodec::HdmvPgs), "PGS is a bitmap codec");
  expect(!isBitmapCodec(BitmapCodec::Unknown), "Unknown is not a bitmap codec");
}

void testColourConversion() {
  // BT.601 limited range: Y=235 with neutral chroma is white, Y=16 is black.
  const std::uint32_t white = ycrcbToArgb(235, 128, 128, 255);
  expectEqual<std::uint32_t>(white, 0xFFFFFFFFU, "Y=235 neutral is opaque white");
  const std::uint32_t black = ycrcbToArgb(16, 128, 128, 255);
  expectEqual<std::uint32_t>(black, 0xFF000000U, "Y=16 neutral is opaque black");
  // Alpha is carried through untouched, never premultiplied into the colour.
  const std::uint32_t half = ycrcbToArgb(235, 128, 128, 128);
  expectEqual<std::uint32_t>(half, 0x80FFFFFFU, "alpha is straight, not premultiplied");
  // Out-of-gamut input clamps instead of wrapping.
  const std::uint32_t clamped = ycrcbToArgb(255, 255, 0, 255);
  expect((clamped & 0x00FF0000U) == 0x00FF0000U, "red clamps to 255, not wraps");
}

PlacedBitmap bitmap(std::uint32_t width, std::uint32_t height,
                    std::vector<std::uint8_t> indices) {
  PlacedBitmap result{100, 200, {width, height, std::move(indices), {}}};
  result.image.palette[1] = 0xFF00FF00;  // opaque green; 0 is transparent
  return result;
}

void testCropToVisible() {
  // A single visible pixel at column 2, row 1.
  PlacedBitmap one = bitmap(4, 4, {0, 0, 0, 0,
                                   0, 0, 1, 0,
                                   0, 0, 0, 0,
                                   0, 0, 0, 0});
  expect(cropToVisible(&one), "an image with an opaque pixel is visible");
  expect(one.image.width == 1 && one.image.height == 1 && one.image.indices == std::vector<std::uint8_t>{1},
         "it is cut down to that pixel");
  // The origin must move by exactly as much as was trimmed, or the caption
  // lands in the wrong place on screen.
  expectEqual<std::int32_t>(one.x, 102, "crop shifts x by the trimmed columns");
  expectEqual<std::int32_t>(one.y, 201, "crop shifts y by the trimmed rows");

  // The box of several: the widest row is neither the first nor the last.
  PlacedBitmap some = bitmap(5, 4, {0, 0, 1, 0, 0,
                                    0, 1, 0, 1, 0,
                                    0, 0, 1, 0, 0,
                                    0, 0, 0, 0, 0});
  expect(cropToVisible(&some) && some.x == 101 && some.y == 200 && some.image.width == 3 &&
             some.image.indices == std::vector<std::uint8_t>{0, 1, 0, 1, 0, 1, 0, 1, 0},
         "every row keeps its pixels");

  PlacedBitmap tight = bitmap(2, 1, {1, 1});
  expect(cropToVisible(&tight) && tight.x == 100 && tight.image.width == 2, "a tight image stays as it is");

  PlacedBitmap blank = bitmap(2, 2, {0, 0, 0, 0});
  expect(!cropToVisible(&blank), "an all-index-0 image is invisible");
  // An image whose palette has no opaque entry is transparent whatever the
  // indices say -- this is the case a zeroed PGS palette produces.
  PlacedBitmap unpainted = bitmap(2, 1, {1, 1});
  unpainted.image.palette[1] = 0x00FFFFFF;
  expect(!cropToVisible(&unpainted), "an image with a fully transparent palette is invisible");
  PlacedBitmap inconsistent = bitmap(4, 4, {0, 1});
  expect(!inconsistent.image.consistent() && !cropToVisible(&inconsistent), "a short index plane is refused");
}

// ---------------------------------------------------------------------------
// PGS
// ---------------------------------------------------------------------------

void testPgsSegmentFraming() {
  const std::vector<std::uint8_t> block = pgsShowBlock();
  std::vector<pgs::Segment> segments;
  std::string error;
  expect(pgs::parseSegments(block, &segments, &error), "a display set parses");
  expectEqual<std::size_t>(segments.size(), 5, "five segments in a display set");
  expect(segments[0].type == pgs::SegmentType::PresentationComposition,
         "the first segment is the composition");
  expect(segments[4].type == pgs::SegmentType::End, "the last segment is END");

  // A segment whose declared size runs past the buffer must be refused, not
  // read past: this is the bounds check that matters most.
  // Drop the zero-length END segment (3 bytes) plus one byte of the object's
  // payload, so the last segment's declared size overruns the buffer.
  std::vector<std::uint8_t> truncated = block;
  truncated.resize(truncated.size() - 4);
  segments.clear();
  error.clear();
  expect(!pgs::parseSegments(truncated, &segments, &error),
         "a truncated segment payload is refused");
  expect(!error.empty(), "truncation reports a reason");

  // An unknown type has no known length rule, so the run cannot be walked.
  std::vector<std::uint8_t> bogus{0x99, 0x00, 0x00};
  segments.clear();
  expect(!pgs::parseSegments(bogus, &segments, &error),
         "an unknown segment type is refused");
  expect(pgs::isKnownSegmentType(0x14) && pgs::isKnownSegmentType(0x80),
         "PDS and END are known types");
  expect(!pgs::isKnownSegmentType(0x00), "0x00 is not a segment type");
}

void testPgsCompositionParsing() {
  const std::vector<std::uint8_t> payload =
      pcsPayload(1920, 1080, 7, 0x80, 3, true, 42, true, 300, 900);
  pgs::PresentationComposition parsed;
  std::string error;
  expect(pgs::parsePresentationComposition(payload, &parsed, &error),
         "a composition parses");
  expectEqual<std::uint16_t>(parsed.width, 1920, "canvas width");
  expectEqual<std::uint16_t>(parsed.height, 1080, "canvas height");
  expectEqual<std::uint16_t>(parsed.compositionNumber, 7, "composition number");
  expect(parsed.state == pgs::CompositionState::EpochStart, "epoch start state");
  expectEqual<std::uint8_t>(parsed.paletteId, 3, "palette id");
  expectEqual<std::size_t>(parsed.objects.size(), 1, "one composition object");
  expectEqual<std::uint16_t>(parsed.objects[0].objectId, 42, "object id");
  // The forced flag is bit 0x40, NOT 0x80 (which is the crop flag). Getting
  // these two backwards would silently force every cropped caption on.
  expect(parsed.objects[0].forced, "flag 0x40 is the forced flag");
  expect(!parsed.objects[0].cropped, "flag 0x40 is not the crop flag");
  expectEqual<std::int32_t>(parsed.objects[0].x, 300, "object x");
  expectEqual<std::int32_t>(parsed.objects[0].y, 900, "object y");

  // A clear: same header, zero objects.
  const std::vector<std::uint8_t> clear =
      pcsPayload(1920, 1080, 8, 0x00, 0, false, 0, false, 0, 0);
  pgs::PresentationComposition parsedClear;
  expect(pgs::parsePresentationComposition(clear, &parsedClear, &error),
         "a clear composition parses");
  expect(parsedClear.objects.empty(), "a clear carries no objects");
  expect(parsedClear.state == pgs::CompositionState::Normal, "normal state");

  // An object count that the payload cannot satisfy must be refused.
  std::vector<std::uint8_t> lying = payload;
  lying[10] = 4;
  expect(!pgs::parsePresentationComposition(lying, &parsedClear, &error),
         "an overstated object count is refused");

  std::vector<std::uint8_t> shortPayload{0, 1, 2};
  expect(!pgs::parsePresentationComposition(shortPayload, &parsedClear, &error),
         "a short composition is refused");
}

void testPgsPaletteAndWindowParsing() {
  std::vector<pgs::WindowRect> windows;
  std::string error;
  expect(pgs::parseWindowDefinition(wdsPayload(11, 22, 33, 44), &windows, &error),
         "a window definition parses");
  expectEqual<std::size_t>(windows.size(), 1, "one window");
  expectEqual<std::uint16_t>(windows[0].x, 11, "window x");
  expectEqual<std::uint16_t>(windows[0].height, 44, "window height");

  pgs::PaletteDefinition palette;
  expect(pgs::parsePaletteDefinition(pdsPayload(2), &palette, &error),
         "a palette definition parses");
  expectEqual<std::uint8_t>(palette.paletteId, 2, "palette id");
  expectEqual<std::size_t>(palette.entries.size(), 2, "two palette entries");
  expectEqual<std::uint8_t>(palette.entries[0].index, 1, "first entry index");
  expectEqual<std::uint8_t>(palette.entries[0].alpha, 255, "first entry alpha");

  // Entries are exactly five bytes; a partial entry means a misparse upstream.
  std::vector<std::uint8_t> ragged = pdsPayload(0);
  ragged.push_back(0x01);
  expect(!pgs::parsePaletteDefinition(ragged, &palette, &error),
         "a ragged palette is refused");
}

void testPgsObjectParsing() {
  const auto rle = rle2x2Colour1();
  pgs::ObjectDefinition object;
  std::string error;
  expect(pgs::parseObjectDefinition(odsPayload(9, 2, 2, rle), &object, &error),
         "an object definition parses");
  expectEqual<std::uint16_t>(object.objectId, 9, "object id");
  expect(object.first && object.last, "0xC0 means first and last");
  expectEqual<std::uint16_t>(object.width, 2, "object width");
  expectEqual<std::uint16_t>(object.height, 2, "object height");
  // The declared length counts the width and height fields themselves; reading
  // it as "just the run-length bytes" truncates every fragmented object.
  expectEqual<std::uint32_t>(object.declaredDataLength,
                             static_cast<std::uint32_t>(rle.size()) + 4,
                             "declared length includes the dimensions");
  expectEqual<std::size_t>(object.data.size(), rle.size(), "the data is the RLE");

  // A continuation segment carries no dimensions and no length.
  pgs::ObjectDefinition continuation;
  expect(pgs::parseObjectDefinition(odsPayload(9, 0, 0, rle, 0x40),
                                    &continuation, &error),
         "a continuation object parses");
  expect(!continuation.first && continuation.last, "0x40 means last only");
  expectEqual<std::size_t>(continuation.data.size(), rle.size(),
                           "a continuation is all data");
}

void testPgsRunLength() {
  std::vector<std::uint8_t> indices;
  std::string error;

  // Single-pixel codes plus explicit end-of-line.
  expect(pgs::decodeRunLength(rle2x2Colour1(), 2, 2, &indices, &error),
         "single-pixel codes decode");
  expectEqual<std::size_t>(indices.size(), 4, "2x2 is four pixels");
  for (std::size_t i = 0; i < 4; ++i) {
    expectEqual<std::uint8_t>(indices[i], 1, "every pixel is colour 1");
  }

  // Short transparent run: 0x00 0x04 == four pixels of colour 0.
  const std::vector<std::uint8_t> transparentRun{0x00, 0x04, 0x00, 0x00};
  expect(pgs::decodeRunLength(transparentRun, 4, 1, &indices, &error),
         "a short zero run decodes");
  for (std::size_t i = 0; i < 4; ++i) {
    expectEqual<std::uint8_t>(indices[i], 0, "a zero run is colour 0");
  }

  // Short coloured run: 0x00 0x83 0x02 == three pixels of colour 2. The 0x80
  // bit selects "coloured"; reading it as the length bit yields a 3-pixel run
  // of colour 0 and a blank caption.
  const std::vector<std::uint8_t> colouredRun{0x00, 0x83, 0x02, 0x00, 0x00};
  expect(pgs::decodeRunLength(colouredRun, 3, 1, &indices, &error),
         "a short coloured run decodes");
  for (std::size_t i = 0; i < 3; ++i) {
    expectEqual<std::uint8_t>(indices[i], 2, "a coloured run is its colour");
  }

  // Long coloured run: 0x00 0xC1 0x04 0x03 == 0x104 (260) pixels of colour 3.
  std::vector<std::uint8_t> longRun{0x00, 0xC1, 0x04, 0x03, 0x00, 0x00};
  expect(pgs::decodeRunLength(longRun, 260, 1, &indices, &error),
         "a long coloured run decodes");
  expectEqual<std::size_t>(indices.size(), 260, "260 pixels");
  expectEqual<std::uint8_t>(indices[0], 3, "long run start");
  expectEqual<std::uint8_t>(indices[259], 3, "long run end");

  // Long transparent run: 0x00 0x41 0x04 == 260 pixels of colour 0.
  std::vector<std::uint8_t> longZero{0x00, 0x41, 0x04, 0x00, 0x00};
  expect(pgs::decodeRunLength(longZero, 260, 1, &indices, &error),
         "a long zero run decodes");
  expectEqual<std::uint8_t>(indices[259], 0, "long zero run is colour 0");

  // A line that ends early is padded, not refused: the second row stays 0.
  const std::vector<std::uint8_t> shortLine{0x01, 0x00, 0x00, 0x00, 0x00};
  expect(pgs::decodeRunLength(shortLine, 2, 2, &indices, &error),
         "a short line pads");
  expectEqual<std::uint8_t>(indices[0], 1, "the written pixel survives");
  expectEqual<std::uint8_t>(indices[1], 0, "the unwritten pixel is colour 0");
  expectEqual<std::uint8_t>(indices[2], 0, "the second row is colour 0");

  // A run that overruns its line is clipped rather than writing out of bounds.
  const std::vector<std::uint8_t> overrun{0x00, 0x88, 0x01, 0x00, 0x00};
  expect(pgs::decodeRunLength(overrun, 2, 1, &indices, &error),
         "an overrunning run is clipped");
  expectEqual<std::size_t>(indices.size(), 2, "the plane stays 2 pixels");
  expectEqual<std::uint8_t>(indices[1], 1, "the clipped run still paints");

  // Truncated escapes are refused rather than read past the buffer.
  const std::vector<std::uint8_t> danglingEscape{0x00};
  expect(!pgs::decodeRunLength(danglingEscape, 2, 1, &indices, &error),
         "a dangling escape is refused");
  const std::vector<std::uint8_t> danglingColour{0x00, 0x83};
  expect(!pgs::decodeRunLength(danglingColour, 4, 1, &indices, &error),
         "a run missing its colour byte is refused");
  const std::vector<std::uint8_t> danglingLength{0x00, 0xC1};
  expect(!pgs::decodeRunLength(danglingLength, 4, 1, &indices, &error),
         "a long run missing its length byte is refused");

  expect(!pgs::decodeRunLength(rle2x2Colour1(), 0, 2, &indices, &error),
         "a zero dimension is refused");
}

void testPgsDecoding() {
  pgs::Decoder decoder;
  expect(decoder.picture().parts.empty(), "nothing is shown before the first display set");
  expect(decoder.apply(pgsShowBlock()), "show block accepted");
  const BitmapPicture shown = decoder.picture();
  expectEqual<std::uint32_t>(shown.canvasWidth, 100, "canvas width from the PCS");
  expectEqual<std::uint32_t>(shown.canvasHeight, 50, "canvas height from the PCS");
  expectEqual<std::size_t>(shown.parts.size(), 1, "one object");
  if (!shown.parts.empty()) {
    const PlacedBitmap& part = shown.parts[0];
    expectEqual<std::int32_t>(part.x, 5, "x from the composition object");
    expectEqual<std::int32_t>(part.y, 7, "y from the composition object");
    expectEqual<std::uint32_t>(part.image.width, 2, "width from the ODS");
    expectEqual<std::uint32_t>(part.image.palette[1], 0xFFFFFFFFU, "palette entry 1 is opaque white");
  }
  expect(!decoder.apply(std::vector<std::uint8_t>{0x16, 0, 9}), "a cut display set is refused");
  expect(!decoder.picture().parts.empty(), "and changes nothing");
  // The clear display set is what ends a PGS caption.
  expect(decoder.apply(pgsClearBlock()), "clear block accepted");
  expect(decoder.picture().parts.empty(), "the clearing display set shows nothing");
}

void testPgsCroppedObject() {
  // The composition shows only the right column of a 2x2 object.
  std::vector<std::uint8_t> composition = pcsPayload(100, 50, 0, 0x80, 0, true, 0, false, 5, 7);
  composition[14] = 0x80;
  for (const std::uint16_t value : {1, 0, 1, 2}) appendU16(composition, value);
  std::vector<std::uint8_t> block;
  appendSegment(block, 0x16, composition);
  appendSegment(block, 0x14, pdsPayload(0));
  appendSegment(block, 0x15, odsPayload(0, 2, 2, {0x01, 0x02, 0x00, 0x00, 0x02, 0x01, 0x00, 0x00}));
  pgs::Decoder decoder;
  expect(decoder.apply(block), "a cropped object is accepted");
  const BitmapPicture picture = decoder.picture();
  expect(picture.parts.size() == 1 && picture.parts[0].image.width == 1 &&
             picture.parts[0].image.indices == std::vector<std::uint8_t>{2, 1},
         "only the cropped part is shown");
}

void testPgsTransparentCompositionIsDropped() {
  // A display set whose palette leaves the object invisible must not become a
  // caption: it would flash an empty overlay on and off.
  std::vector<std::uint8_t> block;
  appendSegment(block, 0x16, pcsPayload(100, 50, 0, 0x80, 0, true, 0, false, 5, 7));
  appendSegment(block, 0x17, wdsPayload(5, 7, 2, 2));
  std::vector<std::uint8_t> clearPalette{0, 0, 1, 235, 128, 128, 0};  // alpha 0
  appendSegment(block, 0x14, clearPalette);
  appendSegment(block, 0x15, odsPayload(0, 2, 2, rle2x2Colour1()));
  appendSegment(block, 0x80, {});

  pgs::Decoder decoder;
  expect(decoder.apply(block), "the block is accepted");
  expect(decoder.picture().parts.empty(), "a fully transparent composition shows nothing");
}

// A composition alone, of an object and a palette sent before.
std::vector<std::uint8_t> pgsAgain(std::uint8_t state) {
  std::vector<std::uint8_t> block;
  appendSegment(block, 0x16, pcsPayload(100, 50, 2, state, 0, true, 0, false, 5, 7));
  appendSegment(block, 0x80, {});
  return block;
}

void testPgsEpochs() {
  pgs::Decoder decoder;
  expect(decoder.apply(pgsShowBlock()) && decoder.apply(pgsClearBlock()) && decoder.apply(pgsAgain(0x00)),
         "a composition of the same epoch parses");
  expect(!decoder.picture().parts.empty(), "within an epoch an object is sent once");
  // The palette alone is how a disc fades a caption.
  std::vector<std::uint8_t> faint;
  appendSegment(faint, 0x16, pcsPayload(100, 50, 2, 0x00, 0, true, 0, false, 5, 7));
  appendSegment(faint, 0x14, {0, 0, 1, 235, 128, 128, 100});
  appendSegment(faint, 0x80, {});
  expect(decoder.apply(faint) && !decoder.picture().parts.empty() &&
             decoder.picture().parts[0].image.palette[1] >> 24 == 100,
         "a palette update shows the same object in other colours");
  // Both an epoch start and an acquisition point bring all they need, so a
  // seek may begin there; neither may reuse what was before.
  for (const std::uint8_t state : {0x80, 0x40}) {
    pgs::Decoder again;
    expect(again.apply(pgsShowBlock()) && again.apply(pgsAgain(state)), "the block parses");
    expect(again.picture().parts.empty(), "a new epoch does not resurrect the old object");
  }
}

// A composition of one object of the running epoch, and the object if `rle` is
// given, in as many segments as it takes.
std::vector<std::uint8_t> pgsObject(std::uint16_t id, const std::vector<std::uint8_t>& rle) {
  constexpr std::size_t kPart = 60'000;
  std::vector<std::uint8_t> block;
  appendSegment(block, 0x16, pcsPayload(100, 50, 0, 0x00, 0, true, id, false, 5, 7));
  for (std::size_t at = 0; at < rle.size(); at += kPart) {
    const auto begin = rle.begin() + static_cast<std::ptrdiff_t>(at);
    const std::size_t size = std::min(kPart, rle.size() - at);
    auto payload = odsPayload(id, 2, 2, {begin, begin + static_cast<std::ptrdiff_t>(size)},
                              static_cast<std::uint8_t>((at == 0 ? 0x80 : 0) | (at + size == rle.size() ? 0x40 : 0)));
    if (at == 0) {
      const std::size_t whole = rle.size() + 4;
      for (int i = 0; i < 3; ++i) payload[4 + i] = static_cast<std::uint8_t>(whole >> (16 - 8 * i));
    }
    appendSegment(block, 0x15, payload);
  }
  return block;
}

void testPgsEpochIsBounded() {
  // Objects that are never replaced were kept until the next epoch, which a
  // hostile track never begins: 335 KB of it took 290 MB. The newest are kept,
  // so that a muxer that never begins one either has all its captions.
  for (const std::size_t bytes : {std::size_t{8}, std::size_t{1'000'000}}) {
    std::vector<std::uint8_t> rle = rle2x2Colour1();
    rle.resize(bytes);
    const int count = bytes == 8 ? 1'000 : 30;
    pgs::Decoder decoder;
    expect(decoder.apply(pgsShowBlock()), "the first object");
    for (int i = 1; i <= count; ++i)
      expect(decoder.apply(pgsObject(static_cast<std::uint16_t>(i), rle)) && !decoder.picture().parts.empty(),
             "every new object of an endless epoch is shown");
    expect(decoder.apply(pgsObject(static_cast<std::uint16_t>(count - 5), {})) && !decoder.picture().parts.empty(),
           "a recent object is still there");
    expect(decoder.apply(pgsObject(1, {})) && decoder.picture().parts.empty(), "an object from long ago is forgotten");
  }

  // A set that names 255 objects of 4096x2160 would take seconds to draw.
  std::vector<std::uint8_t> composition = pcsPayload(4096, 2160, 0, 0x80, 0, true, 0, false, 0, 0);
  const std::vector<std::uint8_t> object(composition.end() - 8, composition.end());
  for (int i = 1; i < 255; ++i) composition.insert(composition.end(), object.begin(), object.end());
  composition[10] = 255;
  std::vector<std::uint8_t> rle{1};
  std::vector<std::uint8_t> block;
  appendSegment(block, 0x16, composition);
  appendSegment(block, 0x14, pdsPayload(0));
  appendSegment(block, 0x15, odsPayload(0, 4096, 2160, rle));
  pgs::Decoder decoder;
  expect(decoder.apply(block), "the hostile set parses");
  expectEqual<std::size_t>(decoder.picture().parts.size(), 2, "two full screens are drawn and no more");
}

// ---------------------------------------------------------------------------
// VobSub
// ---------------------------------------------------------------------------

using wam::test::vobsubPacket;

void testVobsubIdxParsing() {
  const std::string idx =
      "# a comment\n"
      "size: 720x480\n"
      "palette: 000000, ffffff, ff0000, 00ff00, 0000ff, ffff00, 00ffff,"
      " ff00ff, 808080, 404040, c0c0c0, 800000, 008000, 000080, 808000,"
      " 800080\n"
      "langidx: 0\n";
  vobsub::IdxMetadata metadata;
  std::string error;
  expect(vobsub::parseIdxMetadata(idx, &metadata, &error), "an .idx parses");
  expect(metadata.hasSize, "the size line is found");
  expectEqual<std::uint32_t>(metadata.width, 720, "idx width");
  expectEqual<std::uint32_t>(metadata.height, 480, "idx height");
  expect(metadata.hasPalette, "the palette line is found");
  // The .idx palette is RGB, not YCrCb: entry 2 is pure red. Treating it as
  // luma/chroma would tint every DVD caption.
  expectEqual<std::uint32_t>(metadata.palette[1], 0xFFFFFFU, "entry 1 is white");
  expectEqual<std::uint32_t>(metadata.palette[2], 0xFF0000U, "entry 2 is red");
  expectEqual<std::uint32_t>(metadata.palette[4], 0x0000FFU, "entry 4 is blue");

  // A CodecPrivate with no size still yields a usable canvas rather than a
  // zero-sized one that would divide by zero downstream.
  vobsub::IdxMetadata bare;
  expect(vobsub::parseIdxMetadata("palette: 000000, ffffff\n", &bare, &error),
         "a palette-only .idx parses");
  expect(!bare.hasSize, "no size line was present");
  expectEqual<std::uint32_t>(bare.width, 720, "a missing size falls back to 720");
  expectEqual<std::uint32_t>(bare.height, 480, "a missing size falls back to 480");

  vobsub::IdxMetadata empty;
  expect(!vobsub::parseIdxMetadata("", &empty, &error),
         "an empty CodecPrivate reports that it carried nothing");
  expectEqual<std::uint32_t>(empty.width, 720, "the fallback canvas is still set");
}

void testVobsubRunLength() {
  // Rows alternate between the two fields; decoding both into one plane in the
  // right interleave is the whole trick of the format.
  const std::vector<std::uint8_t> data{0x00, 0x01, 0x00, 0x01,
                                       0x00, 0x02, 0x00, 0x02};
  std::vector<std::uint8_t> indices;
  std::string error;
  expect(vobsub::decodeRunLength(data, 0, 4, 4, 4, &indices, &error),
         "an interleaved sub-picture decodes");
  expectEqual<std::size_t>(indices.size(), 16, "4x4 is sixteen pixels");
  for (std::uint32_t col = 0; col < 4; ++col) {
    expectEqual<std::uint8_t>(indices[col], 1, "row 0 comes from the top field");
    expectEqual<std::uint8_t>(indices[4 + col], 2,
                              "row 1 comes from the bottom field");
    expectEqual<std::uint8_t>(indices[8 + col], 1, "row 2 comes from the top field");
    expectEqual<std::uint8_t>(indices[12 + col], 2,
                              "row 3 comes from the bottom field");
  }

  // The short forms: 0x4 | colour in one nibble is a run of 1.
  // 0x7 == run 1 colour 3; 0x9 == run 2 colour 1.
  const std::vector<std::uint8_t> shortForms{0x79, 0x00};
  expect(vobsub::decodeRunLength(shortForms, 0, 0, 3, 1, &indices, &error),
         "one-nibble runs decode");
  expectEqual<std::uint8_t>(indices[0], 3, "nibble 0x7 is one pixel of colour 3");
  expectEqual<std::uint8_t>(indices[1], 1, "nibble 0x9 is two pixels of colour 1");
  expectEqual<std::uint8_t>(indices[2], 1, "the second pixel of that run");

  expect(!vobsub::decodeRunLength(data, 0, 4, 0, 4, &indices, &error),
         "a zero dimension is refused");
  // Offsets past the packet cannot paint anything and must be reported.
  expect(!vobsub::decodeRunLength(data, 99, 99, 4, 4, &indices, &error),
         "out-of-range field offsets are refused");
}

void testVobsubSubPictureDecoding() {
  vobsub::IdxMetadata metadata;
  std::string error;
  (void)vobsub::parseIdxMetadata(
      "size: 720x480\npalette: 000000, ffffff, ff0000, 00ff00\n", &metadata,
      &error);

  vobsub::SubPicture picture;
  expect(vobsub::decodeSubPicture(vobsubPacket(263, false), metadata, &picture,
                                  &error),
         "a sub-picture decodes");
  expectEqual<std::int32_t>(picture.x, 10, "display area x1");
  expectEqual<std::int32_t>(picture.y, 20, "display area y1");
  // The area is inclusive at both ends: x1=10, x2=13 is four pixels, not three.
  expectEqual<std::uint32_t>(picture.image.width, 4, "display area width");
  expectEqual<std::uint32_t>(picture.image.height, 4, "display area height");
  expect(picture.hasStop, "the stop command is seen");
  expect(!picture.forced, "this packet is not forced");
  // Colour 0 is transparent by its alpha nibble; 1 and 2 take .idx entries.
  expectEqual<std::uint32_t>(picture.image.palette[0], 0x00000000U,
                             "colour 0 is transparent");
  expectEqual<std::uint32_t>(picture.image.palette[1], 0xFFFFFFFFU,
                             "colour 1 is opaque white from idx entry 1");
  expectEqual<std::uint32_t>(picture.image.palette[2], 0xFFFF0000U,
                             "colour 2 is opaque red from idx entry 2");

  vobsub::SubPicture forcedPicture;
  expect(vobsub::decodeSubPicture(vobsubPacket(263, true), metadata,
                                  &forcedPicture, &error),
         "a forced sub-picture decodes");
  expect(forcedPicture.forced, "command 0x00 sets the forced flag");

  // A packet with no display area cannot be sized and must be refused.
  std::vector<std::uint8_t> noArea{0x00, 0x08, 0x00, 0x04, 0x00, 0x00, 0xFF, 0x00};
  expect(!vobsub::decodeSubPicture(noArea, metadata, &picture, &error),
         "a packet with no display area is refused");
  std::vector<std::uint8_t> tiny{0x00};
  expect(!vobsub::decodeSubPicture(tiny, metadata, &picture, &error),
         "a truncated packet is refused");
}

void testVobsubDurationPolicy() {
  vobsub::IdxMetadata metadata;
  std::string error;
  expect(vobsub::parseIdxMetadata("size: 720x480\npalette: 000000, ffffff, ff0000\n", &metadata, &error),
         "the idx parses");
  const auto end = [&](std::uint16_t stop, bool withStop, std::int64_t duration) {
    const BitmapPicture picture =
        vobsub::decodePicture(vobsubPacket(stop, false, withStop), metadata, 1 * kSecond, duration);
    expect(picture.parts.size() == 1 && picture.startNanoseconds == 1 * kSecond, "the caption starts at its block");
    return picture.endNanoseconds;
  };
  // BlockDuration is the container's statement and outranks the SPU's stop.
  expectEqual<std::int64_t>(end(263, true, 3 * kSecond), 4 * kSecond, "BlockDuration sets the end");
  // With no BlockDuration the SPU's own stop delay is used: 263 units of
  // 1024/90000 s is 2.992 s.
  const std::int64_t stop = end(263, true, 0);
  expect(stop > 1 * kSecond + 2'900'000'000LL && stop < 1 * kSecond + 3'100'000'000LL,
         "the SPU stop delay sets the end when the container is silent");
  // A maximal stop delay means "unknown", not twelve minutes on screen.
  expectEqual<std::int64_t>(end(0xFFFF, true, 0), 1 * kSecond + kMaximumBitmapCueDurationNanoseconds,
                            "an unknown stop delay is clamped");
  // No stop command at all: the next sub-picture ends it.
  expectEqual<std::int64_t>(end(0, false, 0), std::numeric_limits<std::int64_t>::max(), "an open end is left open");

  const BitmapPicture picture = vobsub::decodePicture(vobsubPacket(263, false), metadata, 0, 0);
  expectEqual<std::uint32_t>(picture.canvasWidth, 720, "canvas width from the idx");
  expectEqual<std::uint32_t>(picture.canvasHeight, 480, "canvas height from the idx");
  if (!picture.parts.empty()) {
    expectEqual<std::int32_t>(picture.parts[0].x, 10, "x from the display area");
    expectEqual<std::int32_t>(picture.parts[0].y, 20, "y from the display area");
  }
  expect(vobsub::decodePicture({}, metadata, 5, 0).parts.empty(), "a damaged packet shows nothing");
}

}  // namespace

int main() {
  testCodecIdentification();
  testColourConversion();
  testCropToVisible();
  testPgsSegmentFraming();
  testPgsCompositionParsing();
  testPgsPaletteAndWindowParsing();
  testPgsObjectParsing();
  testPgsRunLength();
  testPgsDecoding();
  testPgsCroppedObject();
  testPgsTransparentCompositionIsDropped();
  testPgsEpochs();
  testPgsEpochIsBounded();
  testVobsubIdxParsing();
  testVobsubRunLength();
  testVobsubSubPictureDecoding();
  testVobsubDurationPolicy();
  if (failures != 0) {
    std::cerr << failures << " bitmap subtitle test(s) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "Bitmap subtitle tests passed\n";
  return EXIT_SUCCESS;
}
