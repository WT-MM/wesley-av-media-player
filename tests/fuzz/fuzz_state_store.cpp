// The persisted state file (~/Library/Application Support/.../state), loaded
// at every launch. Not attacker-reachable by opening media, but a corrupted
// or hand-edited file must never take the app down.
#include "fuzz_support.hpp"

#include "state_store.hpp"


WAM_FUZZ_TARGET(state_store) {
  const auto path = wam::fuzz::stage("wam-fuzz-state", {data, size});
  wam::StateStore store(path);
  if (store.load()) {
    const auto& state = store.state();
    WAM_FUZZ_CHECK(state.positions.size() <= wam::StateStore::kMaxPositions);
    // A loaded state survives its own save and reload unchanged in shape.
    if (store.save()) {
      wam::StateStore reloaded(path);
      WAM_FUZZ_CHECK(reloaded.load());
      const auto& again = reloaded.state();
      WAM_FUZZ_CHECK(again.positions.size() == state.positions.size());
      WAM_FUZZ_CHECK(again.recent_files == state.recent_files);
      WAM_FUZZ_CHECK(again.saved_queue == state.saved_queue);
      WAM_FUZZ_CHECK(again.saved_queue_current == state.saved_queue_current);
      WAM_FUZZ_CHECK(again.output_device_uid == state.output_device_uid);
      WAM_FUZZ_CHECK(again.file_memories.size() == state.file_memories.size());
      for (const auto& [source, memory] : state.file_memories) {
        const auto* kept = reloaded.memoryFor(source);
        WAM_FUZZ_CHECK(kept != nullptr);
        auto expected = memory;
        expected.used = kept->used;  // renumbered in file order
        WAM_FUZZ_CHECK(*kept == expected);
      }
    }
  }
  std::error_code ignored;
  std::filesystem::remove(path, ignored);
  return 0;
}
