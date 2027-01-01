// CONTRACT.md in the plainest code there is: the whole file in memory, one
// step after the other, nothing incremental. Slow on purpose. `broken` breaks
// one rule, which the check must notice.
#pragma once

#include "film.hpp"
#include "media/byte_source.hpp"

#include <optional>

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
    "an intra picture without parameter sets is cold",
    "the last unit of the file is left out",
    "zeros at the end of a NAL unit are kept",
    "after lost sync the next 0x47 is believed",
    "the decode time is the presentation time",
    "a length prefix is one too big",
    "only IDR pictures of H.264 are cold",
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
    const auto finish = [&] {
      if (all.empty()) return;
      Pes& pes = all.back();
      ts::PesHeader header{};
      if (ts::decodePesHeader(raw.back(), header) != ts::PesStatus::Ok) return;
      pes.good = true;
      if (header.packetLength != 0 && header.packetLength + 6U > header.headerBytes) pes.length = header.packetLength + 6U - header.headerBytes;
      const std::size_t skip = broken_ == 7 ? header.headerBytes - 1U : header.headerBytes;
      pes.stream.assign(raw.back().begin() + static_cast<std::ptrdiff_t>(skip), raw.back().end());
      for (const auto& [start, at] : shares.back()) {
        pes.starts.push_back(start > skip ? start - skip : 0);
        pes.from.push_back(at);
      }
      if (header.hasPts) pes.pts = pts.extend(header.pts);
      if (header.hasPts) pes.dts = dts.extend(header.hasDts && broken_ != 13 ? header.dts : header.pts);
    };
    for (const Packet& packet : packets) {
      const auto& header = packet.header;
      if (header.pid != pid || (header.transportError && broken_ != 1)) continue;
      const bool repeats = !header.discontinuity && header.hasPayload && header.continuityCounter == counter;
      if (repeats && (broken_ == 3 || (broken_ != 2 && std::ranges::equal(packet.payload, payload)))) continue;
      restarts |= header.discontinuity;
      counter = header.continuityCounter;
      if (packet.payload.empty()) continue;
      payload = packet.payload;
      if (header.payloadUnitStart) {
        finish();
        if (restarts) {  // of the clock, for the time stamps from here on
          pts.resynchronize();
          dts.resynchronize();
          restarts = false;
        }
        all.push_back({packet.at, header.randomAccess, {}, {}, {}, {}, {}, 0, false});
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
    for (const Pes& pes : all) {
      if (!pes.good || pes.stream.empty()) continue;
      if (pes.dts) dts = *pes.dts;
      if (&pes == &all.back() && pes.stream.size() < pes.length) continue;
      const auto scan = ts::scanMpeg2AccessUnit(std::span(pes.stream).first(std::min<std::size_t>(pes.stream.size(), 16'384)));
      units.push_back({pes.pts, dts, !video || scan.keyFrame || pes.random, !video || scan.decodableFromCold, pes.stream, pes.at, 0});
    }
    if (broken_ == 10 && !units.empty()) units.pop_back();
    return units;
  }

  // H.264 and HEVC: units start where the standards say, wherever a PES ends.
  [[nodiscard]] std::vector<RefUnit> pictures(std::uint16_t pid, MediaCodec codec) const {
    std::vector<RefUnit> units;
    const auto all = pesOf(pid);
    std::int64_t dts = 0;
    for (std::size_t first = 0; first < all.size();) {
      // A run of PES packets that parse; what is between two runs is lost.
      std::size_t last = first;
      while (last < all.size() && all[last].good) ++last;
      if (last > first) run({all.begin() + static_cast<std::ptrdiff_t>(first), all.begin() + static_cast<std::ptrdiff_t>(last)}, codec, dts, units);
      first = last + 1;
    }
    if (broken_ == 10 && !units.empty()) units.pop_back();
    return units;
  }

 private:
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

  void run(std::span<const Pes> pes, MediaCodec codec, std::int64_t& dts, std::vector<RefUnit>& units) const {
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
        // A message of type 6 whose first bit is a one. No message here has an
        // escaped byte, and none is longer than 254 bytes.
        if (!hevc && type == 6) {
          for (std::size_t at = nal.payload + 1; at + 2 < std::min(nal.end, to); at += 2 + byte(at + 1)) {
            if (byte(at) == 6) recovery = byte(at + 2) >= 0x80;
          }
        }
        std::size_t end = std::min(nal.end, to);
        while (end > nal.payload && byte(end - 1) == 0 && broken_ != 11) --end;
        if (end == nal.payload) continue;
        const auto size = static_cast<unsigned>(end - nal.payload) + (broken_ == 14 ? 1U : 0U);
        put(unit.bytes, {size >> 24U, size >> 16U & 0xFFU, size >> 8U & 0xFFU, size & 0xFFU});
        unit.bytes.insert(unit.bytes.end(), stream.begin() + static_cast<std::ptrdiff_t>(nal.payload),
                          stream.begin() + static_cast<std::ptrdiff_t>(end));
      }
      intra |= recovery && sets[0] && sets[1] && broken_ != 15;
      unit.key |= intra;
      unit.cold = intra && ((sets[0] && sets[1] && sets[2]) || broken_ == 9);
      if (certain && !unit.bytes.empty()) units.push_back(std::move(unit));
    }
  }

  std::span<const std::byte> file_;
  int broken_;
};

}  // namespace tsr
