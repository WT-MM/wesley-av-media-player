// Implicit invariants of the persisted state store and its checkpoint gate,
// catalogued in docs/invariants.md (ids S1..S6). EXHAUSTIVE blocks enumerate
// a finite domain completely; TESTED blocks are deterministic seeded sweeps.
//
// argv[1] is a scratch directory owned by the build tree.

#include "state_store.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include "support/expect.hpp"

#define CHECK(...) EXPECT((__VA_ARGS__))

namespace {

using wam::PersistentState;
using wam::StateCheckpointGate;
using wam::StateStore;

struct Random {
  std::uint64_t state;
  std::uint64_t next() noexcept {
    std::uint64_t z = (state += UINT64_C(0x9E3779B97F4A7C15));
    z = (z ^ (z >> 30U)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27U)) * UINT64_C(0x94D049BB133111EB);
    return z ^ (z >> 31U);
  }
  std::uint64_t below(std::uint64_t bound) noexcept { return next() % bound; }
};

void write(const std::filesystem::path& path, const std::string& text) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  output << text;
  REQUIRE(output.good());
}

// The file orders entries oldest first and load() renumbers `used` 1..n, so
// the round-trip equality is "same preferences, same seconds, same recency
// ORDER", not the same `used` integers.
std::vector<std::pair<std::string, double>> byRecency(const PersistentState& state) {
  std::vector<std::pair<std::uint64_t, std::pair<std::string, double>>> rows;
  for (const auto& [source, position] : state.positions) {
    rows.push_back({position.used, {source, position.seconds}});
  }
  std::sort(rows.begin(), rows.end());
  std::vector<std::pair<std::string, double>> result;
  for (auto& row : rows) result.push_back(std::move(row.second));
  return result;
}

bool samePreferences(PersistentState a, PersistentState b) {
  a.positions.clear();
  b.positions.clear();
  return a == b;
}

// S1: load(save(x)) == x for every in-range x whose positions are stated to
// six significant digits, including sources made of the bytes the line format
// itself uses (quotes, backslashes, spaces, tabs, '#', "position").
void testRoundTrip(const std::filesystem::path& directory) {
  const auto path = directory / "round-trip.tsv";
  Random random{11};
  const std::string alphabet = "\"\\ \t#=:/.aZ0\x7f\x80\xff";
  for (int round = 0; round < 400; ++round) {
    StateStore store(path);
    auto& state = store.state();
    state.volume = static_cast<int>(random.below(401));
    state.maximum_volume = 100 + static_cast<int>(random.below(301));
    state.performance_profile = static_cast<int>(random.below(3));
    state.seek_step_seconds = 1 + static_cast<int>(random.below(60));
    state.restore_positions = random.below(2) != 0;
    state.window_hugs_video = random.below(2) != 0;
    state.preserve_pitch = random.below(2) != 0;
    state.scroll_gestures = random.below(2) != 0;
    state.appearance_theme = static_cast<wam::AppearanceTheme>(random.below(3));
    const auto count = random.below(round % 50 == 0 ? 260 : 12);
    for (std::uint64_t i = 0; i < count; ++i) {
      std::string source;
      const auto length =
          random.below(40) == 0 ? StateStore::kMaxSourceBytes : 1 + random.below(24);
      for (std::uint64_t byte = 0; byte < length; ++byte) {
        source.push_back(alphabet[random.below(alphabet.size())]);
      }
      if (source.find("://") != std::string::npos) continue;
      // k / 2 below 65542: at most six significant digits, exact in binary.
      store.remember(source, 5.0 + static_cast<double>(random.below(1U << 17U)) / 2.0);
    }
    CHECK(state.positions.size() <= StateStore::kMaxPositions);
    REQUIRE(store.save());
    CHECK(!store.dirty());
    StateStore reloaded(path);
    CHECK(reloaded.load());
    CHECK(!reloaded.dirty());
    CHECK(samePreferences(reloaded.state(), store.state()));
    CHECK(byRecency(reloaded.state()) == byRecency(store.state()));
    // Idempotence: a second save writes the same bytes. Each read closes its
    // stream first: Windows cannot replace a file that is still open.
    const auto contents = [&path] {
      std::ifstream input(path, std::ios::binary);
      return std::string((std::istreambuf_iterator<char>(input)), {});
    };
    const std::string before = contents();
    REQUIRE(reloaded.save());
    const std::string after = contents();
    CHECK(before == after);
    CHECK(before.size() <= StateStore::kMaxFileBytes);
  }
}

