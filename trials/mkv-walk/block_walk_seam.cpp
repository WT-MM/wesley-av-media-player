// BlockWalk behind mkw.h, whose MKW_OK is not 0. Only the trial needs this.
#include "block_walk.hpp"
#include "seam.hpp"

namespace {

struct SeamWalk : wam::media::matroska::BlockWalk {
  using BlockWalk::BlockWalk;
  static int verdict(int status) { return status == 0 ? MKW_OK : status; }
  int enter(std::uint32_t scope, std::uint64_t offset, std::uint64_t size) {
    return verdict(BlockWalk::enter(scope, offset, size));
  }
  int next(mkw_event& out, std::span<mkw_frame> frames) {
    return verdict(BlockWalk::next(out, frames));
  }
};

}  // namespace

MKW_EXPORT_WALK(SeamWalk)
