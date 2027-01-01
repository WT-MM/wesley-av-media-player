#include "media/mpegts_units.hpp"

#include "media/native_media_source.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

namespace wam::media::mpegts {
namespace {

constexpr std::size_t kMaximumUnitBytes{MediaSourceLimits::kHardMaximumVideoSampleBytes};
constexpr std::size_t kMaximumPes{65'536};
constexpr std::size_t kStartCode{3};

// What a NAL unit means for where pictures begin (H.264 7.4.1.2.3, HEVC
// 7.4.2.4.4).
struct NalKind {
  enum class Role : std::uint8_t {
    Other,
    Slice,       // starts a unit if it is the first of its picture
    Prefix,      // starts a unit if it comes after a slice
    Delimiter,   // always does
  };
  Role role{Role::Other};
  bool intra{false};
  std::uint8_t parameterSet{0};  // one bit for each kind
  std::uint8_t headerBytes{1};   // up to and with the first slice flag

  [[nodiscard]] static NalKind of(std::uint8_t first, bool hevc) noexcept {
    const auto type = static_cast<std::uint8_t>(hevc ? first >> 1U & 0x3FU : first & 0x1FU);
    NalKind kind;
    if (hevc) {
      kind.headerBytes = type < 32 ? 3 : 2;
      kind.intra = type >= 16 && type <= 23;
      if (type >= 32 && type <= 34) kind.parameterSet = static_cast<std::uint8_t>(1U << (type - 32U));
      if (type < 32) {
        kind.role = Role::Slice;
      } else if (type == 35) {
        kind.role = Role::Delimiter;
      } else if (type <= 34 || type == 39 || (type >= 41 && type <= 44) || (type >= 48 && type <= 55)) {
        kind.role = Role::Prefix;
      }
      return kind;
    }
    kind.headerBytes = type >= 1 && type <= 5 ? 2 : 1;
    kind.intra = type == 5;
    if (type == 7 || type == 8) kind.parameterSet = static_cast<std::uint8_t>(1U << (type - 7U));
    if (type >= 1 && type <= 5) {
      kind.role = Role::Slice;
    } else if (type == 9) {
      kind.role = Role::Delimiter;
    } else if ((type >= 6 && type <= 8) || (type >= 14 && type <= 18)) {
      kind.role = Role::Prefix;
    }
    return kind;
  }
};

}  // namespace

// From byte to byte, for a 0x47 that another one follows a packet later.
WalkStatus PacketWalker::resynchronize(std::uint64_t& offset,
                                       std::span<const std::byte>& packet) noexcept {
  constexpr std::uint64_t kMaximumLoss{4U << 20U};
  const std::uint64_t size = window_.fileSize();
  const std::uint64_t limit = offset + std::min(kMaximumLoss, size - offset);
  for (std::uint64_t at = offset; at + kTsPacketBytes <= limit; ++at) {
    std::span<const std::byte> bytes;
    if (const auto stop = window_.view(at, 1, bytes)) return stop;
    if (bytes[0] != kSyncByte) continue;
    if (at + framing_.packetStride < size) {
      if (const auto stop = window_.view(at + framing_.packetStride, 1, bytes)) return stop;
      if (bytes[0] != kSyncByte) continue;
    }
    if (const auto stop = window_.view(at, kTsPacketBytes, packet)) return stop;
    ++resynchronizations_;
    offset = at + framing_.packetStride;
    return WalkOk;
  }
  return WalkEnd;
}

void UnitReader::start(std::uint64_t offset, std::optional<std::uint32_t> skip,
                       std::int64_t expected, std::uint64_t end) noexcept {
  at_ = offset;
  end_ = end;
  ended_ = over_ = clockRestarts_ = false;
  counter_.reset();
  payload_ = {};
  carrying_ = Carrying::Nothing;
  pts_ = dts_ = TimestampUnwrapper{};
  pts_.seedNear(expected);
  dts_.seedNear(expected);
  given_ = 0;
  unitDts_ = 0;
  losses_.clear();
  skip_ = skip;
  forgetRun();
  begin_ = 0;
}

WalkStatus UnitReader::next(Unit& unit, CancellationToken cancellation) {
  window_.watch(cancellation);
  if (cancellation.cancelled()) return WalkCancelled;
  while (true) {
    if (given_ > 0) {
      drop(std::exchange(given_, 0));
      if (held_ > 0) begin(true);
    }
    if (const auto end = findEnd()) {
      if (give(*end, unit)) return WalkOk;
    } else if (over_) {
      forgetRun();
      if (ended_) return WalkEnd;
    } else if (ended_) {
      return WalkEnd;
    } else if (const auto stop = feed()) {
      return stop;
    }
  }
}

// ---- packets ----------------------------------------------------------------

// Takes the next packet that carries something of this stream.
WalkStatus UnitReader::feed() {
  if (held_ > kMaximumUnitBytes || pes_.size() > kMaximumPes) return WalkLimit;
  for (std::uint64_t after = at_;; at_ = after) {
    std::span<const std::byte> packet;
    if (const auto stop = at_ < end_ ? walker_.next(after, packet) : WalkEnd) {
      if (stop != WalkEnd) return stop;
      ended_ = over_ = true;
      return WalkOk;
    }
    // Most packets belong to others.
    const auto pid = (std::to_integer<unsigned>(packet[1]) & 0x1FU) << 8U |
                     std::to_integer<unsigned>(packet[2]);
    if (pid != pid_) continue;
    TsPacketHeader header{};
    if (decodeTsPacket(packet, header) != TsPacketStatus::Ok || header.transportError) continue;
    auto payload = packet.subspan(header.payloadOffset, header.payloadSize);
    bool repeated = false;
    if (const auto stop = repeats(header, payload, repeated)) return stop;
    if (repeated) continue;
    if (header.payloadUnitStart && !payload.empty() && carrying_ == Carrying::Header) {
      // The header before this one never ended. This packet is taken next time.
      carrying_ = Carrying::Nothing;
      over_ = true;
      return WalkOk;
    }

    if (counter_ && !header.discontinuity &&
        header.continuityCounter != ((*counter_ + (header.hasPayload ? 1U : 0U)) & 0xFU)) {
      ++gaps_;
      losses_.push_back(begin_ + held_);
    }
    counter_ = header.continuityCounter;
    clockRestarts_ |= header.discontinuity;
    if (payload.empty()) continue;
    payload_ = {walker_.startOf(after) + header.payloadOffset, payload.size()};
    if (header.payloadUnitStart) {
      if (std::exchange(clockRestarts_, false)) {
        pts_.resynchronize();
        dts_.resynchronize();
      }
      carrying_ = Carrying::Header;
      headerHeld_ = 0;
      opening_ = {};
      opening_.offset = walker_.startOf(after);
      opening_.randomAccess = header.randomAccess;
    }
    if (carrying_ == Carrying::Header && !openPes(payload)) {
      // What it carries cannot be found. What is held was complete before it.
      carrying_ = Carrying::Nothing;
      at_ = after;
      over_ = true;
      return WalkOk;
    }
    if (carrying_ != Carrying::Stream || payload.empty()) continue;
    append(payload);
    at_ = after;
    return WalkOk;
  }
}

// Whether this is the packet before it once more (13818-1 2.4.3.3). A counter
// that repeats with other bytes is new data: recordings that were joined start
// their counters anywhere.
WalkStatus UnitReader::repeats(const TsPacketHeader& header,
                               std::span<const std::byte> payload, bool& repeated) noexcept {
  repeated = false;
  if (header.discontinuity || !header.hasPayload || counter_ != header.continuityCounter ||
      payload.size() != payload_.size) {
    return WalkOk;
  }
  std::array<std::byte, kTsPacketBytes> before;
  const auto bytes = std::span(before).first(payload.size());
  // That packet may be gone from the window, and then this is a read.
  if (window_.cancelled()) return WalkCancelled;
  if (!window_.copy(payload_.offset, bytes)) return WalkReadFailed;
  repeated = std::ranges::equal(bytes, payload);
  return WalkOk;
}

// ---- PES packets --------------------------------------------------------------

// Takes the header off the front of `payload`, or as much of it as is there.
// False if it is none.
bool UnitReader::openPes(std::span<const std::byte>& payload) {
  const std::size_t taken = std::min(payload.size(), header_.size() - headerHeld_);
  std::memcpy(header_.data() + headerHeld_, payload.data(), taken);
  PesHeader header{};
  const PesStatus status = decodePesHeader(std::span(header_).first(headerHeld_ + taken), header);
  if (status == PesStatus::Incomplete) {
    headerHeld_ += taken;
    payload = {};
    return true;
  }
  if (status != PesStatus::Ok) return false;
  payload = payload.subspan(header.headerBytes - headerHeld_);
  carrying_ = Carrying::Stream;
  opening_.begin = begin_ + held_;
  const unsigned whole = header.packetLength + unsigned{kMinimumPesHeaderBytes};
  if (header.packetLength > 0 && whole > header.headerBytes) {
    opening_.length = whole - header.headerBytes;
  }
  if (header.hasPts) {
    opening_.pts = pts_.extend(header.pts);
    opening_.dts = dts_.extend(header.hasDts ? header.dts : header.pts);
  }
  // One that carries nothing has no unit to give its time to.
  if (!pes_.empty() && pes_.back().begin == opening_.begin) pes_.pop_back();
  pes_.push_back(opening_);
  return true;
}

// ---- the stream -----------------------------------------------------------------

void UnitReader::append(std::span<const std::byte> bytes) {
  if (skip_) {
    const std::size_t skipped = std::min<std::size_t>(*skip_, bytes.size());
    begin_ += skipped;
    bytes = bytes.subspan(skipped);
    *skip_ -= static_cast<std::uint32_t>(skipped);
    if (*skip_ == 0) {
      skip_.reset();
      begin(true);
    }
  }
  if (held_ + bytes.size() > buffer_.size()) {
    buffer_.resize(std::max<std::size_t>({64U << 10U, 2 * buffer_.size(), held_ + bytes.size()}));
  }
  if (!bytes.empty()) std::memcpy(buffer_.data() + held_, bytes.data(), bytes.size());
  held_ += bytes.size();
}

void UnitReader::drop(std::size_t count) noexcept {
  if (count == 0) return;
  held_ -= count;
  begin_ += count;
  searched_ -= std::min(searched_, count);
  untouched_ = false;
  std::memmove(buffer_.data(), buffer_.data() + count, held_);
  const auto after = std::ranges::upper_bound(pes_, begin_, {}, &Pes::begin);
  if (after - pes_.begin() > 1) pes_.erase(pes_.begin(), after - 1);
}

// A unit begins with the first byte that is held.
void UnitReader::begin(bool certain) {
  open_ = true;
  doubtful_ = !certain;
  picture_ = intra_ = randomAccess_ = false;
  parameterSets_ = 0;
  unitPts_.reset();
  nals_.clear();
  const auto after = std::ranges::upper_bound(pes_, begin_, {}, &Pes::begin);
  if (after == pes_.begin()) return;
  Pes& home = *(after - 1);
  pesOffset_ = home.offset;
  pesSkip_ = static_cast<std::uint32_t>(
      std::min<std::uint64_t>(begin_ - home.begin, std::numeric_limits<std::uint32_t>::max()));
  pesLength_ = home.length;
  if (std::exchange(home.claimed, true)) return;
  unitPts_ = home.pts;
  if (home.dts) unitDts_ = *home.dts;
  randomAccess_ = home.randomAccess;
}

// What follows has nothing to do with what was held.
void UnitReader::forgetRun() noexcept {
  begin_ += held_;
  held_ = searched_ = 0;
  over_ = open_ = false;
  untouched_ = picture_ = true;
  pes_.clear();
}

// ---- units ------------------------------------------------------------------------

// Where the unit at the front ends, as soon as that can be known.
std::optional<std::size_t> UnitReader::findEnd() {
  if (cutsPictures()) {
    if (const auto next = findNextPicture()) return next;
  } else {
    if (!open_ && held_ > 0) begin(true);
    const auto next = std::ranges::upper_bound(pes_, begin_, {}, &Pes::begin);
    if (open_ && next != pes_.end()) return next->begin - begin_;
  }
  return over_ && open_ && held_ > 0 ? std::optional(held_) : std::nullopt;
}

// Looks at each NAL unit once, and stops at the one that starts a unit. If that
// is the first of all, it goes on to the second.
std::optional<std::size_t> UnitReader::findNextPicture() {
  const bool hevc = codec_ == MediaCodec::Hevc;
  while (true) {
    const std::size_t code = findStartCode(held(), searched_);
    if (code == held_) {
      searched_ = std::max(searched_, held_ - std::min<std::size_t>(held_, kStartCode - 1));
      break;
    }
    const std::size_t nal = code + kStartCode;
    NalKind kind;
    bool starts = false;
    if (nal < held_) kind = NalKind::of(std::to_integer<std::uint8_t>(buffer_[nal]), hevc);
    if (nal + kind.headerBytes > held_) {
      if (!over_) {  // the rest of its header comes with the next packet
        searched_ = code;
        return std::nullopt;
      }
      kind.role = NalKind::Role::Other;
    }
    switch (kind.role) {
      case NalKind::Role::Other:
        break;
      case NalKind::Role::Slice:
        starts = picture_ && (buffer_[nal + kind.headerBytes - 1] & std::byte{0x80}) != std::byte{0};
        break;
      case NalKind::Role::Prefix:
        starts = picture_;
        break;
      case NalKind::Role::Delimiter:
        starts = true;
        break;
    }
    // A zero before the start code belongs to it, but a unit that begins with
    // a PES begins exactly there.
    const bool zero = code > 0 && buffer_[code - 1] == std::byte{0} &&
                      !std::ranges::binary_search(pes_, begin_ + code, {}, &Pes::begin);
    const std::size_t first = zero ? code - 1 : code;
    if (open_ ? starts && first > 0 : starts || (untouched_ && first == 0)) {
      searched_ = code;
      if (open_) return first;
      // All before it is the rest of a unit that nobody saw begin.
      const bool certain = (untouched_ && first == 0) || kind.role == NalKind::Role::Delimiter;
      drop(first);
      begin(certain);
      continue;
    }
    untouched_ = false;
    if (kind.role != NalKind::Role::Other) picture_ = kind.role == NalKind::Role::Slice;
    endNal(code);
    searched_ = nal;
    if (!open_ || nal == held_) continue;
    nals_.push_back({static_cast<std::uint32_t>(nal), 0});
    intra_ |= kind.intra;
    parameterSets_ |= kind.parameterSet;
  }
  // Without a unit, only what may belong to the next start code is of use.
  if (!open_ && held_ > kStartCode) drop(held_ - kStartCode);
  return std::nullopt;
}

// A NAL unit does not end in a zero; those belong to what follows (H.264 7.4.1,
// HEVC 7.4.2). One of nothing but zeros is none.
void UnitReader::endNal(std::size_t end) noexcept {
  if (!open_ || nals_.empty() || nals_.back().size != 0) return;
  NalRange& nal = nals_.back();
  while (end > nal.offset && buffer_[end - 1] == std::byte{0}) --end;
  nal.size = static_cast<std::uint32_t>(end) - nal.offset;
  if (nal.size == 0) nals_.pop_back();
}

bool UnitReader::recovers() const noexcept {
  constexpr unsigned kSei{6};
  return codec_ == MediaCodec::H264 && std::ranges::any_of(nals_, [this](const NalRange& nal) {
           return (std::to_integer<unsigned>(buffer_[nal.offset]) & 0x1FU) == kSei &&
                  isRecoveryPoint(held().subspan(nal.offset, nal.size));
         });
}

// Hands out the first `end` bytes. False if they are not a unit to hand out.
bool UnitReader::give(std::size_t end, Unit& unit) {
  given_ = end;
  endNal(end);
  open_ = false;
  if (doubtful_ || (cutsPictures() && nals_.empty())) return false;
  const auto bytes = held().first(end);
  unit = {unitPts_, unitDts_, pesOffset_, pesSkip_, randomAccess_, false, false, false, bytes, {}};
  for (const std::uint64_t at : losses_) {
    unit.afterLoss |= at <= begin_;
    unit.holed |= at > begin_ && at <= begin_ + end;
  }
  // One inside it, or right at its end, matters to the next one as well.
  std::erase_if(losses_, [this](std::uint64_t at) { return at <= begin_; });
  if (cutsPictures()) {
    const unsigned needed = codec_ == MediaCodec::Hevc ? 0b111U : 0b11U;
    const bool sets = parameterSets_ == needed;
    intra_ = intra_ || (sets && recovers());
    unit.keyFrame |= intra_;
    unit.cold = intra_ && sets;
    unit.nals = nals_;
    return true;
  }
  // The file ends in the middle of it. If another PES has begun since, this one
  // only has a hole.
  const bool last = ended_ && carrying_ == Carrying::Stream && pes_.back().begin <= begin_;
  if (last && end < pesLength_) return false;
  if (codec_ == MediaCodec::Mpeg2Video) {
    // Everything that says what it is comes first.
    constexpr std::size_t kProbe{16U << 10U};
    const AccessUnitScan scan = scanMpeg2AccessUnit(bytes.first(std::min(kProbe, end)));
    unit.keyFrame |= scan.keyFrame;
    unit.cold = scan.decodableFromCold;
  } else {
    unit.keyFrame = unit.cold = true;
  }
  return true;
}

}  // namespace wam::media::mpegts
