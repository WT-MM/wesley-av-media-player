// What the trial asks of a transport stream reader: the calls that
// NativeCustomSourceCore makes, in the app's own types, up to the bytes that a
// decoder is given. Each implementation is a dynamic library, so that the old
// and the new code, which share their names, can run side by side.
#pragma once

#include "media/byte_source.hpp"
#include "media/native_media_source.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace tsr {

using namespace wam::media;

// One access unit of video, or one PES packet of sound.
struct Unit {
  MediaTime presentation{};
  MediaTime decode{};
  MediaTime duration{};
  bool keyFrame{false};
  bool cold{false};  // decodable by a decoder that has seen nothing
  bool referenceMissing{false};  // a picture that it may need was lost
  // H.264 and HEVC with length prefixes, everything else as in the stream.
  // Valid until the next call for the same lane.
  std::span<const std::byte> bytes;
};

enum class Got : std::uint8_t { Unit, End, Cancelled, Failed };

// One generation: both lanes from where a seek landed.
class Lanes {
 public:
  virtual ~Lanes() = default;
  virtual Got next(bool video, Unit& unit, CancellationToken cancellation) = 0;
  MediaRefusalClass error{MediaRefusalClass::None};
  std::string message;
};

class Asset {
 public:
  virtual ~Asset() = default;
  // Null with `error` and `message` when the seek is refused.
  virtual std::unique_ptr<Lanes> seek(MediaTime target, MediaSeekMode mode, CancellationToken cancellation) = 0;
  [[nodiscard]] virtual MediaTime duration() const = 0;
  [[nodiscard]] virtual bool hasAudio() const = 0;
  MediaRefusalClass error{MediaRefusalClass::None};
  std::string message;
};

class Implementation {
 public:
  virtual ~Implementation() = default;
  // `asset` is null when the file is refused; `error` and `message` say why.
  virtual std::unique_ptr<Asset> open(const std::string& path, MediaRefusalClass& error, std::string& message) = 0;
  virtual std::unique_ptr<Asset> open(std::shared_ptr<SeekableByteReader> reader, CancellationToken cancellation,
                                      MediaRefusalClass& error, std::string& message) = 0;
};

}  // namespace tsr

extern "C" __attribute__((visibility("default"))) tsr::Implementation* implementation();
