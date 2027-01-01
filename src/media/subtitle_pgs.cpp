#include "media/subtitle_pgs.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

namespace wam::media::subtitles::pgs {
namespace {

constexpr std::size_t kSegmentHeaderBytes = 3;   // type + u16 size
// The format allows 64 objects in an epoch and two in a composition, as FFmpeg's
// decoder has it, and a disc player holds 4 MB of them decoded. So no disc comes
// near these. A stream that does is not refused: the oldest objects are
// forgotten, and a muxer that never starts an epoch keeps its captions.
constexpr std::size_t kMaximumEpochObjects = 64;
constexpr std::size_t kMaximumEpochBytes = 16U * 1024U * 1024U;
constexpr std::size_t kMaximumCompositionPixels = 2 * kMaximumBitmapPixels;

[[nodiscard]] std::uint16_t readU16(const std::uint8_t* p) noexcept {
  return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) |
                                    static_cast<std::uint16_t>(p[1]));
}

[[nodiscard]] std::uint32_t readU24(const std::uint8_t* p) noexcept {
  return (static_cast<std::uint32_t>(p[0]) << 16) |
         (static_cast<std::uint32_t>(p[1]) << 8) |
         static_cast<std::uint32_t>(p[2]);
}

void setError(std::string* error, std::string_view reason) {
  if (error != nullptr && error->empty()) {
    error->assign(reason);
  }
}

// Selects the sub-rectangle of the object that the composition shows. Rare, but
// legal, and silently ignoring it would show the wrong pixels.
void crop(BitmapImage* image, const CompositionObject& object) {
  const std::size_t x = std::min<std::uint32_t>(object.cropX, image->width);
  const std::size_t y = std::min<std::uint32_t>(object.cropY, image->height);
  const std::size_t width = std::min<std::size_t>(object.cropWidth, image->width - x);
  const std::size_t height = std::min<std::size_t>(object.cropHeight, image->height - y);
  if (width == 0 || height == 0) {
    return;
  }
  for (std::size_t row = 0; row < height; ++row) {
    std::memmove(image->indices.data() + row * width,
                 image->indices.data() + (row + y) * image->width + x, width);
  }
  image->width = static_cast<std::uint32_t>(width);
  image->height = static_cast<std::uint32_t>(height);
  image->indices.resize(width * height);
}

}  // namespace

bool isKnownSegmentType(std::uint8_t value) noexcept {
  switch (value) {
    case 0x14:
    case 0x15:
    case 0x16:
    case 0x17:
    case 0x80:
      return true;
    default:
      return false;
  }
}

bool parseSegments(std::span<const std::uint8_t> bytes,
                   std::vector<Segment>* out, std::string* error) {
  if (out == nullptr) {
    return false;
  }
  out->clear();
  std::size_t pos = 0;
  while (pos < bytes.size()) {
    if (bytes.size() - pos < kSegmentHeaderBytes) {
      setError(error, "truncated PGS segment header");
      return false;
    }
    const std::uint8_t type = bytes[pos];
    const std::uint16_t size = readU16(bytes.data() + pos + 1);
    if (!isKnownSegmentType(type)) {
      setError(error, "unknown PGS segment type");
      return false;
    }
    const std::size_t body = pos + kSegmentHeaderBytes;
    if (bytes.size() - body < size) {
      setError(error, "truncated PGS segment payload");
      return false;
    }
    Segment segment;
    segment.type = static_cast<SegmentType>(type);
    segment.payload = bytes.subspan(body, size);
    out->push_back(segment);
    pos = body + size;
  }
  return true;
}

