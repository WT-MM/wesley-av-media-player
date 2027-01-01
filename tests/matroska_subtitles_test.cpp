#include "media/matroska_subtitles.hpp"

#if defined(_WIN32)
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <cstring>
#include <fstream>
#include <optional>
#include <span>
#include <utility>
#include <iostream>
#include <string>
#include <vector>

#include "support/ebml_builder.hpp"
#include "support/expect.hpp"
#include "support/indexed_film.hpp"
#include "support/vobsub_builder.hpp"

namespace {

using namespace wam::media;
using namespace wam::media::matroska;


void expectText(const std::string& actual, const std::string& expected,
                const char* message) {
  if (actual != expected) {
    std::cerr << "FAIL: " << message << "\n  expected [" << expected
              << "]\n  actual   [" << actual << "]\n";
    ++failures;
  }
}

constexpr std::int64_t kSecond = 1'000'000'000;

// REAL ffmpeg-muxed Matroska, not a hand-built fixture, so this test is a
// statement about what the muxers people actually use write. Produced by:
//
//   ffmpeg -i en.srt -i fr.srt -i ass.ass -map 0 -map 1 -map 2 -c:s copy \
//     -f matroska \
//     -metadata:s:0 language=eng -metadata:s:0 title="English (SDH)" \
//     -metadata:s:1 language=fre -metadata:s:1 title="Francais" \
//     -metadata:s:2 language=jpn -metadata:s:2 title="ASS" \
//     -disposition:0 0 -disposition:1 default -disposition:2 forced tiny.mkv
//
// Three text tracks in one Segment: S_TEXT/UTF8 x2 and S_TEXT/ASS, carrying
// between them a Name, a Language, FlagDefault on exactly one track and
// FlagForced on exactly one other -- i.e. every field the Subtitles menu
// labels an entry with and every flag the default-selection policy reads.
// Each cue is a BlockGroup with a BlockDuration, which is how text is muxed.
constexpr std::array<unsigned char, 2131> kThreeTextTracksMkv{
    0x1a, 0x45, 0xdf, 0xa3, 0xa3, 0x42, 0x86, 0x81, 0x01, 0x42, 0xf7, 0x81, 0x01, 0x42, 0xf2, 0x81,
    0x04, 0x42, 0xf3, 0x81, 0x08, 0x42, 0x82, 0x88, 0x6d, 0x61, 0x74, 0x72, 0x6f, 0x73, 0x6b, 0x61,
    0x42, 0x87, 0x81, 0x04, 0x42, 0x85, 0x81, 0x02, 0x18, 0x53, 0x80, 0x67, 0x01, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x08, 0x1f, 0x11, 0x4d, 0x9b, 0x74, 0xc0, 0xbf, 0x84, 0x00, 0xe2, 0xb4, 0x5c, 0x4d,
    0xbb, 0x8b, 0x53, 0xab, 0x84, 0x15, 0x49, 0xa9, 0x66, 0x53, 0xac, 0x81, 0xa1, 0x4d, 0xbb, 0x8b,
    0x53, 0xab, 0x84, 0x16, 0x54, 0xae, 0x6b, 0x53, 0xac, 0x81, 0xf1, 0x4d, 0xbb, 0x8c, 0x53, 0xab,
    0x84, 0x12, 0x54, 0xc3, 0x67, 0x53, 0xac, 0x82, 0x03, 0xc8, 0x4d, 0xbb, 0x8c, 0x53, 0xab, 0x84,
    0x1c, 0x53, 0xbb, 0x6b, 0x53, 0xac, 0x82, 0x07, 0x0c, 0xec, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x53, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x15, 0x49, 0xa9, 0x66, 0xcb, 0xbf, 0x84, 0x30, 0xaf, 0x29, 0x96,
    0x2a, 0xd7, 0xb1, 0x83, 0x0f, 0x42, 0x40, 0x4d, 0x80, 0x8d, 0x4c, 0x61, 0x76, 0x66, 0x36, 0x32,
    0x2e, 0x31, 0x32, 0x2e, 0x31, 0x30, 0x32, 0x57, 0x41, 0x8d, 0x4c, 0x61, 0x76, 0x66, 0x36, 0x32,
    0x2e, 0x31, 0x32, 0x2e, 0x31, 0x30, 0x32, 0x73, 0xa4, 0x90, 0xdc, 0xeb, 0x5b, 0xe2, 0x59, 0xc8,
    0x2b, 0x56, 0x50, 0x1a, 0x92, 0xdb, 0x18, 0x1e, 0x45, 0x9a, 0x44, 0x89, 0x88, 0x40, 0xd9, 0x64,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x16, 0x54, 0xae, 0x6b, 0x42, 0xd1, 0xbf, 0x84, 0x5d, 0xe0, 0x92,
    0xca, 0xae, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3f, 0xd7, 0x81, 0x01, 0x73, 0xc5, 0x88,
    0x50, 0x08, 0x4e, 0xee, 0x6b, 0x9a, 0x10, 0x65, 0x9c, 0x81, 0x00, 0x53, 0x6e, 0x8d, 0x45, 0x6e,
    0x67, 0x6c, 0x69, 0x73, 0x68, 0x20, 0x28, 0x53, 0x44, 0x48, 0x29, 0x22, 0xb5, 0x9c, 0x83, 0x65,
    0x6e, 0x67, 0x88, 0x81, 0x00, 0x86, 0x8b, 0x53, 0x5f, 0x54, 0x45, 0x58, 0x54, 0x2f, 0x55, 0x54,
    0x46, 0x38, 0x83, 0x81, 0x11, 0x55, 0xee, 0x81, 0x00, 0xae, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x37, 0xd7, 0x81, 0x02, 0x73, 0xc5, 0x88, 0x00, 0xe8, 0x1e, 0xcc, 0x7a, 0xf1, 0x04, 0x3e,
    0x9c, 0x81, 0x00, 0x53, 0x6e, 0x88, 0x46, 0x72, 0x61, 0x6e, 0x63, 0x61, 0x69, 0x73, 0x22, 0xb5,
    0x9c, 0x83, 0x66, 0x72, 0x65, 0x86, 0x8b, 0x53, 0x5f, 0x54, 0x45, 0x58, 0x54, 0x2f, 0x55, 0x54,
    0x46, 0x38, 0x83, 0x81, 0x11, 0x55, 0xee, 0x81, 0x00, 0xae, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x02, 0x3a, 0xd7, 0x81, 0x03, 0x73, 0xc5, 0x88, 0x56, 0x11, 0xec, 0x5d, 0xcf, 0x2d, 0x59, 0x1e,
    0x9c, 0x81, 0x00, 0x53, 0x6e, 0x83, 0x41, 0x53, 0x53, 0x22, 0xb5, 0x9c, 0x83, 0x6a, 0x70, 0x6e,
    0x88, 0x81, 0x00, 0x55, 0xaa, 0x81, 0x01, 0x86, 0x8a, 0x53, 0x5f, 0x54, 0x45, 0x58, 0x54, 0x2f,
    0x41, 0x53, 0x53, 0x83, 0x81, 0x11, 0x55, 0xee, 0x81, 0x00, 0x63, 0xa2, 0x41, 0xfe, 0x5b, 0x53,
    0x63, 0x72, 0x69, 0x70, 0x74, 0x20, 0x49, 0x6e, 0x66, 0x6f, 0x5d, 0x0a, 0x53, 0x63, 0x72, 0x69,
    0x70, 0x74, 0x54, 0x79, 0x70, 0x65, 0x3a, 0x20, 0x76, 0x34, 0x2e, 0x30, 0x30, 0x2b, 0x0a, 0x50,
    0x6c, 0x61, 0x79, 0x52, 0x65, 0x73, 0x58, 0x3a, 0x20, 0x36, 0x34, 0x30, 0x0a, 0x50, 0x6c, 0x61,
    0x79, 0x52, 0x65, 0x73, 0x59, 0x3a, 0x20, 0x33, 0x36, 0x30, 0x0a, 0x0a, 0x5b, 0x56, 0x34, 0x2b,
    0x20, 0x53, 0x74, 0x79, 0x6c, 0x65, 0x73, 0x5d, 0x0a, 0x46, 0x6f, 0x72, 0x6d, 0x61, 0x74, 0x3a,
    0x20, 0x4e, 0x61, 0x6d, 0x65, 0x2c, 0x20, 0x46, 0x6f, 0x6e, 0x74, 0x6e, 0x61, 0x6d, 0x65, 0x2c,
    0x20, 0x46, 0x6f, 0x6e, 0x74, 0x73, 0x69, 0x7a, 0x65, 0x2c, 0x20, 0x50, 0x72, 0x69, 0x6d, 0x61,
    0x72, 0x79, 0x43, 0x6f, 0x6c, 0x6f, 0x75, 0x72, 0x2c, 0x20, 0x53, 0x65, 0x63, 0x6f, 0x6e, 0x64,
    0x61, 0x72, 0x79, 0x43, 0x6f, 0x6c, 0x6f, 0x75, 0x72, 0x2c, 0x20, 0x4f, 0x75, 0x74, 0x6c, 0x69,
    0x6e, 0x65, 0x43, 0x6f, 0x6c, 0x6f, 0x75, 0x72, 0x2c, 0x20, 0x42, 0x61, 0x63, 0x6b, 0x43, 0x6f,
    0x6c, 0x6f, 0x75, 0x72, 0x2c, 0x20, 0x42, 0x6f, 0x6c, 0x64, 0x2c, 0x20, 0x49, 0x74, 0x61, 0x6c,
    0x69, 0x63, 0x2c, 0x20, 0x55, 0x6e, 0x64, 0x65, 0x72, 0x6c, 0x69, 0x6e, 0x65, 0x2c, 0x20, 0x53,
    0x74, 0x72, 0x69, 0x6b, 0x65, 0x4f, 0x75, 0x74, 0x2c, 0x20, 0x53, 0x63, 0x61, 0x6c, 0x65, 0x58,
    0x2c, 0x20, 0x53, 0x63, 0x61, 0x6c, 0x65, 0x59, 0x2c, 0x20, 0x53, 0x70, 0x61, 0x63, 0x69, 0x6e,
    0x67, 0x2c, 0x20, 0x41, 0x6e, 0x67, 0x6c, 0x65, 0x2c, 0x20, 0x42, 0x6f, 0x72, 0x64, 0x65, 0x72,
    0x53, 0x74, 0x79, 0x6c, 0x65, 0x2c, 0x20, 0x4f, 0x75, 0x74, 0x6c, 0x69, 0x6e, 0x65, 0x2c, 0x20,
    0x53, 0x68, 0x61, 0x64, 0x6f, 0x77, 0x2c, 0x20, 0x41, 0x6c, 0x69, 0x67, 0x6e, 0x6d, 0x65, 0x6e,
    0x74, 0x2c, 0x20, 0x4d, 0x61, 0x72, 0x67, 0x69, 0x6e, 0x4c, 0x2c, 0x20, 0x4d, 0x61, 0x72, 0x67,
    0x69, 0x6e, 0x52, 0x2c, 0x20, 0x4d, 0x61, 0x72, 0x67, 0x69, 0x6e, 0x56, 0x2c, 0x20, 0x45, 0x6e,
    0x63, 0x6f, 0x64, 0x69, 0x6e, 0x67, 0x0a, 0x53, 0x74, 0x79, 0x6c, 0x65, 0x3a, 0x20, 0x44, 0x65,
    0x66, 0x61, 0x75, 0x6c, 0x74, 0x2c, 0x41, 0x72, 0x69, 0x61, 0x6c, 0x2c, 0x32, 0x38, 0x2c, 0x26,
    0x48, 0x30, 0x30, 0x46, 0x46, 0x46, 0x46, 0x46, 0x46, 0x2c, 0x26, 0x48, 0x30, 0x30, 0x30, 0x30,
    0x30, 0x30, 0x46, 0x46, 0x2c, 0x26, 0x48, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x2c,
    0x26, 0x48, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x2c, 0x30, 0x2c, 0x30, 0x2c, 0x30,
    0x2c, 0x30, 0x2c, 0x31, 0x30, 0x30, 0x2c, 0x31, 0x30, 0x30, 0x2c, 0x30, 0x2c, 0x30, 0x2c, 0x31,
    0x2c, 0x32, 0x2c, 0x30, 0x2c, 0x32, 0x2c, 0x31, 0x30, 0x2c, 0x31, 0x30, 0x2c, 0x31, 0x30, 0x2c,
    0x31, 0x0a, 0x0a, 0x5b, 0x45, 0x76, 0x65, 0x6e, 0x74, 0x73, 0x5d, 0x0a, 0x46, 0x6f, 0x72, 0x6d,
    0x61, 0x74, 0x3a, 0x20, 0x4c, 0x61, 0x79, 0x65, 0x72, 0x2c, 0x20, 0x53, 0x74, 0x61, 0x72, 0x74,
    0x2c, 0x20, 0x45, 0x6e, 0x64, 0x2c, 0x20, 0x53, 0x74, 0x79, 0x6c, 0x65, 0x2c, 0x20, 0x4e, 0x61,
    0x6d, 0x65, 0x2c, 0x20, 0x4d, 0x61, 0x72, 0x67, 0x69, 0x6e, 0x4c, 0x2c, 0x20, 0x4d, 0x61, 0x72,
    0x67, 0x69, 0x6e, 0x52, 0x2c, 0x20, 0x4d, 0x61, 0x72, 0x67, 0x69, 0x6e, 0x56, 0x2c, 0x20, 0x45,
    0x66, 0x66, 0x65, 0x63, 0x74, 0x2c, 0x20, 0x54, 0x65, 0x78, 0x74, 0x0a, 0x12, 0x54, 0xc3, 0x67,
    0x40, 0xc8, 0xbf, 0x84, 0x35, 0xa5, 0x8c, 0xc8, 0x73, 0x73, 0xa0, 0x63, 0xc0, 0x80, 0x67, 0xc8,
    0x9a, 0x45, 0xa3, 0x87, 0x45, 0x4e, 0x43, 0x4f, 0x44, 0x45, 0x52, 0x44, 0x87, 0x8d, 0x4c, 0x61,
    0x76, 0x66, 0x36, 0x32, 0x2e, 0x31, 0x32, 0x2e, 0x31, 0x30, 0x32, 0x73, 0x73, 0xb2, 0x63, 0xc0,
    0x8b, 0x63, 0xc5, 0x88, 0x50, 0x08, 0x4e, 0xee, 0x6b, 0x9a, 0x10, 0x65, 0x67, 0xc8, 0xa1, 0x45,
    0xa3, 0x88, 0x44, 0x55, 0x52, 0x41, 0x54, 0x49, 0x4f, 0x4e, 0x44, 0x87, 0x93, 0x30, 0x30, 0x3a,
    0x30, 0x30, 0x3a, 0x32, 0x36, 0x2e, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x00,
    0x73, 0x73, 0xb2, 0x63, 0xc0, 0x8b, 0x63, 0xc5, 0x88, 0x00, 0xe8, 0x1e, 0xcc, 0x7a, 0xf1, 0x04,
    0x3e, 0x67, 0xc8, 0xa1, 0x45, 0xa3, 0x88, 0x44, 0x55, 0x52, 0x41, 0x54, 0x49, 0x4f, 0x4e, 0x44,
    0x87, 0x93, 0x30, 0x30, 0x3a, 0x30, 0x30, 0x3a, 0x32, 0x31, 0x2e, 0x30, 0x30, 0x30, 0x30, 0x30,
    0x30, 0x30, 0x30, 0x30, 0x00, 0x73, 0x73, 0xb2, 0x63, 0xc0, 0x8b, 0x63, 0xc5, 0x88, 0x56, 0x11,
    0xec, 0x5d, 0xcf, 0x2d, 0x59, 0x1e, 0x67, 0xc8, 0xa1, 0x45, 0xa3, 0x88, 0x44, 0x55, 0x52, 0x41,
    0x54, 0x49, 0x4f, 0x4e, 0x44, 0x87, 0x93, 0x30, 0x30, 0x3a, 0x30, 0x30, 0x3a, 0x32, 0x30, 0x2e,
    0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x00, 0x1f, 0x43, 0xb6, 0x75, 0x41, 0x36,
    0xbf, 0x84, 0x97, 0x86, 0x5e, 0x44, 0xe7, 0x82, 0x03, 0xe8, 0xa0, 0x9c, 0xa1, 0x96, 0x81, 0x00,
    0x00, 0x00, 0x46, 0x49, 0x52, 0x53, 0x54, 0x20, 0x45, 0x4e, 0x47, 0x4c, 0x49, 0x53, 0x48, 0x20,
    0x4c, 0x49, 0x4e, 0x45, 0x9b, 0x82, 0x0b, 0xb8, 0xa0, 0xb7, 0xa1, 0xb1, 0x83, 0x00, 0x00, 0x00,
    0x30, 0x2c, 0x30, 0x2c, 0x44, 0x65, 0x66, 0x61, 0x75, 0x6c, 0x74, 0x2c, 0x2c, 0x30, 0x2c, 0x30,
    0x2c, 0x30, 0x2c, 0x2c, 0x7b, 0x5c, 0x69, 0x31, 0x7d, 0x53, 0x54, 0x59, 0x4c, 0x45, 0x44, 0x20,
    0x41, 0x53, 0x53, 0x20, 0x4c, 0x49, 0x4e, 0x45, 0x7b, 0x5c, 0x69, 0x30, 0x7d, 0x9b, 0x82, 0x0b,
    0xb8, 0xa0, 0xa2, 0xa1, 0x9c, 0x82, 0x01, 0xf4, 0x00, 0x50, 0x52, 0x45, 0x4d, 0x49, 0x45, 0x52,
    0x45, 0x20, 0x4c, 0x49, 0x47, 0x4e, 0x45, 0x20, 0x46, 0x52, 0x41, 0x4e, 0x43, 0x41, 0x49, 0x53,
    0x45, 0x9b, 0x82, 0x0b, 0xb8, 0xa0, 0xaf, 0xa1, 0xa9, 0x81, 0x0f, 0xa0, 0x00, 0x53, 0x45, 0x43,
    0x4f, 0x4e, 0x44, 0x20, 0x45, 0x4e, 0x47, 0x4c, 0x49, 0x53, 0x48, 0x20, 0x4c, 0x49, 0x4e, 0x45,
    0x0a, 0x77, 0x69, 0x74, 0x68, 0x20, 0x61, 0x20, 0x73, 0x65, 0x63, 0x6f, 0x6e, 0x64, 0x20, 0x72,
    0x6f, 0x77, 0x9b, 0x82, 0x0b, 0xb8, 0xa0, 0xda, 0xa1, 0xd4, 0x83, 0x0f, 0xa0, 0x00, 0x31, 0x2c,
    0x30, 0x2c, 0x44, 0x65, 0x66, 0x61, 0x75, 0x6c, 0x74, 0x2c, 0x2c, 0x30, 0x2c, 0x30, 0x2c, 0x30,
    0x2c, 0x2c, 0x7b, 0x5c, 0x70, 0x6f, 0x73, 0x28, 0x33, 0x32, 0x30, 0x2c, 0x33, 0x30, 0x30, 0x29,
    0x5c, 0x63, 0x26, 0x48, 0x30, 0x30, 0x46, 0x46, 0x30, 0x30, 0x26, 0x7d, 0x41, 0x53, 0x53, 0x20,
    0x53, 0x45, 0x43, 0x4f, 0x4e, 0x44, 0x20, 0x4c, 0x49, 0x4e, 0x45, 0x5c, 0x4e, 0x77, 0x69, 0x74,
    0x68, 0x20, 0x61, 0x20, 0x68, 0x61, 0x72, 0x64, 0x20, 0x62, 0x72, 0x65, 0x61, 0x6b, 0x9b, 0x82,
    0x0b, 0xb8, 0xa0, 0xa2, 0xa1, 0x9c, 0x82, 0x13, 0x88, 0x00, 0x44, 0x45, 0x55, 0x58, 0x49, 0x45,
    0x4d, 0x45, 0x20, 0x4c, 0x49, 0x47, 0x4e, 0x45, 0x20, 0x46, 0x52, 0x41, 0x4e, 0x43, 0x41, 0x49,
    0x53, 0x45, 0x9b, 0x82, 0x0b, 0xb8, 0x1f, 0x43, 0xb6, 0x75, 0x40, 0x81, 0xbf, 0x84, 0x3b, 0xf5,
    0x9f, 0x21, 0xe7, 0x82, 0x27, 0x10, 0xa0, 0x9c, 0xa1, 0x96, 0x81, 0x00, 0x00, 0x00, 0x54, 0x48,
    0x49, 0x52, 0x44, 0x20, 0x45, 0x4e, 0x47, 0x4c, 0x49, 0x53, 0x48, 0x20, 0x4c, 0x49, 0x4e, 0x45,
    0x9b, 0x82, 0x0f, 0xa0, 0xa0, 0xb2, 0xa1, 0xac, 0x83, 0x00, 0x00, 0x00, 0x32, 0x2c, 0x30, 0x2c,
    0x44, 0x65, 0x66, 0x61, 0x75, 0x6c, 0x74, 0x2c, 0x2c, 0x30, 0x2c, 0x30, 0x2c, 0x30, 0x2c, 0x2c,
    0x70, 0x6c, 0x61, 0x69, 0x6e, 0x20, 0x61, 0x73, 0x73, 0x20, 0x74, 0x68, 0x69, 0x72, 0x64, 0x20,
    0x6c, 0x69, 0x6e, 0x65, 0x9b, 0x82, 0x0f, 0xa0, 0xa0, 0xa3, 0xa1, 0x9d, 0x82, 0x03, 0xe8, 0x00,
    0x54, 0x52, 0x4f, 0x49, 0x53, 0x49, 0x45, 0x4d, 0x45, 0x20, 0x4c, 0x49, 0x47, 0x4e, 0x45, 0x20,
    0x46, 0x52, 0x41, 0x4e, 0x43, 0x41, 0x49, 0x53, 0x45, 0x9b, 0x82, 0x0f, 0xa0, 0x1f, 0x43, 0xb6,
    0x75, 0x40, 0x80, 0xbf, 0x84, 0xda, 0xd9, 0x14, 0x9d, 0xe7, 0x82, 0x3e, 0x80, 0xa0, 0x9d, 0xa1,
    0x97, 0x81, 0x00, 0x00, 0x00, 0x46, 0x4f, 0x55, 0x52, 0x54, 0x48, 0x20, 0x45, 0x4e, 0x47, 0x4c,
    0x49, 0x53, 0x48, 0x20, 0x4c, 0x49, 0x4e, 0x45, 0x9b, 0x82, 0x0f, 0xa0, 0xa0, 0xb0, 0xa1, 0xaa,
    0x83, 0x00, 0x00, 0x00, 0x33, 0x2c, 0x30, 0x2c, 0x44, 0x65, 0x66, 0x61, 0x75, 0x6c, 0x74, 0x2c,
    0x2c, 0x30, 0x2c, 0x30, 0x2c, 0x30, 0x2c, 0x2c, 0x7b, 0x5c, 0x61, 0x6e, 0x38, 0x7d, 0x41, 0x53,
    0x53, 0x20, 0x54, 0x4f, 0x50, 0x20, 0x4c, 0x49, 0x4e, 0x45, 0x9b, 0x82, 0x0f, 0xa0, 0xa0, 0xa3,
    0xa1, 0x9d, 0x82, 0x03, 0xe8, 0x00, 0x51, 0x55, 0x41, 0x54, 0x52, 0x49, 0x45, 0x4d, 0x45, 0x20,
    0x4c, 0x49, 0x47, 0x4e, 0x45, 0x20, 0x46, 0x52, 0x41, 0x4e, 0x43, 0x41, 0x49, 0x53, 0x45, 0x9b,
    0x82, 0x0f, 0xa0, 0x1f, 0x43, 0xb6, 0x75, 0xa8, 0xbf, 0x84, 0x54, 0x99, 0x09, 0x65, 0xe7, 0x82,
    0x55, 0xf0, 0xa0, 0x9c, 0xa1, 0x96, 0x81, 0x00, 0x00, 0x00, 0x46, 0x49, 0x46, 0x54, 0x48, 0x20,
    0x45, 0x4e, 0x47, 0x4c, 0x49, 0x53, 0x48, 0x20, 0x4c, 0x49, 0x4e, 0x45, 0x9b, 0x82, 0x0f, 0xa0,
    0x1c, 0x53, 0xbb, 0x6b, 0x41, 0x0d, 0xbf, 0x84, 0x3b, 0xe4, 0x23, 0xc4, 0xbb, 0xa4, 0xb3, 0x82,
    0x03, 0xe8, 0xb7, 0x8e, 0xf7, 0x81, 0x01, 0xf1, 0x82, 0x04, 0x96, 0xf0, 0x81, 0x0a, 0xb2, 0x82,
    0x0b, 0xb8, 0xb7, 0x8e, 0xf7, 0x81, 0x03, 0xf1, 0x82, 0x04, 0x96, 0xf0, 0x81, 0x28, 0xb2, 0x82,
    0x0b, 0xb8, 0xbb, 0x94, 0xb3, 0x82, 0x05, 0xdc, 0xb7, 0x8e, 0xf7, 0x81, 0x02, 0xf1, 0x82, 0x04,
    0x96, 0xf0, 0x81, 0x61, 0xb2, 0x82, 0x0b, 0xb8, 0xbb, 0xa4, 0xb3, 0x82, 0x13, 0x88, 0xb7, 0x8e,
    0xf7, 0x81, 0x01, 0xf1, 0x82, 0x04, 0x96, 0xf0, 0x81, 0x85, 0xb2, 0x82, 0x0b, 0xb8, 0xb7, 0x8e,
    0xf7, 0x81, 0x03, 0xf1, 0x82, 0x04, 0x96, 0xf0, 0x81, 0xb6, 0xb2, 0x82, 0x0b, 0xb8, 0xbb, 0x95,
    0xb3, 0x82, 0x17, 0x70, 0xb7, 0x8f, 0xf7, 0x81, 0x02, 0xf1, 0x82, 0x04, 0x96, 0xf0, 0x82, 0x01,
    0x12, 0xb2, 0x82, 0x0b, 0xb8, 0xbb, 0xa4, 0xb3, 0x82, 0x27, 0x10, 0xb7, 0x8e, 0xf7, 0x81, 0x01,
    0xf1, 0x82, 0x05, 0xd2, 0xf0, 0x81, 0x0a, 0xb2, 0x82, 0x0f, 0xa0, 0xb7, 0x8e, 0xf7, 0x81, 0x03,
    0xf1, 0x82, 0x05, 0xd2, 0xf0, 0x81, 0x28, 0xb2, 0x82, 0x0f, 0xa0, 0xbb, 0x94, 0xb3, 0x82, 0x2a,
    0xf8, 0xb7, 0x8e, 0xf7, 0x81, 0x02, 0xf1, 0x82, 0x05, 0xd2, 0xf0, 0x81, 0x5c, 0xb2, 0x82, 0x0f,
    0xa0, 0xbb, 0xa4, 0xb3, 0x82, 0x3e, 0x80, 0xb7, 0x8e, 0xf7, 0x81, 0x01, 0xf1, 0x82, 0x06, 0x59,
    0xf0, 0x81, 0x0a, 0xb2, 0x82, 0x0f, 0xa0, 0xb7, 0x8e, 0xf7, 0x81, 0x03, 0xf1, 0x82, 0x06, 0x59,
    0xf0, 0x81, 0x29, 0xb2, 0x82, 0x0f, 0xa0, 0xbb, 0x94, 0xb3, 0x82, 0x42, 0x68, 0xb7, 0x8e, 0xf7,
    0x81, 0x02, 0xf1, 0x82, 0x06, 0x59, 0xf0, 0x81, 0x5b, 0xb2, 0x82, 0x0f, 0xa0, 0xbb, 0x94, 0xb3,
    0x82, 0x55, 0xf0, 0xb7, 0x8e, 0xf7, 0x81, 0x01, 0xf1, 0x82, 0x06, 0xdf, 0xf0, 0x81, 0x0a, 0xb2,
    0x82, 0x0f, 0xa0,
};

// Writes the fixture (or arbitrary bytes) to a private temporary file, since
// both entry points take a path -- they own their own descriptor by design.
class TemporaryFile final {
 public:
  explicit TemporaryFile(std::span<const unsigned char> bytes) {
    std::string pattern =
        (std::filesystem::temp_directory_path() / "wam_subs_XXXXXX").string();
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back('\0');
#if defined(_WIN32)
    const int descriptor = ::_mktemp_s(buffer.data(), buffer.size()) == 0
        ? ::_open(buffer.data(), _O_CREAT | _O_EXCL | _O_RDWR | _O_BINARY,
                  _S_IREAD | _S_IWRITE) : -1;
#else
    const int descriptor = ::mkstemp(buffer.data());
#endif
    if (descriptor < 0)
      return;
    path_ = buffer.data();
    if (!bytes.empty()) {
      const ssize_t written =
          ::write(descriptor, bytes.data(), bytes.size());
      ok_ = written == static_cast<ssize_t>(bytes.size());
    } else {
      ok_ = true;
    }
    ::close(descriptor);
  }

