// CONTRACT.md in the plainest code there is: the whole file in memory, one
// step after the other, nothing incremental. Slow on purpose. `broken` breaks
// one rule, which the check must notice.
#pragma once

#include "film.hpp"
#include "media/byte_source.hpp"

#include <limits>
#include <optional>
#include <utility>

namespace tsr {

namespace ts = wam::media::mpegts;

inline constexpr const char* kBreaks[]{
    "a packet with transport_error_indicator counts",
    "a packet that was sent twice counts twice",
    "a repeated counter with other bytes is dropped",
    "a start code split between two packets is not seen",
    "the time of a PES goes to its second unit",
    "a zero before a PES that opens with a start code belongs to it",
    "a PES header is taken for stream bytes",
    "every slice starts a unit",
    "a key frame without parameter sets is not cold",
    "the last unit of the file is left out",
    "zeros at the end of a NAL unit are kept",
    "after lost sync the next 0x47 is believed",
    "the decode time is the presentation time",
    "a length prefix is one too big",
    "only IDR pictures of H.264 are cold",
    "a broken picture that nothing refers to is given",
    "a missing reference is not said",
};

struct Packet {
  std::uint64_t at{0};
  ts::TsPacketHeader header;
  std::span<const std::byte> payload;
};

struct RefUnit {
  std::optional<std::int64_t> pts;
  std::int64_t dts{0};
  bool key{false};
  bool cold{false};
  Bytes bytes;  // as a decoder gets them
  // Packets were lost in it or right behind it; or since the one before it began;
  // or before it in its PES, which is all that a walk sees that starts there.
  bool holed{false};
  bool afterLoss{false};
  bool lostInPes{false};
  bool referred{false};
  std::optional<unsigned> number;  // frame_num
  bool referenceMissing{false};
  std::uint64_t pes{0};    // where the PES begins that holds its first byte
  std::uint64_t ended{0};  // the packet that showed that it is complete
};

class Reference {
 public:
  explicit Reference(std::span<const std::byte> file, int broken = 0) : file_(file), broken_(broken) {
    if (!ts::detectMpegTsFraming(file.first(std::min<std::size_t>(file.size(), 65'536)), file.size(), framing)) return;
    readPackets();
  }
  Reference(std::span<const std::byte> file, ts::MpegTsFraming known) : framing(known), file_(file), broken_(0) { readPackets(); }

  ts::MpegTsFraming framing{};
  std::vector<Packet> packets;  // those that parse, of every PID

  struct Pes {
    std::uint64_t at{0};
    bool random{false};
    std::optional<std::int64_t> pts;
    std::optional<std::int64_t> dts;
    Bytes stream;                     // without the header
    std::vector<std::size_t> starts;  // where each packet's share of it begins
    std::vector<std::uint64_t> from;  // and where that packet is
    std::size_t length{0};            // as its header states it, or 0
    bool good{false};
    // How much of it came before each loss, and whether its first packet had.
    std::vector<std::pair<std::size_t, bool>> losses;
    std::size_t judged{0};            // and how much of it says whether it is good
  };

  [[nodiscard]] std::int64_t firstClock() const {
    for (const Packet& packet : packets) if (packet.header.hasPcr) return static_cast<std::int64_t>(packet.header.pcrBase);
    return 0;
  }

  // What is left of one PID, by PES packet.
  [[nodiscard]] std::vector<Pes> pesOf(std::uint16_t pid) const {
    std::vector<Pes> all;
    std::vector<Bytes> raw;
    // 33 bits say little; the first clock reference says the rest.
    ts::TimestampUnwrapper pts;
    ts::TimestampUnwrapper dts;
    pts.seedNear(firstClock());
    dts.seedNear(firstClock());
    std::optional<unsigned> counter;
    std::span<const std::byte> payload;  // the last one
    bool restarts = false;
    std::vector<std::vector<std::pair<std::size_t, std::uint64_t>>> shares;
    bool early = false;  // lost before the first PES
    const auto finish = [&] {
      if (all.empty()) return;
      Pes& pes = all.back();
      ts::PesHeader header{};
      pes.judged = std::numeric_limits<std::size_t>::max();
      for (std::size_t n = 1; n <= shares.back().size(); ++n) {
        const std::size_t sofar = n < shares.back().size() ? shares.back()[n].first : raw.back().size();
        if (ts::decodePesHeader(std::span(raw.back()).first(std::min<std::size_t>(sofar, 264)), header) == ts::PesStatus::Incomplete) continue;
        pes.judged = sofar;
        break;
      }
      if (ts::decodePesHeader(raw.back(), header) != ts::PesStatus::Ok) return;
      pes.good = true;
      if (header.packetLength != 0 && header.packetLength + 6U > header.headerBytes) pes.length = header.packetLength + 6U - header.headerBytes;
      const std::size_t skip = broken_ == 7 ? header.headerBytes - 1U : header.headerBytes;
      pes.stream.assign(raw.back().begin() + static_cast<std::ptrdiff_t>(skip), raw.back().end());
      for (const auto& [start, at] : shares.back()) {
        pes.starts.push_back(start > skip ? start - skip : 0);
        pes.from.push_back(at);
      }
      for (auto& [loss, inside] : pes.losses) loss = loss > skip ? loss - skip : 0;
      if (header.hasPts) pes.pts = pts.extend(header.pts);
      if (header.hasPts) pes.dts = dts.extend(header.hasDts && broken_ != 13 ? header.dts : header.pts);
    };
    for (const Packet& packet : packets) {
      const auto& header = packet.header;
      if (header.pid != pid || (header.transportError && broken_ != 1)) continue;
      const bool repeats = !header.discontinuity && header.hasPayload && header.continuityCounter == counter;
      if (repeats && (broken_ == 3 || (broken_ != 2 && std::ranges::equal(packet.payload, payload)))) continue;
      const bool lost = counter && !header.discontinuity && header.continuityCounter != (*counter + (header.hasPayload ? 1U : 0U)) % 16;
      restarts |= header.discontinuity;
      counter = header.continuityCounter;
      if (lost && !(header.payloadUnitStart && !packet.payload.empty())) {
        if (all.empty()) early = true;
        else all.back().losses.emplace_back(raw.back().size(), true);
      }
      if (packet.payload.empty()) continue;
      payload = packet.payload;
      if (header.payloadUnitStart) {
        finish();
        if (restarts) {  // of the clock, for the time stamps from here on
          pts.resynchronize();
          dts.resynchronize();
          restarts = false;
        }
        all.push_back({packet.at, header.randomAccess, {}, {}, {}, {}, {}, 0, false, {}, 0});
        if (lost || early) all.back().losses.emplace_back(0, false);
        early = false;
        raw.emplace_back();
        shares.emplace_back();
      } else if (all.empty()) {
        continue;
      }
      shares.back().emplace_back(raw.back().size(), packet.at);
      raw.back().insert(raw.back().end(), packet.payload.begin(), packet.payload.end());
    }
    finish();
    return all;
  }

  // Sound, and video that comes one picture to a PES.
  [[nodiscard]] std::vector<RefUnit> pesUnits(std::uint16_t pid, bool video) const {
    std::vector<RefUnit> units;
    std::int64_t dts = 0;
    const auto all = pesOf(pid);
    const Losses losses = lossesOf(all);
    for (const Pes& pes : all) {
      if (!pes.good || pes.stream.empty()) continue;
      if (pes.dts) dts = *pes.dts;
      if (&pes == &all.back() && pes.stream.size() < pes.length) continue;
      const auto scan = ts::scanMpeg2AccessUnit(std::span(pes.stream).first(std::min<std::size_t>(pes.stream.size(), 16'384)));
      RefUnit unit{pes.pts, dts, !video || scan.keyFrame || pes.random, !video || scan.decodableFromCold, pes.stream};
      unit.pes = pes.at;
      const std::uint64_t from = losses.begins[static_cast<std::size_t>(&pes - all.data())];
      losses.judge(unit, units, from, from + pes.stream.size());
      units.push_back(std::move(unit));
    }
    if (broken_ == 10 && !units.empty()) units.pop_back();
    return units;
  }

  // H.264 and HEVC: units start where the standards say, wherever a PES ends.
  [[nodiscard]] std::vector<RefUnit> pictures(std::uint16_t pid, MediaCodec codec) const {
    std::vector<RefUnit> units;
    const auto all = pesOf(pid);
    const Losses losses = lossesOf(all);
    std::int64_t dts = 0;
    for (std::size_t first = 0; first < all.size();) {
      // A run of PES packets that parse; what is between two runs is lost.
      std::size_t last = first;
      while (last < all.size() && all[last].good) ++last;
      if (last > first) run({all.begin() + static_cast<std::ptrdiff_t>(first), all.begin() + static_cast<std::ptrdiff_t>(last)}, codec, dts, units, losses, losses.begins[first]);
      first = last + 1;
    }
    if (broken_ == 10 && !units.empty()) units.pop_back();
    return units;
  }

  // What the app is given of them: after a loss, no picture without a time, and
  // no broken one that nothing refers to.
  // `units` are from where the walk starts.
  [[nodiscard]] static std::vector<RefUnit> given(std::span<const RefUnit> units, MediaCodec codec, int broken) {
    std::vector<RefUnit> all;
    bool lost = false;
    bool first = true;
    std::optional<unsigned> last;
    for (RefUnit unit : units) {
      lost |= (std::exchange(first, false) ? unit.lostInPes : unit.afterLoss) || unit.holed;
      if (lost && !unit.pts) continue;
      const bool cut = codec == MediaCodec::H264 || codec == MediaCodec::Hevc;
      if (cut && unit.holed && !unit.referred && !unit.key && broken != 16) continue;
      if (codec == MediaCodec::H264 && unit.number) {
        const unsigned number = *unit.number;
        const bool follows = !last || number == *last || number == (*last + 1) % 16 || (unit.key && number == 0);
        unit.referenceMissing = lost && !follows && broken != 17;
        if (unit.referred) last = number;
      }
      lost = unit.holed;
      all.push_back(std::move(unit));
    }
    return all;
  }

 private:
  // Losses as places in the stream that the good PES packets make, each of the
  // others being one byte long. What is lost once a header is known to be bad
  // comes after that byte.
  struct Losses {
    std::vector<std::uint64_t> begins;  // of each PES
    std::vector<std::pair<std::uint64_t, std::uint64_t>> places;  // and where the PES begins, if its first packet was there
    mutable std::uint64_t before{0};  // where the unit before began, and one more

    void judge(RefUnit& unit, const std::vector<RefUnit>& units, std::uint64_t from, std::uint64_t to) const {
      if (units.empty()) before = 0;
      const std::uint64_t home = *std::prev(std::ranges::upper_bound(begins, from));
      for (const auto& [at, within] : places) {
        unit.afterLoss |= at >= before && at <= from;
        unit.holed |= at > from && at <= to;
        unit.lostInPes |= within == home && at <= from;
      }
      before = from + 1;
    }
  };

  [[nodiscard]] static Losses lossesOf(const std::vector<Pes>& all) {
    Losses losses;
    std::uint64_t at = 0;
    for (const Pes& pes : all) {
      losses.begins.push_back(at);
      for (const auto& [loss, inside] : pes.losses) {
        losses.places.emplace_back(at + (pes.good ? loss : loss < pes.judged ? 0 : 1), inside ? at : std::numeric_limits<std::uint64_t>::max());
      }
      at += pes.good ? pes.stream.size() : 1;
    }
    return losses;
  }

  // A NAL unit behind its first byte, without the bytes that were put in so that
  // it has no start code, up to where it is none that an encoder can write.
  [[nodiscard]] static std::vector<unsigned> unescaped(std::span<const std::byte> nal) {
    std::vector<unsigned> bytes;
    unsigned zeros = 0;
    for (std::size_t i = 1; i < nal.size(); ++i) {
      const auto value = std::to_integer<unsigned>(nal[i]);
      if (zeros >= 2 && value < 3) break;
      if (zeros >= 2 && value == 3) {
        if (i + 1 == nal.size() || std::to_integer<unsigned>(nal[i + 1]) > 3) break;
        zeros = 0;
        continue;
      }
      zeros = value == 0 ? zeros + 1 : 0;
      bytes.push_back(value);
    }
    return bytes;
  }

  // Whether the first message of type 6 begins with a one, which is the number 0
  // in Exp-Golomb code: no pictures to wait for.
  [[nodiscard]] static bool recovers(std::span<const std::byte> nal) {
    const auto bytes = unescaped(nal);
    std::size_t at = 0;
    const auto number = [&] {
      unsigned sum = 0;
      while (at < bytes.size() && bytes[at] == 255) sum += bytes[at++];
      return at < bytes.size() ? sum + bytes[at++] : sum;
    };
    while (at < bytes.size()) {
      const unsigned type = number();
      if (at >= bytes.size()) return false;
      const unsigned size = number();
      if (type == 6) return size > 0 && at < bytes.size() && bytes[at] >= 128;
      at += size;
    }
    return false;
  }

  // The first bits of a slice: two or three numbers in Exp-Golomb code.
  [[nodiscard]] static std::optional<unsigned> frameNumber(std::span<const std::byte> nal) {
    std::vector<bool> bits;
    for (const unsigned value : unescaped(nal.first(std::min<std::size_t>(nal.size(), 64)))) {
      for (int bit = 7; bit >= 0; --bit) bits.push_back((value >> bit & 1U) != 0);
    }
    std::size_t at = 0;
    for (int number = 0; number < 3; ++number) {
      std::size_t leading = 0;
      while (at < bits.size() && !bits[at]) ++at, ++leading;
      if (leading > 31) return std::nullopt;
      at += 1 + leading;
    }
    if (at + 4 > bits.size()) return std::nullopt;
    return bits[at] * 8U + bits[at + 1] * 4U + bits[at + 2] * 2U + bits[at + 3] * 1U;
  }

  void readPackets() {
    for (std::uint64_t at = framing.firstSyncOffset; const auto packet = next(at);) packets.push_back(*packet);
  }

  struct Nal {
    std::size_t start;    // the start code, with its zero_byte
    std::size_t payload;
    std::size_t end;
  };

  [[nodiscard]] std::optional<Packet> next(std::uint64_t& at) const {
    const std::uint64_t size = file_.size();
    const std::uint64_t limit = std::min<std::uint64_t>(size, at + (4U << 20U));
    for (bool lost = false;; ++at) {
      if (at + 188 > size || (lost && at + 188 > limit)) return std::nullopt;
      if (file_[at] != std::byte{0x47}) {
        lost = true;
        continue;
      }
      if (lost && broken_ != 12 && at + framing.packetStride + 1 <= size && file_[at + framing.packetStride] != std::byte{0x47}) continue;
      Packet packet{at, {}, {}};
      at += framing.packetStride;
      const auto bytes = file_.subspan(packet.at, 188);
      if (ts::decodeTsPacket(bytes, packet.header) != ts::TsPacketStatus::Ok) {
        --at;
        lost = false;
        continue;
      }
      if (packet.header.hasPayload) packet.payload = bytes.subspan(packet.header.payloadOffset, packet.header.payloadSize);
      return packet;
    }
  }

  void run(std::span<const Pes> pes, MediaCodec codec, std::int64_t& dts, std::vector<RefUnit>& units, const Losses& losses, std::uint64_t base) const {
    const bool hevc = codec == MediaCodec::Hevc;
    Bytes stream;
    std::vector<std::size_t> pesAt;
    std::vector<std::size_t> edges;
    for (const Pes& one : pes) {
      pesAt.push_back(stream.size());
      for (const std::size_t start : one.starts) edges.push_back(stream.size() + start);
      stream.insert(stream.end(), one.stream.begin(), one.stream.end());
    }
    const auto byte = [&](std::size_t i) { return std::to_integer<unsigned>(stream[i]); };
    const auto startsPes = [&](std::size_t i) { return std::binary_search(pesAt.begin(), pesAt.end(), i); };
    std::vector<Nal> nals;
    for (std::size_t i = 0; i + 2 < stream.size(); ++i) {
      if (byte(i) != 0 || byte(i + 1) != 0 || byte(i + 2) != 1) continue;
      if (broken_ == 4 && std::any_of(edges.begin(), edges.end(), [&](std::size_t edge) { return edge == i + 1 || edge == i + 2; })) continue;
      const bool zero = i > 0 && byte(i - 1) == 0 && (!startsPes(i) || broken_ == 6);
      if (!nals.empty()) nals.back().end = i;
      if (i + 3 == stream.size()) break;  // the file ends before it says what it is
      nals.push_back({zero ? i - 1 : i, i + 3, stream.size()});
      i += 2;
    }
    // Where units start, and whether that is certain.
    std::vector<std::pair<std::size_t, bool>> starts;
    const bool clean = !nals.empty() && nals[0].payload <= 4 && nals[0].start == 0;
    bool picture = !clean;
    for (std::size_t n = 0; n < nals.size(); ++n) {
      const Nal& nal = nals[n];
      if (n == 0 && clean) starts.emplace_back(nal.start, true);
      const unsigned type = hevc ? byte(nal.payload) >> 1U & 0x3FU : byte(nal.payload) & 0x1FU;
      const std::size_t flags = nal.payload + (hevc ? 2 : 1);
      const bool slice = hevc ? type < 32 : type >= 1 && type <= 5;
      if (slice && flags >= stream.size()) break;
      if (hevc && nal.payload + 1 >= stream.size()) break;
      const bool delimiter = type == (hevc ? 35U : 9U);
      const bool prefix = hevc ? (type >= 32 && type <= 35) || type == 39 || (type >= 41 && type <= 44) || (type >= 48 && type <= 55)
                               : (type >= 6 && type <= 9) || (type >= 14 && type <= 18);
      bool begins = false;
      if (slice) {
        begins = picture && ((byte(flags) & 0x80U) != 0 || broken_ == 8);
        picture = true;
      } else if (prefix) {
        begins = picture || delimiter;
        picture = false;
      }
      if (begins && !(n == 0 && clean)) starts.emplace_back(nal.start, !starts.empty() || delimiter);
    }
    std::vector<bool> claimed(pes.size(), false);
    for (std::size_t n = 0; n < starts.size(); ++n) {
      const auto [from, certain] = starts[n];
      const std::size_t to = n + 1 < starts.size() ? starts[n + 1].first : stream.size();
      const auto home = static_cast<std::size_t>(std::upper_bound(pesAt.begin(), pesAt.end(), from) - pesAt.begin()) - 1;
      RefUnit unit;
      unit.pes = pes[home].at;
      const bool mine = broken_ == 5 ? claimed[home] : !claimed[home];
      if (mine) {
        unit.pts = pes[home].pts;
        if (pes[home].dts) dts = *pes[home].dts;
      }
      unit.dts = dts;
      unit.key = mine && pes[home].random;
      claimed[home] = true;
      bool sets[3]{};
      bool intra = false;
      bool recovery = false;
      for (const Nal& nal : nals) {
        if (nal.start < from || nal.start >= to) continue;
        const unsigned type = hevc ? byte(nal.payload) >> 1U & 0x3FU : byte(nal.payload) & 0x1FU;
        if (hevc ? type >= 32 && type <= 34 : type == 7 || type == 8) sets[hevc ? type - 32 : type - 7] = true;
        if (!hevc) sets[2] = true;
        intra |= hevc ? type >= 16 && type <= 23 : type == 5;
        std::size_t end = std::min(nal.end, to);
        while (end > nal.payload && byte(end - 1) == 0 && broken_ != 11) --end;
        if (end == nal.payload) continue;
        if (!hevc && type == 6) recovery |= recovers(std::span(stream).subspan(nal.payload, end - nal.payload));
        if (hevc ? type < 32 : type >= 1 && type <= 5) {
          unit.referred |= hevc ? type >= 16 || type % 2 == 1 : (byte(nal.payload) & 0x60U) != 0;
          if (!hevc && !unit.number) unit.number = frameNumber(std::span(stream).subspan(nal.payload, end - nal.payload));
        }
        const auto size = static_cast<unsigned>(end - nal.payload) + (broken_ == 14 ? 1U : 0U);
        put(unit.bytes, {size >> 24U, size >> 16U & 0xFFU, size >> 8U & 0xFFU, size & 0xFFU});
        unit.bytes.insert(unit.bytes.end(), stream.begin() + static_cast<std::ptrdiff_t>(nal.payload),
                          stream.begin() + static_cast<std::ptrdiff_t>(end));
      }
      unit.cold = (intra || (recovery && broken_ != 15)) && ((sets[0] && sets[1] && sets[2]) || broken_ != 9);
      unit.key |= unit.cold;
      if (!certain || unit.bytes.empty()) continue;
      losses.judge(unit, units, base + from, base + to);
      units.push_back(std::move(unit));
    }
  }

  std::span<const std::byte> file_;
  int broken_;
};

}  // namespace tsr