// S2: every clamp is total and idempotent. EXHAUSTIVE over a window that
// covers each range and both sides of it.
void testClamps(const std::filesystem::path& directory) {
  const auto path = directory / "clamps.tsv";
  struct Field {
    const char* key;
    int minimum, maximum;
    int PersistentState::*member;
  };
  const Field fields[] = {
      {"volume", 0, wam::kMaximumVolumePercent, &PersistentState::volume},
      {"max_volume", wam::kUnityVolumePercent, wam::kMaximumVolumePercent,
       &PersistentState::maximum_volume},
      {"profile", 0, 2, &PersistentState::performance_profile},
      {"seek_step", wam::kMinimumSeekStepSeconds, wam::kMaximumSeekStepSeconds,
       &PersistentState::seek_step_seconds},
  };
  for (const auto& field : fields) {
    for (int value = -520; value <= 520; ++value) {
      write(path, std::string(field.key) + " " + std::to_string(value) + "\n");
      StateStore store(path);
      CHECK(store.load());
      const int loaded = store.state().*field.member;
      CHECK(loaded == std::clamp(value, field.minimum, field.maximum));
      REQUIRE(store.save());
      StateStore again(path);
      CHECK(again.load() && again.state().*field.member == loaded);
    }
    for (const char* hostile :
         {"2147483647", "-2147483648", "2147483648", "99999999999999999999",
          "1.5", "0x10", "", "1 2", "+1", "nan"}) {
      write(path, std::string(field.key) + " " + hostile + "\n");
      StateStore store(path);
      static_cast<void>(store.load());
      const int loaded = store.state().*field.member;
      CHECK(loaded >= field.minimum && loaded <= field.maximum);
    }
  }
  // An out-of-range in-memory value is written as-is and clamped on the way
  // back in: the on-disk file is not itself guaranteed in range.
  StateStore store(path);
  store.state().volume = 100'000;
  REQUIRE(store.save());
  StateStore reloaded(path);
  CHECK(reloaded.load() && reloaded.state().volume == wam::kMaximumVolumePercent);
}

// S3: a damaged file never yields positions, never crashes and always yields
// in-range preferences. TESTED by seeded byte mutation of a valid file.
void testHostileFiles(const std::filesystem::path& directory) {
  const auto path = directory / "hostile.tsv";
  StateStore seed(path);
  seed.state().volume = 250;
  seed.remember("/a \"quoted\" \\ path.mkv", 61.5);
  seed.remember("/second", 9.25);
  REQUIRE(seed.save());
  const std::string valid = [&path] {
    std::ifstream input(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(input)), {});
  }();
  Random random{12};
  const std::string tokens[] = {"position ", "\"",  "\\", "\n",  " ",  "1e999",
                                "-1",        "nan", "inf", "\r", "\t", "volume "};
  for (int round = 0; round < 6000; ++round) {
    std::string text = valid;
    const auto edits = 1 + random.below(4);
    for (std::uint64_t edit = 0; edit < edits; ++edit) {
      const auto at = random.below(text.size() + 1);
      switch (random.below(5)) {
      case 0:
        if (at < text.size()) text[at] = static_cast<char>(random.below(256));
        break;
      case 1:
        if (at < text.size()) text.erase(at, 1 + random.below(8));
        break;
      case 2:
        text.insert(at, tokens[random.below(std::size(tokens))]);
        break;
      case 3:
        text.insert(at, std::string(random.below(3) == 0 ? 9000 : 1 + random.below(40),
                                    static_cast<char>(random.below(256))));
        break;
      default:
        text.resize(at);
        break;
      }
    }
    write(path, text);
    StateStore store(path);
    const bool valid_load = store.load();
    const auto& state = store.state();
    CHECK(state.volume >= 0 && state.volume <= 400);
    CHECK(state.maximum_volume >= 100 && state.maximum_volume <= 400);
    CHECK(state.performance_profile >= 0 && state.performance_profile <= 2);
    CHECK(state.seek_step_seconds >= 1 && state.seek_step_seconds <= 60);
    CHECK(static_cast<int>(state.appearance_theme) >= 0 &&
          static_cast<int>(state.appearance_theme) <= 2);
    if (!valid_load) {
      CHECK(state.positions.empty() && store.dirty());
    }
    CHECK(state.positions.size() <= StateStore::kMaxPositions);
    for (const auto& [source, position] : state.positions) {
      CHECK(!source.empty() && source.size() <= StateStore::kMaxSourceBytes);
      CHECK(std::isfinite(position.seconds) && position.seconds >= 0.0);
    }
    // Whatever was loaded can always be written back and read again.
    CHECK(store.save());
    StateStore again(path);
    CHECK(again.load());
  }
}

