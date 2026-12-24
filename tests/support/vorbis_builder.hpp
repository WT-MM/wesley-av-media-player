#pragma once

// Builders for Matroska A_VORBIS CodecPrivate blobs: the identification
// header, a named (comment/setup) header of filler, and the Xiph-laced packing.
// Shared by matroska_vorbis_test.cpp and the bug-property tests.

#include "media/matroska_vorbis.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace {

using wam::media::matroska::kVorbisIdentificationHeaderBytes;

[[nodiscard]] std::vector<std::byte>
identificationHeader(std::uint8_t channels = 2U, std::uint32_t rate = 44'100U,
                     std::uint8_t packedBlockSizes = 0xBBU,
                     std::uint8_t framing = 0x01U, std::uint32_t version = 0U,
                     std::uint8_t type = 1U, const char *magic = "vorbis") {
  std::vector<std::byte> header(kVorbisIdentificationHeaderBytes,
                                std::byte{0});
  header[0] = static_cast<std::byte>(type);
  for (std::size_t index = 0; index < 6U; ++index) {
    header[index + 1U] =
        static_cast<std::byte>(static_cast<std::uint8_t>(magic[index]));
  }
  for (std::size_t index = 0; index < 4U; ++index) {
    header[7U + index] =
        static_cast<std::byte>((version >> (8U * index)) & 0xFFU);
  }
  header[11] = static_cast<std::byte>(channels);
  for (std::size_t index = 0; index < 4U; ++index) {
    header[12U + index] =
        static_cast<std::byte>((rate >> (8U * index)) & 0xFFU);
  }
  header[28] = static_cast<std::byte>(packedBlockSizes);
  header[29] = static_cast<std::byte>(framing);
  return header;
}

[[nodiscard]] std::vector<std::byte> namedHeader(std::uint8_t type,
                                                 std::size_t size,
                                                 const char *magic = "vorbis") {
  std::vector<std::byte> header(size, std::byte{0x5A});
  header[0] = static_cast<std::byte>(type);
  for (std::size_t index = 0; index < 6U && index + 1U < size; ++index) {
    header[index + 1U] =
        static_cast<std::byte>(static_cast<std::uint8_t>(magic[index]));
  }
  return header;
}

// Packs three headers the way Matroska's A_VORBIS CodecPrivate does: a count
// byte (headers - 1), Xiph-lacing lengths for all but the last, then the
// payloads. The last length is implied by the total size.
[[nodiscard]] std::vector<std::byte>
codecPrivate(std::span<const std::byte> identification,
             std::span<const std::byte> comment,
             std::span<const std::byte> setup, std::uint8_t countByte = 2U) {
  std::vector<std::byte> blob;
  blob.push_back(static_cast<std::byte>(countByte));
  const auto pushLacing = [&blob](std::size_t length) {
    while (length >= 255U) {
      blob.push_back(static_cast<std::byte>(255));
      length -= 255U;
    }
    blob.push_back(static_cast<std::byte>(length));
  };
  pushLacing(identification.size());
  pushLacing(comment.size());
  blob.insert(blob.end(), identification.begin(), identification.end());
  blob.insert(blob.end(), comment.begin(), comment.end());
  blob.insert(blob.end(), setup.begin(), setup.end());
  return blob;
}

}  // namespace