  ~TemporaryFile() {
    if (!path_.empty()) {
      std::error_code ignored;
      std::filesystem::remove(path_, ignored);
    }
  }

  TemporaryFile(const TemporaryFile&) = delete;
  TemporaryFile& operator=(const TemporaryFile&) = delete;

  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }
  [[nodiscard]] bool ok() const noexcept { return ok_; }

 private:
  std::filesystem::path path_;
  bool ok_{false};
};

std::span<const unsigned char> fixture() {
  return {kThreeTextTracksMkv.data(), kThreeTextTracksMkv.size()};
}

// ---------------------------------------------------------------------------

void testHeaderInventory() {
  TemporaryFile file(fixture());
  expect(file.ok(), "the fixture was written");
  const SubtitleTrackInventory inventory =
      inspectMatroskaSubtitleTracks(file.path());
  expect(inventory.valid, "a real ffmpeg Matroska inventories cleanly");
  expect(inventory.tracks.size() == 3, "all three text tracks are reported");
  if (inventory.tracks.size() != 3)
    return;

  const SubtitleTrackInfo& english = inventory.tracks[0];
  expect(english.number == 1, "TrackNumber is carried through");
  expect(english.codec == subtitles::TextCodec::SubRip,
         "S_TEXT/UTF8 is identified as SubRip");
  expectText(english.language, "eng", "Language is read");
  expectText(english.name, "English (SDH)",
             "TrackEntry/Name is decoded from its ByteRange");
  expect(!english.defaultFlag, "FlagDefault is absent on the first track");
  expect(!english.forcedFlag, "FlagForced is absent on the first track");
  expect(english.enabled, "FlagEnabled defaults to set");

  const SubtitleTrackInfo& french = inventory.tracks[1];
  expectText(french.language, "fre", "the second track's Language is read");
  expectText(french.name, "Francais", "the second track's Name is read");
  expect(french.defaultFlag, "FlagDefault is read on the track that carries it");
  expect(!french.forcedFlag, "FlagForced is not confused with FlagDefault");

  const SubtitleTrackInfo& ass = inventory.tracks[2];
  expect(ass.codec == subtitles::TextCodec::Ass,
         "S_TEXT/ASS is identified as ASS");
  expectText(ass.language, "jpn", "the third track's Language is read");
  expect(ass.forcedFlag, "FlagForced is read on the track that carries it");
  expect(!ass.defaultFlag, "FlagDefault is not confused with FlagForced");
}

