// Differential fuzz target. MKW_ORACLE and MKW_IMPLEMENTATIONS (separated by
// ':') name the libraries; an input on which one of them differs from the
// oracle aborts. An input is 6 bytes of settings, then the bytes to walk.
#include "corpus.hpp"

namespace {

using namespace mkw;

struct Setup {
  Setup() {
    const auto setting = [](const char* name) {
      const char* const value = std::getenv(name);
      if (value == nullptr) {
        std::fprintf(stderr, "%s is not set\n", name);
        std::exit(2);
      }
      return std::string(value);
    };
    oracle = new Api(setting("MKW_ORACLE"));
    std::string rest = setting("MKW_IMPLEMENTATIONS");
    while (!rest.empty()) {
      const auto at = rest.find(':');
      subjects.push_back(new Api(rest.substr(0, at)));
      rest = at == std::string::npos ? "" : rest.substr(at + 1);
    }
  }
  Api* oracle{nullptr};
  std::vector<Api*> subjects;
};

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  static const Setup setup;
  constexpr std::size_t kSettings{6};
  if (size < kSettings) return 0;
  Case input;
  input.name = "fuzzed";
  const auto* const bytes = reinterpret_cast<const std::byte*>(data);
  input.bytes.assign(bytes + kSettings, bytes + size);
  input.scope = (data[0] & 1U) != 0 ? MKW_SEGMENT_DATA : MKW_CLUSTER_DATA;
  input.offset = std::min<std::uint64_t>(data[0] >> 5U, input.bytes.size());
  input.size = input.bytes.size() - input.offset;
  input.tracks = usualTracks();
  for (std::size_t i = 0; i < input.tracks.size(); ++i) input.tracks[i].selected = (data[1] >> i) & 1U;
  if ((data[1] & 0x10U) != 0) input.tracks[0].max_frame_bytes = 1 + (data[1] >> 5U);
  if ((data[0] & 2U) != 0) input.limits.max_block_bytes = 16;
  if ((data[0] & 4U) != 0) input.limits.max_size_width = 2;
  if ((data[0] & 8U) != 0) input.limits.max_frames = 3;
  if ((data[0] & 16U) != 0) input.limits.max_references = 1;
  trial::Faults faults;
  if (data[2] != 0) faults.largestRead = data[2];
  const std::uint64_t at = (std::uint64_t{data[3]} << 8U) | data[4];
  bool resumes = false;
  switch (data[5] & 3U) {
    case 1: faults.badByte = at; break;
    case 2: faults.failOnce = at; resumes = true; break;
    case 3: faults.cancelAt = at; faults.largestRead = SIZE_MAX; resumes = true; break;
    default:
      if ((data[5] & 4U) != 0 && input.scope == MKW_CLUSTER_DATA) input.limits.max_elements = 1U + (data[5] >> 3U);
  }
  const trial::Stream want = run(*setup.oracle, input, resumes ? trial::Faults{} : faults);
  for (const Api* const subject : setup.subjects) {
    const std::string found =
        difference(want, run(*subject, input, faults), trial::Match::Exact, MKW_IO);
    if (!found.empty()) {
      std::fprintf(stderr, "implementation differs from the oracle: %s\n", found.c_str());
      std::abort();
    }
  }
  return 0;
}