// S4: the recency cache. remember() never exceeds the bound, evicts exactly
// the least recently remembered entry, and `used` stamps stay unique.
void testRecency(const std::filesystem::path& directory) {
  StateStore store(directory / "recency.tsv");
  Random random{13};
  std::vector<std::string> model;  // oldest first
  for (int step = 0; step < 20'000; ++step) {
    const std::string source = "/f" + std::to_string(random.below(260));
    store.remember(source, 5.0 + static_cast<double>(step));
    std::erase(model, source);
    model.push_back(source);
    if (model.size() > StateStore::kMaxPositions) model.erase(model.begin());
    if (random.below(50) == 0 && !model.empty()) {
      const auto victim = model[random.below(model.size())];
      store.forget(victim);
      std::erase(model, victim);
    }
    if (step % 97 == 0) {
      std::vector<std::string> actual;
      for (auto& row : byRecency(store.state())) actual.push_back(row.first);
      CHECK(actual == model);
      std::set<std::uint64_t> stamps;
      for (const auto& entry : store.state().positions) stamps.insert(entry.second.used);
      CHECK(stamps.size() == store.state().positions.size());
    }
  }
  // Refused inputs change nothing.
  const auto before = store.state();
  store.remember("", 10.0);
  store.remember("/short", 4.999);
  store.remember("/nan", std::nan(""));
  store.remember("/inf", std::numeric_limits<double>::infinity());
  store.remember("http://remote/x", 10.0);
  store.remember("/line\nbreak", 10.0);
  store.remember(std::string("/nul\0x", 6), 10.0);
  store.remember(std::string(StateStore::kMaxSourceBytes + 1, 'a'), 10.0);
  CHECK(store.state() == before);
}

// S5: StateCheckpointGate, EXHAUSTIVE. The gate has three booleans; the
// harness adds `owed` (the caller holds a running timer). Every sequence of
// caller actions is explored to a fixed point over the 16 joint states.
//
// Invariants:
//   a. the gate asks for a timer only when none is owed (never double-arms);
//   b. outside a save, timerArmed() == owed;
//   c. outside a save, dirty() implies owed -- except in the one state a
//      FAILED flushNow leaves behind (dirty, no timer), from which the next
//      request() re-arms;
//   d. a request() during a save never asks for a timer (the gate exposes
//      no saving() accessor; this is its observable effect).
struct Joint {
  StateCheckpointGate gate;
  bool owed{false};
  bool failedFlush{false};
  [[nodiscard]] unsigned key() const {
    return (gate.dirty() ? 1U : 0U) | (gate.timerArmed() ? 2U : 0U) |
           (owed ? 8U : 0U) |
           (failedFlush ? 16U : 0U);
  }
};

void checkGate(const Joint& joint) {
  CHECK(joint.gate.timerArmed() == joint.owed);
  if (joint.gate.dirty() && !joint.failedFlush) CHECK(joint.owed);
}

