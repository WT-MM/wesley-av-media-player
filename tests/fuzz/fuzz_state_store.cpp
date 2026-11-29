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
      WAM_FUZZ_CHECK(reloaded.state().positions.size() == state.positions.size());
    }
  }
  std::error_code ignored;
  std::filesystem::remove(path, ignored);
  return 0;
}