void testCueLoading() {
  TemporaryFile file(fixture());
  const SubtitleTrackLoad load = loadMatroskaSubtitleTrack(
      file.path(), 1, subtitles::TextCodec::SubRip);
  expect(load.ok, "the first text track loads");
  expect(load.error.empty(), "a clean load reports no error");
  expect(!load.truncated, "a five-cue track is not truncated");
  expect(load.skippedWithoutDuration == 0,
         "every ffmpeg-muxed text Block carries a BlockDuration");
  expect(load.cues.size() == 5, "all five cues are read");
  if (load.cues.size() != 5)
    return;
  // Exact times, from the SRT the mux was built from. Matroska's default
  // 1 ms TimestampScale makes these exact integers, not approximations.
  expect(load.cues[0].startNanoseconds == 1 * kSecond,
         "the first cue starts at exactly 1 s");
  expect(load.cues[0].endNanoseconds == 4 * kSecond,
         "BlockDuration produces an exact end time");
  expectText(load.cues[0].text, "FIRST ENGLISH LINE",
             "an S_TEXT/UTF8 payload is the cue text verbatim");
  expectText(load.cues[1].text, "SECOND ENGLISH LINE\nwith a second row",
             "a two-row cue keeps its line break through the mux");
  expect(load.cues[4].startNanoseconds == 22 * kSecond,
         "the last cue's start is exact");
  // Sorted and non-overlapping in this file.
  for (std::size_t i = 1; i < load.cues.size(); ++i) {
    expect(load.cues[i - 1].startNanoseconds <= load.cues[i].startNanoseconds,
           "cues come back sorted by start time");
  }
}