void testCheckpointGate() {
  std::set<unsigned> seen;
  std::vector<Joint> frontier{Joint{}};
  seen.insert(frontier.front().key());
  std::size_t transitions = 0;
  while (!frontier.empty()) {
    const Joint current = frontier.back();
    frontier.pop_back();
    std::vector<Joint> next;
    {  // request()
      Joint joint = current;
      if (joint.gate.request()) {
        CHECK(!joint.owed);
        joint.owed = true;
        joint.failedFlush = false;
      }
      CHECK(joint.gate.dirty());
      next.push_back(joint);
    }
    // save outcome x re-entrant mutation during the save
    for (const bool succeeds : {true, false}) {
      for (const bool reentrant : {true, false}) {
        if (current.owed) {  // the timer fires
          Joint joint = current;
          joint.owed = false;
          const bool rearm = joint.gate.checkpoint([&] {
            CHECK(!joint.gate.dirty());
            if (reentrant) CHECK(!joint.gate.request());
            return succeeds;
          });
          CHECK(rearm == (!succeeds || reentrant));
          joint.owed = rearm;
          next.push_back(joint);
        }
        {  // shutdown flush: the caller stops its timer first
          Joint joint = current;
          joint.owed = false;
          int calls = 0;
          const bool flushed = joint.gate.flushNow([&] {
            // A save that dirties the gate every time would never return:
            // flushNow relies on the capture converging. Mutate once.
            if (reentrant && calls++ == 0) CHECK(!joint.gate.request());
            return succeeds;
          });
          CHECK(flushed == succeeds);
          CHECK(joint.gate.dirty() == !succeeds);
          joint.failedFlush = !succeeds;
          next.push_back(joint);
        }
      }
    }
    for (const auto& joint : next) {
      ++transitions;
      checkGate(joint);
      if (seen.insert(joint.key()).second) frontier.push_back(joint);
    }
  }
  // Reachable joint states: clean, dirty-with-timer, dirty-after-failed-flush.
  CHECK(transitions == 19 && seen.size() == 3);
}

// COUNTEREXAMPLE S1b (expected to fail; registered WILL_FAIL in CMake):
// load(save(x)) == x does NOT hold for the seconds of a resume position. The
// writer uses the stream's default six significant digits, so 3723.456 s
// comes back as 3723.46 s.
void counterexamplePositionPrecision(const std::filesystem::path& directory) {
  const auto path = directory / "precision.tsv";
  StateStore store(path);
  store.remember("/movie.mkv", 3723.456);
  REQUIRE(store.save());
  StateStore reloaded(path);
  REQUIRE(reloaded.load());
  CHECK(reloaded.positionFor("/movie.mkv") == 3723.456);
}

// COUNTEREXAMPLE S5b (expected to fail; registered WILL_FAIL in CMake):
// timerArmed() is true only when the caller was told to arm a timer. When
// the save throws, checkpoint() records the timer as armed and rethrows, so
// the caller never receives the `true` that asks for it, and every later
// request() returns false: nothing checkpoints again until shutdown.
void counterexampleGateExceptionLeavesPhantomTimer() {
  StateCheckpointGate gate;
  REQUIRE(gate.request());
  bool told_to_arm = false;
  try {
    told_to_arm = gate.checkpoint([]() -> bool { throw 1; });
  } catch (int) {
  }
  REQUIRE(gate.dirty());
  // Either the gate is honest that no timer is running, or the next mutation
  // asks for one.
  CHECK(told_to_arm || !gate.timerArmed() || gate.request());
}

}  // namespace

int main(int argc, char** argv) {
  REQUIRE(argc == 2 || argc == 3);
  if (argc == 3) {
    // One directory per case: ctest runs both cases in parallel and each
    // removes its directory on exit.
    const std::filesystem::path scratch =
        std::filesystem::path(argv[1]) /
        ("invariants_state_counterexample_" + std::string(argv[2]) + ".d");
    std::filesystem::create_directories(scratch);
    if (std::string(argv[2]) == "position-precision") {
      counterexamplePositionPrecision(scratch);
    } else {
      REQUIRE(std::string(argv[2]) == "gate-exception-leaves-phantom-timer");
      counterexampleGateExceptionLeavesPhantomTimer();
    }
    std::error_code ignored;
    std::filesystem::remove_all(scratch, ignored);
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
  }
  const std::filesystem::path directory =
      std::filesystem::path(argv[1]) / "invariants_state_test.d";
  std::error_code error;
  std::filesystem::remove_all(directory, error);
  std::filesystem::create_directories(directory);
  testRoundTrip(directory);
  testClamps(directory);
  testHostileFiles(directory);
  testRecency(directory);
  testCheckpointGate();
  std::filesystem::remove_all(directory, error);
  if (failures != 0) {
    std::cerr << failures << " state invariant expectation(s) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "state invariants: all expectations passed\n";
  return EXIT_SUCCESS;
}
