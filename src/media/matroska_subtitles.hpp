#pragma once

#include "media/chapters.hpp"
#include "media/matroska_ebml.hpp"
#include "media/subtitle_bitmap.hpp"
#include "media/subtitle_text.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// Embedded Matroska/WebM TEXT subtitle tracks, read on a lane that is entirely
// separate from playback.
//
// WHY THIS IS NOT IN matroska_demuxer.cpp. The demuxer's prepared asset, its
// cursors and its A/V merge are the playback graph: they own the clock's input,
// the dispatcher's admission and the read-count guarantee that the
// pre-admission pass exists to protect. A subtitle line every few seconds has
// no business anywhere near that. This pair therefore sits directly on the
// public matroska_ebml parser and opens its OWN pread-backed descriptor, so:
//
//   * the demuxer shares no code path with subtitle reading, so its
//     "refuses a multichannel file without reading inside any Cluster"
//     guarantee is unaffected by anything here;
//   * a subtitle read can never block, starve, stall or reorder an audio or
//     video read, because it does not share a descriptor, a thread, a buffer
//     or a lock with them;
//   * admission is unaffected: an unreadable or absent subtitle track degrades
//     to "no subtitle tracks", never to a playback failure.
//
// Bitmap subtitles (S_HDMV/PGS, S_VOBSUB) are reported as tracks like any
// other and are read by loadMatroskaBitmapSubtitleTrack below, which runs on this same private
// descriptor and obeys the same "never disturb playback" rule. A track is
// either a text track or a bitmap track, never both -- `codec` and
// `bitmapCodec` are mutually exclusive and exactly one is set.
namespace wam::media::matroska {

struct SubtitleTrackInfo {
  // Matroska TrackNumber -- the identity the cue loader takes.
  std::uint64_t number{0};
  subtitles::TextCodec codec{subtitles::TextCodec::Unknown};
  // Set instead of `codec` for S_HDMV/PGS and S_VOBSUB.
  subtitles::BitmapCodec bitmapCodec{subtitles::BitmapCodec::Unknown};
  // TrackEntry/Language, ISO 639-2 ("eng", "fre"). "und" when absent.
  // LanguageBCP47 (0x22B59D) is deliberately NOT consulted; the EBML parser
  // does not collect it and Language is present on every real mux.
  std::string language;
  // TrackEntry/Name, decoded from its ByteRange. Empty when absent.
  std::string name;
  bool defaultFlag{false};
  bool forcedFlag{false};
  bool enabled{true};
};

struct SubtitleTrackInventory {
  std::vector<SubtitleTrackInfo> tracks;
  // True when the file parsed far enough to trust `tracks`. False means "we
  // could not tell", which the caller must treat as "no subtitle tracks"
  // rather than as an error worth showing anyone.
  bool valid{false};
};

// Header-only. Parses the EBML header, Info and Tracks and stops at the first
// Cluster; Clusters are skipped in O(1) by declared size and no Block is ever
// touched. This is the same shape as the demuxer's pre-admission probe and
// costs a few hundred reads regardless of file size.
[[nodiscard]] SubtitleTrackInventory inspectMatroskaSubtitleTracks(
    const std::filesystem::path& path, CancellationToken cancellation = {}) noexcept;

// Same pass against a caller-supplied reader. Exists so a test can count and
// bound the reads this makes -- the cost of the header pass is a contract, not
// an implementation detail, because it runs on every Matroska open.
[[nodiscard]] SubtitleTrackInventory inspectMatroskaSubtitleTracks(
    SeekableByteReader& reader, CancellationToken cancellation = {}) noexcept;

struct SubtitleTrackLoad {
  std::vector<subtitles::Cue> cues;
  bool ok{false};
  bool truncated{false};
  bool cancelled{false};
  // Number of Blocks that carried no usable duration and were therefore not
  // shown. Reported rather than hidden: a track that loses cues this way is a
  // fact worth being able to see.
  std::uint32_t skippedWithoutDuration{0};
  std::string error;
};

// One bounded pass over the container, with only `trackNumber` selected, so
// every other track's Blocks are skipped from a bounded prefix with no payload
// read. Text payloads ARE read (they are the point) through the same
// descriptor. Intended to run on a worker thread; honour `cancellation`.
[[nodiscard]] SubtitleTrackLoad loadMatroskaSubtitleTrack(
    const std::filesystem::path& path, std::uint64_t trackNumber,
    subtitles::TextCodec codec, CancellationToken cancellation = {}) noexcept;

// Same load against a caller-supplied reader. The file-identity re-check that
// the path form performs at the end is the one thing this cannot do, so the
// path form stays the production entry point; this exists to make the read
// behaviour measurable next to the header pass above.
[[nodiscard]] SubtitleTrackLoad loadMatroskaSubtitleTrack(
    SeekableByteReader& reader, std::uint64_t trackNumber,
    subtitles::TextCodec codec, CancellationToken cancellation = {}) noexcept;

// ---------------------------------------------------------------------------
// Bitmap subtitle tracks (S_HDMV/PGS, S_VOBSUB).
// ---------------------------------------------------------------------------

struct BitmapSubtitleTrackLoad {
  subtitles::BitmapSubtitleContent content;
  bool ok{false};
  bool cancelled{false};
  std::string error;
};

// One bounded pass over the container with only `trackNumber` selected, exactly
// like the text loader, decoding each Block through the PGS or VobSub decoder.
//
// A bitmap Block is larger than a text Block -- a full-width presentation
// graphic is tens of kilobytes -- so this pass uses its own, larger per-Block
// bound. It is still a few hundred kilobytes per cue at worst, read on a worker
// thread through this lane's own descriptor.
//
// VobSub needs the track's CodecPrivate (the .idx palette); the loader reads it
// during the header pass and hands it to the decoder, so the caller does not
// have to.
[[nodiscard]] BitmapSubtitleTrackLoad loadMatroskaBitmapSubtitleTrack(
    const std::filesystem::path& path, std::uint64_t trackNumber,
    subtitles::BitmapCodec codec, CancellationToken cancellation = {}) noexcept;

[[nodiscard]] BitmapSubtitleTrackLoad loadMatroskaBitmapSubtitleTrack(
    SeekableByteReader& reader, std::uint64_t trackNumber,
    subtitles::BitmapCodec codec, CancellationToken cancellation = {}) noexcept;

// ---------------------------------------------------------------------------
// Chapters.
// ---------------------------------------------------------------------------

// The chapter list of the edition a player shows (see
// ChapterFeatures::atoms): top-level atoms only, nested sub-chapters ignored,
// titles from the first ChapterDisplay. Walks the Segment's top level --
// Clusters are skipped by declared size, no Block is read -- and stops at the
// Chapters element, so it is cheap where muxers put Chapters (before the first
// Cluster) and bounded where they do not. An ordered edition anywhere sets
// deferToEngine. Same private-descriptor rule as the subtitle lanes; run it
// on a worker thread.
[[nodiscard]] chapters::ChapterLoad loadMatroskaChapters(
    const std::filesystem::path& path, CancellationToken cancellation = {}) noexcept;

[[nodiscard]] chapters::ChapterLoad loadMatroskaChapters(
    SeekableByteReader& reader, CancellationToken cancellation = {}) noexcept;

}  // namespace wam::media::matroska
