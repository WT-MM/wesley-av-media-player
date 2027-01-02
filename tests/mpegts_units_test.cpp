// The unit reader of the transport stream route, and the bugs that it ended.
// Each of those was in a release; the sentence says what a viewer saw.
#include "media/mpegts_demuxer.hpp"
#include "media/mpegts_units.hpp"
#include "support/ts_builder.hpp"

#include <algorithm>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace {

using namespace wam::media;
using namespace wam::media::mpegts;
namespace ts = wam::test::ts;
using ts::Bytes;

int failures = 0;
void expect(bool good, const char* what) {
  if (good) return;
  std::fprintf(stderr, "FAILED: %s\n", what);
  ++failures;
}

constexpr std::uint16_t kPid{0x100};
constexpr std::uint64_t kPicture{3'600};
constexpr std::uint64_t kFirst{900'000};

Bytes bytesOf(std::initializer_list<unsigned> values) {
  Bytes bytes;
  ts::put(bytes, values);
  return bytes;
}

void add(Bytes& to, const Bytes& more) { to.insert(to.end(), more.begin(), more.end()); }

// One picture of H.264, a key frame or not, of `size` bytes that are told from
// those of other pictures by `number`.
Bytes picture(std::size_t number, bool key, std::size_t size = 900) {
  Bytes unit = bytesOf({0, 0, 0, 1, 0x09, 0xF0});
  if (key) {
    add(unit, bytesOf({0, 0, 0, 1, 0x67, 0x64, 0x00, 0x1F, 0xAC, 0xD9, 0x40, 0x50, 0x05, 0xBB, 0x01, 0x10, 0x00,
                       0x00, 0x03, 0x00, 0x10, 0x00, 0x00, 0x03, 0x03, 0xC0, 0xF1, 0x83, 0x19, 0x60}));
    add(unit, bytesOf({0, 0, 0, 1, 0x68, 0xEF, 0x8F, 0xCB}));
  }
  add(unit, bytesOf({0, 0, 1, key ? 0x65U : 0x41U, 0x88}));
  for (std::size_t i = 0; i < size; ++i) unit.push_back(static_cast<std::byte>(2 + (number * 31 + i) % 250));
  return unit;
}

// Pictures with a key frame every `gop`, one to a PES.
struct Film {
  std::size_t gop{10};
  ts::Mux mux;
  std::vector<Bytes> pictures;
  std::vector<std::size_t> starts;  // of the PES in the file
  Bytes file;
  explicit Film(std::size_t pictures = 10) : gop(pictures) { mux.tables(kPid, {{0x1B, kPid}}); }

  void show(std::size_t count, std::size_t size = 900) {
    for (std::size_t i = 0; i < count; ++i) {
      const std::size_t number = pictures.size();
      pictures.push_back(picture(number, number % gop == 0, size));
      const std::uint64_t pts = kFirst + number * kPicture;
      starts.push_back(file.size() + tables_);
      const Bytes pes = ts::pes(0xE0, pts, std::nullopt, pictures.back());
      mux.write(kPid, pes, pts - 63'000, number % gop == 0);
      add(file, mux.take());
      tables_ = 0;
    }
  }

 private:
  std::size_t tables_{2 * 188};
};

struct Got {
  std::int64_t pts{-1};
  bool key{false};
  Bytes bytes;
};

// What a decoder is given from a seek on, until the end or a failure.
std::vector<Got> play(Bytes file, std::uint64_t from = 0, std::string* failure = nullptr) {
  std::vector<Got> all;
  const auto opened = prepareMpegTs(std::make_shared<ts::MemoryReader>(std::move(file)), "units.ts", {});
  if (!opened.asset) {
    if (failure) *failure = opened.message;
    return all;
  }
  const auto plan = opened.asset->planGeneration({static_cast<std::int64_t>(from * kPicture), kTimestampHz}, MediaSeekMode::Accurate);
  const auto cursor = plan.plan ? opened.asset->makeVideoCursor(*plan.plan) : nullptr;
  while (cursor) {
    const auto read = cursor->readNext();
    if (const auto* failed = std::get_if<MpegTsCursorFailure>(&read); failed && failure) *failure = failed->message;
    const auto* sample = std::get_if<MpegTsCompressedSample>(&read);
    if (!sample) break;
    const auto ticks = mediaTimeToTicks(sample->presentationTime, kTimestampHz, 1, TickRounding::Exact);
    Got got{ticks.value_or(-1), sample->keyFrame, Bytes(decoderBytes(sample->bytes, sample->nals))};
    copyForDecoder(sample->bytes, sample->nals, got.bytes);
    all.push_back(std::move(got));
  }
  return all;
}

// Plain enough to be right: for pictures without a zero before a start code
// that is not part of it.
Bytes forDecoder(const Bytes& unit) {
  Bytes out;
  std::vector<std::size_t> at;
  for (std::size_t i = 0; i + 2 < unit.size(); ++i) {
    if (unit[i] == std::byte{0} && unit[i + 1] == std::byte{0} && unit[i + 2] == std::byte{1}) at.push_back(i + 3);
  }
  for (std::size_t n = 0; n < at.size(); ++n) {
    std::size_t end = n + 1 < at.size() ? at[n + 1] - 3 : unit.size();
    while (unit[end - 1] == std::byte{0}) --end;
    const std::size_t size = end - at[n];
    ts::put(out, {0, 0, static_cast<unsigned>(size >> 8U), static_cast<unsigned>(size & 0xFFU)});
    out.insert(out.end(), unit.begin() + static_cast<std::ptrdiff_t>(at[n]), unit.begin() + static_cast<std::ptrdiff_t>(end));
  }
  return out;
}

bool isPicture(const Film& film, const Got& got, std::size_t number) {
  return got.pts == static_cast<std::int64_t>(number * kPicture) && got.bytes == forDecoder(film.pictures[number]);
}

bool allPictures(const Film& film, const std::vector<Got>& got, std::size_t from = 0) {
  if (got.size() != film.pictures.size() - from) return false;
  for (std::size_t i = 0; i < got.size(); ++i) if (!isPicture(film, got[i], from + i)) return false;
  return true;
}

// At the first packet that a receiver had marked as damaged, or that the
// broadcaster had sent twice, picture and sound stood still for a third of a
// second and went on in mpv; if the bytes happened to add up, the picture was
// torn instead.
void packetsThatDoNotCountAreInNoUnit() {
  Film film;
  film.show(25);
  Bytes twice = film.file;
  const std::size_t second = film.starts[12] + 188;  // in the middle of a picture
  const Bytes packet(twice.begin() + static_cast<std::ptrdiff_t>(second), twice.begin() + static_cast<std::ptrdiff_t>(second + 188));
  twice.insert(twice.begin() + static_cast<std::ptrdiff_t>(second), packet.begin(), packet.end());
  expect(allPictures(film, play(twice)), "a packet that was sent twice counts once");

  Bytes marked = film.file;
  Bytes wrong = packet;
  wrong[1] |= std::byte{0x80};
  for (std::size_t i = 4; i < wrong.size(); ++i) wrong[i] = std::byte{0xEE};
  marked.insert(marked.begin() + static_cast<std::ptrdiff_t>(second), wrong.begin(), wrong.end());
  expect(allPictures(film, play(marked)), "a packet that is marked as damaged is left out");
}

// Two recordings that were joined: the second starts its counters where it
// wants, and if that is where the first one ended, its first packet is new.
void aCounterAloneIsNoRepeat() {
  ts::Mux mux;
  Bytes sound(184 * 3 - 14, std::byte{0x42});  // with its header, three whole packets
  Bytes other(sound.size(), std::byte{0x43});
  mux.write(kPid, ts::pes(0xC0, kFirst, std::nullopt, sound));
  mux.restartCounter(kPid, static_cast<std::uint8_t>(mux.nextCounter(kPid) + 15));
  mux.write(kPid, ts::pes(0xC0, kFirst + 1920, std::nullopt, other));
  ts::MemoryReader file(mux.take());
  UnitReader units(file, {0, 188, 0, false}, kPid, MediaCodec::Unknown);
  units.start(0, std::nullopt, 0);
  Unit unit;
  expect(units.next(unit) == WalkOk && std::ranges::equal(unit.bytes, sound) && units.next(unit) == WalkOk &&
             std::ranges::equal(unit.bytes, other) && units.gaps() == 1,
         "a counter that repeats with other bytes is new data");
}

// A seek starts the same reader over, and nothing from before may matter.
void aWalkStartsOver() {
  Bytes bytes = bytesOf({0x47, 0x01, 0x00, 0x20, 183, 0});  // carries nothing, counter 0
  bytes.resize(188, std::byte{0xFF});
  ts::Mux mux;
  mux.write(kPid, ts::pes(0xC0, kFirst, std::nullopt, Bytes(100, std::byte{0x42})));
  add(bytes, mux.take());
  ts::MemoryReader file(bytes);
  UnitReader units(file, {0, 188, 0, false}, kPid, MediaCodec::Unknown);
  for (int i = 0; i < 2; ++i) {
    units.start(0, std::nullopt, 0);
    Unit unit;
    expect(units.next(unit) == WalkOk && unit.bytes.size() == 100 && units.next(unit) == WalkEnd, "a second walk finds what the first one found");
  }
}

// What a unit says of itself.
void unitsKnowTheirTimeAndKind() {
  const auto next = [](UnitReader& units) {
    Unit unit;
    expect(units.next(unit) == WalkOk, "there is a unit");
    return unit;
  };
  ts::Mux mux;
  Bytes two = picture(0, true);
  add(two, picture(1, false));
  mux.write(kPid, ts::pes(0xE0, kFirst + 2 * kPicture, kFirst, two));
  // A key frame for a decoder that has the parameter sets already.
  mux.write(kPid, ts::pes(0xE0, kFirst + 3 * kPicture, kFirst + kPicture, bytesOf({0, 0, 1, 0x09, 0xF0, 0, 0, 1, 0x65, 0x88, 0x80})));
  // A picture in two PES: the second one's time is for what begins in it.
  const Bytes cut = picture(3, false);
  mux.write(kPid, ts::pes(0xE0, kFirst + 5 * kPicture, kFirst + 2 * kPicture, std::span(cut).first(400)));
  Bytes rest(cut.begin() + 400, cut.end());
  add(rest, picture(4, true));
  mux.write(kPid, ts::pes(0xE0, kFirst + 4 * kPicture, kFirst + 3 * kPicture, rest));
  const Bytes bytes = mux.take();
  ts::MemoryReader file(bytes);
  UnitReader units(file, {0, 188, 0, false}, kPid, MediaCodec::H264);
  units.start(0, std::nullopt, 0);
  Unit unit = next(units);
  expect(unit.pts == kFirst + 2 * kPicture && unit.dts == kFirst && unit.cold && unit.keyFrame, "the first unit has the time of its PES");
  unit = next(units);
  expect(!unit.pts && unit.dts == kFirst && !unit.keyFrame && unit.pesSkip > 0, "the second one in a PES has no time of its own");
  unit = next(units);
  expect(unit.keyFrame && unit.cold, "a decoder has the parameter sets that a key frame leaves out");
  unit = next(units);
  expect(unit.pts == kFirst + 5 * kPicture && std::ranges::equal(unit.bytes, cut), "a picture goes on in the next PES");
  unit = next(units);
  expect(unit.pts == kFirst + 4 * kPicture && unit.dts == kFirst + 3 * kPicture && unit.cold, "and the one behind it has that time");
  // Where that one begins, a walk can start: a seek lands there.
  const std::uint64_t at = unit.pesOffset;
  const std::uint32_t skip = unit.pesSkip;
  units.start(at, skip, 0);
  unit = next(units);
  expect(unit.cold && unit.pts == kFirst + 4 * kPicture, "a walk starts at a unit inside a PES");
}

// In the middle of a file nobody knows how the first picture began, so it is not
// given, and the one behind it is whole.
void aWalkThatStartsAnywhereGivesWholePictures() {
  ts::Mux mux;
  std::vector<Bytes> pictures;
  Bytes stream;
  std::vector<std::size_t> cuts;
  for (std::size_t i = 0; i < 12; ++i) {
    Bytes one = bytesOf({0, 0, 1, 0x06, 0x05, 0x01, 0xAA, 0x80, 0, 0, 1, 0x41, 0x88});  // SEI, slice
    one.resize(600 + i * 37, static_cast<std::byte>(0x20 + i));
    pictures.push_back(one);
    // PES packets that begin inside a picture, and inside what comes before the
    // slice: a walk that starts there finds the slice, and may not believe it.
    for (const std::size_t at : {std::size_t{0}, std::size_t{4}, std::size_t{300}}) {
      if (at != 0 || i == 0) cuts.push_back(stream.size() + at);
    }
    add(stream, one);
  }
  cuts.push_back(stream.size());
  for (std::size_t i = 0; i + 1 < cuts.size(); ++i) {
    mux.write(kPid, ts::pes(0xE0, kFirst + i, std::nullopt, std::span(stream).subspan(cuts[i], cuts[i + 1] - cuts[i])));
  }
  ts::MemoryReader file(mux.take());
  UnitReader units(file, {0, 188, 0, false}, kPid, MediaCodec::H264);
  for (std::uint64_t at = 188; at < file.size() / 2; at += 188) {
    units.start(at, std::nullopt, 0);
    Unit unit;
    bool right = units.next(unit) == WalkOk;
    const auto first = std::ranges::find_if(pictures, [&](const Bytes& one) { return std::ranges::equal(one, unit.bytes); });
    right = right && first != pictures.end();
    std::size_t count = 1;
    while (units.next(unit) == WalkOk) ++count;
    expect(right && count == static_cast<std::size_t>(pictures.end() - first), "a walk from anywhere starts with a whole picture");
  }
  // Up to a place, and the unit that is open there ends there.
  units.start(0, std::nullopt, 0, 188 * 20);
  Unit unit;
  std::size_t count = 0;
  while (units.next(unit) == WalkOk) ++count;
  expect(count > 2 && count < 12, "a walk ends where it is told to");
}

void aUnitHasALimit() {
  for (const MediaCodec codec : {MediaCodec::Unknown, MediaCodec::H264}) {
    ts::Mux mux;
    mux.write(kPid, ts::pes(0xE0, kFirst, std::nullopt, Bytes(9U << 20U, std::byte{0x42})));
    ts::MemoryReader file(mux.take());
    UnitReader units(file, {0, 188, 0, false}, kPid, codec);
    units.start(0, std::nullopt, 0);
    Unit unit;
    const WalkStatus first = units.next(unit);
    // What has no start code is no picture, and is not kept.
    expect(codec == MediaCodec::H264 ? first == WalkEnd : first == WalkLimit && units.next(unit) == WalkLimit,
           "a unit is not put together without end");
  }
}

// In a recording with a few bytes missing, the first jump to a place behind
// them failed in the native player, and the rest of the film played in mpv.
void seeksStartAtThePacketAndNotOnAGrid() {
  Film film;
  film.show(40);
  for (const int change : {-77, 50}) {
    Bytes file = film.file;
    const auto at = file.begin() + static_cast<std::ptrdiff_t>(film.starts[5] + 250);
    if (change < 0) {
      file.erase(at, at - change);
    } else {
      file.insert(at, static_cast<std::size_t>(change), std::byte{0xAA});
    }
    const auto got = play(file, 23);
    expect(allPictures(film, got, 20), "a seek behind missing or extra bytes starts on its key frame");
  }
}

// Some multiplexers let a PES header run over two packets. The picture behind it
// was not shown, and those that are predicted from it were damaged.
void aPesHeaderMayRunOverPackets() {
  for (const std::size_t first : {1U, 5U, 8U, 9U, 13U}) {
    Film film;
    film.show(4);
    film.pictures.push_back(picture(4, false));
    const Bytes pes = ts::pes(0xE0, kFirst + 4 * kPicture, kFirst + 4 * kPicture, film.pictures.back());
    // The first packet has room for `first` bytes of it.
    Bytes opening = bytesOf({0x47, 0x40U | kPid >> 8U, kPid & 0xFFU, 0x30U | film.mux.nextCounter(kPid),
                             static_cast<unsigned>(183 - first), 0});
    opening.resize(188 - first, std::byte{0xFF});
    opening.insert(opening.end(), pes.begin(), pes.begin() + static_cast<std::ptrdiff_t>(first));
    add(film.file, opening);
    ts::Mux rest;
    rest.restartCounter(kPid, static_cast<std::uint8_t>(film.mux.nextCounter(kPid) + 1));
    rest.write(kPid, std::span(pes).subspan(first));
    Bytes packets = rest.take();
    packets[1] &= std::byte{0xBF};  // it starts no PES
    film.mux.restartCounter(kPid, rest.nextCounter(kPid));
    add(film.file, packets);
    film.show(6);
    expect(allPictures(film, play(film.file)), "a PES header over two packets loses nothing");
  }
}

// One wrong byte in the header of a picture also took the picture before it,
// which was whole.
void aDamagedPesHeaderCostsItsOwnPicture() {
  Film film;
  film.show(20);
  Bytes file = film.file;
  // The start code prefix of the PES, behind 4 bytes of packet header and 8 of
  // adaptation field with the clock.
  file[film.starts[7] + 4 + 8 + 2] = std::byte{0x55};
  const auto got = play(file);
  bool right = got.size() == 19;
  for (std::size_t i = 0; right && i < got.size(); ++i) right = isPicture(film, got[i], i < 7 ? i : i + 1);
  expect(right, "a PES header that makes no sense costs one picture");
}

// Where packets were lost right behind a start code, the next picture was glued
// to the damaged one: one picture less, and a decoder that was given two at once.
void everyStartCodeCounts() {
  Film film;
  film.show(5);
  ts::Mux mux;
  mux.restartCounter(kPid, film.mux.nextCounter(kPid));
  // A start code and nothing behind it, then the next picture.
  Bytes cut = picture(5, false);
  add(cut, bytesOf({0, 0, 1}));
  film.pictures.push_back(picture(5, false));
  mux.write(kPid, ts::pes(0xE0, kFirst + 5 * kPicture, std::nullopt, cut));
  Bytes next = bytesOf({0, 0, 1, 0x41, 0x88});
  next.resize(700, std::byte{0x77});
  mux.write(kPid, ts::pes(0xE0, kFirst + 6 * kPicture, std::nullopt, next));
  film.pictures.push_back(next);
  add(film.file, mux.take());
  const auto got = play(film.file);
  expect(got.size() == 7 && isPicture(film, got[5], 5) && isPicture(film, got[6], 6),
         "a start code right behind a start code starts a picture");
}

// The units of a stream that is one picture, as a decoder gets them.
std::vector<Bytes> unitsOf(const Bytes& stream, MediaCodec codec) {
  ts::Mux mux;
  mux.write(kPid, ts::pes(0xE0, kFirst, std::nullopt, stream));
  ts::MemoryReader file(mux.take());
  UnitReader units(file, {0, 188, 0, false}, kPid, codec);
  units.start(0, std::nullopt, 0);
  std::vector<Bytes> all;
  Unit unit;
  while (units.next(unit) == WalkOk) {
    all.emplace_back(decoderBytes(unit.bytes, unit.nals));
    copyForDecoder(unit.bytes, unit.nals, all.back());
  }
  return all;
}

void decodersGetLengthsForStartCodes() {
  const auto is = [](const std::vector<Bytes>& got, std::initializer_list<unsigned> want) {
    return got.size() == 1 && got[0] == bytesOf(want);
  };
  expect(is(unitsOf(bytesOf({0, 0, 0, 1, 0x67, 0x42, 0xC0, 0x0D, 0, 0, 1, 0x68, 0xCE, 0x0F, 0xC8, 0, 0, 0, 1, 0x65, 0x88, 0x80, 0x10, 0x22}), MediaCodec::H264),
            {0, 0, 0, 4, 0x67, 0x42, 0xC0, 0x0D, 0, 0, 0, 4, 0x68, 0xCE, 0x0F, 0xC8, 0, 0, 0, 5, 0x65, 0x88, 0x80, 0x10, 0x22}),
         "start codes of three and four bytes become lengths of four");
  expect(is(unitsOf(bytesOf({0, 0, 0, 1, 0x40, 0x01, 0x0C, 0, 0, 0, 1, 0x26, 0x01, 0xAF}), MediaCodec::Hevc),
            {0, 0, 0, 3, 0x40, 0x01, 0x0C, 0, 0, 0, 3, 0x26, 0x01, 0xAF}),
         "HEVC is framed in the same way");
  expect(is(unitsOf(bytesOf({0, 0, 1, 0x67, 0xAA, 0, 0, 0, 0, 1, 0x65, 0x88, 0xBB, 0, 0}), MediaCodec::H264),
            {0, 0, 0, 2, 0x67, 0xAA, 0, 0, 0, 3, 0x65, 0x88, 0xBB}),
         "zeros behind a NAL unit belong to none");
  // An empty NAL unit once ended the sample before its slice, while the scan
  // still said that it is a key frame.
  expect(is(unitsOf(bytesOf({0, 0, 1, 0x09, 0xF0, 0, 0, 1, 0, 0, 1, 0x65, 0x88, 0x80}), MediaCodec::H264),
            {0, 0, 0, 2, 0x09, 0xF0, 0, 0, 0, 3, 0x65, 0x88, 0x80}),
         "an empty NAL unit is none, and what is behind it stays");
  expect(unitsOf(bytesOf({0x67, 0x42, 0xC0, 0x0D}), MediaCodec::H264).empty(), "without a start code there is no unit");
}

// Fails or stops in the read it is told to.
class Faulty final : public SeekableByteReader {
 public:
  explicit Faulty(Bytes bytes) : bytes_(std::move(bytes)) {}
  std::uint64_t size() const noexcept override { return bytes_.size(); }
  bool readAt(std::uint64_t offset, std::span<std::byte> into) noexcept override {
    const int number = reads++;
    if (stopped) readAfterStop = true;
    if (number == stopIn) stopped = true;
    if (number == failIn) return false;
    if (badByte >= offset && badByte - offset < into.size()) return false;
    std::copy_n(bytes_.begin() + static_cast<std::ptrdiff_t>(offset), into.size(), into.begin());
    bytes += into.size();
    return true;
  }
  int reads{0};
  std::uint64_t bytes{0};
  int failIn{-1};
  int stopIn{-1};
  std::uint64_t badByte{UINT64_MAX};
  bool stopped{false};
  bool readAfterStop{false};

 private:
  Bytes bytes_;
};

void aCallCanBeMadeAgain() {
  Film film;
  film.show(200);  // four windows
  // With every packet sent twice, one of them is now and then in another window.
  // A packet of nobody in front makes windows end between two that are equal.
  Bytes twice = bytesOf({0x47, 0x1F, 0xFF, 0x10});
  twice.resize(188, std::byte{0xFF});
  for (std::size_t at = 0; at < film.file.size(); at += 188) {
    for (int i = 0; i < 2; ++i) twice.insert(twice.end(), film.file.begin() + static_cast<std::ptrdiff_t>(at), film.file.begin() + static_cast<std::ptrdiff_t>(at + 188));
  }
  for (const bool stop : {false, true}) {
    for (int run = 0; run < 16; ++run) {
      const int at = run / 2;
      Faulty file(run % 2 == 0 ? film.file : twice);
      (stop ? file.stopIn : file.failIn) = at;
      const CancellationToken token{&file.stopped, [](const void* flag) noexcept { return *static_cast<const bool*>(flag); }};
      UnitReader units(file, {0, 188, 0, false}, kPid, MediaCodec::H264);
      units.start(0, std::nullopt, 0);
      std::size_t count = 0;
      int again = 0;
      bool right = true;
      for (Unit unit;;) {
        const WalkStatus status = units.next(unit, token);
        if (status == WalkEnd) break;
        if (status) {
          right = right && status == (stop ? WalkCancelled : WalkReadFailed) && ++again == 1;
          if (!right) break;
          file.stopped = false;
          continue;
        }
        Bytes bytes(decoderBytes(unit.bytes, unit.nals));
        copyForDecoder(unit.bytes, unit.nals, bytes);
        right = right && bytes == forDecoder(film.pictures[count]);
        ++count;
      }
      // A failed read is tried once more with less, so that one may not show.
      expect(right && count == 200 && !file.readAfterStop && (again == 1 || !stop || at >= file.reads), "a call goes on where it failed or was stopped");
    }
  }
  // Nobody reads for somebody who has left: not at the open, not in a seek.
  for (int at = 0, last = 1; at < last; ++at) {
    const auto file = std::make_shared<Faulty>(film.file);
    file->stopIn = at;
    const CancellationToken token{&file->stopped, [](const void* flag) noexcept { return *static_cast<const bool*>(flag); }};
    const auto opened = prepareMpegTs(file, "units.ts", {}, token);
    MediaSourceOpenStatus status = opened.status;
    if (opened.asset) status = opened.asset->planGeneration({150 * static_cast<std::int64_t>(kPicture), kTimestampHz}, MediaSeekMode::Accurate, token).status;
    last = file->stopped ? at + 2 : 0;
    expect(!file->readAfterStop && (!file->stopped || status == MediaSourceOpenStatus::Cancelled), "a caller who stops gets no more reads");
  }
  {
    Faulty file(film.file);
    bool stopped = false;
    const CancellationToken token{&stopped, [](const void* flag) noexcept { return *static_cast<const bool*>(flag); }};
    UnitReader units(file, {0, 188, 0, false}, kPid, MediaCodec::H264);
    units.start(0, std::nullopt, 0);
    Unit unit;
    const bool first = units.next(unit, token) == WalkOk;
    stopped = true;
    expect(first && units.next(unit, token) == WalkCancelled, "a stop counts although the next unit is in memory");
  }
  // What lies before a place that cannot be read is still given.
  Faulty file(film.file);
  file.badByte = film.starts[150] + 500;
  UnitReader units(file, {0, 188, 0, false}, kPid, MediaCodec::H264);
  units.start(0, std::nullopt, 0);
  std::size_t count = 0;
  Unit unit;
  WalkStatus status = WalkOk;
  while ((status = units.next(unit)) == WalkOk) ++count;
  expect(status == WalkReadFailed && count >= 149, "only what is at a bad place is lost");
}

void seeksReadLittle() {
  // 100 seconds, of which a seek may not read more than a few. The bitrate is
  // anything but even.
  Film film;
  film.show(1000, 300);
  film.show(900, 6000);
  film.show(600, 900);
  auto file = std::make_shared<Faulty>(film.file);
  const auto opened = prepareMpegTs(file, "units.ts", {});
  expect(opened.asset != nullptr, "a long film opens");
  if (!opened.asset) return;
  int most = 0;
  for (const std::int64_t at : {2'499, 1, 1'234, 617, 2'000}) {
    file->reads = 0;
    const auto plan = opened.asset->planGeneration({at * static_cast<std::int64_t>(kPicture), kTimestampHz}, MediaSeekMode::Accurate);
    most = std::max(most, file->reads);
    const auto start = plan.plan ? mediaTimeToTicks(plan.plan->actualDecodeStart, kTimestampHz, 1, TickRounding::Exact) : std::nullopt;
    expect(start == at / 10 * 10 * static_cast<std::int64_t>(kPicture), "a seek lands on the last key frame before it");
  }
  std::printf("at most %d reads for a seek in %zu KB\n", most, film.file.size() / 1024);
  expect(most <= 8, "a seek finds its place by the clock in a few reads");
  // Far behind the end there is the last key frame, and no search for more.
  file->reads = 0;
  const auto behind = opened.asset->planGeneration({1'000'000, 1}, MediaSeekMode::Accurate);
  expect(behind.plan && mediaTimeToTicks(behind.plan->actualDecodeStart, kTimestampHz, 1, TickRounding::Exact) == 2'490 * static_cast<std::int64_t>(kPicture) &&
             file->reads <= 8,
         "a target behind the end costs no more");

  // A key frame every 40 seconds: going back to it reads nothing twice, and
  // nothing far behind the target.
  Film rare(1000);
  rare.show(2500, 3000);
  const auto slow = std::make_shared<Faulty>(rare.file);
  const auto asset = prepareMpegTs(slow, "units.ts", {}).asset;
  expect(asset != nullptr, "a film with few key frames opens");
  if (!asset) return;
  slow->bytes = 0;
  const auto late = asset->planGeneration({1'900 * static_cast<std::int64_t>(kPicture), kTimestampHz}, MediaSeekMode::Accurate);
  const auto start = late.plan ? mediaTimeToTicks(late.plan->actualDecodeStart, kTimestampHz, 1, TickRounding::Exact) : std::nullopt;
  const std::uint64_t needed = rare.starts[1'900] - rare.starts[1'000];
  expect(start == 1'000 * static_cast<std::int64_t>(kPicture), "a seek goes back as far as it must");
  // It doubles its steps, so up to twice the way, and the clocks it looked at.
  expect(slow->bytes < needed * 5 / 2, "and reads little more than lies between");
  slow->bytes = 0;
  static_cast<void>(asset->planGeneration({1'020 * static_cast<std::int64_t>(kPicture), kTimestampHz}, MediaSeekMode::Accurate));
  expect(slow->bytes < (rare.starts[1'200] - rare.starts[1'000]), "a seek stops behind its target");
}

// Most broadcasts of H.264 have one IDR picture or none, and say by a recovery
// point where decoding can start. Every seek went back to the IDR picture, and
// the whole film to there was decoded first; without one, mpv played the file.
// A stream that was copied out of an MP4 has no parameter sets there.
void seeksStartAtRecoveryPoints() {
  const Bytes key = picture(0, true);
  const Bytes sets(key.begin() + 6, key.begin() + 6 + 38);  // behind the delimiter
  const auto marked = [&](std::initializer_list<unsigned> message, bool withSets = true) {
    Bytes unit = bytesOf({0, 0, 0, 1, 0x09, 0xF0});
    if (withSets) add(unit, sets);
    add(unit, bytesOf({0, 0, 1, 0x06}));
    add(unit, bytesOf(message));
    add(unit, bytesOf({0, 0, 1, 0x41, 0x88, 0x42, 0x42}));
    return unit;
  };
  ts::Mux mux;
  mux.tables(kPid, {{0x1B, kPid}});
  for (std::uint64_t i = 0; i < 60; ++i) {
    const Bytes unit = i == 0    ? picture(0, true)
                       : i == 20 ? marked({0x06, 0x01, 0xC4, 0x80})                          // a recovery point
                       : i == 30 ? marked({0x05, 0x02, 0xAA, 0xBB, 0x06, 0x01, 0xC4, 0x80})  // one behind another message
                       : i == 35 ? marked({0x06, 0x01, 0xC4, 0x80}, false)
                       : i == 40 ? marked({0x06, 0x02, 0x34, 0x40, 0x80})                    // five pictures ahead
                       : i == 50 ? marked({0xFF, 0x06, 0x01, 0xC4, 0x80})                    // message 261 is something else
                                 : picture(i, false);
    const std::uint64_t pts = kFirst + i * kPicture;
    mux.write(kPid, ts::pes(0xE0, pts, std::nullopt, unit), pts - 63'000);
  }
  const auto opened = prepareMpegTs(std::make_shared<ts::MemoryReader>(mux.take()), "units.ts", {});
  for (const auto& [target, start] : {std::pair{10, 0}, {25, 20}, {34, 30}, {39, 35}, {45, 35}, {59, 35}}) {
    const auto plan = opened.asset ? opened.asset->planGeneration({target * static_cast<std::int64_t>(kPicture), kTimestampHz}, MediaSeekMode::Accurate) : MpegTsPlanOutcome{};
    expect(plan.plan && mediaTimeToTicks(plan.plan->actualDecodeStart, kTimestampHz, 1, TickRounding::Exact) == start * static_cast<std::int64_t>(kPicture),
           "a seek starts at the last recovery point");
  }
}

// A recording that was begun or cut between two key pictures has sound before its
// first one, and pictures that nobody can decode. Nobody was given that sound, and
// every seek to there was refused, also the one to 0: the file went to mpv. An
// exact seek gives the sound from its target now, and the picture comes later.
Bytes lateKeyRecording(std::uint64_t pictures, std::uint64_t firstKey, bool undecodable) {
  constexpr std::uint16_t kSound{0x101};
  ts::Mux mux;
  mux.tables(kPid, {{0x1B, kPid}, {0x0F, kSound}});
  Bytes frame = bytesOf({0xFF, 0xF1, 0x4C, 0x80, 0x0C, 0x9F, 0xFC});  // 100 bytes of ADTS
  frame.resize(100, std::byte{0x55});
  for (std::uint64_t i = 0; i < pictures; ++i) {
    const std::uint64_t pts = kFirst + i * kPicture;
    const bool key = i >= firstKey && (i - firstKey) % 10 == 0;
    const bool shown = i >= firstKey || undecodable;
    if (shown) mux.write(kPid, ts::pes(0xE0, pts, std::nullopt, picture(i, key)), pts - 63'000, key);
    mux.write(kSound, ts::pes(0xC0, pts, std::nullopt, frame), shown ? std::nullopt : std::optional(pts - 63'000));
  }
  return mux.take();
}

void soundBeforeTheFirstPictureIsPlayed() {
  for (const bool undecodable : {false, true}) {
    const std::string kind = undecodable ? " (pictures without a start)" : " (no pictures)";
    const auto opened = prepareMpegTs(std::make_shared<ts::MemoryReader>(lateKeyRecording(60, 25, undecodable)), "units.ts", {});
    expect(opened.asset != nullptr, ("such a recording opens" + kind).c_str());
    if (!opened.asset) continue;
    // Where the plan starts, and the first sound it gives, both in pictures.
    const auto seek = [&](std::int64_t target, MediaSeekMode mode) {
      const auto plan = opened.asset->planGeneration({target * static_cast<std::int64_t>(kPicture), kTimestampHz}, mode);
      const auto cursor = plan.plan ? opened.asset->makeAudioCursor(*plan.plan) : nullptr;
      const auto pictures = [](MediaTime time) {
        return mediaTimeToTicks(time, kTimestampHz, 1, TickRounding::Exact).value_or(-1) / static_cast<std::int64_t>(kPicture);
      };
      if (!cursor) return std::pair<std::int64_t, std::int64_t>{-1, -1};
      expect(plan.plan->firstPicture == (target < 25), ("a plan says whether its picture is the first" + kind).c_str());
      const auto read = cursor->readNext();
      const auto* sample = std::get_if<MpegTsCompressedSample>(&read);
      return std::pair{pictures(plan.plan->actualDecodeStart), sample ? pictures(sample->presentationTime) : -1};
    };
    using Found = std::pair<std::int64_t, std::int64_t>;
    expect(seek(0, MediaSeekMode::Accurate) == Found{25, 0}, ("it plays from where the file begins" + kind).c_str());
    expect(seek(12, MediaSeekMode::Accurate) == Found{25, 0}, ("a seek before the first picture finds its sound" + kind).c_str());
    expect(seek(24, MediaSeekMode::Accurate) == Found{25, 0}, ("so does one just before it" + kind).c_str());
    expect(seek(25, MediaSeekMode::Accurate).first == 25, ("one to the first picture starts at it" + kind).c_str());
    expect(seek(12, MediaSeekMode::KeyFrame).first == 25, ("a seek to a key picture goes to it" + kind).c_str());
    const auto [start, sound] = seek(40, MediaSeekMode::Accurate);
    expect(start == 35 && sound >= 35 && sound <= 40, ("any other seek starts the sound with the picture" + kind).c_str());
  }
  const auto none = prepareMpegTs(std::make_shared<ts::MemoryReader>(lateKeyRecording(60, 1000, true)), "units.ts", {});
  expect(!none.asset || !none.asset->planGeneration({0, kTimestampHz}, MediaSeekMode::Accurate).plan, "no key picture at all is refused");
}

// One lost packet ended the native player. What it costs depends on what it hit:
// a picture that nothing refers to is left out, and when one that others need is
// missing altogether, the next one says so, since no decoder of H.264 does.
void lostPacketsSayWhatTheyCost() {
  constexpr std::size_t kPictures{20};
  const auto referred = [](std::size_t i) { return i % 2 == 0; };
  // The packets of each picture, with `frame_num` as in a real stream.
  std::vector<Bytes> packets[kPictures];
  ts::Mux mux;
  mux.tables(kPid, {{0x1B, kPid}});
  const Bytes tables = mux.take();
  for (std::size_t i = 0; i < kPictures; ++i) {
    Bytes unit = picture(i, i == 0);
    if (i > 0) {
      const std::size_t slice = unit.size() - 902;
      unit[slice] = static_cast<std::byte>(referred(i) ? 0x41 : 0x01);
      unit[slice + 1] = static_cast<std::byte>(0xE1 | ((i + 1) / 2 & 0xFU) << 1U);
    }
    const std::uint64_t pts = kFirst + i * kPicture;
    mux.write(kPid, ts::pes(0xE0, pts, std::nullopt, unit), pts - 63'000, i == 0);
    const Bytes all = mux.take();
    for (std::size_t at = 0; at < all.size(); at += 188) packets[i].emplace_back(all.begin() + static_cast<std::ptrdiff_t>(at), all.begin() + static_cast<std::ptrdiff_t>(at + 188));
  }
  struct Seen {
    std::size_t pictures{0};
    std::vector<std::size_t> afterMissing;  // pictures that say that one is missing
  };
  // `numbered` corrects the counters, as if the film had been made like that.
  const auto watch = [&](const std::function<bool(std::size_t, std::size_t)>& lost, bool numbered = false) {
    Bytes file = tables;
    std::optional<unsigned> counter;
    for (std::size_t i = 0; i < kPictures; ++i) {
      for (std::size_t n = 0; n < packets[i].size(); ++n) {
        if (lost(i, n)) continue;
        Bytes packet = packets[i][n];
        if (numbered) {
          counter = counter ? (*counter + 1) & 0xFU : std::to_integer<unsigned>(packet[3]) & 0xFU;
          packet[3] = packet[3] & std::byte{0xF0} | static_cast<std::byte>(*counter);
        }
        add(file, packet);
      }
    }
    Seen seen;
    const auto opened = prepareMpegTs(std::make_shared<ts::MemoryReader>(std::move(file)), "units.ts", {});
    const auto plan = opened.asset ? opened.asset->planGeneration({0, kTimestampHz}, MediaSeekMode::Accurate) : MpegTsPlanOutcome{};
    const auto cursor = plan.plan ? opened.asset->makeVideoCursor(*plan.plan) : nullptr;
    while (cursor) {
      const auto read = cursor->readNext();
      const auto* sample = std::get_if<MpegTsCompressedSample>(&read);
      if (!sample) break;
      ++seen.pictures;
      if (sample->referenceMissing) {
        seen.afterMissing.push_back(static_cast<std::size_t>(mediaTimeToTicks(sample->presentationTime, kTimestampHz, 1, TickRounding::Exact).value_or(0)) / kPicture);
      }
    }
    return seen;
  };
  const auto is = [](const Seen& seen, std::size_t pictures, const std::vector<std::size_t>& afterMissing) {
    return seen.pictures == pictures && seen.afterMissing == afterMissing;
  };
  expect(packets[6].size() > 4, "a picture is several packets");
  expect(is(watch([](std::size_t, std::size_t) { return false; }), 20, {}), "nothing is missing in a whole film");
  expect(is(watch([](std::size_t i, std::size_t n) { return i == 7 && n == 2; }), 19, {}), "a broken picture that nothing refers to is left out");
  expect(is(watch([&](std::size_t i, std::size_t n) { return i == 7 && n + 1 == packets[7].size(); }), 19, {}), "also if its end is missing");
  expect(is(watch([](std::size_t i, std::size_t n) { return i == 8 && n == 2; }), 20, {}), "a broken one that others need is for the decoder to judge");
  expect(is(watch([](std::size_t i, std::size_t) { return i == 7; }), 19, {}), "one that nothing refers to may be missing");
  expect(is(watch([](std::size_t i, std::size_t) { return i == 8; }), 18, {9}), "the picture after a missing one says so, and the one before may have lost its end");
  expect(is(watch([](std::size_t i, std::size_t) { return i >= 7 && i <= 11; }), 15, {12}), "also after several");
  expect(is(watch([](std::size_t i, std::size_t) { return i == 8; }, true), 19, {}), "odd numbers alone say nothing: some encoders write them");
}

// A time stamp that is damaged does not end the search for the key frame.
void oneWrongTimeEndsNoSearch() {
  Film film(30);
  film.show(200);
  // The first of its five bytes, behind 4 of the packet, 8 of adaptation field
  // and 9 of the PES header: three hours later.
  film.file[film.starts[143] + 21] = std::byte{0x23};
  const auto opened = prepareMpegTs(std::make_shared<ts::MemoryReader>(film.file), "units.ts", {});
  const auto plan = opened.asset ? opened.asset->planGeneration({155 * static_cast<std::int64_t>(kPicture), kTimestampHz}, MediaSeekMode::Accurate) : MpegTsPlanOutcome{};
  expect(plan.plan && mediaTimeToTicks(plan.plan->actualDecodeStart, kTimestampHz, 1, TickRounding::Exact) == 150 * static_cast<std::int64_t>(kPicture),
         "a picture with a wrong time does not end a seek");
}

// Sound that the end of the file cuts off is not handed out.
void soundThatIsCutOffIsLeftOut() {
  ts::Mux mux;
  Bytes sound(1000, std::byte{0x42});
  for (std::uint64_t i = 0; i < 3; ++i) mux.write(kPid, ts::pes(0xC0, kFirst + i * 1920, std::nullopt, sound));
  Bytes bytes = mux.take();
  const auto count = [](Bytes from) {
    ts::MemoryReader file(std::move(from));
    UnitReader units(file, {0, 188, 0, false}, kPid, MediaCodec::Unknown);
    units.start(0, std::nullopt, 0);
    std::size_t found = 0;
    Unit unit;
    while (units.next(unit) == WalkOk) found += unit.bytes.size() == 1000 ? 1 : 100;
    return found;
  };
  expect(count(bytes) == 3, "sound that is all there is given");
  bytes.resize(bytes.size() - 188);
  expect(count(bytes) == 2, "sound that the end of the file cuts off is not");
}

}  // namespace

int main() {
  packetsThatDoNotCountAreInNoUnit();
  seeksStartAtThePacketAndNotOnAGrid();
  aCounterAloneIsNoRepeat();
  aWalkStartsOver();
  unitsKnowTheirTimeAndKind();
  aWalkThatStartsAnywhereGivesWholePictures();
  aUnitHasALimit();
  aPesHeaderMayRunOverPackets();
  aDamagedPesHeaderCostsItsOwnPicture();
  everyStartCodeCounts();
  decodersGetLengthsForStartCodes();
  aCallCanBeMadeAgain();
  seeksReadLittle();
  oneWrongTimeEndsNoSearch();
  seeksStartAtRecoveryPoints();
  lostPacketsSayWhatTheyCost();
  soundBeforeTheFirstPictureIsPlayed();
  soundThatIsCutOffIsLeftOut();
  if (failures == 0) std::puts("transport stream units: all good");
  return failures == 0 ? 0 : 1;
}
