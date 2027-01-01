#pragma once

#include "media/byte_source.hpp"
#include "platform/macos/avfoundation_media_source.hpp"

#import <AVFoundation/AVFoundation.h>
#include <CoreMedia/CoreMedia.h>

#include <atomic>
#include <memory>

namespace wam::macos {

#if defined(WAM_NATIVE_TEST_SEAMS)
// Called before each read of the media file, on the reading queue.
inline std::atomic<void (*)() noexcept> cursorReadHookForTesting{nullptr};
#endif

// One MP4 or MOV track in decode order, without an AVAssetReader: a sample
// cursor names each sample's times and its place in the file, and its bytes
// are read from there, a batch ahead of their use, on a queue of this reader's
// own. cancel() therefore ends a wait even while the disk does not answer.
//
// Samples state the track's media timeline, as an asset reader's do. They
// carry no edit markers and no priming trims.
class AVFoundationCursorReader final {
 public:
  struct Track {
    AVSampleCursor* first{nil};  // the first sample to hand out
    CMFormatDescriptionRef format{nullptr};
    bool video{false};
    // Video: the media time at which the track's edit begins.
    CMTime editStart{kCMTimeZero};
  };

  // Empty when `first` is not in `path`, as in a movie that refers to media in
  // another file, or one cut short before it.
  [[nodiscard]] static std::unique_ptr<AVFoundationCursorReader> create(
      const Track& track, std::shared_ptr<media::StableFileReader> file,
      const std::filesystem::path& path);
  ~AVFoundationCursorReader();
  AVFoundationCursorReader(const AVFoundationCursorReader&) = delete;
  AVFoundationCursorReader& operator=(const AVFoundationCursorReader&) = delete;

  // The next buffer: one picture, or a few audio packets. Waits for its bytes.
  [[nodiscard]] AVFoundationCopiedSample next();
  void cancel() noexcept;

 private:
  struct State;
  explicit AVFoundationCursorReader(std::shared_ptr<State> state) noexcept;
  std::shared_ptr<State> state_;
};

}  // namespace wam::macos
