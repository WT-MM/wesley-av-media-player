// How a C++ implementation is plugged into mkw.h: the callbacks as today's
// SeekableByteReader and CancellationToken, and the four exports. Every C++
// arm includes this file, so that the seam costs all of them the same.
#pragma once

#include "mkw.h"

#include "media/byte_source.hpp"

#include <cstring>
#include <new>

namespace mkw {

// SeekableByteReader promises all of the bytes or false, so a short read is
// asked again for its rest.
class SeamReader final : public wam::media::SeekableByteReader {
 public:
  SeamReader(mkw_read read, mkw_cancelled cancelled, void* context, std::uint64_t size)
      : read_(read), cancelled_(cancelled), context_(context), size_(size) {}

  [[nodiscard]] std::uint64_t size() const noexcept override { return size_; }
  [[nodiscard]] bool readAt(std::uint64_t offset,
                            std::span<std::byte> destination) noexcept override {
    while (!destination.empty()) {
      const std::int64_t count = readSome(offset, destination);
      if (count <= 0) {
        return false;
      }
      offset += static_cast<std::uint64_t>(count);
      destination = destination.subspan(static_cast<std::size_t>(count));
    }
    return true;
  }
  // The callback as it is. An arm has no use for it: the app's readers have
  // only readAt.
  [[nodiscard]] std::int64_t readSome(std::uint64_t offset,
                                      std::span<std::byte> destination) noexcept {
    return read_(context_, offset, reinterpret_cast<std::uint8_t*>(destination.data()),
                 destination.size());
  }
  [[nodiscard]] wam::media::CancellationToken token() const noexcept {
    return {this, [](const void* self) noexcept {
              const auto& reader = *static_cast<const SeamReader*>(self);
              return reader.cancelled_(reader.context_) != 0;
            }};
  }

 private:
  mkw_read read_;
  mkw_cancelled cancelled_;
  void* context_;
  std::uint64_t size_;
};

}  // namespace mkw

// Use it outside every namespace. Walk needs:
//   Walk(wam::media::SeekableByteReader&, wam::media::CancellationToken,
//        const mkw_limits&, std::span<const mkw_track>)
//   int enter(std::uint32_t scope, std::uint64_t offset, std::uint64_t size)
//   int next(mkw_event& out, std::span<mkw_frame> frames)   // out is zeroed
#define MKW_EXPORT_WALK(Walk)                                                      \
  namespace {                                                                      \
  struct MkwState {                                                                \
    mkw::SeamReader reader;                                                        \
    Walk walk;                                                                     \
    MkwState(mkw::SeamReader seam, const mkw_limits& limits,                       \
             std::span<const mkw_track> tracks)                                    \
        : reader(seam), walk(reader, reader.token(), limits, tracks) {}            \
  };                                                                               \
  }                                                                                \
  extern "C" std::uint64_t mkw_state_size(void) { return sizeof(MkwState); }       \
  extern "C" std::int32_t mkw_init(void* state, const mkw_limits* limits,          \
                                   const mkw_track* tracks, std::size_t count,     \
                                   mkw_read read, mkw_cancelled cancelled,         \
                                   void* context, std::uint64_t size) {            \
    if (count > MKW_MAX_TRACKS) return MKW_LIMIT;                                  \
    new (state) MkwState(mkw::SeamReader(read, cancelled, context, size), *limits, \
                         std::span<const mkw_track>(tracks, count));               \
    return MKW_OK;                                                                 \
  }                                                                                \
  extern "C" std::int32_t mkw_enter(void* state, std::uint32_t scope,              \
                                    std::uint64_t offset, std::uint64_t size) {    \
    return static_cast<MkwState*>(state)->walk.enter(scope, offset, size);         \
  }                                                                                \
  extern "C" std::int32_t mkw_next(void* state, mkw_event* out, mkw_frame* frames, \
                                   std::size_t capacity) {                         \
    *out = {};                                                                     \
    return static_cast<MkwState*>(state)->walk.next(                               \
        *out, std::span<mkw_frame>(frames, capacity));                             \
  }
