#include "harness.hpp"

#include <dlfcn.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <malloc/malloc.h>
// Exported by libsystem; no public header declares them.
extern "C" int thread_selfcounts(int kind, void* buffer, std::size_t size);
extern "C" void (*malloc_logger)(std::uint32_t type, std::uintptr_t zone,
                                 std::uintptr_t argument, std::uintptr_t argument2,
                                 std::uintptr_t result, std::uint32_t frames);
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

namespace trial {

std::string difference(const Stream& want, const Stream& got, Match match,
                       int firstFault) {
  if (!got.broken.empty()) {
    return got.broken;
  }
  std::ostringstream text;
  const std::size_t shared = std::min(want.ends.size(), got.ends.size());
  std::size_t begin = 0;
  for (std::size_t event = 0; event < shared; ++event) {
    const std::size_t wantEnd = want.ends[event];
    const std::size_t gotEnd = got.ends[event];
    if (wantEnd != gotEnd ||
        !std::equal(want.words.begin() + static_cast<std::ptrdiff_t>(begin),
                    want.words.begin() + static_cast<std::ptrdiff_t>(wantEnd),
                    got.words.begin() + static_cast<std::ptrdiff_t>(begin))) {
      text << "event " << event << ": want";
      for (std::size_t i = begin; i < std::min(wantEnd, begin + 16); ++i) text << ' ' << want.words[i];
      text << ", got";
      for (std::size_t i = begin; i < std::min(gotEnd, begin + 16); ++i) text << ' ' << got.words[i];
      return text.str();
    }
    begin = wantEnd;
  }
  const bool same =
      want.ends.size() == got.ends.size() && want.status == got.status;
  const bool stoppedEarly = match == Match::MayStopEarly &&
                            got.ends.size() <= want.ends.size() &&
                            got.status >= firstFault;
  if (same || stoppedEarly) {
    return {};
  }
  text << "want " << want.ends.size() << " events then status " << want.status
       << ", got " << got.ends.size() << " then " << got.status;
  return text.str();
}

void MemorySource::copy(std::uint64_t offset, std::span<std::byte> destination) {
  std::memcpy(destination.data(), bytes_.data() + offset, destination.size());
}

std::int64_t Reader::read(std::uint64_t offset, std::byte* destination,
                          std::size_t size) {
  const std::uint64_t index = reads++;
  if (trace != nullptr) {
    trace->push_back({offset, size});
  }
  const auto note = [this](const char* rule) {
    if (broken.empty()) {
      broken = rule;
    }
  };
  if (cancelRaised) {
    note("a read was started after cancellation was raised");
  }
  if (size == 0 || size > allowedRead_) {
    note("a read was empty or over the largest allowed");
  }
  if (offset >= source_.size() || size > source_.size() - offset) {
    note("a read went past the end of the file");
    return 0;
  }
  if (index == faults_.cancelAt) {
    cancelRaised = true;
  }
  if (index == faults_.failOnce) {
    failedOnce = true;
    return -1;
  }
  std::size_t count = std::min(size, faults_.largestRead);
  if (faults_.badByte >= offset && faults_.badByte - offset < count) {
    count = static_cast<std::size_t>(faults_.badByte - offset);
    if (count == 0) {
      return -1;
    }
  }
  if (descriptor >= 0 &&
      ::pread(descriptor, destination, count,
              static_cast<off_t>(offset % (descriptorBytes - count))) < 0) {
    return -1;
  }
  source_.copy(offset, {destination, count});
  bytes += count;
  return static_cast<std::int64_t>(count);
}

Library::Library(const std::string& path)
    : handle_(::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL)) {
  if (handle_ == nullptr) {
    std::fprintf(stderr, "%s\n", ::dlerror());
    std::exit(2);
  }
}

void* Library::symbol(const char* name) const { return ::dlsym(handle_, name); }

int missedBreaks(std::span<const char* const> names,
                 const std::function<std::string(int)>& check) {
  int missed = 0;
  for (std::size_t i = 0; i < names.size(); ++i) {
    const std::string found = check(static_cast<int>(i) + 1);
    missed += found.empty() ? 1 : 0;
    std::printf("  break %2zu %-58s %s\n", i + 1, names[i],
                found.empty() ? "MISSED" : ("caught: " + found.substr(0, 90)).c_str());
  }
  return missed;
}

// ---- cost -----------------------------------------------------------------

