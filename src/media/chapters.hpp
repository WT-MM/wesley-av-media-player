#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// Neutral chapter records: what the container readers produce
// (matroska_subtitles.hpp's loadMatroskaChapters, mp4_subtitles.hpp's
// loadMp4Chapters), the one normalization every route's list goes through,
// and the pure position <-> chapter arithmetic the controller navigates with.
//
// No Qt, no Apple frameworks, like subtitle_text.hpp: a unit test drives all
// of it with synthesized values.
namespace wam::media::chapters {

struct Chapter {
  // Start on the media timeline. A chapter ends where the next one starts.
  std::int64_t startNanoseconds{0};
  // Valid UTF-8, single line, at most kMaximumTitleBytes. May be empty.
  std::string title;
};

// Bounds. File data is hostile: past these the list is truncated, not refused.
inline constexpr std::size_t kMaximumChapters{1'024};
inline constexpr std::size_t kMaximumTitleBytes{512};

// What a container reader returns.
struct ChapterLoad {
  std::vector<Chapter> chapters;
  // The container was read far enough to trust `chapters` (possibly empty).
  bool ok{false};
  // The file has chapters this reader will not model (a Matroska ordered
  // edition, which re-times playback): the playing engine's own list is the
  // honest one, so the caller should use that instead.
  bool deferToEngine{false};
  bool truncated{false};
};

// A title from container bytes: UTF-16 when it opens with a byte-order mark
// (QuickTime chapter samples may), UTF-8 otherwise. Invalid sequences become
// U+FFFD, control characters (line breaks included) become spaces, the ends
// are trimmed, and the result is cut on a character boundary at
// kMaximumTitleBytes.
[[nodiscard]] std::string sanitizeTitle(std::string_view bytes);

// The one normalization every list goes through, whichever reader made it:
// sorted ascending by start, one chapter per start (the first title wins),
// negative starts dropped, at most kMaximumChapters. With durationNanoseconds
// > 0, chapters starting at or past the end are dropped too.
void finalizeChapters(std::vector<Chapter>* chapters,
                      std::int64_t durationNanoseconds = 0);

// ---------------------------------------------------------------------------
// Navigation. `starts` are chapter starts in seconds, sorted ascending (what
// finalizeChapters produces).
// ---------------------------------------------------------------------------

// A position this close BEFORE a start counts as at it. A seek to a chapter
// lands on the native route's exact-target grid (floored to 1/64 s) or on
// mpv's nearest frame, so the playhead can sit a hair short of the start it
// was sent to; without this, Next would land on the same chapter forever.
inline constexpr double kStartToleranceSeconds{0.05};

// The chapter containing `position`: the last one starting at or before it
// (within kStartToleranceSeconds). -1 before the first chapter, for an empty
// list, or a non-finite position. Exactly at a start belongs to that chapter.
[[nodiscard]] int chapterIndexAt(const std::vector<double>& starts,
                                 double position) noexcept;

// Where Next Chapter goes: the first start strictly after `position`, or -1
// when there is none (the last chapter has no next).
[[nodiscard]] int nextChapterIndex(const std::vector<double>& starts,
                                   double position) noexcept;

// How far into a chapter Previous Chapter restarts it rather than stepping
// back -- QuickTime's and mpv's convention.
inline constexpr double kPreviousRestartsAfterSeconds{2.0};

// Where Previous Chapter goes: the current chapter's start when more than
// kPreviousRestartsAfterSeconds into it, else the chapter before it (the first
// chapter's own start when already in the first). -1 for an empty list or a
// position before the first chapter with nothing earlier to go to.
[[nodiscard]] int previousChapterIndex(const std::vector<double>& starts,
                                       double position) noexcept;

}  // namespace wam::media::chapters
