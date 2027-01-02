// Chapter readers (Matroska, MP4 chpl, QuickTime chapter track), the shared
// normalization, and the navigation arithmetic. Synthesized bytes only.
#include "media/chapters.hpp"
#include "media/matroska_subtitles.hpp"
#include "media/mp4_subtitles.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "support/ebml_builder.hpp"
#include "support/expect.hpp"

namespace {

using namespace wam::media;
using chapters::Chapter;
constexpr std::int64_t kSecond = 1'000'000'000;

// ---------------------------------------------------------------------------
// Titles and normalization.

void testSanitizeTitle() {
  expect(chapters::sanitizeTitle("Plain") == "Plain", "ASCII passes");
  expect(chapters::sanitizeTitle("Caf\xC3\xA9 \xE7\xAB\xA0") == "Caf\xC3\xA9 \xE7\xAB\xA0",
         "valid UTF-8 passes unchanged");
  expect(chapters::sanitizeTitle("a\xFF" "b") == "a\xEF\xBF\xBD" "b", "an invalid byte is U+FFFD");
  expect(chapters::sanitizeTitle("\xC0\xAF").find('/') == std::string::npos &&
             chapters::sanitizeTitle("\xC0\xAF").starts_with("\xEF\xBF\xBD"),
         "an overlong form is refused, never decoded to '/'");
  expect(chapters::sanitizeTitle("\xED\xA0\x80") .find("\xED\xA0\x80") == std::string::npos,
         "an encoded surrogate is refused");
  expect(chapters::sanitizeTitle("x\xE2\x82") == "x\xEF\xBF\xBD", "a truncated sequence is U+FFFD");
  expect(chapters::sanitizeTitle("  one\ntwo\t ") == "one two", "controls become spaces, ends trimmed");
  expect(chapters::sanitizeTitle(std::string("ab\0cd", 5)) == "ab", "NUL ends the title");
  expect(chapters::sanitizeTitle("\xEF\xBB\xBFHi") == "Hi", "a UTF-8 BOM is dropped");
  // UTF-16 with a byte-order mark, both orders, with a surrogate pair (U+1F600).
  expect(chapters::sanitizeTitle(std::string("\xFE\xFF\x00H\x00i\xD8\x3D\xDE\x00", 10)) ==
             "Hi\xF0\x9F\x98\x80",
         "UTF-16BE with a pair decodes");
  expect(chapters::sanitizeTitle(std::string("\xFF\xFEH\x00i\x00", 6)) == "Hi", "UTF-16LE decodes");
  expect(chapters::sanitizeTitle(std::string("\xFE\xFF\x00H\x00\x00\x7F", 7)) == "H",
         "a NUL ends UTF-16 before any odd trailing byte is reported");
  expect(chapters::sanitizeTitle(std::string("\xFE\xFF\xDC\x00", 4)) == "\xEF\xBF\xBD",
         "a lone UTF-16 surrogate is U+FFFD");
  const std::string longTitle(2000, 'x');
  expect(chapters::sanitizeTitle(longTitle).size() == chapters::kMaximumTitleBytes, "titles are capped");
  std::string wide;
  for (int i = 0; i < 400; ++i) wide += "\xE7\xAB\xA0";  // 3 bytes each
  const std::string cut = chapters::sanitizeTitle(wide);
  expect(cut.size() <= chapters::kMaximumTitleBytes && cut.size() % 3 == 0,
         "the cap falls on a character boundary");
}

void testFinalize() {
  std::vector<Chapter> list{{5 * kSecond, "b"}, {-1, "neg"}, {0, "a"},
                            {5 * kSecond, "dup"}, {20 * kSecond, "late"}};
  chapters::finalizeChapters(&list, 10 * kSecond);
  expect(list.size() == 2 && list[0].title == "a" && list[1].title == "b",
         "sorted, negative and past-duration dropped, first title of a duplicate start kept");
  std::vector<Chapter> many(5000);
  for (std::size_t i = 0; i < many.size(); ++i) many[i].startNanoseconds = static_cast<std::int64_t>(i);
  chapters::finalizeChapters(&many);
  expect(many.size() == chapters::kMaximumChapters, "the count is capped");
}

// ---------------------------------------------------------------------------
// Navigation.

void testNavigationCases() {
  const std::vector<double> none;
  expect(chapters::chapterIndexAt(none, 3) == -1, "empty: no chapter");
  expect(chapters::nextChapterIndex(none, 3) == -1, "empty: no next");
  expect(chapters::previousChapterIndex(none, 3) == -1, "empty: no previous");

  const std::vector<double> starts{2, 10, 30};
  expect(chapters::chapterIndexAt(starts, 1) == -1, "before the first chapter");
  expect(chapters::chapterIndexAt(starts, 2) == 0, "exactly at a start is that chapter");
  expect(chapters::chapterIndexAt(starts, 9.99) == 1, "within the tolerance before a start counts as it");
  expect(chapters::chapterIndexAt(starts, 9.9) == 0, "outside the tolerance does not");
  expect(chapters::chapterIndexAt(starts, 1e9) == 2, "after the last start is the last chapter");
  expect(chapters::chapterIndexAt(starts, std::nan("")) == -1, "NaN is no chapter");
  expect(chapters::nextChapterIndex(starts, 1) == 0, "before the first, next is the first");
  expect(chapters::nextChapterIndex(starts, 10) == 2, "at a start, next is the one after");
  expect(chapters::nextChapterIndex(starts, 9.98) == 2, "a hair short of a start, next skips it");
  expect(chapters::nextChapterIndex(starts, 30) == -1, "the last chapter has no next");
  expect(chapters::previousChapterIndex(starts, 1) == -1, "before the first, nothing earlier");
  expect(chapters::previousChapterIndex(starts, 11) == 0, "early in a chapter goes back one");
  expect(chapters::previousChapterIndex(starts, 12.5) == 1, "past 2 s restarts the chapter");
  expect(chapters::previousChapterIndex(starts, 12) == 0, "exactly 2 s still goes back");
  expect(chapters::previousChapterIndex(starts, 3) == 0, "early in the first restarts the first");
}

// Property: for random sorted lists and positions, the answers agree with a
// brute-force reading of the rule.
void testNavigationProperties() {
  std::mt19937 random(20261129);
  std::uniform_real_distribution<double> unit(0.0, 1.0);
  const double tol = chapters::kStartToleranceSeconds;
  for (int round = 0; round < 2000; ++round) {
    std::vector<double> starts;
    const int count = static_cast<int>(unit(random) * 12);
    double t = unit(random) * 5;
    for (int i = 0; i < count; ++i) {
      starts.push_back(t);
      t += 0.2 + unit(random) * 20;
    }
    const double horizon = t + 5;
    std::vector<double> probes{-1, 0, horizon};
    for (double s : starts) {
      probes.push_back(s);
      probes.push_back(s - tol / 2);
      probes.push_back(s + 2.0);
      probes.push_back(s + 2.01);
    }
    for (int i = 0; i < 20; ++i) probes.push_back(unit(random) * horizon);
    for (double p : probes) {
      int expectIndex = -1;
      for (int i = 0; i < count; ++i)
        if (starts[i] <= p + tol) expectIndex = i;
      const int index = chapters::chapterIndexAt(starts, p);
      expect(index == expectIndex, "chapterIndexAt matches brute force");
      const int next = chapters::nextChapterIndex(starts, p);
      expect(next == (expectIndex + 1 < count ? expectIndex + 1 : -1), "next is the chapter after the current");
      if (next >= 0) expect(starts[next] > p + tol, "next is strictly ahead");
      const int previous = chapters::previousChapterIndex(starts, p);
      if (index < 0) {
        expect(previous == -1, "no previous before the first chapter");
      } else {
        const bool restart = p - starts[index] > chapters::kPreviousRestartsAfterSeconds;
        expect(previous == (restart ? index : std::max(0, index - 1)), "previous follows the 2 s rule");
        expect(previous <= index, "previous never moves forward");
      }
    }
  }
}

// ---------------------------------------------------------------------------
// Matroska.

class MemoryReader final : public SeekableByteReader {
 public:
  explicit MemoryReader(Bytes bytes) : bytes_(std::move(bytes)) {}
  [[nodiscard]] std::uint64_t size() const noexcept override { return bytes_.size(); }
  [[nodiscard]] bool readAt(std::uint64_t offset, std::span<std::byte> out) noexcept override {
    if (offset > bytes_.size() || out.size() > bytes_.size() - offset) return false;
    std::copy_n(bytes_.begin() + static_cast<std::ptrdiff_t>(offset), out.size(), out.begin());
    return true;
  }
  Bytes bytes_;
};

Bytes text(std::string_view s) {
  Bytes out;
  for (char c : s) out.push_back(static_cast<std::byte>(c));
  return out;
}

Bytes atom(std::uint64_t startNs, std::string_view title, bool hidden = false,
           bool enabled = true, bool nested = false) {
  Bytes payload;
  append(payload, uintElement(0x73C4, startNs + 1));  // ChapterUID
  append(payload, uintElement(0x91, startNs));
  if (hidden) append(payload, uintElement(0x98, 1));
  if (!enabled) append(payload, uintElement(0x4598, 0));
  Bytes display;
  append(display, element(0x85, text(title)));
  append(display, asciiElement(0x437C, "eng"));
  append(payload, element(0x80, display));
  Bytes second;
  append(second, element(0x85, text("Second display")));
  append(payload, element(0x80, second));
  if (nested) append(payload, element(0xB6, [] {
                      Bytes inner;
                      append(inner, uintElement(0x91, 1));
                      return inner;
                    }()));
  return element(0xB6, payload);
}

Bytes edition(const std::vector<Bytes>& atoms, bool ordered = false, bool isDefault = false) {
  Bytes payload;
  if (ordered) append(payload, uintElement(0x45DD, 1));
  if (isDefault) append(payload, uintElement(0x45DB, 1));
  for (const Bytes& a : atoms) append(payload, a);
  return element(0x45B9, payload);
}

Bytes mkv(const Bytes& chaptersPayload, bool chaptersAfterCluster = false) {
  Bytes segment;
  append(segment, element(0x1549A966, uintElement(0x2AD7B1, 1'000'000)));
  Bytes track;
  append(track, uintElement(0xD7, 1));
  append(track, uintElement(0x73C5, 1));
  append(track, uintElement(0x83, 0x11));
  append(track, asciiElement(0x86, "S_TEXT/UTF8"));
  append(segment, element(0x1654AE6B, element(0xAE, track)));
  const Bytes chaptersElement = element(0x1043A770, chaptersPayload);
  if (!chaptersAfterCluster) append(segment, chaptersElement);
  append(segment, element(0x1F43B675, uintElement(0xE7, 0)));
  if (chaptersAfterCluster) append(segment, chaptersElement);
  Bytes file = ebmlHeader();
  append(file, element(0x18538067, segment));
  return file;
}

void testMatroska() {
  {
    Bytes payload;
    append(payload, edition({atom(9 * kSecond, "Finale"), atom(0, "Opening"),
                             atom(4 * kSecond, "Caf\xC3\xA9 \xE7\xAB\xA0", false, true, true),
                             atom(6 * kSecond, "Hidden", true), atom(7 * kSecond, "Off", false, false)}));
    MemoryReader reader(mkv(payload));
    const auto load = matroska::loadMatroskaChapters(reader);
    expect(load.ok && !load.deferToEngine, "a plain edition loads");
    expect(load.chapters.size() == 3, "hidden and disabled atoms are skipped, nested ones ignored");
    if (load.chapters.size() == 3) {
      expect(load.chapters[0].title == "Opening" && load.chapters[0].startNanoseconds == 0, "sorted");
      expect(load.chapters[1].title == "Caf\xC3\xA9 \xE7\xAB\xA0", "the first display's string, UTF-8 kept");
      expect(load.chapters[2].startNanoseconds == 9 * kSecond, "ChapterTimeStart is unscaled ns");
    }
  }
  {
    // The default edition wins over an earlier non-default one.
    Bytes payload;
    append(payload, edition({atom(0, "First edition")}));
    append(payload, edition({atom(kSecond, "Default edition")}, false, true));
    MemoryReader reader(mkv(payload, true));
    const auto load = matroska::loadMatroskaChapters(reader);
    expect(load.ok && load.chapters.size() == 1 && load.chapters[0].title == "Default edition",
           "the default edition is chosen, even after a Cluster");
  }
  {
    Bytes payload;
    append(payload, edition({atom(0, "Ordered")}, true));
    MemoryReader reader(mkv(payload));
    const auto load = matroska::loadMatroskaChapters(reader);
    expect(load.ok && load.deferToEngine && load.chapters.empty(), "an ordered edition defers to the engine");
  }
  {
    // Hostile: an oversized ChapterTimeStart and an empty title.
    Bytes bad;
    append(bad, element(0x91, Bytes(9, std::byte{0xFF})));
    Bytes payload;
    append(payload, edition({element(0xB6, bad), atom(kSecond, "")}));
    MemoryReader reader(mkv(payload));
    const auto load = matroska::loadMatroskaChapters(reader);
    expect(load.ok && load.chapters.size() == 1 && load.chapters[0].title.empty(),
           "an atom with an unreadable start is dropped, the rest survive");
  }
  {
    // Over the cap.
    std::vector<Bytes> atoms;
    for (int i = 0; i < 1100; ++i) atoms.push_back(atom(static_cast<std::uint64_t>(i) * kSecond, "c"));
    MemoryReader reader(mkv(edition(atoms)));
    const auto load = matroska::loadMatroskaChapters(reader);
    expect(load.ok && load.truncated && load.chapters.size() == chapters::kMaximumChapters,
           "atoms past the cap are not collected");
  }
  {
    Bytes payload;
    append(payload, edition({atom(0, "Opening"), atom(kSecond, "Two")}));
    Bytes file = mkv(payload);
    // Truncate inside the Chapters element: nothing may crash or overrun.
    for (std::size_t cut = 0; cut < file.size(); cut += 7) {
      MemoryReader reader(Bytes(file.begin(), file.begin() + static_cast<std::ptrdiff_t>(cut)));
      const auto load = matroska::loadMatroskaChapters(reader);
      expect(load.chapters.size() <= 2, "a truncated file never yields extra chapters");
    }
    MemoryReader none(mkv(Bytes{}));
    expect(matroska::loadMatroskaChapters(none).chapters.empty(), "an empty Chapters element has none");
    MemoryReader junk(text("not matroska at all"));
    expect(!matroska::loadMatroskaChapters(junk).ok, "junk is not ok");
  }
}

// ---------------------------------------------------------------------------
// MP4.

std::string u32(std::uint32_t v) {
  return {static_cast<char>(v >> 24), static_cast<char>(v >> 16), static_cast<char>(v >> 8),
          static_cast<char>(v)};
}
std::string u64(std::uint64_t v) { return u32(static_cast<std::uint32_t>(v >> 32)) + u32(static_cast<std::uint32_t>(v)); }
std::string u16(std::uint16_t v) { return {static_cast<char>(v >> 8), static_cast<char>(v)}; }
std::string box(std::string_view type, const std::string& body) {
  return u32(static_cast<std::uint32_t>(8 + body.size())) + std::string(type) + body;
}
std::string fullBox(std::string_view type, std::uint32_t versionFlags, const std::string& body) {
  return box(type, u32(versionFlags) + body);
}

std::string chpl(const std::vector<std::pair<std::uint64_t, std::string>>& entries) {
  std::string body = u32(0) + std::string(1, static_cast<char>(entries.size()));
  for (const auto& [start, title] : entries)
    body += u64(start) + std::string(1, static_cast<char>(title.size())) + title;
  return fullBox("chpl", 0x01000000, body);
}

std::string trak(std::uint32_t id, std::string_view handler, const std::string& extra,
                 const std::string& stbl) {
  const std::string tkhd = fullBox("tkhd", 1, u32(0) + u32(0) + u32(id) + std::string(60, '\0'));
  const std::string mdhd = fullBox("mdhd", 0, u32(0) + u32(0) + u32(1000) + u32(0) + u16(0x55C4) + u16(0));
  const std::string hdlr = fullBox("hdlr", 0, u32(0) + std::string(handler) + std::string(12, '\0') + "h");
  const std::string minf = box("minf", stbl);
  return box("trak", tkhd + extra + box("mdia", mdhd + hdlr + minf));
}

// A chapter text track: samples at `samplesAt`, durations in ms, texts given.
std::string chapterStbl(std::uint64_t dataOffset, const std::vector<std::uint32_t>& durations,
                        const std::vector<std::string>& samples) {
  std::string stsd = fullBox("stsd", 0, u32(1) + box("text", std::string(40, '\0')));
  std::string stts = u32(static_cast<std::uint32_t>(durations.size()));
  for (std::uint32_t d : durations) stts += u32(1) + u32(d);
  std::string stsz = u32(0) + u32(static_cast<std::uint32_t>(samples.size()));
  for (const std::string& s : samples) stsz += u32(static_cast<std::uint32_t>(s.size()));
  const std::string stsc = u32(1) + u32(1) + u32(static_cast<std::uint32_t>(samples.size())) + u32(1);
  const std::string stco = u32(1) + u32(static_cast<std::uint32_t>(dataOffset));
  return box("stbl", stsd + fullBox("stts", 0, stts) + fullBox("stsz", 0, stsz) +
                         fullBox("stsc", 0, stsc) + fullBox("stco", 0, stco));
}

std::string sample(std::string_view text) { return u16(static_cast<std::uint16_t>(text.size())) + std::string(text); }

// ftyp + mdat(samples) + moov(video trak referencing chapter trak 2 [+ udta]).
std::string mp4(const std::vector<std::uint32_t>& durations, const std::vector<std::string>& samples,
                const std::string& udta, bool withChapterTrack = true, const std::string& edits = "") {
  const std::string ftyp = box("ftyp", "isom" + u32(0));
  std::string payload;
  for (const std::string& s : samples) payload += s;
  const std::string mdat = box("mdat", payload);
  const std::uint64_t dataOffset = ftyp.size() + 8;
  const std::string emptyStbl = box("stbl", fullBox("stsd", 0, u32(0)));
  std::string moov = trak(1, "vide", withChapterTrack ? box("tref", box("chap", u32(2))) : "", emptyStbl);
  if (withChapterTrack) moov += trak(2, "text", edits, chapterStbl(dataOffset, durations, samples));
  moov += fullBox("mvhd", 0, u32(0) + u32(0) + u32(600) + std::string(84, '\0'));
  moov += udta;
  return ftyp + mdat + box("moov", moov);
}

// An edit list: { duration on the 600 movie timescale, media time in ms or -1, rate }.
struct Edit { std::uint32_t duration; std::int32_t mediaTime; std::uint32_t rate{0x10000}; };
std::string edts(const std::vector<Edit>& edits) {
  std::string body = u32(static_cast<std::uint32_t>(edits.size()));
  for (const Edit& e : edits) body += u32(e.duration) + u32(static_cast<std::uint32_t>(e.mediaTime)) + u32(e.rate);
  return box("edts", fullBox("elst", 0, body));
}

void testMp4Edits() {
  const std::vector<std::uint32_t> durations{10'000, 5'000, 5'000};
  const std::vector<std::string> samples{sample("One"), sample("Two"), sample("Three")};
  const std::string nero = box("udta", chpl({{70'000'000, "Nero"}}));
  const auto starts = [&](const std::vector<Edit>& edits) {
    std::vector<std::int64_t> result;
    for (const auto& chapter :
         mp4::loadMp4ChaptersInMemory(mp4(durations, samples, nero, true, edts(edits))).chapters)
      result.push_back(chapter.startNanoseconds);
    return result;
  };
  using Starts = std::vector<std::int64_t>;
  expect(starts({{12'000, 0}}) == Starts{0, 10 * kSecond, 15 * kSecond}, "a whole-track edit changes nothing");
  expect(starts({{3'000, -1}, {12'000, 0}}) == Starts{5 * kSecond, 15 * kSecond, 20 * kSecond},
         "a leading empty edit delays every chapter");
  expect(starts({{6'000, 12'000}}) == Starts{0, 3 * kSecond},
         "a head trim drops what ends before it and clips what spans it");
  expect(starts({{600, 0}, {600, 10'000}}) == Starts{7 * kSecond} &&
             starts({{6'000, 0, 0x20000}}) == Starts{7 * kSecond},
         "an edit list this reader does not model yields to the next chapter source");

  // The same track read as timed text goes through the same mapping.
  const auto path = std::filesystem::temp_directory_path() /
                    ("wam-edits-" + std::to_string(std::random_device{}()) + ".mp4");
  std::ofstream(path, std::ios::binary) << mp4(durations, samples, "", true, edts({{3'000, -1}, {6'000, 12'000}}));
  const auto load = mp4::loadMp4SubtitleTrack(path, 2);
  std::filesystem::remove(path);
  expect(load.ok && load.cues.size() == 2 && load.cues[0].startNanoseconds == 5 * kSecond &&
             load.cues[0].endNanoseconds == 8 * kSecond && load.cues[1].endNanoseconds == 13 * kSecond,
         "timed text follows its edit list");
}

void testMp4() {
  const std::string nero =
      box("udta", chpl({{0, "Nero one"}, {40'000'000, "Nero two"}}));
  {
    const std::string file = mp4({4000, 5000, 6000},
                                 {sample("Opening"), sample("Caf\xC3\xA9"),
                                  sample(std::string("\xFE\xFF\x00" "F\x00i", 6))},
                                 nero);
    const auto load = mp4::loadMp4ChaptersInMemory(file);
    expect(load.ok && load.chapters.size() == 3, "the QuickTime chapter track wins over chpl");
    if (load.chapters.size() == 3) {
      expect(load.chapters[0].title == "Opening" && load.chapters[0].startNanoseconds == 0, "first sample at 0");
      expect(load.chapters[1].startNanoseconds == 4 * kSecond && load.chapters[1].title == "Caf\xC3\xA9",
             "stts timing on the mdhd timescale");
      expect(load.chapters[2].startNanoseconds == 9 * kSecond && load.chapters[2].title == "Fi",
             "a UTF-16 title decodes");
    }
    const auto inventory = mp4::inspectMp4SubtitleTracksInMemory(file);
    expect(inventory.valid && inventory.tracks.empty(), "a chapter track is not a subtitle track");
  }
  {
    const auto load = mp4::loadMp4ChaptersInMemory(mp4({}, {}, nero, false));
    expect(load.ok && load.chapters.size() == 2 && load.chapters[1].startNanoseconds == 4 * kSecond &&
               load.chapters[1].title == "Nero two",
           "chpl alone: 100 ns units");
  }
  {
    // Hostile: a length field past the sample, a zero-size sample, a chpl
    // count past its box, and truncation at every length.
    std::string lying = u16(500) + "abc";
    std::string badChpl = box("udta", fullBox("chpl", 0x01000000, u32(0) + std::string(1, '\xFF') + u64(0) +
                                                                   std::string(1, '\x05') + "ab"));
    const std::string file = mp4({1000, 1000}, {lying, ""}, badChpl);
    const auto load = mp4::loadMp4ChaptersInMemory(file);
    expect(load.ok && load.chapters.size() == 2 && load.chapters[0].title == "abc" &&
               load.chapters[1].title.empty(),
           "a lying length is clamped and an empty sample keeps its start");
    for (std::size_t cut = 0; cut < file.size(); cut += 5) {
      const auto partial = mp4::loadMp4ChaptersInMemory(std::string_view(file).substr(0, cut));
      expect(partial.chapters.size() <= 2, "truncated MP4 never yields extra chapters");
    }
    expect(!mp4::loadMp4ChaptersInMemory("garbage").ok, "garbage is not ok");
  }
  {
    // Review regression: a 64-bit box size near 2^64 wrapped `offset + size`
    // and the box walker never advanced. Must return, with nothing.
    const std::string huge = u32(1) + "trak" + u64(~std::uint64_t{0} - 15) + std::string(32, '\0');
    const std::string file = box("ftyp", "isom") + box("moov", huge + box("trak", ""));
    const auto load = mp4::loadMp4ChaptersInMemory(file);
    expect(load.chapters.empty(), "a wrapping 64-bit box size is refused");
    expect(mp4::inspectMp4SubtitleTracksInMemory(file).tracks.empty(), "and the inventory walk ends");
  }
  // Review regression: stsc entries whose first_chunk does not increase made
  // the chunk walk quadratic. {1, 0xFFFFFFFF} alternating, and {k, 0} with k
  // rising: a zero was skipped, but the entry before it still ran to the end.
  for (const bool zeros : {false, true}) {
    constexpr int kEntries = 1'600'000;
    constexpr int kChunks = kEntries / 2;
    std::string stsc = u32(kEntries);
    for (int i = 0; i < kEntries; ++i) {
      const std::uint32_t first = zeros ? (i % 2 == 0 ? static_cast<std::uint32_t>(i / 2 + 1) : 0U)
                                        : (i % 2 == 0 ? 1U : 0xFFFFFFFFU);
      stsc += u32(first) + u32(1) + u32(1);
    }
    std::string stco = u32(kChunks);
    for (int i = 0; i < kChunks; ++i) stco += u32(64);
    const std::string stbl = box("stbl", fullBox("stsd", 0, u32(1) + box("text", std::string(40, '\0'))) +
                                             fullBox("stts", 0, u32(1) + u32(kChunks) + u32(10)) +
                                             fullBox("stsz", 0, u32(4) + u32(kChunks)) +
                                             fullBox("stsc", 0, stsc) + fullBox("stco", 0, stco));
    const std::string moov = trak(1, "vide", box("tref", box("chap", u32(2))), box("stbl", "")) +
                             trak(2, "text", "", stbl);
    const std::string file = box("ftyp", "isom") + box("mdat", sample("Hi") + "xx") + box("moov", moov);
    const auto started = std::chrono::steady_clock::now();
    const auto load = mp4::loadMp4ChaptersInMemory(file);
    const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    std::cout << "chapters: stsc walk " << (zeros ? "{k, 0}" : "{1, max}") << " " << seconds << " s\n";
    expect(seconds < 5.0, "a non-increasing stsc stays linear");
    expect(load.chapters.size() <= chapters::kMaximumChapters, "and stays capped");
  }
}

}  // namespace

int main() {
  testSanitizeTitle();
  testFinalize();
  testNavigationCases();
  testNavigationProperties();
  testMatroska();
  testMp4();
  testMp4Edits();
  if (failures != 0) {
    std::cerr << failures << " failure(s)\n";
    return 1;
  }
  std::cout << "chapters: ok\n";
  return 0;
}