namespace {

constexpr std::size_t kStackBytes{4U << 20U};
constexpr std::uint64_t kPaint{0xA5A5A5A5A5A5A5A5ULL};

struct Heap {
  pthread_t thread{};
  std::uint64_t allocations{0};
  std::uint64_t live{0};
  std::uint64_t peak{0};
  // Live blocks by address; a full table only stops the peak from being exact.
  struct Block {
    std::uintptr_t address{0};
    std::size_t size{0};
  };
  Block blocks[4096]{};
};
Heap heap;

#if defined(__APPLE__)
constexpr std::uint32_t kLoggedAllocation{2};
constexpr std::uint32_t kLoggedFree{4};

void logAllocation(std::uint32_t type, std::uintptr_t, std::uintptr_t argument,
                   std::uintptr_t argument2, std::uintptr_t result, std::uint32_t) {
  if (pthread_equal(pthread_self(), heap.thread) == 0) {
    return;
  }
  const auto slotOf = [](std::uintptr_t address) {
    return &heap.blocks[(address >> 4U) % std::size(heap.blocks)];
  };
  if ((type & kLoggedFree) != 0) {
    Heap::Block* block = slotOf(argument);
    if (block->address == argument) {
      heap.live -= block->size;
      *block = {};
    }
  }
  if ((type & kLoggedAllocation) != 0) {
    const std::size_t size = (type & kLoggedFree) != 0 ? argument2 : argument;
    ++heap.allocations;
    *slotOf(result) = {result, size};
    heap.live += size;
    heap.peak = std::max(heap.peak, heap.live);
  }
}
#endif

struct Run {
  const std::function<void()>* body;
  Cost cost;
};

void* runMeasured(void* argument) {
  auto& run = *static_cast<Run*>(argument);
  std::uint64_t before[2]{};
  std::uint64_t after[2]{};
#if defined(__APPLE__)
  heap.thread = pthread_self();
  heap.allocations = heap.live = heap.peak = 0;
  malloc_logger = logAllocation;
  thread_selfcounts(1, before, sizeof before);
#endif
  const auto start = std::chrono::steady_clock::now();
  (*run.body)();
  const auto stop = std::chrono::steady_clock::now();
#if defined(__APPLE__)
  thread_selfcounts(1, after, sizeof after);
  malloc_logger = nullptr;
#endif
  run.cost.instructions = after[0] - before[0];
  run.cost.cycles = after[1] - before[1];
  run.cost.nanoseconds = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(stop - start).count());
  run.cost.allocations = heap.allocations;
  run.cost.heapPeak = heap.peak;
  return nullptr;
}

}  // namespace

static void keepBest(Cost& best, const Cost& cost) {
  best.instructions = std::min(best.instructions, cost.instructions);
  best.cycles = std::min(best.cycles, cost.cycles);
  best.nanoseconds = std::min(best.nanoseconds, cost.nanoseconds);
  best.stackPeak = std::min(best.stackPeak, cost.stackPeak);
}

Cost measureHere(int repeats, const std::function<void()>& body) {
  Cost best;
  for (int repeat = 0; repeat < repeats; ++repeat) {
    Run run{&body, {}};
    runMeasured(&run);
    if (repeat == 0) best = run.cost; else keepBest(best, run.cost);
  }
  return best;
}

Cost measure(int repeats, const std::function<void()>& body) {
  Cost best;
  void* const stack = ::mmap(nullptr, kStackBytes, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANON, -1, 0);
  if (stack == MAP_FAILED) {
    std::exit(2);
  }
  for (int repeat = 0; repeat < repeats; ++repeat) {
    auto* const words = static_cast<std::uint64_t*>(stack);
    std::fill_n(words, kStackBytes / sizeof *words, kPaint);
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstack(&attributes, stack, kStackBytes);
    Run run{&body, {}};
    pthread_t thread{};
    if (pthread_create(&thread, &attributes, runMeasured, &run) != 0) {
      std::exit(2);
    }
    pthread_join(thread, nullptr);
    pthread_attr_destroy(&attributes);
    const std::size_t untouched = static_cast<std::size_t>(
        std::find_if(words, words + kStackBytes / sizeof *words,
                     [](std::uint64_t word) { return word != kPaint; }) - words);
    run.cost.stackPeak = kStackBytes - untouched * sizeof *words;
    if (repeat == 0) {
      best = run.cost;
      continue;
    }
    keepBest(best, run.cost);
  }
  ::munmap(stack, kStackBytes);
  return best;
}

// ---- output ---------------------------------------------------------------

std::string grouped(std::uint64_t value) {
  std::string text = std::to_string(value);
  for (std::ptrdiff_t at = static_cast<std::ptrdiff_t>(text.size()) - 3; at > 0; at -= 3) {
    text.insert(static_cast<std::size_t>(at), ",");
  }
  return text;
}

void printTable(const std::vector<std::vector<std::string>>& rows) {
  std::vector<std::size_t> widths;
  for (const auto& row : rows) {
    widths.resize(std::max(widths.size(), row.size()));
    for (std::size_t i = 0; i < row.size(); ++i) widths[i] = std::max(widths[i], row[i].size());
  }
  for (const auto& row : rows) {
    for (std::size_t i = 0; i < row.size(); ++i) {
      std::printf(i == 0 ? "%-*s" : "  %*s", static_cast<int>(widths[i]), row[i].c_str());
    }
    std::printf("\n");
  }
}

}  // namespace trial
