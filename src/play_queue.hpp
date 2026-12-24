#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace wam {

// Natural ("human") filename order: "ep2" < "ep10", case-insensitive for
// ASCII letters. Every other byte, UTF-8 continuation bytes included,
// compares as itself, so multibyte names keep their code-point order and are
// never split. A digit run compares by value without converting it to a
// number (leading zeros skipped, then length, then digits), so runs of any
// length cannot overflow. Names equal under those rules ("A1" and "a01")
// fall back to plain byte order, which makes this a strict TOTAL order:
// sorting the same names always yields the same sequence, whatever order
// they arrived in.
[[nodiscard]] int naturalCompare(std::string_view a, std::string_view b) noexcept;
[[nodiscard]] inline bool naturalLess(std::string_view a, std::string_view b) noexcept {
  return naturalCompare(a, b) < 0;
}

enum class RepeatMode : int { Off = 0, One = 1, All = 2 };

// One window's play queue: opaque entries (WAM stores absolute local paths,
// or a URL for anything else) and the index of the one playing. Invariant:
// current() is -1 exactly when the queue is empty, otherwise a valid index.
class PlayQueue {
 public:
  // A folder can hold any number of files; the queue (and the directory scan
  // that feeds it) stops here.
  static constexpr std::size_t kMaxEntries = 5000;

  [[nodiscard]] const std::vector<std::string>& entries() const noexcept { return entries_; }
  [[nodiscard]] int size() const noexcept { return static_cast<int>(entries_.size()); }
  [[nodiscard]] bool empty() const noexcept { return entries_.empty(); }
  [[nodiscard]] int current() const noexcept { return current_; }
  [[nodiscard]] const std::string* currentEntry() const noexcept {
    return current_ < 0 ? nullptr : &entries_[static_cast<std::size_t>(current_)];
  }
  [[nodiscard]] int indexOf(std::string_view entry) const noexcept;

  [[nodiscard]] RepeatMode repeat() const noexcept { return repeat_; }
  void setRepeat(RepeatMode mode) noexcept { repeat_ = mode; }

  // Replaces the whole queue, positioned at `current` (clamped). Past
  // kMaxEntries the list is cut to a kMaxEntries window that still holds
  // `current`.
  void replace(std::vector<std::string> entries, int current);
  // Appends at the end; false once the queue is full. An empty queue starts
  // at the new entry.
  bool append(std::string entry);
  // Moves one entry; the playing entry stays the playing one.
  bool move(int from, int to);
  // Removes one entry. Removing the playing entry makes the one after it
  // (or, at the end, the one before) current.
  bool remove(int index);
  bool jumpTo(int index) noexcept;
  void clear() noexcept;
  // Shuffle: the playing entry moves to the front and stays the playing one;
  // every other entry follows in a random order drawn from `seed` (the same
  // seed always gives the same order, on every platform).
  void shuffle(std::uint64_t seed);

  // The entry Next File would play: the following one, wrapping only under
  // Repeat All. -1 when there is none.
  [[nodiscard]] int nextIndex() const noexcept;
  // The entry Previous File would play, by the same rule.
  [[nodiscard]] int previousIndex() const noexcept;
  // What the end of the current entry plays: itself under Repeat One,
  // otherwise nextIndex(). -1 means stop.
  [[nodiscard]] int endOfEntryIndex() const noexcept;

 private:
  std::vector<std::string> entries_;
  int current_ = -1;
  RepeatMode repeat_ = RepeatMode::Off;
};

// Whether a file name is one WAM opens as media: an extension from the one
// table (media/media_container_routing.hpp), not a playlist, not hidden.
[[nodiscard]] bool isQueueableMediaName(std::string_view file_name);

// The media files next to `file`, natural-sorted, as absolute paths, with
// `file` itself always included. Bounded: at most PlayQueue::kMaxEntries
// results and kMaxScannedEntries directory entries examined, so a huge or
// slow folder costs a bounded amount of work. This touches the filesystem and
// may block on a network volume: never call it on the GUI thread.
inline constexpr std::size_t kMaxScannedEntries = 50000;
[[nodiscard]] std::vector<std::string> siblingMediaFiles(const std::filesystem::path& file);
// The media files directly inside `folder`, natural-sorted, by the same rules
// and bounds (Add Folder… in the queue panel). Off the GUI thread too.
[[nodiscard]] std::vector<std::string> folderMediaFiles(const std::filesystem::path& folder);

}  // namespace wam
