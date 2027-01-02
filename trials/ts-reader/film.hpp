// Transport streams as encoders and broadcasters write them, with a record of
// what was put in: the payload is random but free of start codes, the order of
// the packets follows the clock, and video is sent before the sound that goes
// with it.
#pragma once

#include "media/mpegts_packet.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <span>
#include <string>
#include <vector>

namespace tsr {

using Bytes = std::vector<std::byte>;
using wam::media::MediaCodec;

struct Random {
  std::uint64_t state;
  explicit Random(std::uint64_t seed) : state(seed * 0x9E3779B97F4A7C15ULL + 1) {}
  std::uint64_t next() {
    state ^= state << 13U;
    state ^= state >> 7U;
    state ^= state << 17U;
    return state * 0x2545F4914F6CDD1DULL;
  }
  std::uint64_t below(std::uint64_t limit) { return (next() >> 11U) % limit; }
  bool chance(std::uint64_t one, std::uint64_t in) { return below(in) < one; }
};

inline void put(Bytes& out, std::initializer_list<unsigned> values) {
  for (const unsigned value : values) out.push_back(static_cast<std::byte>(value));
}

struct Recipe {
  double seconds{10};
  double megabits{8};  // of one program's video
  MediaCodec codec{MediaCodec::H264};
  unsigned stride{188};  // 192: four bytes of arrival time in front; 204: 16 behind
  unsigned programs{1};
  unsigned slices{4};
  unsigned gop{49};  // one more than a multiple of three
  bool openGops{false};  // H.264: only the first key frame is an IDR picture
  bool setsOnce{false};  // H.264 and HEVC: parameter sets at the first one only
  bool audio{true};
  double audioLate{0};           // seconds without sound at the start
  double audioBehind{0.5};       // seconds from a picture's bytes to those of its sound
  unsigned audioFramesPerPes{6};
  bool audioAligned{true};       // false: ADTS frames run across PES packets
  bool pesPerUnit{true};         // false: PES packets end anywhere
  bool delimiters{true};
  bool splitHeaders{false};      // now and then a PES header runs over packets
  std::uint64_t firstPts{126'000};
  std::uint64_t seed{1};
};

inline constexpr std::uint64_t kClock{90'000};
inline constexpr std::uint64_t kFrame{3'600};  // 25 pictures a second
inline constexpr std::uint64_t kWrap{1ULL << 33U};

// What one program was made of: the stream's own bytes, whole units.
struct Made {
  std::uint64_t pts{0};
  std::uint64_t dts{0};
  bool key{false};
  std::size_t at{0};  // in Film::units
  std::size_t size{0};
};

class Film {
 public:
  explicit Film(const Recipe& recipe);

  Bytes file;
  std::vector<Made> video;  // of the first program, in the order of the file
  std::vector<Made> audio;
  Bytes units;  // the bytes `video` and `audio` speak of
  // Offsets of clock fields, for films that repeat: 33 bits in the layouts of
  // a PCR and of a PTS or DTS.
  std::vector<std::uint64_t> clocks;
  std::vector<std::uint64_t> stamps;

  static constexpr std::uint16_t kVideoPid{0x100};
  static constexpr std::uint16_t kAudioPid{0x101};

 private:
  struct Lane {
    std::uint16_t pid{0};
    unsigned streamId{0};
    bool video{false};
    bool first{false};  // of the program that is played
    std::uint64_t next{0};         // number of the next unit
    Bytes stream;                  // elementary bytes not yet in a PES
    std::size_t streamAt{0};
    Bytes pes;
    std::size_t pesAt{0};
    bool key{false};
    double sendFrom{0};  // when the PES starts and ends, in ticks
    double sendTo{0};
    std::uint8_t counter{0};
    Random random{1};
    bool done{false};
    std::uint64_t cutPts{0};
  };

  void packet(std::uint16_t pid, std::span<const std::byte> payload, std::uint8_t& counter, bool start,
              const std::uint64_t* clock, bool key, std::size_t most = 184);
  void table(std::uint16_t pid, Bytes section, std::uint8_t& counter);
  void tables();
  void refill(Lane& lane);
  void refillVideo(Lane& lane);
  void refillAudio(Lane& lane);
  void videoUnit(Lane& lane, std::uint64_t number, Bytes& out);
  void noise(Bytes& out, std::size_t size, Random& random);
  void openPes(Lane& lane, bool stamped, std::uint64_t pts, std::uint64_t dts, std::span<const std::byte> payload);
  static void stamp(Bytes& out, unsigned prefix, std::uint64_t value);

  Recipe recipe_;
  std::uint64_t pictures_;
  Bytes noise_;
  std::uint8_t patCounter_{0};
  std::array<std::uint8_t, 8> pmtCounters_{};
  std::uint8_t nullCounter_{0};
};

// The biggest part of a picture costs nothing to make: a pool of bytes as an
// entropy coder writes them, with emulation prevention.
inline void Film::noise(Bytes& out, std::size_t size, Random& random) {
  if (noise_.empty()) {
    Random source(99);
    unsigned zeros = 0;
    while (noise_.size() < (4U << 20U)) {
      auto value = static_cast<unsigned>(source.next() >> 40U) & 0xFFU;
      if (zeros >= 2 && value <= 3) {
        noise_.push_back(std::byte{3});
        zeros = 0;
      }
      noise_.push_back(static_cast<std::byte>(value));
      zeros = value == 0 ? zeros + 1 : 0;
    }
  }
  while (size > 0) {
    const std::size_t take = std::min<std::size_t>(size, 1U << 20U);
    const std::size_t from = random.below(noise_.size() - take);
    const std::size_t at = out.size();
    out.insert(out.end(), noise_.begin() + static_cast<std::ptrdiff_t>(from), noise_.begin() + static_cast<std::ptrdiff_t>(from + take));
    // No pool cut may form a start code or end in a zero.
    for (const std::size_t edge : {at, at + 1, out.size() - 1}) {
      if (edge < out.size()) out[edge] |= std::byte{0x10};
    }
    size -= take;
  }
}

inline void Film::stamp(Bytes& out, unsigned prefix, std::uint64_t value) {
  value %= kWrap;
  put(out, {prefix << 4U | (static_cast<unsigned>(value >> 29U) & 0xEU) | 1U, static_cast<unsigned>(value >> 22U) & 0xFFU,
            (static_cast<unsigned>(value >> 14U) & 0xFEU) | 1U, static_cast<unsigned>(value >> 7U) & 0xFFU,
            (static_cast<unsigned>(value << 1U) & 0xFEU) | 1U});
}

inline void Film::packet(std::uint16_t pid, std::span<const std::byte> payload, std::uint8_t& counter, bool start,
                         const std::uint64_t* clock, bool key, std::size_t most) {
  if (recipe_.stride == 192) put(file, {0, 0, 0, 0});
  const std::size_t base = file.size();
  const std::size_t needed = (clock != nullptr ? 8U : key ? 2U : 0U);
  const std::size_t room = 184 - needed;
  const std::size_t take = std::min({room, payload.size(), most});
  const std::size_t field = 184 - take;  // adaptation with its length byte
  if (take > 0) counter = (counter + 1U) & 0xFU;
  put(file, {0x47U, (start ? 0x40U : 0U) | static_cast<unsigned>(pid >> 8U), pid & 0xFFU,
             (field > 0 ? 0x20U : 0U) | (take > 0 ? 0x10U : 0U) | ((counter + 15U) & 0xFU)});
  if (field > 0) {
    put(file, {static_cast<unsigned>(field - 1)});
    if (field > 1) put(file, {(key ? 0x40U : 0U) | (clock != nullptr ? 0x10U : 0U)});
    if (clock != nullptr) {
      const std::uint64_t value = *clock % kWrap;
      clocks.push_back(file.size());
      put(file, {static_cast<unsigned>(value >> 25U) & 0xFFU, static_cast<unsigned>(value >> 17U) & 0xFFU,
                 static_cast<unsigned>(value >> 9U) & 0xFFU, static_cast<unsigned>(value >> 1U) & 0xFFU,
                 static_cast<unsigned>(value & 1U) << 7U | 0x7EU, 0U});
    }
    file.resize(base + 188 - take, std::byte{0xFF});
  }
  file.insert(file.end(), payload.begin(), payload.begin() + static_cast<std::ptrdiff_t>(take));
  if (recipe_.stride == 204) file.resize(file.size() + 16, std::byte{0xAA});
}

inline void Film::table(std::uint16_t pid, Bytes section, std::uint8_t& counter) {
  const std::uint32_t crc = wam::media::mpegts::mpegCrc32(section);
  put(section, {crc >> 24U, crc >> 16U & 0xFFU, crc >> 8U & 0xFFU, crc & 0xFFU});
  section.insert(section.begin(), std::byte{0});
  section.resize(184, std::byte{0xFF});
  packet(pid, section, counter, true, nullptr, false);
}

inline void Film::tables() {
  Bytes pat;
  put(pat, {0x00, 0xB0, 9 + 4 * recipe_.programs, 0x00, 0x01, 0xC1, 0x00, 0x00});
  for (unsigned i = 0; i < recipe_.programs; ++i) put(pat, {0, i + 1, 0xF0, i});
  table(0, pat, patCounter_);
  const unsigned type = recipe_.codec == MediaCodec::H264 ? 0x1B : recipe_.codec == MediaCodec::Hevc ? 0x24 : 0x02;
  for (unsigned i = 0; i < recipe_.programs; ++i) {
    Bytes pmt;
    put(pmt, {0x02, 0xB0, recipe_.audio ? 23U : 18U, 0x00, i + 1, 0xC1, 0x00, 0x00, 0xE1U + i, 0x00, 0xF0, 0x00,
              type, 0xE1U + i, 0x00, 0xF0, 0x00});
    if (recipe_.audio) put(pmt, {0x0F, 0xE1U + i, 0x01, 0xF0, 0x00});
    table(static_cast<std::uint16_t>(0x1000U + i), pmt, pmtCounters_[i]);
  }
}

inline void Film::videoUnit(Lane& lane, std::uint64_t number, Bytes& out) {
  const bool key = number % recipe_.gop == 0;
  const auto code = [&] { put(out, {0, 0, 0, 1}); };
  // A key frame has the size of eight others.
  const double average = recipe_.megabits * 125'000 / 25;
  const double other = average * recipe_.gop / (recipe_.gop + 7);
  const auto size = static_cast<std::size_t>(key ? other * 8 : other * (0.5 + static_cast<double>(lane.random.below(1000)) / 1000));
  const std::size_t slice = std::max<std::size_t>(size / recipe_.slices, 16);
  if (recipe_.codec == MediaCodec::Mpeg2Video) {
    if (key) {
      put(out, {0, 0, 1, 0xB3, 0x78, 0x04, 0x38, 0x33, 0xFF, 0xFF, 0xE0, 0x18, 0, 0, 1, 0xB5, 0x14, 0x4A, 0x00, 0x01,
                0x00, 0x01, 0, 0, 1, 0xB8, 0x00, 0x08, 0x01, 0x41});
    }
    put(out, {0, 0, 1, 0, 0x01, key ? 0x0FU : 0x17U, 0xFF, 0xF9});
    for (unsigned i = 0; i < recipe_.slices; ++i) {
      put(out, {0, 0, 1, i + 1});
      noise(out, slice, lane.random);
    }
    return;
  }
  const bool hevc = recipe_.codec == MediaCodec::Hevc;
  if (recipe_.delimiters || number == 0) {
    put(out, {0, 0, 1});
    hevc ? put(out, {0x46, 0x01, 0x50}) : put(out, {0x09, 0xF0});
  }
  const bool sets = key && (number == 0 || !recipe_.setsOnce);
  if (sets && hevc) {
    code();
    put(out, {0x40, 0x01, 0x0C, 0x01, 0xFF, 0xFF, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00,
              0x03, 0x00, 0x78, 0x95, 0x98, 0x09});
    code();
    put(out, {0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x78,
              0xA0, 0x03, 0xC0, 0x80, 0x10, 0xE5, 0x96, 0x56, 0x69, 0x24, 0xCA, 0xF0, 0x16, 0x80, 0x80, 0x00, 0x00, 0x03,
              0x00, 0x80, 0x00, 0x00, 0x0C, 0x04});
    code();
    put(out, {0x44, 0x01, 0xC1, 0x72, 0xB4, 0x62, 0x40});
  } else if (sets) {
    code();
    put(out, {0x67, 0x64, 0x00, 0x28, 0xAC, 0xD9, 0x40, 0x78, 0x02, 0x27, 0xE5, 0xC0, 0x44, 0x00, 0x00, 0x03, 0x00, 0x04,
              0x00, 0x00, 0x03, 0x00, 0xC0, 0x3C, 0x60, 0xC6, 0x58});
    code();
    put(out, {0x68, 0xEB, 0xE3, 0xCB, 0x22, 0xC0});
  }
  if (key && !hevc && recipe_.openGops) {
    // Something else first; then a recovery point, and every third time one
    // that is five pictures ahead, which is none to start at.
    const bool late = number / recipe_.gop % 3 == 2;
    code();
    late ? put(out, {0x06, 0x05, 0x02, 0xAA, 0xBB, 0x06, 0x02, 0x34, 0x40, 0x80}) : put(out, {0x06, 0x05, 0x02, 0xAA, 0xBB, 0x06, 0x01, 0xC4, 0x80});
  }
  // In groups of P, B, B; nothing refers to the last B of a group.
  const std::uint64_t place = number % recipe_.gop;
  const bool referred = key || place % 3 != 0;
  // frame_num: how many that are referred to came before, since the IDR picture.
  const auto before = [](std::uint64_t pictures) { return pictures == 0 ? 0 : 1 + (pictures - 1) / 3 * 2 + std::min<std::uint64_t>((pictures - 1) % 3, 2); };
  const std::uint64_t count = before(place) + (recipe_.openGops ? number / recipe_.gop * before(recipe_.gop) : 0);
  const auto frame = static_cast<unsigned>(count % 16);
  for (unsigned i = 0; i < recipe_.slices; ++i) {
    put(out, {0, 0, 1});
    if (hevc) {
      put(out, {key ? 0x28U : referred ? 0x02U : 0x00U, 0x01, (i == 0 ? 0x80U : 0U) | 0x21U});
    } else {
      put(out, {key && (number == 0 || !recipe_.openGops) ? 0x65U : referred ? 0x41U : 0x01U});
      // The first macroblock (0 or 1), slice type 0, PPS 0, the number.
      i == 0 ? put(out, {0xE1U | frame << 1U}) : put(out, {0x58U | frame >> 1U, (frame & 1U) << 7U | 0x7FU});
    }
    noise(out, slice, lane.random);
  }
}

inline void Film::openPes(Lane& lane, bool stamped, std::uint64_t pts, std::uint64_t dts, std::span<const std::byte> payload) {
  lane.pes.clear();
  lane.pesAt = 0;
  const unsigned fields = !stamped ? 0U : dts == pts ? 5U : 10U;
  const std::size_t length = 3 + fields + payload.size();
  const bool bounded = length <= 0xFFFF;
  put(lane.pes, {0, 0, 1, lane.streamId, bounded ? static_cast<unsigned>(length >> 8U) : 0U,
                 bounded ? static_cast<unsigned>(length & 0xFFU) : 0U, 0x80, fields == 0 ? 0U : fields == 5 ? 0x80U : 0xC0U, fields});
  if (fields == 5) stamp(lane.pes, 2, pts);
  if (fields == 10) {
    stamp(lane.pes, 3, pts);
    stamp(lane.pes, 1, dts);
  }
  lane.pes.insert(lane.pes.end(), payload.begin(), payload.end());
}

inline void Film::refillVideo(Lane& lane) {
  if (lane.next >= pictures_ && lane.streamAt >= lane.stream.size()) {
    lane.done = true;
    return;
  }
  // In groups of I, P, B, B: decoded in this order, shown as I, B, B, P.
  const std::uint64_t number = lane.next;
  const std::uint64_t place = number % recipe_.gop;
  const std::uint64_t shown = number - place + (place == 0 ? 0 : place % 3 == 1 ? place + 2 : place - 1);
  const std::uint64_t dts = recipe_.firstPts + number * kFrame;
  const std::uint64_t pts = recipe_.firstPts + (shown + 1) * kFrame;
  const bool last = number >= pictures_;
  const std::size_t at = lane.stream.size();
  if (!last) {
    videoUnit(lane, number, lane.stream);
    if (lane.first) {
      video.push_back({pts, dts, place == 0, units.size(), lane.stream.size() - at});
      units.insert(units.end(), lane.stream.begin() + static_cast<std::ptrdiff_t>(at), lane.stream.end());
    }
  }
  // A PES holds the first byte of the unit whose time it states, and of no
  // other; where it ends is free.
  std::size_t end = lane.stream.size();
  if (!recipe_.pesPerUnit && !last && number + 1 < pictures_) {
    if (lane.random.chance(1, 4)) {
      lane.stream.push_back(std::byte{0});  // the unit after this one may have four bytes of start code then
      ++end;
    } else {
      end -= lane.random.below(std::min<std::size_t>((end - at) / 2, 4000));
    }
  }
  openPes(lane, !last, pts, dts, std::span(lane.stream).subspan(lane.streamAt, end - lane.streamAt));
  lane.key = !last && place == 0;
  const double span = static_cast<double>(kFrame);
  lane.sendFrom = static_cast<double>(number) * span;
  lane.sendTo = lane.sendFrom + span;
  lane.streamAt = end;
  if (lane.streamAt > (1U << 20U) || lane.streamAt == lane.stream.size()) {
    lane.stream.erase(lane.stream.begin(), lane.stream.begin() + static_cast<std::ptrdiff_t>(lane.streamAt));
    lane.streamAt = 0;
  }
  ++lane.next;
}

inline void Film::refillAudio(Lane& lane) {
  const double spacing = 1920.0 * recipe_.audioFramesPerPes;
  const auto skipped = static_cast<std::uint64_t>(recipe_.audioLate * kClock / spacing);
  const std::uint64_t number = lane.next + skipped;
  const double at = static_cast<double>(number) * spacing;
  if (at >= static_cast<double>(pictures_ * kFrame)) {
    lane.done = true;
    return;
  }
  for (unsigned i = 0; i < recipe_.audioFramesPerPes; ++i) {
    const auto size = static_cast<unsigned>(400 + lane.random.below(224));
    put(lane.stream, {0xFF, 0xF1, 0x4C, 0x80U | size >> 11U, size >> 3U & 0xFFU, (size & 7U) << 5U | 0x1FU, 0xFC});
    for (unsigned byte = 7; byte < size; ++byte) lane.stream.push_back(static_cast<std::byte>(1 + lane.random.below(0xFE)));
  }
  const std::uint64_t pts = recipe_.firstPts + static_cast<std::uint64_t>(at);
  std::size_t end = lane.stream.size();
  if (!recipe_.audioAligned) end -= lane.random.below(390);
  if (lane.first) {
    audio.push_back({pts, pts, true, units.size(), end - lane.streamAt});
    units.insert(units.end(), lane.stream.begin() + static_cast<std::ptrdiff_t>(lane.streamAt),
                 lane.stream.begin() + static_cast<std::ptrdiff_t>(end));
  }
  openPes(lane, true, pts, pts, std::span(lane.stream).subspan(lane.streamAt, end - lane.streamAt));
  lane.stream.erase(lane.stream.begin(), lane.stream.begin() + static_cast<std::ptrdiff_t>(end));
  lane.streamAt = 0;
  // Sent in one burst.
  lane.sendFrom = at + recipe_.audioBehind * kClock;
  lane.sendTo = lane.sendFrom + 1000;
  ++lane.next;
}

inline void Film::refill(Lane& lane) { lane.video ? refillVideo(lane) : refillAudio(lane); }

inline Film::Film(const Recipe& recipe) : recipe_(recipe), pictures_(static_cast<std::uint64_t>(recipe.seconds * 25)) {
  const double rate = (recipe.megabits + 0.2) * recipe.programs * 1.06;
  file.reserve(static_cast<std::size_t>(rate * 125'000 * recipe.seconds * recipe.stride / 188) + 4096);
  std::vector<Lane> lanes;
  for (unsigned i = 0; i < recipe.programs; ++i) {
    for (const bool picture : {true, false}) {
      if (!picture && !recipe.audio) continue;
      Lane lane;
      lane.pid = static_cast<std::uint16_t>(0x100U + 0x100U * i + (picture ? 0U : 1U));
      lane.streamId = picture ? 0xE0U : 0xC0U;
      lane.video = picture;
      lane.first = i == 0;
      lane.random = Random(recipe.seed * 16 + i * 2 + (picture ? 0 : 1));
      refill(lane);
      lanes.push_back(std::move(lane));
    }
  }
  double tablesAt = 0;
  std::array<double, 8> clockAt{};
  // The clock starts well before the first picture is due.
  const std::uint64_t lead = std::min<std::uint64_t>(recipe.firstPts, 63'000);
  while (true) {
    Lane* soonest = nullptr;
    double when = 0;
    for (Lane& lane : lanes) {
      if (lane.done) continue;
      const double share = static_cast<double>(lane.pesAt) / static_cast<double>(lane.pes.size());
      const double time = lane.sendFrom + (lane.sendTo - lane.sendFrom) * share;
      if (soonest == nullptr || time < when) {
        soonest = &lane;
        when = time;
      }
    }
    if (soonest == nullptr) break;
    if (when >= tablesAt) {
      tables();
      packet(0x1FFF, Bytes(184, std::byte{0xFF}), nullCounter_, false, nullptr, false);
      tablesAt += 0.1 * kClock;
    }
    Lane& lane = *soonest;
    const bool start = lane.pesAt == 0;
    const unsigned program = lane.pid / 0x100U - 1;
    std::uint64_t clock = 0;
    const bool clocked = lane.video && when >= clockAt[program];
    if (clocked) {
      clock = recipe.firstPts - lead + static_cast<std::uint64_t>(when);
      clockAt[program] = when + 0.03 * kClock;
    }
    const auto rest = std::span<const std::byte>(lane.pes).subspan(lane.pesAt);
    const std::size_t most = start && recipe.splitHeaders && lane.random.chance(1, 6) ? 1 + lane.random.below(18) : 184;
    packet(lane.pid, rest, lane.counter, start, clocked ? &clock : nullptr, start && lane.key, most);
    const std::size_t taken = std::min<std::size_t>({rest.size(), 184U - (clocked ? 8U : start && lane.key ? 2U : 0U), most});
    if (start && most == 184) {
      const unsigned fields = std::to_integer<unsigned>(lane.pes[8]);
      const std::uint64_t pes = file.size() - (recipe.stride == 204 ? 16 : 0) - taken;
      for (unsigned field = 0; field < fields; field += 5) stamps.push_back(pes + 9 + field);
    }
    lane.pesAt += taken;
    if (lane.pesAt >= lane.pes.size()) refill(lane);
  }
}

}  // namespace tsr
