#pragma once

#include "media/audio_track_info.hpp"
#include "media/chapters.hpp"
#include "media/matroska_ebml.hpp"
#include "media/subtitle_bitmap.hpp"
#include "media/subtitle_text.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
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
// other and are read by SubtitleTrackReader and BitmapTrack below, which run on this same private
// descriptor and obey the same "never disturb playback" rule. A track is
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
  // The sound tracks, which the same pass meets. Without those that the file
  // switches off.
  std::vector<AudioTrackInfo> audio;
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
  // SubtitleTrackReader only: nothing was added since the last call, and the
  // captions are left out.
  bool unchanged{false};
  // Number of Blocks that carried no usable duration and were therefore not
  // shown. Reported rather than hidden: a track that loses cues this way is a
  // fact worth being able to see.
  std::uint32_t skippedWithoutDuration{0};
  std::string error;
};

// The whole track, by a SubtitleTrackReader run to its end (see below). Intended
// to run on a worker thread; honour `cancellation`.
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

// Where the Blocks of a bitmap track are, and what each puts on the screen. Only
// the places are kept, some 40 bytes for a caption: a picture is read and
// decoded when it is asked for.
class BitmapTrack {
 public:
  ~BitmapTrack();

  // Blocks are numbered by time.
  [[nodiscard]] std::size_t size() const noexcept;
  // The last Block that begins by this time, if any does.
  [[nodiscard]] std::optional<std::size_t> at(std::int64_t nanoseconds) const noexcept;
  [[nodiscard]] std::int64_t startOf(std::size_t block) const noexcept;

  // Reads the file, so not for the thread that draws. Any thread may call it;
  // calls wait for each other. Asking for one Block after another costs one
  // decoded picture each; anywhere else, also the steps since its epoch began.
  // Nothing when the file could not be read.
  [[nodiscard]] std::optional<subtitles::BitmapPicture> picture(std::size_t block) noexcept;

 private:
  friend class SubtitleTrackReader;
  struct State;
  explicit BitmapTrack(std::unique_ptr<State> state);
  std::unique_ptr<State> state_;
};

struct BitmapSubtitleTrackLoad {
  std::shared_ptr<BitmapTrack> track;
  bool ok{false};
  bool truncated{false};
  bool cancelled{false};
  // As in SubtitleTrackLoad.
  bool unchanged{false};
  std::string error;
};

// Reads one track in steps, so that its captions can be shown before all of the
// file has been looked at.
//
//   1. The file's index (Cues) names the Blocks of the track, if the muxer
//      wrote it to. They are read directly: the cost follows the number of
//      captions, not the size of the film.
//   2. An index may leave captions out, or be wrong, and does not say so. It is
//      enough only where the writer also counted the track's Blocks for this
//      very file and the index led to that many. Otherwise every Cluster is
//      walked, adding what the index left out and dropping what is not there.
//
// Either part starts near `fromNanoseconds`, the playhead, and comes to what is
// before it last.
class SubtitleTrackReader {
 public:
  // `codec` is Unknown for a bitmap track. Nothing is read, or opened, yet.
  SubtitleTrackReader(std::filesystem::path path, std::uint64_t trackNumber,
                      subtitles::TextCodec codec, std::int64_t fromNanoseconds = 0,
                      CancellationToken cancellation = {});
  // `file` must outlive this object.
  SubtitleTrackReader(SeekableByteReader& file, std::uint64_t trackNumber,
                      subtitles::TextCodec codec, std::int64_t fromNanoseconds = 0,
                      CancellationToken cancellation = {});
  ~SubtitleTrackReader();

  // Reads on for about `budget`, or to the end of the index where that gave
  // captions. False when nothing is left to read.
  bool readMore(std::chrono::nanoseconds budget) noexcept;
  // The captions of the index are read and the walk is still to come.
  [[nodiscard]] bool onlyChecking() const noexcept;

  // The captions so far: one or the other, by the kind of track.
  [[nodiscard]] SubtitleTrackLoad text() noexcept;
  [[nodiscard]] BitmapSubtitleTrackLoad bitmaps(subtitles::BitmapCodec codec) noexcept;

 private:
  struct State;
  std::unique_ptr<State> state_;
};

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
