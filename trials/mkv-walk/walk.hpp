// Runs one implementation of mkw.h over one case and records what it said.
#pragma once

#include "mkw.h"

#include "../harness/harness.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace mkw {

struct Api {
  explicit Api(const std::string& path)
      : library(path),
        stateSize(reinterpret_cast<decltype(&mkw_state_size)>(need("mkw_state_size"))),
        init(reinterpret_cast<decltype(&mkw_init)>(need("mkw_init"))),
        enter(reinterpret_cast<decltype(&mkw_enter)>(need("mkw_enter"))),
        next(reinterpret_cast<decltype(&mkw_next)>(need("mkw_next"))),
        copies(static_cast<std::uint64_t*>(library.symbol("trial_large_copies"))) {}

  trial::Library library;
  decltype(&mkw_state_size) stateSize;
  decltype(&mkw_init) init;
  decltype(&mkw_enter) enter;
  decltype(&mkw_next) next;
  std::uint64_t* copies;  // only in a build that counts them
  bool chargesAgain{false};  // today's code, for the element budget of a repeated step

 private:
  void* need(const char* name) const {
    void* const found = library.symbol(name);
    if (found == nullptr) {
      std::fprintf(stderr, "the library does not export %s\n", name);
      std::exit(2);
    }
    return found;
  }
};

inline constexpr mkw_limits kAppLimits{64ULL << 20U, 256U << 10U, 1'000'000, 256, 16, 8};

struct Case {
  std::string name;
  std::vector<std::byte> bytes;
  std::uint32_t scope{MKW_CLUSTER_DATA};
  std::uint64_t offset{0};
  std::uint64_t size{0};
  std::vector<mkw_track> tracks;
  mkw_limits limits{kAppLimits};
};

// What the caller of the ABI owns. It is not on the stack or the heap of the
// Walker, so that neither is charged to a walk.
struct WalkMemory {
  alignas(16) std::array<std::byte, 256U << 10U> state;
  std::array<mkw_frame, MKW_MAX_FRAMES> frames;
};
class Walker {
 public:
  Walker(const Api& api, trial::Reader& reader, std::uint64_t fileSize,
         std::span<const mkw_track> tracks, const mkw_limits& limits, WalkMemory& memory)
      : frames(memory.frames), api_(api), state_(memory.state.data()) {
    if (api_.stateSize() > memory.state.size()) {
      std::fprintf(stderr, "the state is over %zu bytes\n", memory.state.size());
      std::exit(2);
    }
    std::memset(state_, 0, api_.stateSize());
    status = api_.init(state_, &limits, tracks.data(), tracks.size(), &trial::Reader::callback,
                       &trial::Reader::cancelled, &reader, fileSize);
  }
  int enter(std::uint32_t scope, std::uint64_t offset, std::uint64_t size) {
    return api_.enter(state_, scope, offset, size);
  }
  int next() { return api_.next(state_, &event, frames.data(), frames.size()); }

  int status{MKW_TRAPPED};
  mkw_event event{};
  std::span<mkw_frame> frames;

 private:
  const Api& api_;
  void* state_;
};

inline void record(trial::Stream& stream, const mkw_event& event,
                   const mkw_frame* frames) {
  for (const std::uint64_t word :
       {std::uint64_t{event.kind}, std::uint64_t{event.flags}, event.offset, event.track,
        event.duration, static_cast<std::uint64_t>(event.discard_padding), event.timestamp,
        static_cast<std::uint64_t>(std::int64_t{event.relative_time}),
        std::uint64_t{event.lacing}, std::uint64_t{event.references},
        std::uint64_t{event.frame_count}}) {
    stream.word(word);
  }
  for (std::uint32_t i = 0; i < event.frame_count && i < MKW_MAX_FRAMES; ++i) {
    stream.word(frames[i].offset);
    stream.word(frames[i].size);
  }
  stream.close();
}

// A cancelled call and a read that failed once are repeated, as the app's
// cursor does; whatever that loses or doubles shows in the stream.
inline trial::Stream run(const Api& api, trial::Source& source, const Case& input,
                         trial::Faults faults = {}, std::uint64_t* reads = nullptr) {
  trial::Reader reader(source, faults, MKW_MAX_READ);
  trial::Stream stream;
  static WalkMemory memory;
  Walker walker(api, reader, source.size(), input.tracks, input.limits, memory);
  stream.status = walker.status;
  if (stream.status == MKW_OK) {
    stream.status = walker.enter(input.scope, input.offset, input.size);
  }
  bool retried = false;
  const std::uint64_t mostEvents = input.size / 2U + 2U;
  while (stream.status == MKW_OK) {
    const int status = walker.next();
    if (status == MKW_OK) {
      record(stream, walker.event, walker.frames.data());
      if (stream.ends.size() > mostEvents) {
        stream.broken = "more events than the input has room for";
      }
      if (stream.broken.empty()) continue;
    }
    if (status == MKW_CANCELLED && reader.cancelRaised) {
      reader.cancelRaised = false;
      continue;
    }
    if (status == MKW_IO && reader.failedOnce && !retried) {
      retried = true;
      continue;
    }
    stream.status = status;
    reader.settle();
    const bool repeats = status == MKW_END || !api.chargesAgain || input.limits.max_elements == kAppLimits.max_elements;
    if (stream.broken.empty() && repeats && walker.next() != status) {
      stream.broken = "the last status was not repeated by another call";
    }
  }
  if (stream.broken.empty()) stream.broken = reader.broken;
  if (reads != nullptr) *reads = reader.reads;
  return stream;
}

inline trial::Stream run(const Api& api, const Case& input, trial::Faults faults = {},
                         std::uint64_t* reads = nullptr) {
  trial::MemorySource source(input.bytes);
  return run(api, source, input, faults, reads);
}

}  // namespace mkw
