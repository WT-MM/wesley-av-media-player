#pragma once
#include "media/libavformat_cursor.hpp"
#ifdef __OBJC__
@class AVURLAsset;  // not imported: AVMediaType collides with FFmpeg's
#endif
namespace wam::macos {
struct LibavformatAacTiming {
  media::MediaTime origin, demuxOrigin, end;
};
// Validate a single rate-one edit (optionally following declared silence).
// Packet skip side data remains the exact priming authority for ordinary MP4.
struct LibavformatAacEdit { media::MediaTime start, end; };
// With a reader (network source), the edit list is read through an
// AVAssetResourceLoader over that reader instead of the path.
std::optional<LibavformatAacEdit> inspectLibavformatAacEdit(
    const std::filesystem::path&, int trackId,
    std::shared_ptr<media::SeekableByteReader> reader = nullptr);
std::optional<LibavformatAacTiming> proveLibavformatAacTiming(
    const std::filesystem::path&, int trackId,
    const media::LibavformatCursor::Packet&,
    std::shared_ptr<media::SeekableByteReader> reader = nullptr);
#ifdef __OBJC__
// An AVURLAsset reading every byte through `reader` (WAMKit's network frame
// capture). *keepAlive must be retained as long as the asset is used.
AVURLAsset* readerBackedAsset(std::shared_ptr<media::SeekableByteReader> reader, id* keepAlive);
#endif
}
