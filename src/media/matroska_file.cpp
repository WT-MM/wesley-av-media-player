#include "media/matroska_file.hpp"

#include "media/matroska_walk.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <utility>

namespace wam::media::matroska {
namespace {

constexpr std::uint32_t kEbml{0x1A45DFA3};
constexpr std::uint32_t kSegment{0x18538067};
constexpr std::uint32_t kSeekHead{0x114D9B74};
constexpr std::uint32_t kInfo{0x1549A966};
constexpr std::uint32_t kDuration{0x4489};
constexpr std::uint32_t kTracks{0x1654AE6B};
constexpr std::uint32_t kCluster{0x1F43B675};
constexpr std::uint32_t kCues{0x1C53BB6B};
constexpr std::uint32_t kSimpleBlock{0xA3};
constexpr std::uint32_t kBlockGroup{0xA0};
constexpr std::uint64_t kVoid{0xEC & 0x7F};

struct Element {
  std::uint32_t id{0};
  std::uint64_t at{0}, sizeAt{0}, data{0}, size{0};
  unsigned sizeWidth{0};
  bool unknownSize{false};
  // Whether all of it is before `end`.
  [[nodiscard]] bool endsBy(std::uint64_t limit) const noexcept {
    return !unknownSize && data <= limit && size <= limit - data;
  }
  [[nodiscard]] std::uint64_t end() const noexcept { return data + size; }
};

// The file with some of its bytes replaced, and without what follows `size`.
class PatchedReader final : public SeekableByteReader {
 public:
  explicit PatchedReader(std::shared_ptr<SeekableByteReader> file) noexcept
      : file_(std::move(file)), size_(file_->size()) {}

  [[nodiscard]] std::uint64_t size() const noexcept override { return size_; }
  [[nodiscard]] bool readAt(std::uint64_t offset, std::span<std::byte> into) noexcept override {
    if (offset > size_ || into.size() > size_ - offset || !file_->readAt(offset, into)) return false;
    for (std::size_t i = 0; i < count_; ++i) {
      const Patch& patch = patches_[i];
      const auto from = std::max(offset, patch.at);
      const auto to = std::min(offset + into.size(), patch.at + patch.size);
      for (auto at = from; at < to; ++at) into[at - offset] = patch.bytes[at - patch.at];
    }
    return true;
  }

  void endAt(std::uint64_t size) noexcept { size_ = size; }
  // A size of the same width that says nothing: all ones after the marker bit.
  void forgetSize(const Element& element) noexcept {
    put(element.sizeAt, element.sizeWidth, ~std::uint64_t{0});
  }
  // An element of the same length that is there for no reason. Void has the
  // shortest ID, so that its size can have the bytes that are left.
  void forget(const Element& element) noexcept {
    const auto width = static_cast<unsigned>(std::min<std::uint64_t>(8, element.data - element.at - 1));
    put(element.at, 1, kVoid);
    put(element.at + 1, width, element.end() - element.at - 1 - width);
  }

 private:
  struct Patch {
    std::uint64_t at{0};
    std::size_t size{0};
    std::array<std::byte, 8> bytes{};
  };
  // An integer of `width` bytes with its marker bit.
  void put(std::uint64_t at, unsigned width, std::uint64_t value) noexcept {
    if (count_ == patches_.size()) return;
    Patch& patch = patches_[count_++];
    patch.at = at;
    patch.size = width;
    const std::uint64_t marker = std::uint64_t{1} << (7U * width);
    value = marker | (value & (marker - 1));
    for (unsigned i = width; i-- > 0; value >>= 8U) patch.bytes[i] = static_cast<std::byte>(value);
  }

  std::shared_ptr<SeekableByteReader> file_;
  std::uint64_t size_;
  // The sizes of a Segment and one Cluster, its length and its indexes: two for
  // each, and there are at most two SeekHeads and one Cues.
  std::array<Patch, 14> patches_{};
  std::size_t count_{0};
};

// Goes from element to element without reading what is in them.
class Elements {
 public:
  explicit Elements(SeekableByteReader& file) noexcept : window_(file) {}
  // Nothing where no element begins, or its header is not all there.
  [[nodiscard]] std::optional<Element> at(std::uint64_t offset) noexcept {
    std::array<std::byte, 24> bytes{};
    const std::uint64_t size = window_.fileSize();
    const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(12, size - std::min(offset, size)));
    if (count == 0) return std::nullopt;
    std::span<const std::byte> seen;
    if (window_.view(offset, count, seen)) {
      failed_ = true;
      return std::nullopt;
    }
    std::ranges::copy(seen, bytes.begin());
    const auto word = [&](std::size_t from) {
      std::uint64_t value = 0;
      for (std::size_t i = 0; i < 8; ++i) value = value << 8U | std::to_integer<std::uint64_t>(bytes[from + i]);
      return value;
    };
    sawZero_ = bytes[0] == std::byte{0};
    const unsigned idWidth = Vint::widthOf(word(0));
    if (idWidth > 4 || !Vint::of(word(0), idWidth).isElementId()) return std::nullopt;
    const unsigned sizeWidth = Vint::widthOf(word(idWidth));
    if (sizeWidth > 8 || idWidth + sizeWidth > count) return std::nullopt;
    const Vint length = Vint::of(word(idWidth), sizeWidth);
    return Element{static_cast<std::uint32_t>(word(0) >> (64U - 8U * idWidth)), offset, offset + idWidth,
                   offset + idWidth + sizeWidth, length.value, sizeWidth, length.value == length.ones};
  }
  [[nodiscard]] bool failed() const noexcept { return failed_; }
  // Whether the last place asked about holds a zero, with which no element begins.
  [[nodiscard]] bool sawZero() const noexcept { return sawZero_; }

