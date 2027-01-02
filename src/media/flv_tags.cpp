#include "media/flv_tags.hpp"

#include <algorithm>

namespace wam::media::flv {
namespace {

// The size of the tag before, a tag's header, and the five bytes at most that
// say what its first sample is.
constexpr std::uint64_t kSizeBytes{4};
constexpr std::uint64_t kHeaderBytes{11};
constexpr std::uint64_t kAvcBytes{5};
constexpr std::uint64_t kAacBytes{2};
constexpr std::size_t kRead{kSizeBytes + kHeaderBytes + kAvcBytes};
// More than the pictures H.264 may hold back before it shows them.
constexpr int kReorderedPictures{17};
constexpr std::int64_t kMilliseconds{1000};

[[nodiscard]] std::uint32_t byte(const std::byte* at, std::size_t index) noexcept {
  return std::to_integer<std::uint32_t>(at[index]);
}
[[nodiscard]] std::uint32_t be24(const std::byte* at) noexcept {
  return byte(at, 0) << 16 | byte(at, 1) << 8 | byte(at, 2);
}
[[nodiscard]] std::uint32_t be32(const std::byte* at) noexcept { return byte(at, 0) << 24 | be24(at + 1); }

enum class Content : std::uint8_t { Other, Configuration, Sample };

struct Tag {
  Kind kind{};
  Content content{Content::Other};
  std::uint32_t size{};        // of its data
  std::uint32_t prefix{};      // of these, before the sample
  std::int64_t time{};
  std::int32_t compositionOffset{};
  std::uint32_t soundFormat{};
  bool key{};
};

// `at` points to `count` bytes of a tag, from its header on.
[[nodiscard]] Status readTag(const std::byte* at, std::uint64_t count, Tag& tag) noexcept {
  const std::uint32_t type = byte(at, 0);
  tag.size = be24(at + 1);
  tag.time = static_cast<std::int64_t>(byte(at, 7) << 24 | be24(at + 4));
  if ((type & 0x20U) != 0) return Status::Protected;
  if (type != 8 && type != 9) return type == 18 ? Status::Ok : Status::UnknownBox;
  if (tag.size == 0) return Status::Ok;
  const std::byte* data = at + kHeaderBytes;
  count = std::min<std::uint64_t>(count - kHeaderBytes, tag.size);
  if (count == 0) return Status::BadBox;
  const std::uint32_t flags = byte(data, 0);
  if (type == 8) {
    tag.kind = Kind::Aac;
    tag.prefix = kAacBytes;
    if (flags >> 4U != 10) return Status::SampleDescription;
    if (count < kAacBytes) return Status::BadBox;
    const std::uint32_t packet = byte(data, 1);
    if (packet > 1) return Status::UnknownBox;
    tag.key = true;
    tag.soundFormat = flags;
    if (tag.size > kAacBytes) tag.content = packet == 0 ? Content::Configuration : Content::Sample;
    return Status::Ok;
  }
  tag.kind = Kind::Avc;
  tag.prefix = kAvcBytes;
  if ((flags & 0x80U) != 0) return Status::UnknownBox;  // the enhanced form
  if (flags >> 4U == 5) return Status::Ok;              // a command to a player
  if ((flags & 15U) != 7) return Status::SampleDescription;
  if (count < kAvcBytes) return Status::BadBox;
  const std::uint32_t packet = byte(data, 1);
  const std::uint32_t offset = be24(data + 2);
  tag.compositionOffset = static_cast<std::int32_t>(offset) - ((offset & 0x800000U) != 0 ? 0x1000000 : 0);
  // libavformat takes more than a quarter of an hour for damage.
  if (tag.compositionOffset > 15 * 60 * kMilliseconds) return Status::DecodeOrder;
  tag.key = flags >> 4U == 1;
  if (tag.size == kAvcBytes) return Status::Ok;         // the end of a sequence
  if (packet > 1) return Status::UnknownBox;
  tag.content = packet == 0 ? Content::Configuration : Content::Sample;
  return Status::Ok;
}

// More than a tag out of its place.
bool startsOver(std::int64_t time, std::int64_t last) noexcept { return last - time > kMilliseconds; }

}  // namespace

Walk::Walk(Window& window, std::uint64_t begin, std::uint64_t end, std::span<const Kind> lanes,
           std::uint64_t ahead) noexcept
    : window_(window), end_(end), laneCount_(std::min(lanes.size(), kLanes)), ahead_(ahead) {
  std::copy_n(lanes.begin(), laneCount_, lanes_.begin());
  placeAt(begin);
}

void Walk::placeAt(std::uint64_t offset) noexcept {
  at_ = {};
  at_.at = offset;
  at_.last.fill(INT64_MIN);
  at_.opened.fill(INT64_MIN);
}

Status Walk::next(Sample& sample, CancellationToken cancellation) noexcept {
  for (;;) {
    if (cancellation.cancelled()) return Status::Cancelled;
    if (at_.at > end_ || end_ - at_.at < kSizeBytes) return Status::BadBox;
    // Long tags leave most of a large window unused, short ones fill it.
    const std::uint64_t ahead = ahead_ != 0 ? ahead_ : typicalTag_ > 16'384 ? 4'096 : 65'536;
    const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(kRead, end_ - at_.at));
    const std::byte* const bytes = window_.at(at_.at, count, at_.at + ahead);
    if (bytes == nullptr) return window_.fault();
    if (at_.before != 0 && be32(bytes) != at_.before) return Status::BadBox;
    if (count == kSizeBytes) return Status::End;
    if (count < kSizeBytes + kHeaderBytes) return Status::BadBox;
    Tag tag;
    if (const Status status = readTag(bytes + kSizeBytes, count - kSizeBytes, tag); status != Status::Ok) {
      return status;
    }
    const std::uint64_t data = at_.at + kSizeBytes + kHeaderBytes;
    if (end_ - data < std::uint64_t{tag.size} + kSizeBytes) return Status::OutsideMedia;
    const std::uint64_t here = at_.at;
    at_.at = data + tag.size;
    at_.before = tag.size + kHeaderBytes;
    typicalTag_ = (typicalTag_ * 7 + tag.size) / 8;
    if (tag.content == Content::Other) continue;
    const auto lanes = std::span(lanes_).first(laneCount_);
    const auto found = std::find(lanes.begin(), lanes.end(), tag.kind);
    if (found == lanes.end()) continue;
    const auto lane = static_cast<std::size_t>(found - lanes.begin());
    if (tag.content == Content::Configuration) {
      // The one before the first sample is the one the file was opened with. A
      // recorder that starts its times over begins with another.
      if (at_.last[lane] == INT64_MIN) continue;
      return startsOver(tag.time, at_.last[lane]) ? Status::TimesStartOver : Status::SampleDescription;
    }
    if (tag.time <= at_.last[lane]) {
      return startsOver(tag.time, at_.last[lane]) ? Status::TimesStartOver : Status::DecodeOrder;
    }
    // To libavformat another format is another stream, even if it is all AAC.
    if (tag.kind == Kind::Aac) {
      if (at_.soundFormat != 0 && tag.soundFormat != at_.soundFormat) return Status::SampleDescription;
      at_.soundFormat = tag.soundFormat;
    }
    at_.last[lane] = tag.time;
    const bool opens = tag.kind == Kind::Avc ? tag.key
                                             : at_.opened[lane] == INT64_MIN ||
                                                   tag.time - at_.opened[lane] >= kMilliseconds;
    if (opens) at_.opened[lane] = tag.time;
    start_ = here;
    sample = {data + tag.prefix, tag.time, tag.size - tag.prefix, 0, tag.compositionOffset,
              static_cast<std::uint8_t>(lane), tag.key, opens};
    return Status::Ok;
  }
}

