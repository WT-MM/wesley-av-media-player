#include "media/fragmented_mp4.hpp"

#include <algorithm>

namespace wam::media::fmp4 {
namespace {

[[nodiscard]] constexpr std::uint32_t tag(const char (&name)[5]) noexcept {
  return std::uint32_t(static_cast<unsigned char>(name[0])) << 24 |
         std::uint32_t(static_cast<unsigned char>(name[1])) << 16 |
         std::uint32_t(static_cast<unsigned char>(name[2])) << 8 |
         std::uint32_t(static_cast<unsigned char>(name[3]));
}
[[nodiscard]] std::uint32_t be32(const std::byte* at) noexcept {
  return std::to_integer<std::uint32_t>(at[0]) << 24 |
         std::to_integer<std::uint32_t>(at[1]) << 16 |
         std::to_integer<std::uint32_t>(at[2]) << 8 |
         std::to_integer<std::uint32_t>(at[3]);
}
[[nodiscard]] std::uint64_t be64(const std::byte* at) noexcept {
  return std::uint64_t{be32(at)} << 32 | be32(at + 4);
}

// A size and a type, and the eight bytes more of a 64-bit size.
constexpr std::size_t kBoxHeader{8};
constexpr std::size_t kLongBoxHeader{16};

struct Box {
  std::uint32_t type{};
  std::uint64_t content{}, end{};
};

// The box at `offset` within `parentEnd`. Bytes as far as `until` will follow.
[[nodiscard]] Status readBox(Window& window, std::uint64_t offset, std::uint64_t parentEnd,
                             std::uint64_t until, Box& box) noexcept {
  if (offset > parentEnd || parentEnd - offset < kBoxHeader) return Status::BadBox;
  const std::byte* at = window.at(offset, kBoxHeader, until);
  if (at == nullptr) return window.fault();
  box.type = be32(at + 4);
  std::uint64_t size = be32(at);
  std::size_t header = kBoxHeader;
  if (size == 1) {
    header = kLongBoxHeader;
    if (parentEnd - offset < header) return Status::BadBox;
    at = window.at(offset, header, until);
    if (at == nullptr) return window.fault();
    size = be64(at + 8);
  } else if (size == 0) {
    size = parentEnd - offset;
  }
  if (size < header || size > parentEnd - offset) return Status::BadBox;
  box.content = offset + header;
  box.end = offset + size;
  return Status::Ok;
}

// The first `count` content bytes of `box`.
[[nodiscard]] const std::byte* content(Window& window, const Box& box, std::size_t count,
                                       std::uint64_t until) noexcept {
  return box.end - box.content < count ? nullptr : window.at(box.content, count, until);
}

// Calls `visit(child)` for each box in `parent` until one returns a fault.
template <typename Visit>
[[nodiscard]] Status eachChild(Window& window, const Box& parent, std::uint64_t until,
                               Visit&& visit) noexcept {
  for (std::uint64_t at = parent.content; at < parent.end;) {
    Box child;
    Status status = readBox(window, at, parent.end, until, child);
    if (status == Status::Ok) status = visit(child);
    if (status != Status::Ok) return status;
    at = child.end;
  }
  return Status::Ok;
}

// What a trak holds on the way to its Track.
struct TrackBoxes {
  std::uint32_t id{}, timescale{};
  bool described{}, sized{};
};

[[nodiscard]] Status readSampleTable(Window& window, const Box& box, std::uint64_t until,
                                     TrackBoxes& track) noexcept {
  const std::byte* at = nullptr;
  switch (box.type) {
    case tag("stsd"): {
      // version and flags, the count, then the one entry's size and type
      at = content(window, box, 16, until);
      if (at == nullptr) return window.fault();
      if (be32(at + 4) != 1 || be32(at + 8) > box.end - box.content - 8) return Status::SampleDescription;
      const auto type = be32(at + 12);
      track.described = true;
      return type == tag("encv") || type == tag("enca") ? Status::Protected : Status::Ok;
    }
    case tag("stsz"):
      at = content(window, box, 12, until);
      if (at == nullptr) return window.fault();
      track.sized = true;
      return be32(at + 8) != 0 ? Status::MovieHasSamples : Status::Ok;
    case tag("stz2"):
      return Status::MovieHasSamples;
    case tag("stss"):
      return Status::SyncSampleTable;
    default:
      return Status::Ok;
  }
}

[[nodiscard]] Status readTrack(Window& window, const Box& box, std::uint64_t until,
                               TrackBoxes& track) noexcept {
  return eachChild(window, box, until, [&](const Box& child) noexcept {
    const std::byte* at = nullptr;
    switch (child.type) {
      // Both begin with two times, whose width the version gives.
      case tag("tkhd"):
      case tag("mdhd"): {
        at = content(window, child, 24, until);
        if (at == nullptr) return window.fault();
        if (at[0] > std::byte{1}) return Status::BadBox;
        (child.type == tag("tkhd") ? track.id : track.timescale) =
            be32(at + (at[0] == std::byte{1} ? 20 : 12));
        return Status::Ok;
      }
      // Three levels that hold nothing else of interest.
      case tag("mdia"):
      case tag("minf"):
        return readTrack(window, child, until, track);
      case tag("stbl"):
        return eachChild(window, child, until, [&](const Box& table) noexcept {
          return readSampleTable(window, table, until, track);
        });
      default:
        return Status::Ok;
    }
  });
}

struct TrackSound {
  bool enabled{}, sound{}, samples{};
};
[[nodiscard]] Status readTrackSound(Window& window, const Box& box, std::uint64_t until,
                                    TrackSound& track) noexcept {
  return eachChild(window, box, until, [&](const Box& child) noexcept {
    const auto type = child.type;
    if (type == tag("mdia") || type == tag("minf") || type == tag("stbl")) {
      return readTrackSound(window, child, until, track);
    }
    const bool sizes = type == tag("stsz") || type == tag("stz2");
    if (!sizes && type != tag("tkhd") && type != tag("hdlr")) return Status::Ok;
    const std::byte* const at = content(window, child, 12, until);
    if (at == nullptr) return window.fault();
    if (type == tag("tkhd")) track.enabled = (at[3] & std::byte{1}) != std::byte{0};
    // A MOV's minf has an hdlr too, which names the kind of data reference.
    if (type == tag("hdlr") && be32(at + 8) == tag("soun")) track.sound = true;
    if (sizes) track.samples = be32(at + 8) != 0;
    return Status::Ok;
  });
}

struct TrackDurations {
  std::uint32_t id{};
  bool sized{}, reordered{};
  SampleDurations durations{};
};
[[nodiscard]] Status readTrackDurations(Window& window, const Box& box, std::uint64_t until,
                                        TrackDurations& track) noexcept {
  return eachChild(window, box, until, [&](const Box& child) noexcept {
    const std::byte* at = nullptr;
    switch (child.type) {
      case tag("mdia"):
      case tag("minf"):
      case tag("stbl"):
        return readTrackDurations(window, child, until, track);
      case tag("tkhd"):
      case tag("mdhd"):
        at = content(window, child, 24, until);
        if (at == nullptr) return window.fault();
        if (at[0] > std::byte{1}) return Status::BadBox;
        (child.type == tag("tkhd") ? track.id : track.durations.timescale) =
            be32(at + (at[0] == std::byte{1} ? 20 : 12));
        return Status::Ok;
      case tag("ctts"):
        track.reordered = true;
        return Status::Ok;
      case tag("stsz"):
      case tag("stz2"):
        at = content(window, child, 12, until);
        if (at == nullptr) return window.fault();
        track.durations.samples = be32(at + 8);
        track.sized = true;
        return Status::Ok;
      case tag("stts"):
        at = content(window, child, 8, until);
        if (at == nullptr) return window.fault();
        if (track.durations.end != 0 || be32(at + 4) > (child.end - child.content - 8) / 8) return Status::BadBox;
        track.durations.runs = be32(at + 4);
        track.durations.at = child.content + 8;
        track.durations.end = child.end;
        return Status::Ok;
      default:
        return Status::Ok;
    }
  });
}

}  // namespace

const std::byte* Window::read(std::uint64_t offset, std::size_t count,
                              std::uint64_t until) noexcept {
  failed_ = false;
  const std::uint64_t size = file_.size();
  if (offset > size || count > size - offset || count > memory_.size()) return nullptr;
  const std::uint64_t ahead = until > offset ? until - offset : 0;
  length_ = static_cast<std::size_t>(std::min<std::uint64_t>(
      {std::max<std::uint64_t>(ahead, count), memory_.size(), size - offset}));
  start_ = offset;
  if (!file_.readAt(offset, memory_.first(length_))) {
    length_ = 0;
    failed_ = true;
    return nullptr;
  }
  return memory_.data();
}

const Track* Movie::find(std::uint32_t id) const noexcept {
  const auto end = tracks.begin() + static_cast<std::ptrdiff_t>(count);
  const auto found = std::find_if(tracks.begin(), end,
                                  [id](const Track& track) { return track.id == id; });
  return found == end ? nullptr : &*found;
}

Status readMovie(Window& window, ByteRange moov, Movie& movie) noexcept {
  movie = {};
  const std::uint64_t until = moov.offset + moov.size;
  Box root;
  if (const Status status = readBox(window, moov.offset, until, until, root);
      status != Status::Ok) {
    return status;
  }
  // The defaults may come before or after the tracks they are for.
  std::array<Track, kMaximumTracks> defaults{};
  std::size_t defaultCount = 0;
  const Status status = eachChild(window, root, until, [&](const Box& box) noexcept {
    switch (box.type) {
      case tag("trak"):
      {
        if (movie.count == movie.tracks.size()) return Status::TooManyTracks;
        TrackBoxes track;
        if (const Status read = readTrack(window, box, until, track); read != Status::Ok) return read;
        if (track.id == 0 || track.timescale == 0 || track.timescale > std::uint32_t{INT32_MAX} ||
            !track.described || !track.sized || movie.find(track.id) != nullptr) {
          return Status::IncompleteTrack;
        }
        movie.tracks[movie.count++] = {track.id, track.timescale, 0, 0, 0};
        return Status::Ok;
      }
      case tag("mvex"):
        return eachChild(window, box, until, [&](const Box& child) noexcept {
          if (child.type != tag("trex")) return Status::Ok;
          const std::byte* at = content(window, child, 24, until);
          if (at == nullptr) return window.fault();
          if (defaultCount == defaults.size()) return Status::TooManyTracks;
          if (be32(at + 8) != 1) return Status::SampleDescription;
          defaults[defaultCount++] = {be32(at + 4), 0, be32(at + 12), be32(at + 16), be32(at + 20)};
          return Status::Ok;
        });
      case tag("pssh"):
        return Status::Protected;
      default:
        return Status::Ok;
    }
  });
  if (status != Status::Ok) return status;
  for (std::size_t i = 0; i < movie.count; ++i) {
    Track& track = movie.tracks[i];
    const auto end = defaults.begin() + static_cast<std::ptrdiff_t>(defaultCount);
    const auto given = std::find_if(defaults.begin(), end, [&](const Track& candidate) {
      return candidate.id == track.id;
    });
    if (given == end) return Status::IncompleteTrack;
    track = {track.id, track.timescale, given->defaultDuration, given->defaultSize,
             given->defaultFlags};
  }
  return Status::Ok;
}

std::optional<bool> hasSound(Window& window, std::uint64_t fileBytes) noexcept {
  bool tracks = false, filled = false, empty = false, fragmented = false;
  const Box file{0, 0, fileBytes};
  const Status status = eachChild(window, file, 0, [&](const Box& top) noexcept {
    if (top.type != tag("moov")) return Status::Ok;
    const Status read = eachChild(window, top, top.end, [&](const Box& box) noexcept {
      fragmented = fragmented || box.type == tag("mvex");
      if (box.type != tag("trak")) return Status::Ok;
      tracks = true;
      TrackSound track;
      const Status status = readTrackSound(window, box, top.end, track);
      if (track.enabled && track.sound) (track.samples ? filled : empty) = true;
      return status;
    });
    return read == Status::Ok ? Status::End : read;  // what follows does not matter
  });
  if (filled) return true;
  if (status != Status::End || !tracks) return std::nullopt;
  // Its samples are in the fragments.
  return empty && fragmented;
}

Status SampleDurations::next(Window& window, std::uint32_t& count, std::uint32_t& duration) noexcept {
  if (runs == 0) return Status::End;
  const std::byte* const run = window.at(at, 8, end);
  if (run == nullptr) return window.fault();
  count = be32(run);
  duration = be32(run + 4);
  at += 8;
  --runs;
  return Status::Ok;
}

Status findSampleDurations(Window& window, std::uint64_t fileBytes, std::uint32_t id,
                           SampleDurations& durations) noexcept {
  durations = {};
  bool fragmented = false, found = false;
  const Status status = eachChild(window, Box{0, 0, fileBytes}, 0, [&](const Box& top) noexcept {
    if (top.type != tag("moov")) return Status::Ok;
    const Status read = eachChild(window, top, top.end, [&](const Box& box) noexcept {
      fragmented = fragmented || box.type == tag("mvex");
      if (box.type != tag("trak") || found) return Status::Ok;
      TrackDurations track;
      const Status status = readTrackDurations(window, box, top.end, track);
      if (status != Status::Ok || track.id != id) return status;
      found = true;
      durations = track.durations;
      if (track.reordered) return Status::DecodeOrder;
      return track.sized && durations.end != 0 && durations.timescale != 0 ? Status::Ok
                                                                           : Status::IncompleteTrack;
    });
    return read == Status::Ok ? Status::End : read;  // what follows does not matter
  });
  if (status != Status::End) return status == Status::Ok ? Status::IncompleteTrack : status;
  return fragmented ? Status::UnknownBox : found ? Status::Ok : Status::UnknownTrack;
}

Walk::Walk(Window& window, std::uint64_t begin, std::uint64_t end,
           std::span<const Track> lanes, const Movie* movie) noexcept
    : window_(window), movie_(movie), end_(end), laneCount_(std::min(lanes.size(), kLanes)) {
  std::copy_n(lanes.begin(), laneCount_, lanes_.begin());
  at_.box = begin;
  at_.last.fill(INT64_MIN);
}

Status Walk::next(Sample& sample, CancellationToken cancellation) noexcept {
  while (at_.left == 0) {
    if (const Status status = step(cancellation); status != Status::Ok) return status;
  }
  std::uint32_t duration = at_.duration, size = at_.size, flags = at_.firstFlags;
  std::int32_t composition = 0;
  if (at_.entryBytes != 0) {
    const std::byte* entry = window_.at(at_.entry, at_.entryBytes, at_.moofEnd + kLongBoxHeader);
    if (entry == nullptr) return window_.fault();
    const auto take = [&entry] {
      entry += 4;
      return be32(entry - 4);
    };
    if ((at_.runFlags & 0x100U) != 0) duration = take();
    if ((at_.runFlags & 0x200U) != 0) size = take();
    if ((at_.runFlags & 0x400U) != 0) flags = take();
    if ((at_.runFlags & 0x800U) != 0) composition = static_cast<std::int32_t>(take());
  }
  if (size == 0 || duration == 0) return Status::EmptySample;
  if (at_.data < at_.moofEnd || at_.data > end_ || size > end_ - at_.data) return Status::OutsideMedia;
  if (at_.time <= at_.last[at_.lane] || at_.time > INT64_MAX - std::int64_t{duration}) {
    return Status::DecodeOrder;
  }
  sample = {at_.data, at_.time, size, duration, composition, at_.lane,
            // neither "not a sync sample" nor "depends on others"
            (flags & 0x01010000U) == 0, at_.opens};
  at_.last[at_.lane] = at_.time;
  at_.time += duration;
  at_.data += size;
  at_.samplesEnd = std::max(at_.samplesEnd, at_.data);
  at_.entry += at_.entryBytes;
  at_.firstFlags = at_.flags;
  at_.opens = false;
  --at_.left;
  return Status::Ok;
}

// One box further: to the next one in the traf, in the moof or in the file.
Status Walk::step(CancellationToken cancellation) noexcept {
  const std::uint64_t until = at_.moofEnd + kLongBoxHeader;
  Box box;
  if (at_.trafChild < at_.trafEnd) {
    if (const Status status = readBox(window_, at_.trafChild, at_.trafEnd, until, box);
        status != Status::Ok) {
      return status;
    }
    at_.trafChild = box.end;
    if (box.type == tag("tfhd")) return enterFragmentHeader(box.content, box.end);
    if (!at_.headed) return Status::BadBox;
    switch (box.type) {
      case tag("tfdt"): {
        const std::byte* at = content(window_, box, 8, until);
        if (at != nullptr && at[0] > std::byte{1}) return Status::BadBox;
        const bool wide = at != nullptr && at[0] == std::byte{1};
        if (wide) at = content(window_, box, 12, until);
        if (at == nullptr) return window_.fault();
        const std::uint64_t time = wide ? be64(at + 4) : be32(at + 4);
        if (time > std::uint64_t{INT64_MAX}) return Status::DecodeOrder;
        at_.time = static_cast<std::int64_t>(time);
        at_.timed = true;
        return Status::Ok;
      }
      case tag("trun"):
        return enterRun(box.content, box.end);
      // Nothing that moves, times or protects a sample.
      case tag("sdtp"):
      case tag("sgpd"):
      case tag("sbgp"):
      case tag("subs"):
      case tag("free"):
      case tag("skip"):
        return Status::Ok;
      case tag("senc"):
      case tag("saiz"):
      case tag("saio"):
        return Status::Protected;
      default:
        return Status::UnknownBox;
    }
  }
  if (at_.child < at_.moofEnd) {
    if (const Status status = readBox(window_, at_.child, at_.moofEnd, until, box);
        status != Status::Ok) {
      return status;
    }
    at_.first = at_.trafEnd == 0;
    at_.child = box.end;
    switch (box.type) {
      case tag("traf"):
        at_.trafChild = box.content;
        at_.trafEnd = box.end;
        at_.headed = at_.timed = false;
        return Status::Ok;
      case tag("mfhd"):
      case tag("free"):
      case tag("skip"):
        return Status::Ok;
      case tag("pssh"):
        return Status::Protected;
      default:
        return Status::UnknownBox;
    }
  }
  // Fewer bytes than a box header after the last box hold no media.
  if (at_.box >= end_ || end_ - at_.box < kBoxHeader) {
    return at_.samplesEnd > at_.mediaEnd ? Status::OutsideMedia : Status::End;
  }
  if (cancellation.cancelled()) return Status::Cancelled;
  if (const Status status = readBox(window_, at_.box, end_, at_.box + headerBytes_, box);
      status != Status::Ok) {
    return status;
  }
  const std::uint64_t start = at_.box;
  at_.box = box.end;
  switch (box.type) {
    case tag("mdat"):
      at_.mediaEnd = box.end;
      return Status::Ok;
    case tag("moof"):
      break;
    // Indexes, which say nothing new, and events, clocks and padding.
    case tag("styp"):
    case tag("sidx"):
    case tag("ssix"):
    case tag("mfra"):
    case tag("emsg"):
    case tag("prft"):
    case tag("free"):
    case tag("skip"):
      return Status::Ok;
    case tag("pssh"):
      return Status::Protected;
    default:
      return Status::UnknownBox;
  }
  if (box.end - start > std::uint64_t{UINT32_MAX}) return Status::BadBox;
  if (at_.samplesEnd > at_.mediaEnd) return Status::OutsideMedia;
  at_.samplesEnd = at_.mediaEnd = 0;
  at_.moof = start;
  at_.moofEnd = box.end;
  at_.child = box.content;
  at_.trafChild = at_.trafEnd = 0;
  // An eighth more, since the next one is seldom exactly as long.
  const std::uint64_t taken = box.end - start + kLongBoxHeader;
  headerBytes_ = std::max<std::uint64_t>(4096, taken + taken / 8);
  return Status::Ok;
}

Status Walk::enterFragmentHeader(std::uint64_t at, std::uint64_t end) noexcept {
  const std::uint64_t until = at_.moofEnd + kLongBoxHeader;
  const Box box{tag("tfhd"), at, end};
  const std::byte* fields = content(window_, box, 8, until);
  if (fields == nullptr) return window_.fault();
  const std::uint32_t flags = be32(fields) & 0xFFFFFFU;
  const std::uint32_t id = be32(fields + 4);
  const std::size_t bytes = 8U + ((flags & 0x1U) != 0 ? 8U : 0U) + ((flags & 0x2U) != 0 ? 4U : 0U) +
                            ((flags & 0x8U) != 0 ? 4U : 0U) + ((flags & 0x10U) != 0 ? 4U : 0U) +
                            ((flags & 0x20U) != 0 ? 4U : 0U);
  const auto lanes = std::span(lanes_).first(laneCount_);
  const auto lane = std::find_if(lanes.begin(), lanes.end(),
                                 [id](const Track& track) { return track.id == id; });
  if (lane == lanes.end()) {
    if (movie_ != nullptr && movie_->find(id) == nullptr) return Status::UnknownTrack;
    at_.trafChild = at_.trafEnd;
    return Status::Ok;
  }
  if (at_.headed) return Status::BadBox;
  fields = content(window_, box, bytes, until);
  if (fields == nullptr) return window_.fault();
  fields += 8;
  const auto take = [&fields] {
    fields += 4;
    return be32(fields - 4);
  };
  if ((flags & 0x1U) != 0) {
    at_.base = be64(fields);
    fields += 8;
  } else if ((flags & 0x20000U) != 0 || at_.first) {
    at_.base = at_.moof;
  } else {
    // It counts from the end of the track fragment before, which was skipped.
    return Status::NoDataOffset;
  }
  if ((flags & 0x2U) != 0 && take() != 1) return Status::SampleDescription;
  at_.duration = (flags & 0x8U) != 0 ? take() : lane->defaultDuration;
  at_.size = (flags & 0x10U) != 0 ? take() : lane->defaultSize;
  at_.flags = (flags & 0x20U) != 0 ? take() : lane->defaultFlags;
  at_.lane = static_cast<std::uint8_t>(lane - lanes.begin());
  at_.headed = at_.opens = true;
  return Status::Ok;
}

Status Walk::enterRun(std::uint64_t at, std::uint64_t end) noexcept {
  if (!at_.timed) return Status::NoDecodeTime;
  const std::uint64_t until = at_.moofEnd + kLongBoxHeader;
  const Box box{tag("trun"), at, end};
  const std::byte* fields = content(window_, box, 8, until);
  if (fields == nullptr) return window_.fault();
  at_.runFlags = be32(fields) & 0xFFFFFFU;
  const std::uint32_t count = be32(fields + 4);
  if (count == 0) return Status::Ok;
  if ((at_.runFlags & 0x1U) == 0) return Status::NoDataOffset;
  const bool first = (at_.runFlags & 0x4U) != 0;
  const std::size_t header = first ? 16 : 12;
  fields = content(window_, box, header, until);
  if (fields == nullptr) return window_.fault();
  const auto offset = static_cast<std::int32_t>(be32(fields + 8));
  const std::uint64_t magnitude = static_cast<std::uint64_t>(
      offset < 0 ? -std::int64_t{offset} : std::int64_t{offset});
  if (offset < 0 ? magnitude > at_.base : at_.base > UINT64_MAX - magnitude) {
    return Status::OutsideMedia;
  }
  at_.data = offset < 0 ? at_.base - magnitude : at_.base + magnitude;
  at_.firstFlags = first ? be32(fields + 12) : at_.flags;
  at_.entryBytes = 0;
  for (const std::uint32_t field : {0x100U, 0x200U, 0x400U, 0x800U}) {
    if ((at_.runFlags & field) != 0) at_.entryBytes += 4;
  }
  at_.entry = at + header;
  if (end - at_.entry < std::uint64_t{count} * at_.entryBytes) return Status::BadBox;
  at_.left = count;
  return Status::Ok;
}

void Walk::placeAt(const FragmentStart& start) noexcept {
  at_ = {};
  at_.box = start.offset;
  at_.last.fill(INT64_MIN);
  headerBytes_ = std::uint64_t{start.bytes} + kLongBoxHeader;
}

Status Walk::seek(std::span<const FragmentStart> starts, std::int64_t time,
                  std::int64_t delay, CancellationToken cancellation) noexcept {
  if (starts.empty()) return Status::End;
  auto after = std::upper_bound(starts.begin(), starts.end(), time,
                                [](std::int64_t value, const FragmentStart& start) {
                                  return value < start.decodeTime;
                                });
  for (; after != starts.begin(); --after) {
    const FragmentStart& start = *(after - 1);
    placeAt(start);
    Position found{};
    bool any = false;
    for (;;) {
      const Position before = at_;
      Sample sample;
      const Status status = next(sample, cancellation);
      if (status == Status::End) break;
      if (status != Status::Ok) return status;
      if (at_.moof != start.offset || sample.decodeTime > time) break;
      if (sample.key && delay + sample.compositionOffset <= time - sample.decodeTime) {
        found = before;
        any = true;
      }
    }
    if (any) {
      at_ = found;
      return Status::Ok;
    }
  }
  placeAt(starts.front());
  return Status::Ok;
}

std::uint64_t Walk::contiguousAfter(std::uint64_t enough) const noexcept {
  if ((at_.runFlags & 0x200U) == 0) {
    return std::min<std::uint64_t>(enough, std::uint64_t{at_.left} * at_.size);
  }
  std::uint64_t bytes = 0, entry = at_.entry;
  for (std::uint32_t left = at_.left; left != 0 && bytes < enough; --left) {
    const std::byte* at = window_.held(entry, at_.entryBytes);
    if (at == nullptr) break;
    bytes += be32(at + ((at_.runFlags & 0x100U) != 0 ? 4 : 0));
    entry += at_.entryBytes;
  }
  return bytes;
}

}  // namespace wam::media::fmp4