bool parsePresentationComposition(std::span<const std::uint8_t> payload,
                                  PresentationComposition* out,
                                  std::string* error) {
  if (out == nullptr) {
    return false;
  }
  // width(2) height(2) framerate(1) compositionNumber(2) state(1)
  // paletteUpdate(1) paletteId(1) objectCount(1)
  constexpr std::size_t kFixed = 11;
  if (payload.size() < kFixed) {
    setError(error, "short PGS presentation composition");
    return false;
  }
  *out = PresentationComposition{};
  out->width = readU16(payload.data());
  out->height = readU16(payload.data() + 2);
  // payload[4] is the frame-rate field; the spec fixes it and no decoder uses
  // it, so it is deliberately not surfaced.
  out->compositionNumber = readU16(payload.data() + 5);
  const std::uint8_t state = payload[7];
  switch (state) {
    case 0x00:
      out->state = CompositionState::Normal;
      break;
    case 0x40:
      out->state = CompositionState::AcquisitionPoint;
      break;
    case 0x80:
      out->state = CompositionState::EpochStart;
      break;
    default:
      setError(error, "invalid PGS composition state");
      return false;
  }
  out->paletteId = payload[9];
  const std::uint8_t count = payload[10];

  std::size_t pos = kFixed;
  out->objects.reserve(count);
  for (std::uint8_t i = 0; i < count; ++i) {
    // objectId(2) windowId(1) flags(1) x(2) y(2) [+ crop rect(8)]
    constexpr std::size_t kObjectFixed = 8;
    if (payload.size() - pos < kObjectFixed) {
      setError(error, "short PGS composition object");
      return false;
    }
    CompositionObject object;
    object.objectId = readU16(payload.data() + pos);
    object.windowId = payload[pos + 2];
    const std::uint8_t flags = payload[pos + 3];
    object.cropped = (flags & 0x80) != 0;
    object.forced = (flags & 0x40) != 0;
    object.x = static_cast<std::int32_t>(readU16(payload.data() + pos + 4));
    object.y = static_cast<std::int32_t>(readU16(payload.data() + pos + 6));
    pos += kObjectFixed;
    if (object.cropped) {
      if (payload.size() - pos < 8) {
        setError(error, "short PGS composition object crop rect");
        return false;
      }
      object.cropX = readU16(payload.data() + pos);
      object.cropY = readU16(payload.data() + pos + 2);
      object.cropWidth = readU16(payload.data() + pos + 4);
      object.cropHeight = readU16(payload.data() + pos + 6);
      pos += 8;
    }
    out->objects.push_back(object);
  }
  return true;
}

bool parseWindowDefinition(std::span<const std::uint8_t> payload,
                           std::vector<WindowRect>* out, std::string* error) {
  if (out == nullptr) {
    return false;
  }
  out->clear();
  if (payload.empty()) {
    setError(error, "empty PGS window definition");
    return false;
  }
  const std::uint8_t count = payload[0];
  std::size_t pos = 1;
  out->reserve(count);
  for (std::uint8_t i = 0; i < count; ++i) {
    // windowId(1) x(2) y(2) width(2) height(2)
    constexpr std::size_t kWindowBytes = 9;
    if (payload.size() - pos < kWindowBytes) {
      setError(error, "short PGS window definition");
      return false;
    }
    WindowRect rect;
    rect.windowId = payload[pos];
    rect.x = readU16(payload.data() + pos + 1);
    rect.y = readU16(payload.data() + pos + 3);
    rect.width = readU16(payload.data() + pos + 5);
    rect.height = readU16(payload.data() + pos + 7);
    out->push_back(rect);
    pos += kWindowBytes;
  }
  return true;
}

bool parsePaletteDefinition(std::span<const std::uint8_t> payload,
                            PaletteDefinition* out, std::string* error) {
  if (out == nullptr) {
    return false;
  }
  if (payload.size() < 2) {
    setError(error, "short PGS palette definition");
    return false;
  }
  *out = PaletteDefinition{};
  out->paletteId = payload[0];
  out->version = payload[1];
  const std::size_t body = payload.size() - 2;
  if (body % 5 != 0) {
    setError(error, "PGS palette definition is not a whole number of entries");
    return false;
  }
  out->entries.reserve(body / 5);
  for (std::size_t pos = 2; pos + 5 <= payload.size(); pos += 5) {
    PaletteEntry entry;
    entry.index = payload[pos];
    entry.y = payload[pos + 1];
    entry.cr = payload[pos + 2];
    entry.cb = payload[pos + 3];
    entry.alpha = payload[pos + 4];
    out->entries.push_back(entry);
  }
  return true;
}

bool parseObjectDefinition(std::span<const std::uint8_t> payload,
                           ObjectDefinition* out, std::string* error) {
  if (out == nullptr) {
    return false;
  }
  // objectId(2) version(1) sequenceFlags(1)
  constexpr std::size_t kFixed = 4;
  if (payload.size() < kFixed) {
    setError(error, "short PGS object definition");
    return false;
  }
  *out = ObjectDefinition{};
  out->objectId = readU16(payload.data());
  out->version = payload[2];
  const std::uint8_t flags = payload[3];
  out->first = (flags & 0x80) != 0;
  out->last = (flags & 0x40) != 0;
  if (!out->first && !out->last && flags != 0x00) {
    setError(error, "invalid PGS object sequence flags");
    return false;
  }
  std::size_t pos = kFixed;
  if (out->first) {
    // dataLength(3) width(2) height(2); dataLength counts width+height too.
    if (payload.size() - pos < 7) {
      setError(error, "short PGS object definition header");
      return false;
    }
    out->declaredDataLength = readU24(payload.data() + pos);
    out->width = readU16(payload.data() + pos + 3);
    out->height = readU16(payload.data() + pos + 5);
    if (out->declaredDataLength < 4) {
      setError(error, "PGS object data length excludes its own dimensions");
      return false;
    }
    pos += 7;
  }
  out->data = payload.subspan(pos);
  return true;
}