void testTrackIsolation() {
  TemporaryFile file(fixture());
  // Selecting one track must return that track's cues and NOTHING from its
  // neighbours -- the whole point of handing the parser a constraint table
  // with exactly one row selected.
  const SubtitleTrackLoad english = loadMatroskaSubtitleTrack(
      file.path(), 1, subtitles::TextCodec::SubRip);
  const SubtitleTrackLoad french = loadMatroskaSubtitleTrack(
      file.path(), 2, subtitles::TextCodec::SubRip);
  expect(english.ok && french.ok, "both text tracks load independently");
  expect(english.cues.size() == 5, "the English track has five cues");
  expect(french.cues.size() == 4, "the French track has four cues");
  for (const subtitles::Cue& cue : english.cues) {
    expect(cue.text.find("FRANCAISE") == std::string::npos,
           "no French line leaks into the English track");
  }
  for (const subtitles::Cue& cue : french.cues) {
    expect(cue.text.find("ENGLISH") == std::string::npos,
           "no English line leaks into the French track");
  }
  if (french.cues.size() == 4) {
    expect(french.cues[0].startNanoseconds == 1'500'000'000,
           "the French track keeps its own offset timing");
    expectText(french.cues[0].text, "PREMIERE LIGNE FRANCAISE",
               "the French track's first cue");
  }
}

void testEmbeddedAssRendering() {
  TemporaryFile file(fixture());
  const SubtitleTrackLoad load =
      loadMatroskaSubtitleTrack(file.path(), 3, subtitles::TextCodec::Ass);
  expect(load.ok, "the embedded ASS track loads");
  expect(load.cues.size() == 4, "all four ASS dialogues are read");
  if (load.cues.size() != 4)
    return;
  // The mux stores each Dialogue as a comma-separated field list; the override
  // tags in the source (.ass) must be gone and the hard break must survive.
  expectText(load.cues[0].text, "STYLED ASS LINE",
             "{\\i1}/{\\i0} override tags are stripped from a real ASS Block");
  expectText(load.cues[1].text, "ASS SECOND LINE\nwith a hard break",
             "{\\pos}/{\\c} are stripped and \\N becomes a break");
  expectText(load.cues[2].text, "plain ass third line",
             "an ASS line with no overrides is unchanged");
  expectText(load.cues[3].text, "ASS TOP LINE",
             "{\\an8} is stripped rather than rendered");
  for (const subtitles::Cue& cue : load.cues) {
    expect(cue.text.find('{') == std::string::npos &&
               cue.text.find('}') == std::string::npos,
           "no brace survives into a displayed ASS cue");
    expect(cue.text.find("\\N") == std::string::npos,
           "no literal escape survives into a displayed ASS cue");
  }
}

void testCodecMismatchIsHarmless() {
  TemporaryFile file(fixture());
  // Reading the ASS track as if it were SubRip must not crash or invent text
  // it cannot justify -- it renders the raw field list, which is ugly but
  // safe. What matters is that it stays inside its bounds.
  const SubtitleTrackLoad asSubRip =
      loadMatroskaSubtitleTrack(file.path(), 3, subtitles::TextCodec::SubRip);
  expect(asSubRip.ok, "a codec mismatch does not fail the load");
  // And an unknown codec is refused outright rather than guessed.
  const SubtitleTrackLoad unknown =
      loadMatroskaSubtitleTrack(file.path(), 1, subtitles::TextCodec::Unknown);
  expect(!unknown.ok, "an unknown codec is refused");
  expect(!unknown.error.empty(), "the refusal names a reason");
  expect(unknown.cues.empty(), "a refused load returns no cues");
}

