// libFuzzer entry for a single-harness executable: exactly one
// WAM_FUZZ_TARGET is linked beside this file.
#include "fuzz_support.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  static const auto entry = [] {
    auto& targets = wam::fuzz::registry();
    if (targets.size() != 1) wam::fuzz::fail("one target per fuzzer", __FILE__, __LINE__);
    return targets.front().entry;
  }();
  return entry(data, size);
}
