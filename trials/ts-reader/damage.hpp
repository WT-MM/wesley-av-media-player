// What happens to a transport stream between the sender and the file.
#pragma once

#include "film.hpp"

#include <functional>

namespace tsr {

struct Damage {
  const char* name;
  std::function<void(Bytes&, unsigned stride, Random&)> apply;
  // Ticks by which all clocks jump at half of the film, as where two
  // recordings were joined.
  std::int64_t jump{0};
  bool splitHeaders{false};
};

inline std::size_t packetsIn(const Bytes& file, unsigned stride) { return file.size() / stride; }

// The first packets hold the tables and the first pictures; most damage comes
// later, as it does in a recording that was worth keeping.
inline std::size_t somewhere(const Bytes& file, unsigned stride, Random& random) {
  const std::size_t count = packetsIn(file, stride);
  return count / 5 + random.below(count - count / 5 - 1);
}

inline std::byte* packetAt(Bytes& file, unsigned stride, std::size_t index) {
  return file.data() + index * stride + (stride == 192 ? 4 : 0);
}

inline bool hasPayload(const std::byte* packet) { return (packet[3] & std::byte{0x10}) != std::byte{0}; }

inline void addTo(std::byte* field, bool pcr, std::uint64_t ticks) {
  const auto at = [&](int i) { return std::to_integer<std::uint64_t>(field[i]); };
  if (pcr) {
    const std::uint64_t value = ((at(0) << 25U | at(1) << 17U | at(2) << 9U | at(3) << 1U | at(4) >> 7U) + ticks) % kWrap;
    for (int i = 0; i < 4; ++i) field[i] = static_cast<std::byte>(value >> (25 - 8 * i));
    field[4] = (field[4] & std::byte{0x7F}) | static_cast<std::byte>((value & 1U) << 7U);
    return;
  }
  const std::uint64_t value = (((at(0) >> 1U & 7U) << 30U | at(1) << 22U | (at(2) >> 1U) << 15U | at(3) << 7U | at(4) >> 1U) + ticks) % kWrap;
  field[0] = static_cast<std::byte>((at(0) & 0xF1U) | (value >> 29U & 0xEU));
  field[1] = static_cast<std::byte>(value >> 22U);
  field[2] = static_cast<std::byte>((value >> 14U & 0xFEU) | 1U);
  field[3] = static_cast<std::byte>(value >> 7U);
  field[4] = static_cast<std::byte>((value << 1U & 0xFEU) | 1U);
}

inline const std::vector<Damage>& damages() {
  static const std::vector<Damage> all{
      {"nothing", [](Bytes&, unsigned, Random&) {}},
      {"PES headers over two packets", [](Bytes&, unsigned, Random&) {}, 0, true},
      {"the clock jumps an hour ahead", [](Bytes&, unsigned, Random&) {}, 3600 * 90'000LL},
      {"the clock jumps back", [](Bytes&, unsigned, Random&) {}, -100'000},
      {"lost packets", [](Bytes& file, unsigned stride, Random& random) {
         for (int i = 0; i < 6; ++i) {
           const auto at = static_cast<std::ptrdiff_t>(somewhere(file, stride, random) * stride);
           const auto count = std::min<std::ptrdiff_t>(static_cast<std::ptrdiff_t>(1 + random.below(30)) * stride, static_cast<std::ptrdiff_t>(file.size()) - at);
           file.erase(file.begin() + at, file.begin() + at + count);
         }
       }},
      {"packets marked as wrong", [](Bytes& file, unsigned stride, Random& random) {
         for (int i = 0; i < 12; ++i) {
           std::byte* const packet = packetAt(file, stride, somewhere(file, stride, random));
           packet[1] |= std::byte{0x80};
           packet[20 + random.below(160)] ^= std::byte{0x55};
         }
       }},
      {"packets sent twice", [](Bytes& file, unsigned stride, Random& random) {
         for (int i = 0; i < 12; ++i) {
           const std::size_t at = somewhere(file, stride, random) * stride;
           if (!hasPayload(file.data() + at + (stride == 192 ? 4 : 0))) continue;
           const Bytes copy(file.begin() + static_cast<std::ptrdiff_t>(at), file.begin() + static_cast<std::ptrdiff_t>(at + stride));
           file.insert(file.begin() + static_cast<std::ptrdiff_t>(at + stride), copy.begin(), copy.end());
         }
       }},
      {"wrong bytes", [](Bytes& file, unsigned stride, Random& random) {
         for (int i = 0; i < 20; ++i) file[somewhere(file, stride, random) * stride + random.below(stride)] = static_cast<std::byte>(random.below(256));
       }},
      {"bytes missing or extra", [](Bytes& file, unsigned stride, Random& random) {
         for (int i = 0; i < 4; ++i) {
           const auto at = static_cast<std::ptrdiff_t>(somewhere(file, stride, random) * stride + random.below(stride));
           if (random.chance(1, 2)) {
             const auto count = std::min<std::ptrdiff_t>(static_cast<std::ptrdiff_t>(1 + random.below(3000)), static_cast<std::ptrdiff_t>(file.size()) - at);
             file.erase(file.begin() + at, file.begin() + at + count);
           } else {
             Bytes extra(1 + random.below(3000));
             for (std::byte& value : extra) value = static_cast<std::byte>(random.below(256));
             file.insert(file.begin() + at, extra.begin(), extra.end());
           }
         }
       }},
      {"zeros where a block was lost", [](Bytes& file, unsigned stride, Random& random) {
         const std::size_t at = somewhere(file, stride, random) * stride + random.below(stride);
         const std::size_t count = std::min<std::size_t>(1 + random.below(40'000), file.size() - at);
         std::memset(file.data() + at, 0, count);
       }},
      {"counters start again", [](Bytes& file, unsigned stride, Random& random) {
         const std::size_t from = somewhere(file, stride, random);
         const auto shift = static_cast<unsigned>(random.below(16));
         for (std::size_t i = from; i < packetsIn(file, stride); ++i) {
           std::byte* const packet = packetAt(file, stride, i);
           const unsigned old = std::to_integer<unsigned>(packet[3]);
           packet[3] = static_cast<std::byte>((old & 0xF0U) | ((old + shift) & 0xFU));
         }
       }},
      {"the end is missing", [](Bytes& file, unsigned stride, Random& random) {
         file.resize(file.size() - 1 - random.below(std::min<std::size_t>(file.size() / 3, 60 * std::size_t{stride})));
       }},
      {"starts anywhere", [](Bytes& file, unsigned stride, Random& random) {
         file.erase(file.begin(), file.begin() + static_cast<std::ptrdiff_t>(random.below(std::min<std::uint64_t>(300 * std::uint64_t{stride}, file.size() / 2))));
       }},
  };
  return all;
}

inline void jump(Film& film, std::int64_t ticks) {
  const std::uint64_t half = film.file.size() / 2;
  const std::uint64_t by = static_cast<std::uint64_t>(ticks) % kWrap;
  for (const std::uint64_t at : film.clocks) if (at >= half) addTo(film.file.data() + at, true, by);
  for (const std::uint64_t at : film.stamps) if (at >= half) addTo(film.file.data() + at, false, by);
}

}  // namespace tsr