void testMissingAndMalformedFiles() {
  const SubtitleTrackInventory missing = inspectMatroskaSubtitleTracks(
      std::filesystem::path("/nonexistent/wam/subtitle/fixture.mkv"));
  expect(!missing.valid, "a missing file is not a valid inventory");
  expect(missing.tracks.empty(), "a missing file reports no tracks");

  const SubtitleTrackLoad missingLoad = loadMatroskaSubtitleTrack(
      std::filesystem::path("/nonexistent/wam/subtitle/fixture.mkv"), 1,
      subtitles::TextCodec::SubRip);
  expect(!missingLoad.ok, "a missing file does not load");
  expect(!missingLoad.error.empty(), "a missing file names a reason");

  // Not Matroska at all.
  static constexpr std::array<unsigned char, 16> kJunk{
      'n', 'o', 't', ' ', 'm', 'a', 't', 'r',
      'o', 's', 'k', 'a', '\n', 0x00, 0xff, 0x7f};
  TemporaryFile junk(std::span<const unsigned char>(kJunk.data(), kJunk.size()));
  const SubtitleTrackInventory junkInventory =
      inspectMatroskaSubtitleTracks(junk.path());
  expect(!junkInventory.valid || junkInventory.tracks.empty(),
         "junk bytes yield no subtitle tracks");
  const SubtitleTrackLoad junkLoad = loadMatroskaSubtitleTrack(
      junk.path(), 1, subtitles::TextCodec::SubRip);
  expect(!junkLoad.ok, "junk bytes do not load as a subtitle track");

  // Empty file.
  TemporaryFile empty(std::span<const unsigned char>{});
  expect(!inspectMatroskaSubtitleTracks(empty.path()).valid,
         "an empty file is not a valid inventory");

  // A real Matroska truncated mid-Segment: the header still parses, so tracks
  // may be reported, but nothing may crash or run past the end.
  std::vector<unsigned char> truncated(
      kThreeTextTracksMkv.begin(),
      kThreeTextTracksMkv.begin() + static_cast<std::ptrdiff_t>(
                                        kThreeTextTracksMkv.size() / 2));
  TemporaryFile half(std::span<const unsigned char>(truncated.data(),
                                                    truncated.size()));
  const SubtitleTrackLoad halfLoad =
      loadMatroskaSubtitleTrack(half.path(), 1, subtitles::TextCodec::SubRip);
  expect(halfLoad.cues.size() <= 5,
         "a truncated file never yields more cues than the whole one");

  // A requested track number that does not exist.
  TemporaryFile file(fixture());
  const SubtitleTrackLoad absent =
      loadMatroskaSubtitleTrack(file.path(), 99, subtitles::TextCodec::SubRip);
  expect(absent.cues.empty(), "an absent track number yields no cues");
  const SubtitleTrackLoad zero =
      loadMatroskaSubtitleTrack(file.path(), 0, subtitles::TextCodec::SubRip);
  expect(!zero.ok, "track number zero is refused");
}

void testCancellation() {
  TemporaryFile file(fixture());
  static bool cancelled = true;
  const CancellationToken token{
      nullptr, [](const void*) noexcept { return cancelled; }};
  const SubtitleTrackLoad load = loadMatroskaSubtitleTrack(
      file.path(), 1, subtitles::TextCodec::SubRip, token);
  expect(load.cancelled, "a cancelled load reports cancellation");
  expect(!load.ok, "a cancelled load is not ok");
}

// Records every read as a [offset, end) range, so a test can say exactly which
// regions of the file a pass touched.
class CountingReader final : public wam::media::SeekableByteReader {
 public:
  explicit CountingReader(std::span<const unsigned char> bytes)
      : bytes_(bytes) {}

  [[nodiscard]] std::uint64_t size() const noexcept override {
    return bytes_.size();
  }

  [[nodiscard]] bool readAt(std::uint64_t offset,
                            std::span<std::byte> destination) noexcept override {
    if (offset > bytes_.size() || destination.size() > bytes_.size() - offset)
      return false;
    reads.emplace_back(offset, offset + destination.size());
    std::memcpy(destination.data(), bytes_.data() + offset, destination.size());
    return true;
  }

  std::vector<std::pair<std::uint64_t, std::uint64_t>> reads;

 private:
  std::span<const unsigned char> bytes_;
};

// Every Cluster's DATA range in the fixture. A Cluster's own element header
// lies before its data offset, so reading the header is not "descending into"
// the Cluster -- reading a byte inside the data range is.
std::vector<std::pair<std::uint64_t, std::uint64_t>> clusterDataRanges(
    std::span<const unsigned char> bytes) {
  std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
  for (std::size_t i = 0; i + 5 <= bytes.size(); ++i) {
    if (bytes[i] != 0x1F || bytes[i + 1] != 0x43 || bytes[i + 2] != 0xB6 ||
        bytes[i + 3] != 0x75) {
      continue;
    }
    const unsigned char first = bytes[i + 4];
    if (first == 0)
      continue;
    unsigned width = 1;
    unsigned char mask = 0x80;
    while ((first & mask) == 0) {
      mask = static_cast<unsigned char>(mask >> 1);
      ++width;
    }
    if (i + 4 + width > bytes.size())
      continue;
    std::uint64_t size = static_cast<std::uint64_t>(first & (mask - 1));
    for (unsigned b = 1; b < width; ++b)
      size = (size << 8) | bytes[i + 4 + b];
    const std::uint64_t dataOffset = static_cast<std::uint64_t>(i) + 4 + width;
    // Reject a coincidental byte match inside a payload.
    if (size == 0 || dataOffset + size > bytes.size())
      continue;
    ranges.emplace_back(dataOffset, dataOffset + size);
    i = static_cast<std::size_t>(dataOffset + size) - 1;
  }
  return ranges;
}

void testHeaderPassStaysOutOfClusters() {
  // The header inventory is what the Subtitles menu is built from, so it runs
  // on every Matroska open. It must stay O(header). The demuxer's own
  // pre-admission pass exists precisely because descending into Clusters cost
  // 3,030,956 reads on a 1.9 GiB file; a subtitle menu that reintroduced that
  // walk would undo that fix in a different place.
  //
  // Pinned by exactly the boundary the demuxer's own read-count test pins: not
  // one byte inside any Cluster's DATA range may be read. Everything the
  // inventory needs -- the EBML header, Info and Tracks -- lies outside those
  // ranges, and a Cluster is skipped in O(1) by its declared size. The
  // assertion is independent of file size and of page-cache state.
  const auto clusters = clusterDataRanges(fixture());
  expect(!clusters.empty(),
         "the fixture contains at least one Cluster to bound the pass");

  CountingReader reader(fixture());
  const SubtitleTrackInventory inventory =
      inspectMatroskaSubtitleTracks(reader);
  expect(inventory.valid && inventory.tracks.size() == 3,
         "the measured pass is the real one and found all three tracks");

  std::uint64_t insideCluster = 0;
  for (const auto& read : reader.reads) {
    for (const auto& cluster : clusters) {
      if (read.first < cluster.second && read.second > cluster.first)
        ++insideCluster;
    }
  }
  expect(insideCluster == 0,
         "the subtitle header pass reads no byte inside any Cluster");
  // Also bound the absolute cost, so a change that starts re-reading the
  // header repeatedly is caught even while it stays outside the Clusters.
  // Measured: 507 reads on this 2,131-byte fixture, 692 on a 3.5 MB one and
  // 9,555 on a 1.9 GiB one -- the count tracks the number of top-level
  // elements, not the number of Blocks, which is the property that matters.
  expect(reader.reads.size() < 1'024,
         "the subtitle header pass costs a bounded number of reads");

  // The contrast that gives the assertion above its meaning: the cue load, by
  // design, DOES read inside the Clusters -- which is exactly why it is lazy,
  // runs only on an explicit track selection, and runs on a worker thread.
  CountingReader loadReader(fixture());
  const SubtitleTrackLoad load =
      loadMatroskaSubtitleTrack(loadReader, 1, subtitles::TextCodec::SubRip);
  expect(load.ok && load.cues.size() == 5,
         "the control load reads the same track successfully");
  std::uint64_t loadInsideCluster = 0;
  for (const auto& read : loadReader.reads) {
    for (const auto& cluster : clusters) {
      if (read.first < cluster.second && read.second > cluster.first)
        ++loadInsideCluster;
    }
  }
  expect(loadInsideCluster > 0,
         "the cue load does read inside Clusters, unlike the header pass");
}

// A film with one video track and one subtitle track, and one caption in its
// first and its last Cluster.
struct FilmShape {
  std::size_t clusters{2};
  std::size_t videoBlocksPerCluster{1};
  bool unknownClusterSizes{false};
  std::size_t cuePointsBeforeClusters{0};
  // A Block of this size follows the first caption.
  std::size_t hugeCaptionBytes{0};
  std::string_view codec{"S_TEXT/UTF8"};
  Bytes caption{std::byte{'H'}, std::byte{'i'}};
};