Status Walk::seek(std::span<const FragmentStart> starts, std::int64_t time, std::int64_t delay,
                  CancellationToken cancellation) noexcept {
  if (starts.empty()) return Status::End;
  auto after = std::upper_bound(starts.begin(), starts.end(), time,
                                [](std::int64_t value, const FragmentStart& start) {
                                  return value < start.decodeTime;
                                });
  for (; after != starts.begin(); --after) {
    placeAt((after - 1)->offset);
    Position found{};
    bool any = false;
    for (;;) {
      const Position before = at_;
      Sample sample;
      const Status status = next(sample, cancellation);
      if (status == Status::End) break;
      if (status != Status::Ok) return status;
      if (sample.decodeTime > time) break;
      if (sample.key && delay + sample.compositionOffset <= time - sample.decodeTime) {
        found = before;
        any = true;
      }
      // A picture's start is its only key sample.
      if (lanes_[0] == Kind::Avc) break;
    }
    if (any) {
      at_ = found;
      return Status::Ok;
    }
  }
  placeAt(starts.front().offset);
  return Status::Ok;
}

std::uint64_t firstTag(Window& window) noexcept {
  const std::byte* const bytes = window.at(0, 9, 4'096);
  if (bytes == nullptr || byte(bytes, 0) != 'F' || byte(bytes, 1) != 'L' || byte(bytes, 2) != 'V') return 0;
  const std::uint64_t offset = be32(bytes + 5);
  return offset < 9 ? 0 : offset;
}

Status readEnds(Window& window, std::uint64_t begin, std::uint64_t end, std::span<const Kind> lanes,
                Ends& ends) noexcept {
  ends = {};
  const auto wants = [&](Kind kind) { return std::find(lanes.begin(), lanes.end(), kind) != lanes.end(); };
  int pictures = wants(Kind::Avc) ? kReorderedPictures : 0;
  bool sound = wants(Kind::Aac);
  while (pictures > 0 || sound) {
    if (end < begin || end - begin < kSizeBytes) return Status::BadBox;
    if (end - begin == kSizeBytes) return Status::Ok;  // the whole file was short
    const std::byte* bytes = window.at(end - kSizeBytes, kSizeBytes, end);
    if (bytes == nullptr) return window.fault();
    const std::uint64_t size = be32(bytes);
    if (size < kHeaderBytes || size > end - begin - 2 * kSizeBytes) return Status::BadBox;
    const std::uint64_t at = end - kSizeBytes - size;
    const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(kRead, size));
    bytes = window.at(at, count, at + count);
    if (bytes == nullptr) return window.fault();
    Tag tag;
    if (const Status status = readTag(bytes, count, tag); status != Status::Ok) return status;
    if (tag.size + kHeaderBytes != size) return Status::BadBox;
    if (tag.content == Content::Sample && tag.kind == Kind::Avc && pictures > 0) {
      ends.picture = std::max(ends.picture, tag.time + tag.compositionOffset);
      --pictures;
    } else if (tag.content == Content::Sample && tag.kind == Kind::Aac && sound) {
      ends.sound = tag.time;
      sound = false;
    }
    end = at;
  }
  return Status::Ok;
}

}  // namespace wam::media::flv
