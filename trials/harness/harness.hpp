// What every module trial needs and no module owns: compare what two
// implementations did, feed them bytes that fail on purpose, prove that the
// comparison catches mistakes, and count what they cost. A module adds its
// contract, its corpus and an adapter for today's code.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace trial {

// Everything one run said, as events of 64-bit words, and how it ended.
struct Stream {
  std::vector<std::uint64_t> words;
  std::vector<std::size_t> ends;  // ends[i] is one past event i in `words`
  int status{0};
  std::string broken;  // a rule of the contract the run broke, whatever it said

  void word(std::uint64_t value) { words.push_back(value); }
  void close() { ends.push_back(words.size()); }
};

enum class Match {
  Exact,
  // `got` may end in a fault before `want` does, if every event it did
  // deliver is right. Only today's code is judged by this.
  MayStopEarly,
};

// Empty when `got` is acceptable, else the first difference.
[[nodiscard]] std::string difference(const Stream& want, const Stream& got,
                                     Match match, int firstFault);

// The bytes under test. `copy` is never asked past size().
class Source {
 public:
  virtual ~Source() = default;
  [[nodiscard]] virtual std::uint64_t size() const = 0;
  virtual void copy(std::uint64_t offset, std::span<std::byte> destination) = 0;
};

class MemorySource final : public Source {
 public:
  explicit MemorySource(std::span<const std::byte> bytes) : bytes_(bytes) {}
  [[nodiscard]] std::uint64_t size() const override { return bytes_.size(); }
  void copy(std::uint64_t offset, std::span<std::byte> destination) override;

 private:
  std::span<const std::byte> bytes_;
};

inline constexpr std::uint64_t kNever{UINT64_MAX};

struct Faults {
  std::uint64_t badByte{kNever};   // no read gets this byte; reads stop short of it
  std::uint64_t failOnce{kNever};  // this read fails, and works when repeated
  std::uint64_t cancelAt{kNever};  // cancellation is raised during this read
  std::size_t largestRead{SIZE_MAX};  // longer reads come back short
};

// The read callback: counts, injects faults, and notes broken rules.
class Reader {
 public:
  struct Request {
    std::uint64_t offset;
    std::uint64_t size;
  };

  explicit Reader(Source& source, Faults faults = {}, std::size_t allowedRead = SIZE_MAX)
      : source_(source), faults_(faults), allowedRead_(allowedRead) {}

  std::int64_t read(std::uint64_t offset, std::byte* destination, std::size_t size);
  static std::int64_t callback(void* self, std::uint64_t offset,
                               std::uint8_t* destination, std::size_t size) {
    return static_cast<Reader*>(self)->read(
        offset, reinterpret_cast<std::byte*>(destination), size);
  }
  static std::int32_t cancelled(void* self) {
    return static_cast<Reader*>(self)->cancelRaised ? 1 : 0;
  }

  // No more faults that depend on counting reads; a bad byte stays bad.
  void settle() { faults_.failOnce = faults_.cancelAt = kNever; }

  std::uint64_t reads{0};
  std::uint64_t bytes{0};
  bool cancelRaised{false};
  bool failedOnce{false};
  std::string broken;
  std::vector<Request>* trace{nullptr};
  // Costs a real pread of the same length per read, so that the kernel's share
  // is counted without the file having to exist on disk.
  int descriptor{-1};
  std::uint64_t descriptorBytes{0};

 private:
  Source& source_;
  Faults faults_;
  std::size_t allowedRead_;
};

// An implementation built as a dynamic library, so that all of them are
// called in the same way and the harness is not rebuilt for one.
class Library {
 public:
  explicit Library(const std::string& path);  // exits with a message on failure
  [[nodiscard]] void* symbol(const char* name) const;  // null when absent

 private:
  void* handle_{nullptr};
};

// Runs check(n) for breaks 1..names.size(). Each must return a difference.
// Prints one line per break; returns how many were missed.
[[nodiscard]] int missedBreaks(std::span<const char* const> names,
                               const std::function<std::string(int)>& check);

// User and kernel work of one thread: the smallest of `repeats` runs, because
// everything that disturbs these counters adds to them.
struct Cost {
  std::uint64_t instructions{0};
  std::uint64_t cycles{0};
  std::uint64_t nanoseconds{0};
  std::uint64_t allocations{0};
  std::uint64_t heapPeak{0};
  std::uint64_t stackPeak{0};
};
[[nodiscard]] Cost measure(int repeats, const std::function<void()>& body);
// The same on the thread that calls, for what belongs to one; without the stack.
[[nodiscard]] Cost measureHere(int repeats, const std::function<void()>& body);

// Columns are as wide as their widest cell; the first is left-aligned.
void printTable(const std::vector<std::vector<std::string>>& rows);
[[nodiscard]] std::string grouped(std::uint64_t value);  // 1234567 -> 1,234,567

}  // namespace trial
