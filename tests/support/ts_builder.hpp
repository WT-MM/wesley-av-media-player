#pragma once

#include "media/byte_source.hpp"
#include "media/mpegts_packet.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <optional>
#include <span>
#include <utility>
#include <vector>

// A minimal in-memory MPEG transport-stream mux for the property tests: PAT,
// PMT and PES packets of any size carried across as many 188-byte packets as
// they need. Only what the generated streams use.
namespace wam::test::ts {

using Bytes = std::vector<std::byte>;

inline void put(Bytes& out, std::initializer_list<unsigned> values) {
  for (const unsigned value : values) {
    out.push_back(static_cast<std::byte>(value & 0xFFU));
  }
}

class MemoryReader final : public wam::media::SeekableByteReader {
 public:
  explicit MemoryReader(Bytes bytes) : bytes_(std::move(bytes)) {}
  [[nodiscard]] std::uint64_t size() const noexcept override {
    return bytes_.size();
  }
  [[nodiscard]] bool readAt(std::uint64_t offset,
                            std::span<std::byte> destination) noexcept
      override {
    if (offset > bytes_.size() || destination.size() > bytes_.size() - offset) {
      return false;
    }
    if (!destination.empty()) {
      std::memcpy(destination.data(), bytes_.data() + offset,
                  destination.size());
    }
    return true;
  }

 private:
  Bytes bytes_;
};

class Mux {
 public:
  // One PES (or section) payload split over transport packets of `pid`. The
  // first packet carries payload_unit_start and, when given, the PCR and the
  // random_access_indicator; the last is stuffed to 188 bytes.
  void write(std::uint16_t pid, std::span<const std::byte> payload,
             std::optional<std::uint64_t> pcr = std::nullopt,
             bool randomAccess = false) {
    std::uint8_t& counter = counters_[pid & 0x1FFFU];
    std::size_t at = 0;
    bool first = true;
    do {
      Bytes adaptation;  // flags + optional PCR, without the length byte
      if (first && (pcr || randomAccess)) {
        adaptation.push_back(static_cast<std::byte>(
            (randomAccess ? 0x40U : 0U) | (pcr ? 0x10U : 0U)));
        if (pcr) {
          const std::uint64_t base = *pcr & ((UINT64_C(1) << 33) - 1);
          put(adaptation,
              {static_cast<unsigned>(base >> 25),
               static_cast<unsigned>(base >> 17),
               static_cast<unsigned>(base >> 9),
               static_cast<unsigned>(base >> 1),
               static_cast<unsigned>(((base & 1U) << 7) | 0x7EU), 0U});
        }
      }
      std::size_t room = 184 - (adaptation.empty() ? 0 : 1 + adaptation.size());
      const std::size_t take = std::min(room, payload.size() - at);
      if (take < room) {  // stuff: an adaptation field of the missing bytes
        const std::size_t missing = room - take;
        if (adaptation.empty()) {
          if (missing >= 2) {
            adaptation.push_back(std::byte{0});
            adaptation.insert(adaptation.end(), missing - 2, std::byte{0xFF});
          }
          // missing == 1: a zero-length adaptation field (the length byte).
        } else {
          adaptation.insert(adaptation.end(), missing, std::byte{0xFF});
        }
        room = take;
      }
      const bool hasAdaptation = !adaptation.empty() || take < 184;
      put(bytes_, {0x47U, (first ? 0x40U : 0U) | ((pid >> 8) & 0x1FU),
                   pid & 0xFFU,
                   (hasAdaptation ? 0x20U : 0U) | 0x10U | (counter & 0x0FU)});
      counter = static_cast<std::uint8_t>((counter + 1) & 0x0F);
      if (hasAdaptation) {
        bytes_.push_back(static_cast<std::byte>(adaptation.size()));
        bytes_.insert(bytes_.end(), adaptation.begin(), adaptation.end());
      }
      bytes_.insert(bytes_.end(), payload.begin() + at,
                    payload.begin() + at + take);
      at += take;
      first = false;
    } while (at < payload.size());
  }