Bytes film(const FilmShape& shape) {
  const auto track = [](std::uint64_t number, std::uint64_t type,
                        std::string_view codec, const Bytes& more) {
    Bytes entry = uintElement(0xD7, number);
    append(entry, uintElement(0x73C5, number));
    append(entry, uintElement(0x83, type));
    append(entry, asciiElement(0x86, codec));
    append(entry, more);
    return element(0xAE, entry);
  };
  Bytes size = uintElement(0xB0, 64);
  append(size, uintElement(0xBA, 48));
  Bytes tracks = track(1, 1, "V_MPEG4/ISO/AVC", element(0xE0, size));
  append(tracks, track(2, 0x11, shape.codec, {}));

  Bytes segment = element(0x1549A966, uintElement(0x2AD7B1, 1'000'000));
  append(segment, element(0x1654AE6B, tracks));

  const auto captionGroup = [](const Bytes& caption) {
    Bytes block{std::byte{0x82}, std::byte{0}, std::byte{0}, std::byte{0}};
    append(block, caption);
    Bytes group = element(0xA1, block);
    append(group, uintElement(0x9B, 1'000));
    return element(0xA0, group);
  };
  Bytes clusters;
  std::uint64_t secondCluster = 0;
  for (std::size_t index = 0; index < shape.clusters; ++index) {
    Bytes body = uintElement(0xE7, index * 5'000);
    for (std::size_t i = 0; i < shape.videoBlocksPerCluster; ++i)
      append(body, element(0xA3, {std::byte{0x81}, std::byte{0}, std::byte{0},
                                  std::byte{0}, std::byte{0}}));
    if (index == 0 || index + 1 == shape.clusters)
      append(body, captionGroup(shape.caption));
    if (index == 0 && shape.hugeCaptionBytes != 0)
      append(body, captionGroup(Bytes(shape.hugeCaptionBytes, std::byte{'x'})));
    if (index == 1)
      secondCluster = clusters.size();
    if (shape.unknownClusterSizes) {
      appendId(clusters, 0x1F43B675);
      clusters.push_back(std::byte{0xFF});
      append(clusters, body);
    } else {
      append(clusters, element(0x1F43B675, body));
    }
  }
  if (shape.cuePointsBeforeClusters != 0) {
    // One size for every CuePoint, so that the offset they state is known.
    const auto cues = [&](std::uint64_t position) {
      Bytes points;
      for (std::size_t i = 0; i < shape.cuePointsBeforeClusters; ++i) {
        Bytes time;
        for (int shift = 24; shift >= 0; shift -= 8)
          time.push_back(static_cast<std::byte>(i >> shift));
        Bytes where = uintElement(0xF7, 1);
        Bytes offset;
        for (int shift = 24; shift >= 0; shift -= 8)
          offset.push_back(static_cast<std::byte>(position >> shift));
        append(where, element(0xF1, offset));
        Bytes point = element(0xB3, time);
        append(point, element(0xB7, where));
        append(points, element(0xBB, point));
      }
      return element(0x1C53BB6B, points);
    };
    append(segment, cues(segment.size() + cues(0).size() + secondCluster));
  }
  append(segment, clusters);
  // Chapters last, where an editor that adds them later puts them.
  Bytes atom = uintElement(0x73C4, 1);
  append(atom, uintElement(0x91, 0));
  append(segment, element(0x1043A770, element(0x45B9, element(0xB6, atom))));
  Bytes file = ebmlHeader();
  append(file, element(0x18538067, segment));
  return file;
}

std::span<const unsigned char> octets(const Bytes& bytes) {
  return {reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size()};
}

void testLongFilmKeepsItsLastLine() {
  // The parser once visited at most a million elements, whatever the file:
  // the subtitles of a film with three AAC tracks stopped after an hour and
  // forty minutes, and the load said that all was well.
  for (const bool unknown : {false, true}) {
    const TemporaryFile file(octets(film({.clusters = 101,
                                          .videoBlocksPerCluster = 10'000,
                                          .unknownClusterSizes = unknown})));
    const SubtitleTrackInventory inventory =
        inspectMatroskaSubtitleTracks(file.path());
    expect(inventory.valid && inventory.tracks.size() == 1,
           "a long film lists its subtitle track");
    const SubtitleTrackLoad load = loadMatroskaSubtitleTrack(
        file.path(), 2, subtitles::TextCodec::SubRip);
    expect(load.ok && !load.truncated && load.cues.size() == 2 &&
               load.cues.back().startNanoseconds == 500 * kSecond,
           "a long film keeps the line past its millionth Block");
    const chapters::ChapterLoad chapters = loadMatroskaChapters(file.path());
    expect(chapters.ok && chapters.chapters.size() == 1,
           "a long film keeps the chapters past its millionth Block");
  }
}

void testSubtitlesDoNotNeedTheCues() {
  // A file of nothing but key frames has one CuePoint for each, and the
  // parser takes 65,536 of them. No caption and no chapter needs any.
  const TemporaryFile file(
      octets(film({.cuePointsBeforeClusters = 65'537})));
  expect(inspectMatroskaSubtitleTracks(file.path()).tracks.size() == 1,
         "a file with very many CuePoints lists its subtitle track");
  const SubtitleTrackLoad load = loadMatroskaSubtitleTrack(
      file.path(), 2, subtitles::TextCodec::SubRip);
  expect(load.ok && !load.truncated && load.cues.size() == 2,
         "a file with very many CuePoints loads its lines");
  expect(loadMatroskaChapters(file.path()).chapters.size() == 1,
         "a file with very many CuePoints loads its chapters");
}

void testReachedLimitIsReported() {
  // A Block over the size limit ends the walk of its Cluster. The captions of
  // the others are kept, and the load has to say that some are missing.
  const TemporaryFile text(octets(film({.hugeCaptionBytes = 64U * 1024U + 1U})));
  const SubtitleTrackLoad lines = loadMatroskaSubtitleTrack(
      text.path(), 2, subtitles::TextCodec::SubRip);
  expect(lines.ok && lines.truncated && lines.cues.size() == 2,
         "a text track cut at a limit says so");

  const TemporaryFile bitmap(octets(film({.hugeCaptionBytes = 1024U * 1024U + 1U,
                                          .codec = "S_HDMV/PGS",
                                          .caption = pgsPicture()})));
  SubtitleTrackReader pictures(bitmap.path(), 2, subtitles::TextCodec::Unknown);
  while (pictures.readMore(std::chrono::hours(1))) {
  }
  const BitmapSubtitleTrackLoad load = pictures.bitmaps(subtitles::BitmapCodec::HdmvPgs);
  expect(load.ok && load.truncated && load.track && load.track->size() == 2,
         "a bitmap track cut at a limit says so");
}

// ---------------------------------------------------------------------------
// The index (Cues), and when it is not enough.
// ---------------------------------------------------------------------------

// Every caption once, in order, whatever the index said.
bool isWholeFilm(const SubtitleTrackLoad& load) {
  if (!load.ok || load.truncated || load.cues.size() != kFilmCaptions)
    return false;
  for (std::size_t i = 0; i < kFilmCaptions; ++i) {
    const std::int64_t start =
        static_cast<std::int64_t>(i / 3) * 5 * kSecond + (i % 3 == 2 ? 3 : 1) * kSecond;
    if (load.cues[i].startNanoseconds != start ||
        load.cues[i].endNanoseconds != start + 3 * kSecond / 2 ||
        load.cues[i].text != std::to_string(i))
      return false;
  }
  return true;
}

struct FilmLoad {
  SubtitleTrackLoad load;
  std::size_t reads{0};
};

FilmLoad loadFilm(const Bytes& film) {
  CountingReader reader(octets(film));
  FilmLoad result{loadMatroskaSubtitleTrack(reader, 2, subtitles::TextCodec::SubRip)};
  result.reads = reader.reads.size();
  return result;
}

void testWholeIndexIsEnough() {
  // The cost follows the captions and not the pictures between them: no more
  // is read of a film ten times the size.
  const FilmLoad small = loadFilm(indexedFilm({.pictureBytes = 40'000}));
  const FilmLoad large = loadFilm(indexedFilm({.pictureBytes = 400'000}));
  expect(isWholeFilm(small.load) && isWholeFilm(large.load),
         "a whole index gives every caption");
  expect(large.reads <= small.reads + 8 && large.reads < 4 * kFilmCaptions,
         "a whole index costs a few reads for each caption");
  for (const bool unknown : {false, true})
    expect(isWholeFilm(loadFilm(indexedFilm({.unknownClusterSizes = unknown,
                                       .unknownSegmentSize = unknown}))
                           .load),
           "the index leads into Clusters of unknown size");
}

void testInventoryStopsAtTheFirstCluster() {
  // The SeekHead names the Cues behind the last Cluster, and proving that used
  // to visit every Cluster of the film, on the thread that opens it.
  const Bytes film = indexedFilm({});
  CountingReader reader(octets(film));
  expect(inspectMatroskaSubtitleTracks(reader).tracks.size() == 1, "the track is listed");
  const std::uint64_t first = clusterDataRanges(octets(film)).front().first;
  expect(std::all_of(reader.reads.begin(), reader.reads.end(),
                     [first](const auto& read) { return read.second <= first; }),
         "listing the tracks reads nothing behind the head of the film");
}

void testIndexThatProvesNothing() {
  // Each of these leaves out captions, or might, and none may cost one.
  const auto third = [](std::size_t caption) { return caption % 3 != 1; };
  const auto tick = [](std::size_t caption, IndexedFilm::Entry& entry) {
    entry.tick += caption % 3 == 1 ? 1 : 0;
  };
  const auto relative = [](std::size_t caption, IndexedFilm::Entry& entry) {
    entry.relative += caption % 3 == 1 ? 1 : 0;
  };
  const auto cluster = [](std::size_t caption, IndexedFilm::Entry& entry) {
    entry.cluster += caption % 3 == 1 ? 7 : 0;
  };
  const auto beyond = [](std::size_t caption, IndexedFilm::Entry& entry) {
    (caption % 2 == 1 ? entry.cluster : entry.relative) = UINT64_MAX - caption;
  };
  const auto same = [](std::size_t, IndexedFilm::Entry& entry) {
    entry = {1'000, entry.cluster, 0};
  };
  const std::pair<IndexedFilm, const char*> films[]{
      {{.named = third}, "a count larger than the index"},
      {{.named = third, .count = 24, .countedBy = "mkvmerge v89"},
       "a count copied from a file of another writer"},
      {{.named = third, .count = 24, .countedOn = "2026-12-31 23:59:59"},
       "a count copied from a file of another day"},
      {{.named = third, .count = 24, .countedTrack = 101}, "the count of another track"},
      {{.named = third, .count = {}}, "no count"},
      {{.named = [](std::size_t) { return false; }, .count = 0},
       "an index of the pictures only"},
      {{.named = [](std::size_t) { return false; }, .pictureIndex = false}, "an empty index"},
      {{.lie = tick}, "an index with wrong times"},
      {{.lie = relative}, "an index that points beside the captions"},
      {{.lie = cluster}, "an index that points beside the Clusters"},
      {{.lie = beyond}, "an index that points out of the file"},
      {{.lie = same}, "an index that points at no Block"},
      {{.relativePositions = false}, "an index without positions in the Cluster"},
      {{.named = third, .count = {}, .unknownClusterSizes = true}, "Clusters of unknown size"},
      {{.named = third, .count = {}, .unknownClusterSizes = true, .unknownSegmentSize = true},
       "a Segment of unknown size"},
  };
  for (const auto& [shape, what] : films)
    expect(isWholeFilm(loadFilm(indexedFilm(shape)).load),
           (std::string("no caption is lost to ") + what).c_str());
}

// What a player shows after each step of a read.
std::vector<SubtitleTrackLoad> steps(SubtitleTrackReader& reader) {
  std::vector<SubtitleTrackLoad> shown;
  for (bool more = true; more;) {
    more = reader.readMore({});
    SubtitleTrackLoad load = reader.text();
    if (!load.unchanged)
      shown.push_back(std::move(load));
  }
  return shown;
}

void testCaptionsComeInSteps() {
  // Two thirds are in the index. They come first, from the playhead on, and
  // the walk adds the others.
  const Bytes film = indexedFilm({.named = [](std::size_t caption) { return caption % 3 != 1; },
                            .count = {}});
  CountingReader file(octets(film));
  SubtitleTrackReader reader(file, 2, subtitles::TextCodec::SubRip, 41 * kSecond);
  auto shown = steps(reader);
  // 31 s, ten seconds before the playhead, is in the seventh Cluster.
  expect(shown.size() == kFilmCaptions && shown.front().cues.size() == 1 &&
             shown.front().cues.front().text == "18",
         "the captions around the playhead come first");
  expect(shown.size() == kFilmCaptions && shown[23].cues.size() == 24 &&
             shown[23].cues.front().text == "0" && shown[24].cues.size() == 25 &&
             shown[24].cues[13].text == "19",
         "the walk begins at the playhead too");
  expect(!shown.empty() && isWholeFilm(shown.back()),
         "the last step has every caption once");

  // With nothing to add, nothing is shown again: that is what would flicker.
  const Bytes unproven = indexedFilm({.count = {}});
  CountingReader again(octets(unproven));
  SubtitleTrackReader second(again, 2, subtitles::TextCodec::SubRip);
  expect(second.readMore(std::chrono::hours(1)) && second.onlyChecking(),
         "the captions of the index can be shown before the walk begins");
  expect(isWholeFilm(second.text()), "the index alone had every caption");
  while (second.readMore({})) {
  }
  const SubtitleTrackLoad end = second.text();
  expect(end.ok && end.unchanged && end.cues.empty(), "a walk that adds nothing says so");
}

void testForgedCaptionsGo() {
  // A picture may hold any bytes, and the index may point there.
  const Bytes forged = captionGroup(1'000, characterBytes("forged"));
  const Bytes film = indexedFilm({.lie = [&](std::size_t caption, IndexedFilm::Entry& entry) {
                              if (caption == 1)
                                entry.relative -= 20'000 + forged.size();
                            },
                            .count = {},
                            .inPicture = forged});
  CountingReader file(octets(film));
  SubtitleTrackReader reader(file, 2, subtitles::TextCodec::SubRip);
  const auto shown = steps(reader);
  expect(std::any_of(shown.begin(), shown.end(), [](const SubtitleTrackLoad& load) {
           return std::any_of(load.cues.begin(), load.cues.end(),
                              [](const subtitles::Cue& cue) { return cue.text == "forged"; });
         }), "the index led into the picture");
  expect(!shown.empty() && isWholeFilm(shown.back()),
         "a caption that only the index knows is dropped after the walk");

  // Or at what looks like a Cluster, from which a caption has another time.
  Bytes cluster;
  appendId(cluster, 0x1F43B675);
  cluster.push_back(std::byte{0xFF});
  append(cluster, uintElement(0xE7, 50'000));
  const SubtitleTrackLoad late =
      loadFilm(indexedFilm({.lie = [&](std::size_t caption, IndexedFilm::Entry& entry) {
                              if (caption == 1)
                                entry = {51'000, entry.cluster + 7 + entry.relative - 20'000 - cluster.size(),
                                         20'000 + cluster.size() - 5};
                            },
                            .count = {},
                            .inPicture = cluster})).load;
  expect(isWholeFilm(late), "the walk corrects a time the index had wrong");
}

void testDamageCostsOneCluster() {
  // The walk used to end at the first Block that could not be read, and the
  // captions after it were lost without a word.
  const SubtitleTrackLoad load =
      loadFilm(indexedFilm({.pictureIndex = false, .relativePositions = false, .damaged = 4})).load;
  expect(isWholeFilm(load), "the Clusters after a damaged one are still read");
}

// A disk that goes away after a number of reads.
class FailingReader final : public wam::media::SeekableByteReader {
 public:
  FailingReader(const Bytes& bytes, std::size_t good) : file_(octets(bytes)), good_(good) {}
  [[nodiscard]] std::uint64_t size() const noexcept override { return file_.size(); }
  [[nodiscard]] bool readAt(std::uint64_t offset,
                            std::span<std::byte> destination) noexcept override {
    return ++reads <= good_ ? file_.readAt(offset, destination) : false;
  }
  std::size_t reads{0};

 private:
  CountingReader file_;
  std::size_t good_;
};

void testLostDiskEndsTheRead() {
  const Bytes film = indexedFilm({.count = {}});
  const std::size_t all = loadFilm(film).reads;
  for (std::size_t good = 0; good < all; ++good) {
    FailingReader reader(film, good);
    const SubtitleTrackLoad load =
        loadMatroskaSubtitleTrack(reader, 2, subtitles::TextCodec::SubRip);
    // Every read of a dead network drive can take half a minute.
    expect(!load.ok && !load.error.empty() && reader.reads <= good + 4,
           "a read error ends the load and is reported");
  }
}

void testChangedFileIsReported() {
  const TemporaryFile file(octets(indexedFilm({.count = {}})));
  SubtitleTrackReader reader(file.path(), 2, subtitles::TextCodec::SubRip);
  expect(reader.readMore({}) && reader.text().ok, "the first step is fine");
  std::ofstream(file.path(), std::ios::binary | std::ios::app) << "more";
  expect(!reader.readMore({}) && !reader.text().ok,
         "a file still being written ends the read and says so");
}

using Pictures = std::vector<subtitles::BitmapPicture>;

// What is shown from the first Block to the last.
Pictures picturesOf(BitmapTrack& track) {
  Pictures shown;
  for (std::size_t block = 0; block < track.size(); ++block) {
    const auto picture = track.picture(block);
    expect(picture.has_value(), "every picture can be read");
    if (picture && !picture->parts.empty())
      shown.push_back(*picture);
  }
  return shown;
}

bool isSame(const subtitles::BitmapPicture& a, const subtitles::BitmapPicture& b) {
  return a.startNanoseconds == b.startNanoseconds && a.endNanoseconds == b.endNanoseconds &&
         a.canvasWidth == b.canvasWidth &&
         std::equal(a.parts.begin(), a.parts.end(), b.parts.begin(), b.parts.end(),
                    [](const auto& x, const auto& y) {
                      return x.x == y.x && x.y == y.y && x.image.width == y.image.width &&
                             x.image.indices == y.image.indices && x.image.palette == y.image.palette;
                    });
}

std::shared_ptr<BitmapTrack> wholeTrack(SubtitleTrackReader& reader, subtitles::BitmapCodec codec) {
  while (reader.readMore(std::chrono::hours(1))) {
  }
  const auto track = reader.bitmaps(codec).track;
  expect(track != nullptr, "the track is read");
  return track;
}

void testBitmapTracks() {
  // A picture at the first second of every Cluster, taken away at the third. A
  // PGS decoder needs them in the order of the film, whatever order the reader
  // came by them in.
  const auto payload = [](std::size_t caption) {
    return caption % 3 == 1 ? pgsPicture() : pgsClear();
  };
  const auto isWhole = [](const Pictures& pictures) {
    if (pictures.size() != kFilmClusters)
      return false;
    for (std::size_t i = 0; i < kFilmClusters; ++i) {
      const std::int64_t cluster = static_cast<std::int64_t>(i) * 5 * kSecond;
      if (pictures[i].startNanoseconds != cluster + kSecond ||
          pictures[i].endNanoseconds != cluster + 3 * kSecond)
        return false;
    }
    return true;
  };
  const auto noPictures = [](std::size_t caption) { return caption % 3 != 1; };
  const auto noEnds = [](std::size_t caption) { return caption % 3 != 2; };
  for (const auto& shape : {IndexedFilm{.codec = "S_HDMV/PGS", .payload = payload},
                            IndexedFilm{.named = noPictures, .codec = "S_HDMV/PGS", .payload = payload},
#ifdef __APPLE__  // As mkvmerge writes them. Only the macOS build has zlib.
                            IndexedFilm{.codec = "S_HDMV/PGS",
                                        .payload = [&](std::size_t caption) { return zlibStream(payload(caption)); },
                                        .trackExtras = contentEncodings(0)},
#endif
                            IndexedFilm{.named = noEnds, .codec = "S_HDMV/PGS", .payload = payload}}) {
    const Bytes film = indexedFilm(shape);
    CountingReader file(octets(film));
    SubtitleTrackReader reader(file, 2, subtitles::TextCodec::Unknown, 41 * kSecond);
    std::shared_ptr<BitmapTrack> last;
    for (bool more = true; more;) {
      more = reader.readMore({});
      auto load = reader.bitmaps(subtitles::BitmapCodec::HdmvPgs);
      expect(load.ok, "every step of a bitmap track can be shown");
      if (!load.unchanged)
        last = std::move(load.track);
    }
    expect(last && isWhole(picturesOf(*last)), "a PGS track has every picture, each with its end");
  }

  IndexedFilm dvd{.codec = "S_VOBSUB", .payload = [](std::size_t) {
                    const auto packet = wam::test::vobsubPacket(50, false);
                    const auto bytes = std::as_bytes(std::span(packet));
                    return Bytes(bytes.begin(), bytes.end());
                  }};
  const Bytes film = indexedFilm(dvd);
  CountingReader file(octets(film));
  SubtitleTrackReader reader(file, 2, subtitles::TextCodec::Unknown);
  const auto track = wholeTrack(reader, subtitles::BitmapCodec::VobSub);
  expect(file.reads.size() < 4 * kFilmCaptions, "the index serves a VobSub track");
  const auto pictures = picturesOf(*track);
  // Two Blocks begin at the first second of every Cluster; both are drawn, and
  // the first is over as the second begins.
  expect(pictures.size() == kFilmCaptions && pictures[1].startNanoseconds == kSecond &&
             pictures[1].endNanoseconds == 5 * kSecond / 2 && pictures[0].endNanoseconds == kSecond,
         "a DVD picture ends with its BlockDuration, or the next");
}

void testPicturesAreReadWhenAskedFor() {
  // A picture of one colour, faded out in two palette updates: an epoch is a
  // Cluster. Every caption has its own colour, so none can pass for another.
  const auto fade = [](std::size_t caption) {
    const auto shade = static_cast<std::byte>(caption / 3 + 20);
    Bytes set = pgsPicture();
    if (caption % 3 != 0) {
      set[10] = std::byte{0};             // of the same epoch
      set.erase(set.begin() + 32, set.end());  // no object: it was sent before
    }
    set[28] = shade;
    set[31] = static_cast<std::byte>(255 - 100 * (caption % 3));
    return set;
  };
  const Bytes film = indexedFilm({.codec = "S_HDMV/PGS", .payload = fade});
  CountingReader file(octets(film));
  SubtitleTrackReader reader(file, 2, subtitles::TextCodec::Unknown);
  const auto track = wholeTrack(reader, subtitles::BitmapCodec::HdmvPgs);
  expect(track->size() == kFilmCaptions, "every step of a fade is a Block");

  Pictures forward;
  for (std::size_t block = 0; block < track->size(); ++block)
    forward.push_back(track->picture(block).value_or(subtitles::BitmapPicture{}));
  expect(std::all_of(forward.begin(), forward.end(), [](const auto& picture) { return picture.parts.size() == 1; }),
         "every step shows the caption");
  expect(forward[3].parts[0].image.palette != forward[0].parts[0].image.palette &&
             forward[1].parts[0].image.palette != forward[0].parts[0].image.palette,
         "in its own colours");

  // Backwards, and from anywhere to anywhere, the same.
  for (std::size_t i = 0; i < 400; ++i) {
    const std::size_t block = i < track->size() ? track->size() - 1 - i : i * 7'919 % track->size();
    const auto picture = track->picture(block);
    expect(picture && isSame(*picture, forward[block]), "a picture does not depend on what was shown before");
  }
  file.reads.clear();
  (void)track->picture(30);  // begins an epoch
  expect(file.reads.size() <= 2, "a picture costs its own Block");
  file.reads.clear();
  (void)track->picture(31);
  (void)track->picture(32);
  expect(file.reads.size() <= 3, "and each step after it only that step");
  file.reads.clear();
  (void)track->picture(5);
  expect(file.reads.size() <= 6, "a seek into a fade reads back to its beginning and no further");

  expect(!track->at(kSecond - 1) && track->at(kSecond) == 1U && track->at(3 * kSecond - 1) == 1U &&
             track->at(3 * kSecond) == 2U && track->at(1'000 * kSecond) == track->size() - 1,
         "the Block that is due is the last that has begun");
  expect(forward.back().endNanoseconds == forward.back().startNanoseconds + 3 * kSecond / 2 + 30 * kSecond,
         "a last caption that nothing takes away goes by itself");

  // A track cut from the middle of an epoch: its first Block names an object
  // that never came, and no other picture may pass for it.
  const Bytes headless = indexedFilm({.codec = "S_HDMV/PGS", .payload = [&](std::size_t caption) {
                                        return fade(caption == 0 ? 1 : caption);
                                      }});
  CountingReader cutFile(octets(headless));
  SubtitleTrackReader cutReader(cutFile, 2, subtitles::TextCodec::Unknown);
  const auto cut = wholeTrack(cutReader, subtitles::BitmapCodec::HdmvPgs);
  for (const std::size_t block : {0, 9, 0})
    expect(cut->picture(block)->parts.empty() == (block == 0), "a caption without its beginning is not shown");

  // Blocks out of order: a film may have them, and time decides.
  const Bytes shuffled = indexedFilm({.codec = "S_HDMV/PGS", .captionTimes = {3'000, 2'000, 1'000}, .payload = fade});
  CountingReader shuffledFile(octets(shuffled));
  SubtitleTrackReader shuffledReader(shuffledFile, 2, subtitles::TextCodec::Unknown);
  const auto byTime = wholeTrack(shuffledReader, subtitles::BitmapCodec::HdmvPgs);
  for (std::size_t block = 1; block < byTime->size(); ++block)
    expect(byTime->startOf(block - 1) < byTime->startOf(block) && byTime->at(byTime->startOf(block)) == block,
           "the Blocks of a track are in the order of their times");

  FailingReader lost(film, 1'000);
  SubtitleTrackReader again(lost, 2, subtitles::TextCodec::Unknown);
  const auto orphan = wholeTrack(again, subtitles::BitmapCodec::HdmvPgs);
  expect(orphan->picture(7).has_value(), "the disk is there");
  lost.reads = 1'000;
  expect(!orphan->picture(14), "a lost disk is reported");
  lost.reads = 0;
  const auto back = orphan->picture(8);
  expect(back && isSame(*back, forward[8]), "and when it is back, so are the pictures");
}

void testCompressedTracks() {
  const auto number = [](std::size_t caption) { return characterBytes(std::to_string(caption)); };
#ifdef __APPLE__  // Only the macOS build has zlib; elsewhere mpv plays these tracks.
  for (const bool counted : {false, true}) {
    IndexedFilm shape{.payload = [&](std::size_t caption) { return zlibStream(number(caption)); },
                      .trackExtras = contentEncodings(0)};
    if (!counted)
      shape.count.reset();
    expect(isWholeFilm(loadFilm(indexedFilm(shape)).load), "a zlib track is unpacked");
  }
  const SubtitleTrackLoad damaged =
      loadFilm(indexedFilm({.payload = [&](std::size_t caption) {
                              Bytes stream = zlibStream(number(caption));
                              if (caption == 5)
                                stream.pop_back();
                              return stream;
                            },
                            .trackExtras = contentEncodings(0)})).load;
  expect(damaged.ok && damaged.cues.size() == kFilmCaptions - 1, "a damaged stream costs its own caption");
#else
  const SubtitleTrackLoad packed = loadFilm(indexedFilm({.trackExtras = contentEncodings(0)})).load;
  expect(!packed.ok && !packed.error.empty() && packed.cues.empty(), "a zlib track is refused, not shown as text");
#endif
  const SubtitleTrackLoad stripped =
      loadFilm(indexedFilm({.payload = number, .trackExtras = contentEncodings(3, characterBytes("No. "))})).load;
  expect(stripped.cues.size() == kFilmCaptions && stripped.cues.front().text == "No. 0",
         "what was taken off the front of every frame is put back");
  for (const Bytes& encodings : {contentEncodings(1), contentEncodings(2)}) {
    const SubtitleTrackLoad unknown = loadFilm(indexedFilm({.trackExtras = encodings})).load;
    expect(!unknown.ok && !unknown.error.empty() && unknown.cues.empty(),
           "bzip2 and LZO are refused, not shown as text");
  }
}

void testHostileIndexIsBounded() {
  // Every entry names a BlockGroup of a hundred thousand two-byte children and
  // no Block.
  Bytes voids;
  for (std::size_t i = 0; i < 100'000; ++i)
    append(voids, element(0xEC, {}));
  const Bytes group = element(0xA0, voids);
  const Bytes film = indexedFilm({.lie = [&](std::size_t, IndexedFilm::Entry& entry) {
                                    entry.relative -= 20'000 + group.size();
                                  },
                                  .count = {},
                                  .inPicture = group});
  CountingReader file(octets(film));
  SubtitleTrackReader reader(file, 2, subtitles::TextCodec::SubRip);
  for (std::size_t entry = 0; entry < kFilmCaptions; ++entry)
    expect(reader.readMore({}), "the entries are read one by one");
  expect(file.reads.size() < 5 * kFilmCaptions, "what one entry may cost is bounded");
}

}  // namespace

int main() {
  testHeaderInventory();
  testCueLoading();
  testTrackIsolation();
  testEmbeddedAssRendering();
  testCodecMismatchIsHarmless();
  testMissingAndMalformedFiles();
  testCancellation();
  testHeaderPassStaysOutOfClusters();
  testLongFilmKeepsItsLastLine();
  testSubtitlesDoNotNeedTheCues();
  testReachedLimitIsReported();
  testWholeIndexIsEnough();
  testInventoryStopsAtTheFirstCluster();
  testIndexThatProvesNothing();
  testCaptionsComeInSteps();
  testForgedCaptionsGo();
  testDamageCostsOneCluster();
  testLostDiskEndsTheRead();
  testChangedFileIsReported();
  testBitmapTracks();
  testPicturesAreReadWhenAskedFor();
  testCompressedTracks();
  testHostileIndexIsBounded();
  if (failures != 0) {
    std::cerr << failures << " Matroska subtitle test(s) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "Matroska subtitle tests passed\n";
  return EXIT_SUCCESS;
}