 private:
  ReadWindow window_;
  bool failed_{false};
  bool sawZero_{false};
};

}  // namespace

WholePart wholePart(std::shared_ptr<SeekableByteReader> file, CancellationToken cancellation,
                    Extent extent) {
  const WholePart asItIs{file, false};
  if (file == nullptr) return asItIs;
  const std::uint64_t fileEnd = file->size();
  Elements elements(*file);
  const auto header = elements.at(0);
  if (!header || header->id != kEbml || !header->endsBy(fileEnd)) return asItIs;
  const auto segment = elements.at(header->data + header->size);
  if (!segment || segment->id != kSegment || segment->endsBy(fileEnd)) return asItIs;

  auto whole = std::make_shared<PatchedReader>(file);
  if (!segment->unknownSize) whole->forgetSize(*segment);
  // Where the children of a Cluster stop being whole, or stop being its own.
  struct Children {
    std::uint64_t end;
    bool blocks{false}, sibling{false};
  };
  // Zeros that never were written may follow: the element before them may end in
  // some, and is not trusted.
  const auto children = [&](const Element& cluster, std::uint64_t limit, bool thenZeros = false) {
    Children seen{cluster.data}, before = seen;
    while (seen.end < limit && !cancellation.cancelled()) {
      const auto child = elements.at(seen.end);
      if (!child && elements.sawZero()) return before;
      if (!child) break;
      before = seen;
      seen.sibling = isOutsideCluster(child->id);
      if (seen.sibling || !child->endsBy(limit)) break;
      seen.blocks = seen.blocks || child->id == kSimpleBlock || child->id == kBlockGroup;
      seen.end = child->end();
    }
    return thenZeros && seen.end == limit ? before : seen;
  };
  std::uint64_t at = segment->data;
  std::optional<Element> last;  // that says it is whole
  bool clusters = false, tracks = false;
  while (at < fileEnd && !cancellation.cancelled()) {
    const auto element = elements.at(at);
    if (!element) break;
    if (element->id == kCluster && extent == Extent::Head && tracks) {
      whole->endAt(at);
      return {std::move(whole), true};
    }
    if (element->id == kCluster && !element->endsBy(fileEnd)) {
      const Children seen = children(*element, fileEnd);
      if (!element->unknownSize) whole->forgetSize(*element);
      last.reset();
      // Without a Block it need not even have a time.
      if (seen.blocks) at = seen.end;
      clusters = clusters || seen.blocks;
      if (!seen.sibling || !seen.blocks) break;
      continue;
    }
    if (!element->endsBy(fileEnd)) break;
    last = element;
    tracks = tracks || element->id == kTracks;
    if (element->id == kCluster) {
      clusters = true;
    } else if (element->id == kSeekHead || element->id == kCues) {
      whole->forget(*element);  // it may name what is not there
    } else if (element->id == kInfo) {
      for (auto field = elements.at(element->data); field && field->endsBy(element->end());
           field = elements.at(field->end())) {
        if (field->id == kDuration) whole->forget(*field);
        if (field->end() == element->end()) break;
      }
    }
    at = element->end();
  }
  // After a power cut the file can be as long as it was to be, with nothing in it.
  if (last) {
    const bool thenZeros = at < fileEnd && elements.sawZero();
    if (last->id != kCluster) {
      if (thenZeros) at = last->at;
    } else if (const Children seen = children(*last, last->end(), thenZeros); seen.end != last->end()) {
      whole->forgetSize(*last);
      at = seen.blocks ? seen.end : last->at;
    }
  }
  // With nothing to play it is refused for what it is.
  if (!clusters || elements.failed() || cancellation.cancelled()) return asItIs;
  whole->endAt(std::min(at, fileEnd));
  return {std::move(whole), true};
}

OpenedFile openFile(const std::filesystem::path& path, CancellationToken cancellation,
                    Extent extent) noexcept {
  try {
    auto file = StableFileReader::open(path);
    if (file == nullptr) return {};
    WholePart part = wholePart(file, cancellation, extent);
    if (part.unfinished) file->mayGrow();
    return {std::move(file), std::move(part.reader)};
  } catch (...) {
    return {};
  }
}

}  // namespace wam::media::matroska