bool decodeRunLength(std::span<const std::uint8_t> rle, std::uint32_t width,
                     std::uint32_t height, std::vector<std::uint8_t>* indices,
                     std::string* error) {
  if (indices == nullptr) {
    return false;
  }
  if (width == 0 || height == 0) {
    setError(error, "PGS object has a zero dimension");
    return false;
  }
  const std::size_t pixels =
      static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  if (pixels > kMaximumBitmapPixels) {
    setError(error, "PGS object exceeds the pixel bound");
    return false;
  }
  try {
    indices->assign(pixels, 0);
  } catch (...) {
    setError(error, "PGS object allocation failed");
    return false;
  }

  std::uint32_t row = 0;
  std::uint32_t col = 0;
  std::size_t pos = 0;
  while (pos < rle.size()) {
    if (row >= height) {
      // Trailing data past the declared height. Real muxes pad; stop cleanly
      // rather than refusing a caption that has already decoded fully.
      break;
    }
    const std::uint8_t first = rle[pos++];
    std::uint32_t run = 1;
    std::uint8_t colour = first;
    if (first != 0x00) {
      // Single pixel of colour `first`; run stays 1.
    } else {
      if (pos >= rle.size()) {
        setError(error, "truncated PGS run-length escape");
        return false;
      }
      const std::uint8_t second = rle[pos++];
      if (second == 0x00) {
        // End of line: pad the remainder with colour 0 and advance.
        ++row;
        col = 0;
        continue;
      }
      const bool longRun = (second & 0x40) != 0;
      const bool coloured = (second & 0x80) != 0;
      run = static_cast<std::uint32_t>(second & 0x3F);
      if (longRun) {
        if (pos >= rle.size()) {
          setError(error, "truncated PGS long run length");
          return false;
        }
        run = (run << 8) | rle[pos++];
      }
      if (coloured) {
        if (pos >= rle.size()) {
          setError(error, "truncated PGS run colour");
          return false;
        }
        colour = rle[pos++];
      } else {
        colour = 0;
      }
      if (run == 0) {
        // A zero-length run carries no pixels and is legal padding.
        continue;
      }
    }

    // Clip rather than refuse; see decodeRunLength in the header.
    const std::uint32_t remaining = width - std::min(col, width);
    const std::uint32_t writeCount = std::min(run, remaining);
    if (writeCount > 0) {
      std::uint8_t* line =
          indices->data() + static_cast<std::size_t>(row) * width + col;
      std::memset(line, colour, writeCount);
    }
    col += run;
    if (col >= width) {
      // Clamp at the right edge. The row advances only on the explicit
      // end-of-line marker, so any further pixels on this line are clipped.
      col = width;
    }
  }
  return true;
}

// ---------------------------------------------------------------------------

std::optional<PresentationComposition> compositionOf(
    std::span<const std::uint8_t> payload) {
  std::vector<Segment> segments;
  PresentationComposition composition;
  if (parseSegments(payload, &segments, nullptr)) {
    for (const Segment& segment : segments) {
      if (segment.type == SegmentType::PresentationComposition) {
        return parsePresentationComposition(segment.payload, &composition, nullptr)
                   ? std::optional(std::move(composition))
                   : std::nullopt;
      }
    }
  }
  return std::nullopt;
}

