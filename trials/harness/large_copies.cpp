// Linked into the counting build of an implementation: its calls to memcpy
// and memmove of 256 bytes or more are counted, as Blood counts buffer
// copies. Smaller ones are values, not buffers.
#include <cstddef>
#include <cstdint>

extern "C" {
std::uint64_t trial_large_copies{0};

void* memmove(void* destination, const void* source, std::size_t size) {
  trial_large_copies += size >= 256 ? 1U : 0U;
  auto* to = static_cast<volatile unsigned char*>(destination);
  const auto* from = static_cast<const volatile unsigned char*>(source);
  if (to < from) {
    for (std::size_t i = 0; i < size; ++i) to[i] = from[i];
  } else {
    for (std::size_t i = size; i > 0; --i) to[i - 1] = from[i - 1];
  }
  return destination;
}
void* memcpy(void* destination, const void* source, std::size_t size) {
  return memmove(destination, source, size);
}
}
