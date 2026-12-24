#pragma once

// A DVD sub-picture (SPU) packet builder, shared by subtitle_bitmap_test.cpp
// and the bug-property tests.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace wam::test {

namespace vobsub_detail {
inline void appendU16(std::vector<std::uint8_t>& out, std::uint16_t value) {
  out.push_back(static_cast<std::uint8_t>(value >> 8));
  out.push_back(static_cast<std::uint8_t>(value & 0xFF));
}
}  // namespace vobsub_detail

// A 4x4 sub-picture at (10,20): even rows colour 1, odd rows colour 2.
inline std::vector<std::uint8_t> vobsubPacket(std::uint16_t stopDelay, bool forced,
                                              bool withStop = true) {
  std::vector<std::uint8_t> p;
  vobsub_detail::appendU16(p, 0);  // packet size, patched below
  vobsub_detail::appendU16(p, 0);  // control offset, patched below

  const std::size_t topOffset = p.size();
  // "run to end of line" is the four-nibble form with run 0: 0x000C | colour.
  p.insert(p.end(), {0x00, 0x01, 0x00, 0x01});  // rows 0 and 2, colour 1
  const std::size_t bottomOffset = p.size();
  p.insert(p.end(), {0x00, 0x02, 0x00, 0x02});  // rows 1 and 3, colour 2

  const std::size_t controlOffset = p.size();
  vobsub_detail::appendU16(p, 0);  // delay 0 -> starts at the block timestamp
  const std::size_t nextField = p.size();
  vobsub_detail::appendU16(p, 0);  // next sequence offset, patched below
  if (forced) {
    p.push_back(0x00);  // forced display
  }
  p.push_back(0x01);  // start display
  p.push_back(0x03);  // set palette: colours 3,2,1,0 -> idx 3,2,1,0
  p.push_back(0x32);
  p.push_back(0x10);
  p.push_back(0x04);  // set alpha: colours 3,2,1 opaque, colour 0 transparent
  p.push_back(0xFF);
  p.push_back(0xF0);
  p.push_back(0x05);  // display area x1=10 x2=13 y1=20 y2=23
  p.push_back(0x00);
  p.push_back(0xA0);
  p.push_back(0x0D);
  p.push_back(0x01);
  p.push_back(0x40);
  p.push_back(0x17);
  p.push_back(0x06);  // pixel-data offsets
  vobsub_detail::appendU16(p, static_cast<std::uint16_t>(topOffset));
  vobsub_detail::appendU16(p, static_cast<std::uint16_t>(bottomOffset));
  p.push_back(0xFF);  // end of commands

  std::size_t secondOffset = controlOffset;
  if (withStop) {
    secondOffset = p.size();
    vobsub_detail::appendU16(p, stopDelay);
    vobsub_detail::appendU16(p, static_cast<std::uint16_t>(secondOffset));  // points at itself
    p.push_back(0x02);  // stop display
    p.push_back(0xFF);
  }
  p[nextField] = static_cast<std::uint8_t>(secondOffset >> 8);
  p[nextField + 1] = static_cast<std::uint8_t>(secondOffset & 0xFF);

  p[0] = static_cast<std::uint8_t>(p.size() >> 8);
  p[1] = static_cast<std::uint8_t>(p.size() & 0xFF);
  p[2] = static_cast<std::uint8_t>(controlOffset >> 8);
  p[3] = static_cast<std::uint8_t>(controlOffset & 0xFF);
  return p;
}

}  // namespace wam::test
