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

// Pictures with a key frame every ten, one to a PES.
struct Film {
  ts::Mux mux;
  std::vector<Bytes> pictures;
  std::vector<std::size_t> starts;  // of the PES in the file
  Bytes file;
  Film() { mux.tables(kPid, {{0x1B, kPid}}); }

  void show(std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) {
      const std::size_t number = pictures.size();
      pictures.push_back(picture(number, number % 10 == 0));
      const std::uint64_t pts = kFirst + number * kPicture;
      starts.push_back(file.size() + tables_);
      const Bytes pes = ts::pes(0xE0, pts, std::nullopt, pictures.back());
      mux.write(kPid, pes, pts - 63'000, number % 10 == 0);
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
    return true;
  }
  int reads{0};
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
  for (const bool stop : {false, true}) {
    for (int at = 0; at < 4; ++at) {
      Faulty file(film.file);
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
      expect(right && count == 200 && !file.readAfterStop && (again == 1 || !stop), "a call goes on where it failed or was stopped");
    }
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
  // 100 seconds, of which a seek may not read more than a few.
  Film film;
  film.show(2500);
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
  expect(most <= 10, "a seek finds its place by the clock in a few reads");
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
  aPesHeaderMayRunOverPackets();
  aDamagedPesHeaderCostsItsOwnPicture();
  everyStartCodeCounts();
  decodersGetLengthsForStartCodes();
  aCallCanBeMadeAgain();
  seeksReadLittle();
  soundThatIsCutOffIsLeftOut();
  if (failures == 0) std::puts("transport stream units: all good");
  return failures == 0 ? 0 : 1;
}
