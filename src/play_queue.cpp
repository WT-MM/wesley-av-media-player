#include "play_queue.hpp"

#include "media/media_container_routing.hpp"

#include <algorithm>
#include <system_error>

namespace wam {
namespace {

constexpr bool isDigit(unsigned char c) noexcept { return c >= '0' && c <= '9'; }
constexpr unsigned char lowerAscii(unsigned char c) noexcept {
  return c >= 'A' && c <= 'Z' ? static_cast<unsigned char>(c - 'A' + 'a') : c;
}

// The natural key comparison alone: equal for "A1" and "a01".
int naturalPrimary(std::string_view a, std::string_view b) noexcept {
  std::size_t i = 0;
  std::size_t j = 0;
  while (i < a.size() && j < b.size()) {
    const auto ca = static_cast<unsigned char>(a[i]);
    const auto cb = static_cast<unsigned char>(b[j]);
    if (isDigit(ca) && isDigit(cb)) {
      std::size_t end_a = i;
      while (end_a < a.size() && isDigit(static_cast<unsigned char>(a[end_a]))) ++end_a;
      std::size_t end_b = j;
      while (end_b < b.size() && isDigit(static_cast<unsigned char>(b[end_b]))) ++end_b;
      while (i < end_a && a[i] == '0') ++i;
      while (j < end_b && b[j] == '0') ++j;
      // More significant digits is the larger value; equal length compares
      // digit by digit. No conversion, so no run is too long.
      if (end_a - i != end_b - j) return end_a - i < end_b - j ? -1 : 1;
      for (; i < end_a; ++i, ++j)
        if (a[i] != b[j]) return a[i] < b[j] ? -1 : 1;
      i = end_a;
      j = end_b;
      continue;
    }
    // A digit against a non-digit compares as bytes. The digits are one
    // contiguous band that ASCII lowering never maps into, so every digit
    // run sits at the same place relative to any other byte: still a
    // consistent (transitive) order.
    const unsigned char la = lowerAscii(ca);
    const unsigned char lb = lowerAscii(cb);
    if (la != lb) return la < lb ? -1 : 1;
    ++i;
    ++j;
  }
  if (i < a.size()) return 1;
  if (j < b.size()) return -1;
  return 0;
}

}  // namespace

int naturalCompare(std::string_view a, std::string_view b) noexcept {
  if (const int primary = naturalPrimary(a, b); primary != 0) return primary;
  const int bytes = a.compare(b);
  return bytes < 0 ? -1 : (bytes > 0 ? 1 : 0);
}

int PlayQueue::indexOf(std::string_view entry) const noexcept {
  const auto found = std::find(entries_.begin(), entries_.end(), entry);
  return found == entries_.end() ? -1 : static_cast<int>(found - entries_.begin());
}

void PlayQueue::replace(std::vector<std::string> entries, int current) {
  if (entries.empty()) {
    clear();
    return;
  }
  current = std::clamp(current, 0, static_cast<int>(entries.size()) - 1);
  if (entries.size() > kMaxEntries) {
    const int window = static_cast<int>(kMaxEntries);
    const int start = std::clamp(current - window / 2, 0, static_cast<int>(entries.size()) - window);
    entries = std::vector<std::string>(std::make_move_iterator(entries.begin() + start),
                                       std::make_move_iterator(entries.begin() + start + window));
    current -= start;
  }
  entries_ = std::move(entries);
  current_ = current;
}

bool PlayQueue::append(std::string entry) {
  if (entries_.size() >= kMaxEntries) return false;
  entries_.push_back(std::move(entry));
  if (current_ < 0) current_ = 0;
  return true;
}

bool PlayQueue::move(int from, int to) {
  if (from < 0 || to < 0 || from >= size() || to >= size()) return false;
  if (from == to) return true;
  const auto first = entries_.begin();
  if (from < to)
    std::rotate(first + from, first + from + 1, first + to + 1);
  else
    std::rotate(first + to, first + from, first + from + 1);
  if (current_ == from)
    current_ = to;
  else if (from < current_ && to >= current_)
    --current_;
  else if (from > current_ && to <= current_)
    ++current_;
  return true;
}

bool PlayQueue::remove(int index) {
  if (index < 0 || index >= size()) return false;
  entries_.erase(entries_.begin() + index);
  if (entries_.empty())
    current_ = -1;
  else if (index < current_ || current_ >= size())
    --current_;
  return true;
}

bool PlayQueue::jumpTo(int index) noexcept {
  if (index < 0 || index >= size()) return false;
  current_ = index;
  return true;
}

void PlayQueue::clear() noexcept {
  entries_.clear();
  current_ = -1;
}

void PlayQueue::shuffle(std::uint64_t seed) {
  if (current_ > 0) std::rotate(entries_.begin(), entries_.begin() + current_, entries_.begin() + current_ + 1);
  if (current_ >= 0) current_ = 0;
  // Fisher-Yates over everything after the playing entry, with a SplitMix64
  // stream rather than <random>'s distributions, whose output is
  // implementation-defined. The modulo bias is below 2^-50 for any queue
  // this size.
  const std::size_t first = current_ >= 0 ? 1 : 0;
  std::uint64_t state = seed;
  const auto next = [&state] {
    std::uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
  };
  for (std::size_t i = entries_.size(); i > first + 1; --i) {
    const std::size_t j = first + static_cast<std::size_t>(next() % (i - first));
    std::swap(entries_[i - 1], entries_[j]);
  }
}

int PlayQueue::nextIndex() const noexcept {
  if (current_ < 0) return -1;
  if (current_ + 1 < size()) return current_ + 1;
  return repeat_ == RepeatMode::All && size() > 1 ? 0 : -1;
}

int PlayQueue::previousIndex() const noexcept {
  if (current_ < 0) return -1;
  if (current_ > 0) return current_ - 1;
  return repeat_ == RepeatMode::All && size() > 1 ? size() - 1 : -1;
}

int PlayQueue::endOfEntryIndex() const noexcept {
  if (current_ < 0) return -1;
  if (repeat_ == RepeatMode::One) return current_;
  // Repeat All over a one-entry queue is a loop of that entry.
  if (repeat_ == RepeatMode::All && size() == 1) return current_;
  return nextIndex();
}

bool isQueueableMediaName(std::string_view name) {
  if (name.empty() || name.front() == '.') return false;
  const auto dot = name.rfind('.');
  if (dot == std::string_view::npos || dot == 0) return false;
  std::string extension(name.substr(dot));
  for (char& c : extension) c = static_cast<char>(lowerAscii(static_cast<unsigned char>(c)));
  return std::any_of(std::begin(media::kMediaFileExtensions), std::end(media::kMediaFileExtensions),
                     [&](const media::MediaFileExtensionRow& row) {
                       return !row.playlist && row.extension == extension;
                     });
}

namespace {

// Queue keys cross the Qt boundary as UTF-8 with forward slashes.
std::string queuePath(const std::filesystem::path& path) {
  const auto bytes = path.generic_u8string();
  return std::string(bytes.begin(), bytes.end());
}

// The listing both public scans share; `self` (may be empty) is always kept.
std::vector<std::string> listMediaFiles(const std::filesystem::path& folder, const std::string& self) {
  namespace fs = std::filesystem;
  std::vector<std::string> found;
  std::error_code error;
  fs::directory_iterator it(folder, fs::directory_options::skip_permission_denied, error);
  std::size_t scanned = 0;
  bool self_seen = false;
  for (; !error && it != fs::directory_iterator() && scanned < kMaxScannedEntries; it.increment(error)) {
    ++scanned;
    const fs::path& path = it->path();
    // Past the cap the folder is listed only in part (in directory order);
    // the opened file is still always in the queue.
    if (found.size() + (self_seen || self.empty() ? 0 : 1) >= PlayQueue::kMaxEntries) break;
    std::error_code type_error;
    if (!isQueueableMediaName(queuePath(path.filename())) || !it->is_regular_file(type_error)) continue;
    std::string entry = queuePath(path);
    if (entry == self) self_seen = true;
    found.push_back(std::move(entry));
  }
  if (!self_seen && !self.empty()) found.push_back(self);
  std::sort(found.begin(), found.end(), [](const std::string& a, const std::string& b) {
    return naturalLess(a, b);
  });
  return found;
}

}  // namespace

std::vector<std::string> siblingMediaFiles(const std::filesystem::path& file) {
  return listMediaFiles(file.parent_path(), queuePath(file));
}

std::vector<std::string> folderMediaFiles(const std::filesystem::path& folder) {
  return listMediaFiles(folder, {});
}

}  // namespace wam
