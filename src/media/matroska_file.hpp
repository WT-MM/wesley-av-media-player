#pragma once
#include "media/byte_source.hpp"

#include <filesystem>
#include <memory>

// A Matroska file as far as it is whole. A recorder that crashed, is still at it,
// or a download that stopped leaves a last element that runs past the end of the
// file, and sizes and a length that were to be filled in, or that are not true of
// what is there. A file as long as its Segment says counts as finished, also if a
// download was to fill it and part of it is still empty.
namespace wam::media::matroska {

struct WholePart {
  // What to parse: the file itself if it is finished. Otherwise it ends with the
  // last whole Block, the sizes of the Segment and of a Cluster that is cut are
  // unknown, and no length is stated, as in a live recording.
  std::shared_ptr<SeekableByteReader> reader;
  // More may be added to its end; what is there stays.
  bool unfinished{false};
};
// How much of the file will be read.
enum class Extent : std::uint8_t {
  All,
  Head,  // the track table: an unfinished file ends before its first Cluster
};
// A finished file costs three small reads, any other one for each Cluster, and one
// for each Block of a Cluster without a size. Gives the file as it is if it is not
// Matroska, or cannot be read.
[[nodiscard]] WholePart wholePart(std::shared_ptr<SeekableByteReader> file,
                                  CancellationToken cancellation, Extent extent = Extent::All);

struct OpenedFile {
  std::shared_ptr<StableFileReader> file;      // null if it cannot be opened
  std::shared_ptr<SeekableByteReader> reader;  // its whole part
};
[[nodiscard]] OpenedFile openFile(const std::filesystem::path& path, CancellationToken cancellation,
                                  Extent extent = Extent::All) noexcept;

}  // namespace wam::media::matroska
