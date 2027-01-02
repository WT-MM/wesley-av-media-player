// What plays next: names, a place among them, and the folders that are asked for.
#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <limits>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "messages.hpp"
#include "news.hpp"
#include "play_queue.hpp"

namespace app_core {

class Queue {
 public:
  std::optional<Repeat> mode;  // chosen in the window

  [[nodiscard]] const std::vector<std::string>& names() const { return list_.entries(); }
  [[nodiscard]] std::uint32_t current() const { return static_cast<std::uint32_t>(std::max(list_.current(), 0)); }
  [[nodiscard]] bool isByHand() const { return hand_ != Hand::Followed; }
  [[nodiscard]] bool isListing() const { return neighbours_ || !folders_.empty(); }

  [[nodiscard]] Repeat repeat(AtEnd at_end) const {
    return mode.value_or(at_end == AtEnd::Loop && !(isByHand() && list_.size() > 1) ? Repeat::One : Repeat::Off);
  }
  [[nodiscard]] bool repeatsEntry(AtEnd at_end) const {
    return repeat(at_end) == Repeat::One || (repeat(at_end) == Repeat::All && list_.size() == 1);
  }
  [[nodiscard]] bool goesOn(AtEnd at_end) const { return isByHand() || at_end == AtEnd::Next || repeat(at_end) == Repeat::All; }
  // Whether only the list that is due keeps it from going on.
  [[nodiscard]] bool waits(AtEnd at_end) const { return !isByHand() && neighbours_ && goesOn(at_end) && !next(at_end); }
  [[nodiscard]] std::optional<std::uint32_t> next(AtEnd at_end) const {
    if (list_.current() + 1 < list_.size()) return static_cast<std::uint32_t>(list_.current() + 1);
    if (joins(at_end)) return 0;
    return std::nullopt;
  }
  [[nodiscard]] std::optional<std::uint32_t> previous(AtEnd at_end) const {
    if (list_.current() > 0) return static_cast<std::uint32_t>(list_.current() - 1);
    if (joins(at_end)) return static_cast<std::uint32_t>(list_.size() - 1);
    return std::nullopt;
  }

  // Moves, and asks for what is there.
  void goTo(std::optional<std::uint32_t> to, News& news) {
    if (!to || !list_.jumpTo(index(*to))) return;
    called_ = true;
    if (hand_ == Hand::Restored) hand_ = Hand::ByHand;
    news.say(effect::OpenEntry{*list_.currentEntry()});
  }

  // A file opens. Answers the subtitle files that came with its entry.
  [[nodiscard]] std::vector<std::string> open(const Source& source, News& news) {
    const bool called = std::exchange(called_, false);
    if (const int at = list_.indexOf(source.name); at >= 0 && hand_ != Hand::Restored) {
      const bool answers = called && at == list_.current();
      list_.jumpTo(at);
      const auto text = text_.find(source.name);
      return answers && text != text_.end() ? text->second : std::vector<std::string>{};
    }
    replace({source.name}, Hand::Followed);
    if (source.folder) {
      neighbours_ = source.name;
      news.say(effect::ListFolder{source.name, true});
    }
    return {};
  }

  void openAll(const std::vector<QueueEntry>& entries, News& news) {
    std::vector<std::string> names;
    decltype(text_) text;
    for (const QueueEntry& each : entries)
      if (text.try_emplace(each.name, each.text).second) names.push_back(each.name);
    if (names.size() < 2) return;
    replace(std::move(names), Hand::ByHand);
    text_ = std::move(text);
    goTo(0, news);
  }

  void add(const std::vector<std::string>& names) {
    std::unordered_set<std::string> there(list_.entries().begin(), list_.entries().end());
    for (const std::string& each : names)
      if (there.insert(each).second && list_.append(each)) hand_ = Hand::ByHand;
  }

  // False if as many as can be are asked for already.
  [[nodiscard]] bool addFolder(const std::string& path, News& news) {
    if (folders_.size() == 8) return false;
    folders_.push_back(path);
    if (folders_.size() == 1) news.say(effect::ListFolder{path, false});
    return true;
  }

  // A folder's list, if it is one that is due. True if the file now stands among its neighbours.
  bool listed(const std::string& path, const std::vector<std::string>& names, News& news) {
    if (neighbours_ == path) {
      neighbours_.reset();
      const auto at = std::find(names.begin(), names.end(), path);
      if (isByHand() || list_.size() != 1 || *list_.currentEntry() != path || at == names.end()) return false;
      list_.replace(names, static_cast<int>(at - names.begin()));
      return true;
    }
    if (folders_.empty() || folders_.front() != path) return false;
    folders_.pop_front();
    if (!folders_.empty()) news.say(effect::ListFolder{folders_.front(), false});
    add(names);
    return false;
  }

  void move(std::uint32_t from, std::uint32_t to) {
    if (from != to && list_.move(index(from), index(to))) hand_ = Hand::ByHand;
  }
  void remove(std::uint32_t at, News& news) {
    if (list_.size() < 2 || at >= names().size()) return;
    const bool was_current = at == current();
    text_.erase(names()[at]);
    list_.remove(index(at));
    hand_ = Hand::ByHand;
    if (was_current) goTo(current(), news);
  }
  void clear() {
    if (list_.size() < 2) return;
    std::erase_if(text_, [&](const auto& each) { return each.first != *list_.currentEntry(); });
    list_.replace({*list_.currentEntry()}, 0);
    hand_ = Hand::ByHand;
    folders_.clear();
  }
  void shuffle(std::uint64_t seed) {
    if (list_.size() < 2) return;
    list_.shuffle(seed);
    hand_ = Hand::ByHand;
  }
  void restore(const std::vector<std::string>& names, std::uint32_t current) {
    if (!list_.empty() || names.empty()) return;
    list_.replace(names, index(current));
    hand_ = Hand::Restored;
  }

 private:
  // Followed: it came with a file. Restored: from last time, and nobody has chosen from it.
  enum class Hand : std::uint8_t { Followed, ByHand, Restored };

  [[nodiscard]] static int index(std::uint32_t at) {
    return static_cast<int>(std::min<std::uint32_t>(at, std::numeric_limits<int>::max()));
  }
  [[nodiscard]] bool joins(AtEnd at_end) const { return repeat(at_end) == Repeat::All && list_.size() > 1; }
  void replace(std::vector<std::string> names, Hand hand) {
    list_.replace(std::move(names), 0);
    hand_ = hand;
    folders_.clear();
    neighbours_.reset();
    text_.clear();
  }

  wam::PlayQueue list_;  // its own repeat mode is not used: here it follows from `mode`
  Hand hand_{Hand::Followed};
  bool called_{false};  // OpenEntry asked for the current entry, and no Open has come since
  std::optional<std::string> neighbours_;  // the file whose neighbours are asked for
  std::deque<std::string> folders_;        // asked for one after the other, the first now
  std::unordered_map<std::string, std::vector<std::string>> text_;  // subtitle files that came with an entry that is in the list
};

}  // namespace app_core