  void section(std::uint16_t pid, Bytes section) {
    const std::uint32_t crc =
        wam::media::mpegts::mpegCrc32(std::span<const std::byte>(section));
    put(section, {crc >> 24, crc >> 16, crc >> 8, crc});
    section.insert(section.begin(), std::byte{0});  // pointer_field
    write(pid, section);
  }

  // A single-program PAT and its PMT. `streams` is {stream_type, pid}.
  void tables(std::uint16_t pcrPid,
              std::initializer_list<std::pair<unsigned, unsigned>> streams) {
    std::vector<PmtStream> described;
    for (const auto& [type, pid] : streams) {
      described.push_back({type, pid, {}});
    }
    tables(pcrPid, described);
  }

  // The same, with each stream's descriptor loop given as raw bytes.
  struct PmtStream {
    unsigned type;
    unsigned pid;
    Bytes descriptors;
  };
  void tables(std::uint16_t pcrPid, const std::vector<PmtStream>& streams) {
    Bytes pat;
    put(pat, {0x00, 0xB0, 13, 0x00, 0x01, 0xC1, 0x00, 0x00, 0x00, 0x01, 0xF0,
              0x00});
    section(0, std::move(pat));
    Bytes pmt;
    unsigned length = 9 + 4;
    for (const PmtStream& stream : streams) {
      length += 5 + static_cast<unsigned>(stream.descriptors.size());
    }
    put(pmt, {0x02, 0xB0 | (length >> 8), length & 0xFF, 0x00, 0x01, 0xC1, 0x00,
              0x00, 0xE0U | (pcrPid >> 8), pcrPid & 0xFFU, 0xF0, 0x00});
    for (const PmtStream& stream : streams) {
      const auto info = static_cast<unsigned>(stream.descriptors.size());
      put(pmt, {stream.type, 0xE0U | (stream.pid >> 8), stream.pid & 0xFFU,
                0xF0U | (info >> 8), info & 0xFFU});
      pmt.insert(pmt.end(), stream.descriptors.begin(), stream.descriptors.end());
    }
    section(0x1000, std::move(pmt));
  }

  // The next packet of `pid` carries this continuity counter, as when
  // independently muxed segments are concatenated.
  void restartCounter(std::uint16_t pid, std::uint8_t value) {
    counters_[pid & 0x1FFFU] = value & 0x0F;
  }
  [[nodiscard]] std::uint8_t nextCounter(std::uint16_t pid) const {
    return counters_[pid & 0x1FFFU];
  }

  [[nodiscard]] Bytes take() { return std::move(bytes_); }

 private:
  Bytes bytes_;
  std::uint8_t counters_[0x2000]{};
};

inline void putTimestamp(Bytes& out, unsigned prefix, std::uint64_t value) {
  put(out, {(prefix << 4) | (static_cast<unsigned>(value >> 29) & 0x0EU) | 1U,
            static_cast<unsigned>(value >> 22),
            (static_cast<unsigned>(value >> 14) & 0xFEU) | 1U,
            static_cast<unsigned>(value >> 7),
            (static_cast<unsigned>(value << 1) & 0xFEU) | 1U});
}

// A PES packet; without `pts` it carries no timestamp at all.
[[nodiscard]] inline Bytes pes(unsigned streamId,
                               std::optional<std::uint64_t> pts,
                               std::optional<std::uint64_t> dts,
                               std::span<const std::byte> payload) {
  Bytes stamps;
  unsigned flags = 0;
  if (pts && dts) {
    flags = 0xC0;
    putTimestamp(stamps, 3, *pts);
    putTimestamp(stamps, 1, *dts);
  } else if (pts) {
    flags = 0x80;
    putTimestamp(stamps, 2, *pts);
  }
  const std::size_t length = 3 + stamps.size() + payload.size();
  Bytes out;
  put(out, {0, 0, 1, streamId,
            length > 0xFFFF ? 0U : static_cast<unsigned>(length >> 8),
            length > 0xFFFF ? 0U : static_cast<unsigned>(length & 0xFF), 0x80,
            flags, static_cast<unsigned>(stamps.size())});
  out.insert(out.end(), stamps.begin(), stamps.end());
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}

}  // namespace wam::test::ts
