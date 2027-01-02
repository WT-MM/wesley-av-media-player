#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace wam::media {

// One audio track of a file, as a reader beside playback saw it.
struct AudioTrackInfo {
  // What names the track for good, in the native engine, in mpv's list and in
  // the memory of the file: the container's own number (Matroska TrackNumber,
  // MP4 track_ID, elementary PID), or the position in the file from 1 where the
  // container has none (LibavformatCursor::trackNumber).
  std::uint64_t number{0};
  // The same stream for FFmpeg, behind "0:": its index, or "i:" and its id. Never
  // its place in a list: FFmpeg and mpv also count tracks that a list leaves out.
  std::string stream;
  // Which of a transport stream's programs holds it, from 0. mpv plays one of
  // them, and only that one's tracks are in its list.
  int program{0};
  std::string language;
  std::string title;
  // Free text from whichever reader saw it ("A_AAC", "mp4a", "aac", ...).
  std::string codec;
  unsigned channels{0};
  bool defaultFlag{false};
};

// At most this many are listed (Matroska's own budget is 64).
inline constexpr std::size_t kMaximumAudioTracks{64};

}  // namespace wam::media
