#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace wam::media {

// Container-neutral byte access shared by every demuxer. Readers must either
// fill the complete destination or return false.
class SeekableByteReader {
 public:
  virtual ~SeekableByteReader() = default;
  [[nodiscard]] virtual std::uint64_t size() const noexcept = 0;
  [[nodiscard]] virtual bool
  readAt(std::uint64_t offset, std::span<std::byte> destination) noexcept = 0;
};

struct CancellationToken {
  const void* context{nullptr};
  bool (*probe)(const void*) noexcept{nullptr};

  [[nodiscard]] bool cancelled() const noexcept {
    return probe != nullptr && probe(context);
  }
};

struct ByteRange {
  std::uint64_t offset{0};
  std::uint64_t size{0};

  friend constexpr bool operator==(ByteRange, ByteRange) = default;
};

struct FrameRange {
  ByteRange bytes;

  friend constexpr bool operator==(FrameRange, FrameRange) = default;
};

// One sequential read: the Matroska copy chunk, the MPEG-TS read window and
// the libavformat AVIO buffer, so every demuxer presents the same I/O shape to
// the page cache.
inline constexpr std::size_t kSequentialReadBytes{64U * 1024U};

// What "the file did not change" means for every reader that holds a plan
// built from a file's bytes: the bytes reachable through the retained
// descriptor are still the bytes the plan was built against. dev+ino catch a
// replaced file, size catches truncation and extension, and mtime catches any
// write to the content.
//
// st_ctime is deliberately NOT part of that identity. ctime is the
// INODE-metadata timestamp: it moves for xattr writes, chmod, chown,
// link-count and rename -- none of which touch a single content byte. On
// macOS those happen to a media file constantly and from outside this
// process: Spotlight/mds indexing, iCloud/FileProvider sync bookkeeping,
// quarantine and last-used-date stamping. Including ctime would report "the
// file changed" for events that are, by construction, not changes to the
// file's content -- a false positive whose probability grows with how long
// the plan is held and with how busy the machine's metadata daemons are. It
// surfaced as a load-dependent Matroska-only open/playback failure
// (FileChanged -> SourceOpen/SourceRead -> Protocol/Decode -> fallback) that
// the AVFoundation route, which makes no such assertion, never shows.
//
// What dropping ctime gives up is only the case of an in-place, byte-count-
// preserving write whose mtime is then restored by an explicit utimes() call.
// That is deliberate forgery, not a hazard a local media player is defending
// against, and every honest mutation still moves mtime or size.
struct FileIdentity {
  std::uint64_t device{}, inode{}, size{};
  // On Windows modifiedSeconds holds the raw FILETIME (100 ns units).
  std::int64_t modifiedSeconds{}, modifiedNanoseconds{};

  // Empty unless the descriptor names a regular file.
  [[nodiscard]] static std::optional<FileIdentity> of(int descriptor) noexcept;

  friend bool operator==(const FileIdentity&, const FileIdentity&) = default;

  // The same file, as a recorder leaves it that has only added to its end.
  [[nodiscard]] bool grownFrom(const FileIdentity& earlier) const noexcept {
    return device == earlier.device && inode == earlier.inode && size >= earlier.size;
  }
};

// pread-backed reader over one retained descriptor.
class StableFileReader final : public SeekableByteReader {
 public:
  [[nodiscard]] static std::shared_ptr<StableFileReader>
  open(const std::filesystem::path& path) noexcept;
  ~StableFileReader() override;
  StableFileReader(const StableFileReader&) = delete;
  StableFileReader& operator=(const StableFileReader&) = delete;

  [[nodiscard]] std::uint64_t size() const noexcept override {
    return identity_.size;
  }
  [[nodiscard]] bool readAt(std::uint64_t offset,
                            std::span<std::byte> destination) noexcept override;
  // True while the descriptor keeps the FileIdentity it had at open.
  [[nodiscard]] bool unchanged() const noexcept;

 private:
  StableFileReader(int descriptor, FileIdentity identity) noexcept
      : descriptor_(descriptor), identity_(identity) {}

  int descriptor_{-1};
  FileIdentity identity_{};
};

// The arm64 macOS VM page. A smaller page elsewhere only means a header walk
// reads up to this much around each header instead of one page.
inline constexpr std::size_t kHeaderWalkPageBytes{16U * 1024U};

// Serves a whole-file walk from one sequential window instead of a pread per
// Block header and payload byte: the walk visits every Block of every track in
// file order. Reads larger than the window go straight to the file.
//
// `pageAligned` is for walks that read only headers and skip the payloads
// between them: the window is then the aligned page holding the request, which
// the kernel faults in whole for a one-byte pread anyway, so the walk touches
// exactly the pages it touched unbuffered. A request straddling two pages goes
// straight to the file.
class WindowedReader final : public SeekableByteReader {
 public:
  explicit WindowedReader(SeekableByteReader& file,
                          std::size_t windowBytes = 1U << 20U,
                          bool pageAligned = false)
      : file_(file), window_(windowBytes), pageAligned_(pageAligned) {}
  [[nodiscard]] std::uint64_t size() const noexcept override {
    return file_.size();
  }
  [[nodiscard]] bool readAt(std::uint64_t offset,
                            std::span<std::byte> destination) noexcept override {
    if (destination.size() > window_.size()) {
      return file_.readAt(offset, destination);
    }
    if (offset < start_ || offset - start_ > length_ ||
        destination.size() > length_ - (offset - start_)) {
      const std::uint64_t size = file_.size();
      if (offset > size || destination.size() > size - offset) {
        return false;
      }
      const std::uint64_t start =
          pageAligned_ ? offset - offset % window_.size() : offset;
      if (destination.size() > window_.size() - (offset - start)) {
        return file_.readAt(offset, destination);
      }
      length_ = static_cast<std::size_t>(
          std::min<std::uint64_t>(window_.size(), size - start));
      start_ = start;
      if (!file_.readAt(start, std::span(window_).first(length_))) {
        length_ = 0;
        return false;
      }
    }
    std::copy_n(window_.begin() + static_cast<std::ptrdiff_t>(offset - start_),
                destination.size(), destination.begin());
    return true;
  }

 private:
  SeekableByteReader& file_;
  std::vector<std::byte> window_;
  bool pageAligned_;
  std::uint64_t start_{0};
  std::size_t length_{0};
};

}  // namespace wam::media
