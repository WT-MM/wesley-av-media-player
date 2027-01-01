// What the seam itself costs: a walk that does nothing but report events, and,
// in the other scope, one single-byte read before each.
#include "seam.hpp"

#include <array>

namespace {

class Noop {
 public:
  Noop(wam::media::SeekableByteReader& reader, wam::media::CancellationToken,
       const mkw_limits&, std::span<const mkw_track>)
      : reader_(reader) {}
  int enter(std::uint32_t scope, std::uint64_t offset, std::uint64_t size) {
    reads_ = scope == MKW_SEGMENT_DATA;
    at_ = offset;
    left_ = size;
    return MKW_OK;
  }
  int next(mkw_event& out, std::span<mkw_frame>) {
    if (left_ == 0) return MKW_END;
    --left_;
    std::array<std::byte, 1> byte{};
    if (reads_ && !reader_.readAt(at_, byte)) return MKW_IO;
    out.kind = MKW_BLOCK;
    return MKW_OK;
  }

 private:
  wam::media::SeekableByteReader& reader_;
  std::uint64_t at_{0};
  std::uint64_t left_{0};
  bool reads_{false};
};

}  // namespace

MKW_EXPORT_WALK(Noop)
