#include "media/mp4_subtitles.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>

namespace wam::media::mp4 {
namespace {

constexpr std::size_t kBoxHeader{8};

[[nodiscard]] unsigned char at(std::string_view s, std::size_t i) noexcept {
  return static_cast<unsigned char>(s[i]);
}

[[nodiscard]] std::uint16_t readU16(std::string_view s, std::size_t i) noexcept {
  return static_cast<std::uint16_t>((at(s, i) << 8) | at(s, i + 1));
}

[[nodiscard]] std::uint32_t readU32(std::string_view s, std::size_t i) noexcept {
  return (static_cast<std::uint32_t>(at(s, i)) << 24) |
         (static_cast<std::uint32_t>(at(s, i + 1)) << 16) |
         (static_cast<std::uint32_t>(at(s, i + 2)) << 8) |
         static_cast<std::uint32_t>(at(s, i + 3));
}

[[nodiscard]] std::uint64_t readU64(std::string_view s, std::size_t i) noexcept {
  return (static_cast<std::uint64_t>(readU32(s, i)) << 32) |
         static_cast<std::uint64_t>(readU32(s, i + 4));
}

struct Box {
  std::string_view type;
  std::size_t begin{0};  // first byte of the body
  std::size_t end{0};    // one past the last byte of the body
};

// Calls `fn(Box)` for each box directly inside [begin, end). Stops on the
// first malformed header rather than guessing.
template <typename Fn>
void forEachBox(std::string_view d, std::size_t begin, std::size_t end,
                Fn&& fn) {
  std::size_t offset = begin;
  while (offset + kBoxHeader <= end) {
    std::uint64_t size = readU32(d, offset);
    const std::string_view type = d.substr(offset + 4, 4);
    std::size_t header = kBoxHeader;
    if (size == 1) {
      if (offset + 16 > end) return;
      size = readU64(d, offset + 8);
      header = 16;
    } else if (size == 0) {
      size = end - offset;
    }
    if (size < header || size > end - offset) return;  // no wrap: offset <= end
    fn(Box{type, offset + header, offset + static_cast<std::size_t>(size)});
    offset += static_cast<std::size_t>(size);
  }
}

[[nodiscard]] bool findBox(std::string_view d, std::size_t begin,
                           std::size_t end, std::string_view type, Box* out) {
  bool found = false;
  forEachBox(d, begin, end, [&](const Box& box) {
    if (!found && box.type == type) {
      *out = box;
      found = true;
    }
  });
  return found;
}

// Descends a path of box types, e.g. {"mdia","minf","stbl","stsd"}.
[[nodiscard]] bool findPath(std::string_view d, Box scope,
                            std::initializer_list<std::string_view> path,
                            Box* out) {
  Box current = scope;
  for (const std::string_view type : path) {
    Box next;
    if (!findBox(d, current.begin, current.end, type, &next)) return false;
    current = next;
  }
  *out = current;
  return true;
}

struct SampleEntry {
  std::uint64_t offset{0};
  std::uint32_t size{0};
  std::uint64_t startTicks{0};
  std::uint32_t durationTicks{0};
};

// Expands stts/stsz/stsc/stco into a flat sample list.
[[nodiscard]] bool buildSampleTable(std::string_view d, Box stbl,
                                    std::vector<SampleEntry>* out,
                                    bool* truncated,
                                    CancellationToken cancellation = {}) {
  Box stts;
  Box stsz;
  Box stsc;
  Box stco;
  const bool haveStco = findBox(d, stbl.begin, stbl.end, "stco", &stco);
  const bool haveCo64 =
      !haveStco && findBox(d, stbl.begin, stbl.end, "co64", &stco);
  if (!findBox(d, stbl.begin, stbl.end, "stts", &stts) ||
      !findBox(d, stbl.begin, stbl.end, "stsz", &stsz) ||
      !findBox(d, stbl.begin, stbl.end, "stsc", &stsc) ||
      (!haveStco && !haveCo64)) {
    return false;
  }

  // Sizes.
  if (stsz.begin + 12 > stsz.end) return false;
  const std::uint32_t uniformSize = readU32(d, stsz.begin + 4);
  std::uint32_t sampleCount = readU32(d, stsz.begin + 8);
  if (sampleCount > kMaximumSubtitleSamples) {
    sampleCount = static_cast<std::uint32_t>(kMaximumSubtitleSamples);
    *truncated = true;
  }
  std::vector<std::uint32_t> sizes(sampleCount, uniformSize);
  if (uniformSize == 0) {
    if (stsz.begin + 12 + 4ULL * sampleCount > stsz.end) return false;
    for (std::uint32_t i = 0; i < sampleCount; ++i) {
      sizes[i] = readU32(d, stsz.begin + 12 + 4ULL * i);
    }
  }

  // Durations.
  if (stts.begin + 8 > stts.end) return false;
  const std::uint32_t sttsCount = readU32(d, stts.begin + 4);
  std::vector<std::uint32_t> durations;
  durations.reserve(sampleCount);
  for (std::uint32_t i = 0; i < sttsCount; ++i) {
    const std::size_t entry = stts.begin + 8 + 8ULL * i;
    if (entry + 8 > stts.end) break;
    const std::uint32_t count = readU32(d, entry);
    const std::uint32_t delta = readU32(d, entry + 4);
    for (std::uint32_t k = 0; k < count && durations.size() < sampleCount; ++k) {
      durations.push_back(delta);
    }
  }
  durations.resize(sampleCount, 0);

  // Chunk offsets.
  if (stco.begin + 8 > stco.end) return false;
  const std::uint32_t chunkCount = readU32(d, stco.begin + 4);
  std::vector<std::uint64_t> chunks;
  // The stated count is untrusted: reserve only what the box can hold.
  chunks.reserve(std::min<std::size_t>(
      chunkCount, (stco.end - stco.begin - 8) / (haveCo64 ? 8U : 4U)));
  for (std::uint32_t i = 0; i < chunkCount; ++i) {
    const std::size_t entry = stco.begin + 8 + (haveCo64 ? 8ULL : 4ULL) * i;
    if (entry + (haveCo64 ? 8U : 4U) > stco.end) break;
    chunks.push_back(haveCo64 ? readU64(d, entry) : readU32(d, entry));
  }

  // Samples per chunk.
  if (stsc.begin + 8 > stsc.end) return false;
  const std::uint32_t stscCount = readU32(d, stsc.begin + 4);
  std::vector<std::uint32_t> perChunk(chunks.size(), 0);
  // first_chunk must increase (ISO/IEC 14496-12 8.7.4); the table ends at an
  // entry that does not, which keeps the walk linear (each chunk is written
  // once) on a hostile table.
  std::uint32_t previousFirst = 0;
  for (std::uint32_t i = 0; i < stscCount; ++i) {
    const std::size_t entry = stsc.begin + 8 + 12ULL * i;
    if (entry + 12 > stsc.end) break;
    if ((i & 0xFFFU) == 0 && cancellation.cancelled()) return false;
    const std::uint32_t firstChunk = readU32(d, entry);
    if (firstChunk <= previousFirst) break;
    previousFirst = firstChunk;
    const std::uint32_t samples = readU32(d, entry + 4);
    std::uint32_t lastChunk = static_cast<std::uint32_t>(chunks.size());
    if (i + 1 < stscCount && entry + 24 <= stsc.end) {
      const std::uint32_t nextFirst = readU32(d, entry + 12);
      if (nextFirst >= 1) lastChunk = nextFirst - 1;
    }
    for (std::uint32_t c = firstChunk; c >= 1 && c <= lastChunk &&
                                       c <= chunks.size();
         ++c) {
      perChunk[c - 1] = samples;
    }
  }

  // Flatten.
  out->reserve(sampleCount);
  std::uint32_t sampleIndex = 0;
  std::uint64_t ticks = 0;
  for (std::size_t c = 0; c < chunks.size() && sampleIndex < sampleCount; ++c) {
    std::uint64_t offset = chunks[c];
    for (std::uint32_t k = 0; k < perChunk[c] && sampleIndex < sampleCount;
         ++k) {
      SampleEntry entry;
      entry.offset = offset;
      entry.size = sizes[sampleIndex];
      entry.startTicks = ticks;
      entry.durationTicks = durations[sampleIndex];
      out->push_back(entry);
      offset += sizes[sampleIndex];
      ticks += durations[sampleIndex];
      ++sampleIndex;
    }
  }
  return !out->empty();
}

[[nodiscard]] SubtitleTrackKind classifyTrack(std::string_view d, Box trak,
                                              std::string_view handler) {
  Box stsd;
  if (!findPath(d, trak, {"mdia", "minf", "stbl", "stsd"}, &stsd)) {
    return SubtitleTrackKind::Unknown;
  }
  // stsd: version/flags (4) + entry_count (4), then sample entries.
  if (stsd.begin + 8 + kBoxHeader > stsd.end) return SubtitleTrackKind::Unknown;
  const std::string_view format = d.substr(stsd.begin + 12, 4);
  if (handler == "sbtl" || handler == "text") {
    if (format == "tx3g" || format == "text") return SubtitleTrackKind::Tx3gText;
  }
  if (handler == "clcp") return SubtitleTrackKind::ClosedCaptionTrack;
  return SubtitleTrackKind::Unknown;
}

struct TrackTiming {
  std::uint32_t timescale{0};
  std::string language{"und"};
};

[[nodiscard]] bool readMdhd(std::string_view d, Box trak, TrackTiming* out) {
  Box mdhd;
  if (!findPath(d, trak, {"mdia", "mdhd"}, &mdhd)) return false;
  if (mdhd.begin + 4 > mdhd.end) return false;
  const unsigned char version = at(d, mdhd.begin);
  const std::size_t timescaleOffset = mdhd.begin + (version == 1 ? 20 : 12);
  const std::size_t languageOffset = mdhd.begin + (version == 1 ? 32 : 20);
  if (languageOffset + 2 > mdhd.end) return false;
  out->timescale = readU32(d, timescaleOffset);
  out->language = unpackIso639Language(readU16(d, languageOffset));
  return out->timescale != 0;
}

// ticks/timescale as nanoseconds, or -1 when it does not fit.
[[nodiscard]] std::int64_t ticksToNanoseconds(std::uint64_t ticks,
                                              std::uint32_t timescale) {
  if (timescale == 0) return -1;
  const std::uint64_t whole = ticks / timescale;
  const std::uint64_t rest = ticks % timescale;
  if (whole > 9'000'000'000ULL) return -1;  // ~285 years
  return static_cast<std::int64_t>(whole * 1'000'000'000ULL +
                                   rest * 1'000'000'000ULL / timescale);
}

// Where a track's samples sit on the movie timeline.
struct TrackEdit {
  std::uint64_t mediaStart{0};    // ticks hidden by a head trim
  std::int64_t movieStart{0};     // nanoseconds of leading empty edits
};

// Reads edts/elst. Modelled: no list, or leading empty edits and then one edit
// at normal speed, which is what muxers and trims write. False for the rest.
[[nodiscard]] bool readTrackEdit(std::string_view d, Box moov, Box trak,
                                 TrackEdit* out) {
  Box elst;
  if (!findPath(d, trak, {"edts", "elst"}, &elst)) return true;
  if (elst.begin + 8 > elst.end) return false;
  const bool wide = at(d, elst.begin) == 1;
  const std::size_t field = wide ? 8 : 4;
  const std::size_t entryBytes = 2 * field + 4;
  const std::uint32_t count = readU32(d, elst.begin + 4);
  if (count > (elst.end - elst.begin - 8) / entryBytes) return false;
  std::uint64_t emptyTicks = 0;
  for (std::uint32_t i = 0; i < count; ++i) {
    const std::size_t entry = elst.begin + 8 + i * entryBytes;
    const std::uint64_t duration = wide ? readU64(d, entry) : readU32(d, entry);
    const std::int64_t mediaTime =
        wide ? static_cast<std::int64_t>(readU64(d, entry + field))
             : static_cast<std::int32_t>(readU32(d, entry + field));
    if (mediaTime == -1) {
      if (duration > UINT64_MAX - emptyTicks) return false;
      emptyTicks += duration;
      continue;
    }
    if (mediaTime < 0 || i + 1 != count ||
        readU32(d, entry + 2 * field) != 0x10000U)
      return false;
    out->mediaStart = static_cast<std::uint64_t>(mediaTime);
  }
  if (emptyTicks == 0) return true;
  // Empty edits are measured on the movie timescale; mvhd is laid out as mdhd.
  Box mvhd;
  if (!findBox(d, moov.begin, moov.end, "mvhd", &mvhd) ||
      mvhd.begin + 24 > mvhd.end)
    return false;
  out->movieStart = ticksToNanoseconds(
      emptyTicks, readU32(d, mvhd.begin + (at(d, mvhd.begin) == 1 ? 20 : 12)));
  return out->movieStart >= 0;
}

// A track time as nanoseconds on the movie timeline, or -1 when it does not
// fit. Time before the edit is clipped to its start.
[[nodiscard]] std::int64_t movieTime(std::uint64_t ticks, std::uint32_t timescale,
                                     const TrackEdit& edit) {
  const std::int64_t offset = ticksToNanoseconds(
      ticks > edit.mediaStart ? ticks - edit.mediaStart : 0, timescale);
  return offset < 0 || offset > INT64_MAX - edit.movieStart
             ? -1
             : edit.movieStart + offset;
}

[[nodiscard]] std::uint32_t readTrackId(std::string_view d, Box trak,
                                        bool* enabled) {
  Box tkhd;
  if (!findBox(d, trak.begin, trak.end, "tkhd", &tkhd)) return 0;
  if (tkhd.begin + 4 > tkhd.end) return 0;
  const unsigned char version = at(d, tkhd.begin);
  *enabled = (readU32(d, tkhd.begin) & 0x1U) != 0;
  const std::size_t idOffset = tkhd.begin + (version == 1 ? 20 : 12);
  if (idOffset + 4 > tkhd.end) return 0;
  return readU32(d, idOffset);
}

[[nodiscard]] std::string readHandler(std::string_view d, Box trak) {
  Box hdlr;
  if (!findPath(d, trak, {"mdia", "hdlr"}, &hdlr)) return {};
  if (hdlr.begin + 12 > hdlr.end) return {};
  return std::string(d.substr(hdlr.begin + 8, 4));
}

[[nodiscard]] std::string readTrackName(std::string_view d, Box trak) {
  Box udta;
  if (!findBox(d, trak.begin, trak.end, "udta", &udta)) return {};
  Box name;
  if (!findBox(d, udta.begin, udta.end, "name", &name)) return {};
  if (name.end <= name.begin) return {};
  return subtitles::normalizeCueText(
      d.substr(name.begin, name.end - name.begin));
}

// Reads the whole moov box into `out`. Returns false when there is none, when
// it is larger than kMaximumMoovBytes, or when the file cannot be read.
[[nodiscard]] bool readMoov(const std::filesystem::path& path,
                            std::string* out,
                            CancellationToken cancellation = {}) {
  std::ifstream file(path, std::ios::binary);
  if (!file) return false;
  file.seekg(0, std::ios::end);
  const auto fileSize = static_cast<std::uint64_t>(file.tellg());
  std::uint64_t offset = 0;
  // A file of tiny top-level boxes is a long walk; it stays cancellable.
  for (std::uint64_t boxes = 0; offset + kBoxHeader <= fileSize; ++boxes) {
    if ((boxes & 0x3FFU) == 0 && cancellation.cancelled()) return false;
    char header[16];
    file.seekg(static_cast<std::streamoff>(offset));
    if (!file.read(header, kBoxHeader)) return false;
    const std::string_view view(header, kBoxHeader);
    std::uint64_t size = readU32(view, 0);
    const std::string_view type = view.substr(4, 4);
    std::uint64_t headerBytes = kBoxHeader;
    if (size == 1) {
      if (!file.read(header + kBoxHeader, 8)) return false;
      size = readU64(std::string_view(header, 16), 8);
      headerBytes = 16;
    } else if (size == 0) {
      size = fileSize - offset;
    }
    if (size < headerBytes || size > fileSize - offset) return false;
    if (type == "moov") {
      if (size > kMaximumMoovBytes) return false;
      out->assign(static_cast<std::size_t>(size), '\0');
      file.seekg(static_cast<std::streamoff>(offset));
      return static_cast<bool>(
          file.read(out->data(), static_cast<std::streamsize>(size)));
    }
    offset += size;
  }
  return false;
}

// Every track id named by any track's tref/'chap' box, capped.
[[nodiscard]] std::vector<std::uint32_t> chapterTrackIds(std::string_view d,
                                                         Box moov) {
  std::vector<std::uint32_t> ids;
  forEachBox(d, moov.begin, moov.end, [&](const Box& trak) {
    if (trak.type != "trak") return;
    Box chap;
    if (!findPath(d, trak, {"tref", "chap"}, &chap)) return;
    for (std::size_t at = chap.begin; at + 4 <= chap.end && ids.size() < 16;
         at += 4) {
      const std::uint32_t id = readU32(d, at);
      if (id != 0) ids.push_back(id);
    }
  });
  return ids;
}

// Reads at most `size` bytes at a file offset into `out`. False when nothing
// could be read.
using SampleReader = bool (*)(void* context, std::uint64_t offset,
                              std::size_t size, std::string* out);

// One chapter title sample is a 16-bit length and the text; UTF-16 doubles
// the bytes a capped title can need, plus a BOM.
constexpr std::size_t kMaximumChapterSampleRead{
    2 + 2 * chapters::kMaximumTitleBytes + 8};

[[nodiscard]] bool readChapterTrack(std::string_view d, Box moov,
                                    std::uint32_t trackId, void* context,
                                    SampleReader read,
                                    CancellationToken cancellation,
                                    chapters::ChapterLoad* load) {
  bool found = false;
  Box selected{};
  TrackTiming timing;
  forEachBox(d, moov.begin, moov.end, [&](const Box& trak) {
    bool enabled = true;
    if (found || trak.type != "trak" ||
        readTrackId(d, trak, &enabled) != trackId || !readMdhd(d, trak, &timing))
      return;
    selected = trak;
    found = true;
  });
  Box stbl;
  if (!found || !findPath(d, selected, {"mdia", "minf", "stbl"}, &stbl))
    return false;
  // Wrong times are worse than none: chpl or the engine's list is used instead.
  TrackEdit edit;
  if (!readTrackEdit(d, moov, selected, &edit)) return false;
  std::vector<SampleEntry> samples;
  bool truncated = false;
  if (!buildSampleTable(d, stbl, &samples, &truncated, cancellation)) return false;
  std::string buffer;
  for (const SampleEntry& entry : samples) {
    if (cancellation.cancelled()) return false;
    if (load->chapters.size() >= chapters::kMaximumChapters) {
      load->truncated = true;
      break;
    }
    if (entry.startTicks < edit.mediaStart &&
        entry.startTicks + entry.durationTicks <= edit.mediaStart)
      continue;
    const std::int64_t start = movieTime(entry.startTicks, timing.timescale, edit);
    if (start < 0) break;
    chapters::Chapter chapter;
    chapter.startNanoseconds = start;
    buffer.clear();
    if (entry.size >= 2 &&
        read(context, entry.offset,
             std::min<std::size_t>(entry.size, kMaximumChapterSampleRead),
             &buffer) &&
        buffer.size() >= 2) {
      const std::size_t length = std::min<std::size_t>(
          readU16(buffer, 0), buffer.size() - 2);
      chapter.title = chapters::sanitizeTitle(std::string_view(buffer).substr(2, length));
    }
    load->chapters.push_back(std::move(chapter));
  }
  return !load->chapters.empty();
}

// Nero 'chpl': version(1) flags(3) [reserved(4) when version 1] count(1),
// then count x { start u64 in 100 ns, length u8, title }.
void readNeroChapters(std::string_view d, Box moov, chapters::ChapterLoad* load) {
  Box chpl;
  if (!findPath(d, moov, {"udta", "chpl"}, &chpl)) return;
  std::size_t pos = chpl.begin;
  if (pos + 4 > chpl.end) return;
  const unsigned char version = at(d, pos);
  pos += 4;
  if (version != 0) pos += 4;
  if (pos + 1 > chpl.end) return;
  const unsigned count = at(d, pos);
  pos += 1;
  for (unsigned k = 0; k < count; ++k) {
    if (pos + 9 > chpl.end) break;
    const std::uint64_t start = readU64(d, pos);
    const std::size_t length = at(d, pos + 8);
    pos += 9;
    if (pos + length > chpl.end) break;
    if (start <= static_cast<std::uint64_t>(INT64_MAX / 100)) {
      chapters::Chapter chapter;
      chapter.startNanoseconds = static_cast<std::int64_t>(start * 100);
      chapter.title = chapters::sanitizeTitle(d.substr(pos, length));
      load->chapters.push_back(std::move(chapter));
    }
    pos += length;
  }
}

[[nodiscard]] chapters::ChapterLoad loadChapters(std::string_view d,
                                                 void* context, SampleReader read,
                                                 CancellationToken cancellation) {
  chapters::ChapterLoad load;
  Box moov;
  if (!findBox(d, 0, d.size(), "moov", &moov)) return load;
  try {
    for (const std::uint32_t id : chapterTrackIds(d, moov)) {
      load.chapters.clear();
      load.truncated = false;
      if (readChapterTrack(d, moov, id, context, read, cancellation, &load))
        break;
      if (cancellation.cancelled()) return {};
    }
    if (load.chapters.empty()) readNeroChapters(d, moov, &load);
    chapters::finalizeChapters(&load.chapters);
  } catch (...) {
    return {};
  }
  load.ok = true;
  return load;
}

}  // namespace

chapters::ChapterLoad loadMp4Chapters(const std::filesystem::path& path,
                                      CancellationToken cancellation) noexcept {
  std::string moov;
  if (!readMoov(path, &moov, cancellation)) return {};
  std::ifstream file(path, std::ios::binary);
  if (!file) return {};
  const SampleReader read = [](void* context, std::uint64_t offset,
                               std::size_t size, std::string* out) {
    auto& stream = *static_cast<std::ifstream*>(context);
    out->assign(size, '\0');
    stream.clear();
    stream.seekg(static_cast<std::streamoff>(offset));
    stream.read(out->data(), static_cast<std::streamsize>(size));
    out->resize(static_cast<std::size_t>(std::max<std::streamsize>(0, stream.gcount())));
    return !out->empty();
  };
  return loadChapters(moov, &file, read, cancellation);
}

chapters::ChapterLoad loadMp4ChaptersInMemory(std::string_view file) noexcept {
  const SampleReader read = [](void* context, std::uint64_t offset,
                               std::size_t size, std::string* out) {
    const auto& bytes = *static_cast<const std::string_view*>(context);
    if (offset >= bytes.size()) return false;
    *out = std::string(bytes.substr(static_cast<std::size_t>(offset), size));
    return true;
  };
  return loadChapters(file, &file, read, {});
}

std::string unpackIso639Language(std::uint16_t packed) {
  // Three 5-bit letters, each offset from 0x60. 0 is "undetermined".
  if (packed == 0 || (packed & 0x8000U) != 0) return "und";
  std::string out;
  for (int shift = 10; shift >= 0; shift -= 5) {
    const auto letter =
        static_cast<char>(((packed >> shift) & 0x1FU) + 0x60U);
    if (letter < 'a' || letter > 'z') return "und";
    out.push_back(letter);
  }
  return out;
}

SubtitleTrackInventory inspectMp4SubtitleTracksInMemory(
    std::string_view bytes) noexcept {
  SubtitleTrackInventory inventory;
  Box moov;
  // The caller may hand us either a whole file or the moov box alone.
  if (!findBox(bytes, 0, bytes.size(), "moov", &moov)) {
    moov = Box{"moov", 0, bytes.size()};
  }
  // A QuickTime chapter track is a 'text' track too, but its samples are
  // chapter titles: listing it would offer the chapter names as subtitles.
  const std::vector<std::uint32_t> chapterTracks = chapterTrackIds(bytes, moov);
  forEachBox(bytes, moov.begin, moov.end, [&](const Box& trak) {
    if (trak.type != "trak") return;
    bool ignored = true;
    if (std::find(chapterTracks.begin(), chapterTracks.end(),
                  readTrackId(bytes, trak, &ignored)) != chapterTracks.end())
      return;
    const std::string handler = readHandler(bytes, trak);
    if (handler != "sbtl" && handler != "text" && handler != "clcp") return;
    const SubtitleTrackKind kind = classifyTrack(bytes, trak, handler);
    if (kind == SubtitleTrackKind::Unknown) return;
    SubtitleTrackInfo info;
    bool enabled = true;
    info.trackId = readTrackId(bytes, trak, &enabled);
    if (info.trackId == 0) return;
    info.kind = kind;
    info.enabled = enabled;
    TrackTiming timing;
    if (readMdhd(bytes, trak, &timing)) info.language = timing.language;
    info.name = readTrackName(bytes, trak);
    Box stsz;
    if (findPath(bytes, trak, {"mdia", "minf", "stbl", "stsz"}, &stsz) &&
        stsz.begin + 12 <= stsz.end) {
      info.sampleCount = readU32(bytes, stsz.begin + 8);
    }
    inventory.tracks.push_back(std::move(info));
  });
  inventory.valid = true;
  return inventory;
}

SubtitleTrackInventory inspectMp4SubtitleTracks(
    const std::filesystem::path& path) noexcept {
  std::string moov;
  if (!readMoov(path, &moov)) return {};
  return inspectMp4SubtitleTracksInMemory(moov);
}

SubtitleTrackLoad loadMp4SubtitleTrack(const std::filesystem::path& path,
                                       std::uint32_t trackId,
                                       CancellationToken cancellation) noexcept {
  SubtitleTrackLoad load;
  std::string moov;
  if (!readMoov(path, &moov, cancellation)) {
    load.error = "no readable moov box";
    return load;
  }
  const std::string_view d(moov);

  Box moovBox;
  if (!findBox(d, 0, d.size(), "moov", &moovBox)) {
    load.error = "no moov box";
    return load;
  }

  Box selected{};
  TrackTiming timing;
  bool found = false;
  forEachBox(d, moovBox.begin, moovBox.end, [&](const Box& trak) {
    if (found || trak.type != "trak") return;
    bool enabled = true;
    if (readTrackId(d, trak, &enabled) != trackId) return;
    if (!readMdhd(d, trak, &timing)) return;
    selected = trak;
    found = true;
  });
  if (!found) {
    load.error = "track not found";
    return load;
  }

  Box stbl;
  if (!findPath(d, selected, {"mdia", "minf", "stbl"}, &stbl)) {
    load.error = "track has no sample table";
    return load;
  }
  std::vector<SampleEntry> samples;
  if (!buildSampleTable(d, stbl, &samples, &load.truncated, cancellation)) {
    load.error = "track sample table is unreadable";
    return load;
  }

  std::ifstream file(path, std::ios::binary);
  if (!file) {
    load.error = "file could not be reopened for sample reads";
    return load;
  }

  // An edit list outside the model leaves the cues on the track's own times.
  TrackEdit edit;
  if (!readTrackEdit(d, moovBox, selected, &edit)) edit = {};

  std::size_t totalTextBytes = 0;
  std::string buffer;
  for (std::size_t i = 0; i < samples.size(); ++i) {
    if (cancellation.cancelled()) {
      load.cancelled = true;
      return load;
    }
    const SampleEntry& entry = samples[i];
    if (entry.size == 0 || entry.size > kMaximumSubtitleSampleBytes) {
      ++load.skipped;
      continue;
    }
    buffer.assign(entry.size, '\0');
    file.seekg(static_cast<std::streamoff>(entry.offset));
    if (!file.read(buffer.data(), static_cast<std::streamsize>(entry.size))) {
      ++load.skipped;
      continue;
    }
    subtitles::Tx3gSample sample;
    if (!subtitles::decodeTx3gSample(buffer, &sample) || sample.clearsScreen ||
        sample.text.empty()) {
      // A zero-length sample is the format's "clear"; it produces no cue, and
      // the previous cue's end already stops at this sample's start.
      continue;
    }
    if (load.cues.size() >= subtitles::kMaximumCues ||
        totalTextBytes + sample.text.size() >
            subtitles::kMaximumTotalTextBytes) {
      load.truncated = true;
      break;
    }
    std::uint64_t endTicks = entry.startTicks + entry.durationTicks;
    if (i + 1 < samples.size()) {
      endTicks = std::min(endTicks, samples[i + 1].startTicks);
    }
    subtitles::Cue cue;
    cue.startNanoseconds = movieTime(entry.startTicks, timing.timescale, edit);
    cue.endNanoseconds = movieTime(endTicks, timing.timescale, edit);
    // Out of range reads as -1. A timescale above 1 GHz can also truncate a
    // one-tick cue to nothing.
    if (cue.startNanoseconds < 0 || cue.endNanoseconds <= cue.startNanoseconds) {
      ++load.skipped;
      continue;
    }
    totalTextBytes += sample.text.size();
    cue.text = std::move(sample.text);
    load.cues.push_back(std::move(cue));
    load.styles.push_back(std::move(sample.styles));
  }

  load.ok = true;
  return load;
}

}  // namespace wam::media::mp4