bool Decoder::apply(std::span<const std::uint8_t> payload) {
  std::vector<Segment> segments;
  if (!parseSegments(payload, &segments, nullptr)) {
    return false;
  }
  for (const Segment& segment : segments) {
    switch (segment.type) {
      case SegmentType::PresentationComposition: {
        PresentationComposition parsed;
        if (!parsePresentationComposition(segment.payload, &parsed, nullptr)) {
          return false;
        }
        if (parsed.state != CompositionState::Normal) {
          // Every retained object and palette is sent again, or is over.
          objects_.clear();
          palettes_.clear();
          objectBytes_ = 0;
        }
        composition_ = std::move(parsed);
        break;
      }
      case SegmentType::PaletteDefinition: {
        PaletteDefinition palette;
        if (!parsePaletteDefinition(segment.payload, &palette, nullptr)) {
          break;
        }
        auto it = std::find_if(palettes_.begin(), palettes_.end(),
                               [&](const auto& entry) {
                                 return entry.first == palette.paletteId;
                               });
        if (it == palettes_.end()) {
          palettes_.emplace_back(palette.paletteId, BitmapPalette{});
          it = std::prev(palettes_.end());
          // Entries never sent are fully transparent, which a zeroed palette
          // already is (alpha byte 0).
        }
        for (const PaletteEntry& entry : palette.entries) {
          it->second[entry.index] =
              ycrcbToArgb(entry.y, entry.cr, entry.cb, entry.alpha);
        }
        break;
      }
      case SegmentType::ObjectDefinition: {
        ObjectDefinition object;
        if (!parseObjectDefinition(segment.payload, &object, nullptr)) {
          break;
        }
        const auto forget = [this](auto entry) {
          objectBytes_ -= entry->second.data.size();
          objects_.erase(entry);
        };
        auto it = std::find_if(
            objects_.begin(), objects_.end(),
            [&](const auto& entry) { return entry.first == object.objectId; });
        if (object.first) {
          if (it != objects_.end()) {
            forget(it);
          }
          while (objects_.size() >= kMaximumEpochObjects ||
                 objectBytes_ >= kMaximumEpochBytes) {
            forget(objects_.begin());
          }
          it = objects_.emplace(objects_.end(), object.objectId, ObjectState{});
          it->second.width = object.width;
          it->second.height = object.height;
          it->second.declaredDataLength = object.declaredDataLength;
        } else if (it == objects_.end()) {
          break;  // a continuation without a first segment
        }
        ObjectState& state = it->second;
        const std::size_t pixels = static_cast<std::size_t>(state.width) *
                                   static_cast<std::size_t>(state.height);
        if (pixels == 0 || pixels > kMaximumBitmapPixels) {
          state.complete = false;
          break;
        }
        // Bound the accumulated run-length data by the declared length so a
        // corrupt stream cannot grow this without limit.
        const std::size_t declaredRle =
            state.declaredDataLength >= 4
                ? static_cast<std::size_t>(state.declaredDataLength) - 4
                : 0;
        const std::size_t added = std::min(
            object.data.size(), declaredRle - std::min(declaredRle, state.data.size()));
        state.data.insert(state.data.end(), object.data.begin(),
                          object.data.begin() + static_cast<std::ptrdiff_t>(added));
        objectBytes_ += added;
        state.complete = object.last;
        break;
      }
      case SegmentType::WindowDefinition:  // advisory
      case SegmentType::End:
        break;
    }
  }
  return true;
}

BitmapPicture Decoder::picture() const {
  BitmapPicture picture;
  if (!composition_) {
    return picture;
  }
  picture.canvasWidth = composition_->width;
  picture.canvasHeight = composition_->height;
  const auto palette = std::find_if(
      palettes_.begin(), palettes_.end(),
      [this](const auto& entry) { return entry.first == composition_->paletteId; });
  if (palette == palettes_.end()) {
    return picture;
  }
  // A hostile set names 255 objects of the largest size.
  std::size_t pixelsLeft = kMaximumCompositionPixels;
  for (const CompositionObject& object : composition_->objects) {
    const auto it = std::find_if(
        objects_.begin(), objects_.end(),
        [&](const auto& entry) { return entry.first == object.objectId; });
    if (it == objects_.end() || !it->second.complete) {
      continue;
    }
    const ObjectState& state = it->second;
    const std::size_t pixels = static_cast<std::size_t>(state.width) * state.height;
    if (pixels > pixelsLeft) {
      break;
    }
    pixelsLeft -= pixels;
    PlacedBitmap part;
    part.x = object.x;
    part.y = object.y;
    part.image.width = state.width;
    part.image.height = state.height;
    part.image.palette = palette->second;
    if (!decodeRunLength(state.data, state.width, state.height, &part.image.indices,
                         nullptr)) {
      continue;
    }
    if (object.cropped) {
      crop(&part.image, object);
    }
    if (cropToVisible(&part)) {
      picture.parts.push_back(std::move(part));
    }
  }
  return picture;
}

}  // namespace wam::media::subtitles::pgs
