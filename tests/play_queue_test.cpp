#include "play_queue.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "support/expect.hpp"

namespace {

bool less(const std::string& a, const std::string& b) { return wam::naturalLess(a, b); }

std::vector<std::string> sorted(std::vector<std::string> names) {
  std::sort(names.begin(), names.end(), less);
  return names;
}

// Random names over the alphabet natural sort has to get right: digits
// (including long runs and leading zeros), both cases, separators and a
// two-byte UTF-8 letter.
std::string randomName(std::mt19937& rng) {
  static const std::vector<std::string> pieces = {
      "0", "1", "2", "9", "10", "007", "00", "a", "A", "b", "B", "z", "Z", ".", "-", " ", "_",
      "\xC3\xA9", "\xC3\x89", "ep", "Ep", "12345678901234567890123", "99999999999999999999999"};
  std::uniform_int_distribution<std::size_t> count(0, 6);
  std::uniform_int_distribution<std::size_t> pick(0, pieces.size() - 1);
  std::string name;
  for (std::size_t n = count(rng); n > 0; --n) name += pieces[pick(rng)];
  return name;
}

void naturalOrderExamples() {
  EXPECT(less("ep2", "ep10"));
  EXPECT(!less("ep10", "ep2"));
  EXPECT(less("Episode 9.mkv", "episode 10.mkv"));
  EXPECT(less("a", "B") && less("A", "b"));
  EXPECT(less("file", "file1"));
  EXPECT(less("x1y2", "x1y10"));
  EXPECT(less("img007", "img8") && less("img8", "img010"));
  // Equal values with different zero padding are distinct and ordered.
  EXPECT(less("a01", "a1") != less("a1", "a01"));
  EXPECT(wam::naturalCompare("a01", "a01") == 0);
  // Long runs compare by value with no overflow.
  EXPECT(less("t99999999999999999999999", "t100000000000000000000000"));
  EXPECT(less("t000000000000000000000000000001", "t2"));
  // Multibyte names are not split: UTF-8 byte order is code-point order.
  EXPECT(less("caf\xC3\xA9 2", "caf\xC3\xA9 10"));
  EXPECT(less("z", "\xC3\xA9"));
  EXPECT(sorted({"ep10.mkv", "ep2.mkv", "EP1.mkv", "ep02.mkv"}) ==
         (std::vector<std::string>{"EP1.mkv", "ep02.mkv", "ep2.mkv", "ep10.mkv"}));
}

void naturalOrderProperties() {
  std::mt19937 rng(20261129);
  std::vector<std::string> sample;
  for (int i = 0; i < 300; ++i) sample.push_back(randomName(rng));
  sample.push_back("");
  for (const std::string& a : sample) {
    REQUIRE_DETAIL(!less(a, a), "irreflexive: " + a);
    for (const std::string& b : sample) {
      const bool ab = less(a, b);
      const bool ba = less(b, a);
      REQUIRE_DETAIL(!(ab && ba), "asymmetric: " + a + " / " + b);
      // Total: only identical names are equivalent.
      REQUIRE_DETAIL(ab || ba || a == b, "total: " + a + " / " + b);
    }
  }
  // Transitivity on random triples.
  std::uniform_int_distribution<std::size_t> pick(0, sample.size() - 1);
  for (int n = 0; n < 200000; ++n) {
    const std::string& a = sample[pick(rng)];
    const std::string& b = sample[pick(rng)];
    const std::string& c = sample[pick(rng)];
    if (less(a, b) && less(b, c)) REQUIRE_DETAIL(less(a, c), "transitive: " + a + " < " + b + " < " + c);
  }
  // Same result whatever order the names arrive in.
  const std::vector<std::string> reference = sorted(sample);
  for (int round = 0; round < 20; ++round) {
    std::vector<std::string> shuffled = sample;
    std::shuffle(shuffled.begin(), shuffled.end(), rng);
    REQUIRE(sorted(shuffled) == reference);
  }
}

bool invariant(const wam::PlayQueue& q) {
  return q.empty() ? q.current() == -1 : (q.current() >= 0 && q.current() < q.size());
}

void queueBehaviour() {
  using wam::PlayQueue;
  using wam::RepeatMode;
  PlayQueue q;
  EXPECT(q.current() == -1 && q.nextIndex() == -1 && q.previousIndex() == -1 && q.endOfEntryIndex() == -1);
  q.replace({"a", "b", "c"}, 1);
  EXPECT(q.current() == 1 && *q.currentEntry() == "b");
  EXPECT(q.nextIndex() == 2 && q.previousIndex() == 0 && q.endOfEntryIndex() == 2);
  q.jumpTo(2);
  EXPECT(q.nextIndex() == -1 && q.endOfEntryIndex() == -1);  // Off stops at the end.
  q.setRepeat(RepeatMode::All);
  EXPECT(q.nextIndex() == 0 && q.endOfEntryIndex() == 0);    // All wraps.
  q.jumpTo(0);
  EXPECT(q.previousIndex() == 2);
  q.setRepeat(RepeatMode::One);
  EXPECT(q.endOfEntryIndex() == 0 && q.nextIndex() == 1);    // One replays; Next still moves.
  q.setRepeat(RepeatMode::Off);
  EXPECT(q.previousIndex() == -1);

  q.replace({"only"}, 0);
  q.setRepeat(RepeatMode::All);
  EXPECT(q.nextIndex() == -1 && q.endOfEntryIndex() == 0);   // All over one entry loops it.
  q.setRepeat(RepeatMode::Off);

  q.replace({"a", "b", "c", "d"}, 2);
  EXPECT(q.move(2, 0) && q.current() == 0 && q.entries()[0] == "c");
  EXPECT(q.move(3, 1) && q.current() == 0 && q.entries()[1] == "d");
  EXPECT(q.move(0, 3) && q.current() == 3 && *q.currentEntry() == "c");
  EXPECT(!q.move(0, 4) && !q.move(-1, 0));
  EXPECT(q.remove(3) && *q.currentEntry() == q.entries().back());  // Removing the last current.
  EXPECT(q.remove(0) && invariant(q));
  while (!q.empty()) EXPECT(q.remove(0) && invariant(q));
  EXPECT(q.current() == -1 && !q.remove(0));
  EXPECT(q.append("x") && q.current() == 0);
  EXPECT(q.indexOf("x") == 0 && q.indexOf("y") == -1);
  q.replace({}, 3);
  EXPECT(q.empty() && q.current() == -1);
  q.replace({"a", "b"}, 99);
  EXPECT(q.current() == 1);

  // Past the cap the kept window still holds the current entry.
  std::vector<std::string> many;
  for (std::size_t i = 0; i < PlayQueue::kMaxEntries + 700; ++i) many.push_back(std::to_string(i));
  q.replace(many, static_cast<int>(PlayQueue::kMaxEntries) + 600);
  EXPECT(q.size() == static_cast<int>(PlayQueue::kMaxEntries));
  EXPECT(*q.currentEntry() == std::to_string(PlayQueue::kMaxEntries + 600));
  EXPECT(!q.append("full"));
}

void queueProperties() {
  std::mt19937 rng(7);
  wam::PlayQueue q;
  std::uniform_int_distribution<int> op(0, 8);
  std::uniform_int_distribution<int> index(-2, 12);
  for (int step = 0; step < 100000; ++step) {
    switch (op(rng)) {
      case 0: {
        std::vector<std::string> entries(static_cast<std::size_t>(std::uniform_int_distribution<int>(0, 8)(rng)), "e");
        q.replace(entries, index(rng));
        break;
      }
      case 1: q.append("e"); break;
      case 2: q.move(index(rng), index(rng)); break;
      case 3: q.remove(index(rng)); break;
      case 4: q.jumpTo(index(rng)); break;
      case 5: q.setRepeat(static_cast<wam::RepeatMode>(std::uniform_int_distribution<int>(0, 2)(rng))); break;
      default: {
        const int next = q.nextIndex();
        const int previous = q.previousIndex();
        const int end = q.endOfEntryIndex();
        REQUIRE(next >= -1 && next < q.size() && previous >= -1 && previous < q.size());
        REQUIRE(end >= -1 && end < q.size());
        if (q.current() == q.size() - 1 && q.repeat() == wam::RepeatMode::Off) REQUIRE(next == -1 && end == -1);
        if (q.current() == q.size() - 1 && q.repeat() == wam::RepeatMode::All && q.size() > 1) REQUIRE(next == 0);
        if (next >= 0) q.jumpTo(next);
        break;
      }
    }
    REQUIRE(invariant(q));
  }
}

// Shuffle keeps the playing entry playing (moved to the front), permutes the
// rest, and is a pure function of the seed.
void shuffleProperties() {
  std::mt19937 rng(11);
  for (int round = 0; round < 2000; ++round) {
    const int size = std::uniform_int_distribution<int>(0, 40)(rng);
    std::vector<std::string> entries;
    for (int i = 0; i < size; ++i) entries.push_back("e" + std::to_string(i));
    wam::PlayQueue q;
    q.replace(entries, std::uniform_int_distribution<int>(0, std::max(0, size - 1))(rng));
    const std::string playing = q.empty() ? "" : *q.currentEntry();
    const std::uint64_t seed = rng();
    wam::PlayQueue twin = q;
    q.shuffle(seed);
    twin.shuffle(seed);
    REQUIRE(invariant(q));
    REQUIRE(q.entries() == twin.entries());
    if (size > 0) REQUIRE(q.current() == 0 && *q.currentEntry() == playing);
    std::vector<std::string> a = q.entries();
    std::vector<std::string> b = entries;
    std::sort(a.begin(), a.end());
    std::sort(b.begin(), b.end());
    REQUIRE(a == b);
  }
  // Not the identity: over a long queue some entry after the first moves.
  std::vector<std::string> entries;
  for (int i = 0; i < 50; ++i) entries.push_back(std::to_string(i));
  wam::PlayQueue q;
  q.replace(entries, 0);
  q.shuffle(1);
  EXPECT(q.entries() != entries && q.entries()[0] == "0");
  // Every position after the first is reachable for a three-entry queue.
  std::vector<int> firstAfterPlaying(3, 0);
  for (std::uint64_t seed = 0; seed < 400; ++seed) {
    wam::PlayQueue small;
    small.replace({"0", "1", "2"}, 0);
    small.shuffle(seed);
    ++firstAfterPlaying[static_cast<std::size_t>(std::stoi(small.entries()[1]))];
  }
  EXPECT(firstAfterPlaying[0] == 0 && firstAfterPlaying[1] > 100 && firstAfterPlaying[2] > 100);
}

void siblings() {
  namespace fs = std::filesystem;
  // Under the build tree (the ctest working directory), never /tmp.
  const fs::path dir = fs::current_path() / "play_queue_test_dir";
  fs::remove_all(dir);
  fs::create_directories(dir / "sub.mkv");
  for (const char* name : {"ep10.mkv", "ep2.MP4", "ep1.wmv", ".hidden.mkv", "ep3.srt", "notes.txt",
                           "list.m3u", "caf\xC3\xA9.mov", "noext"})
    std::ofstream(dir / fs::u8path(name)) << "x";
  const std::vector<std::string> found = wam::siblingMediaFiles(dir / "ep2.MP4");
  std::vector<std::string> names;
  for (const std::string& path : found) names.push_back(path.substr(path.rfind('/') + 1));
  EXPECT(names == (std::vector<std::string>{"caf\xC3\xA9.mov", "ep1.wmv", "ep2.MP4", "ep10.mkv"}));
  // A file the listing cannot see (gone, or unlisted) is still queued.
  EXPECT(wam::siblingMediaFiles(dir / "missing.mkv").size() == 5);
  EXPECT(wam::siblingMediaFiles(dir / "nodir" / "x.mkv").size() == 1);
  // Add Folder: the same listing, nothing added for the folder itself.
  EXPECT(wam::folderMediaFiles(dir).size() == 4 && wam::folderMediaFiles(dir / "nodir").empty());
  fs::remove_all(dir);
}

}  // namespace

int main() {
  naturalOrderExamples();
  naturalOrderProperties();
  queueBehaviour();
  queueProperties();
  shuffleProperties();
  siblings();
  return failures == 0 ? 0 : 1;
}
